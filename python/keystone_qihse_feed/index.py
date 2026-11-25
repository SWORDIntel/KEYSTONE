"""Authorized search index projection and stream consumer for QIHSE change feed.

Maintains an indexed projection of metadata, permitted disassembly text, and QIHSE
artifact-ID backreferences derived strictly from the durable feed. Search operations
enforce explicit tenant, clearance, and SCI compartment authorization with zero
metadata leakage. Payload bytes are never served directly from the index without
QIHSE reauthorization and exact content verification.
"""

from __future__ import annotations

import base64
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
from typing import Any
import uuid

from . import FeedCorruption, FeedRecord, TOMBSTONE
from .custody import (
    CUSTODY_SCHEMA,
    AnalysisCustodyRecord,
    CustodyValidationError,
    LocalCustodyStore,
    _utc_now_iso,
    compute_record_sha256,
    validate_custody_record,
)
from .durable import DurableFeed


class SearchAuthorizationError(PermissionError):
    """The requesting principal lacks the necessary tenant, clearance, or SCI context."""


class QihseReauthorizationError(PermissionError):
    """QIHSE denied reauthorization to retrieve payload bytes."""


class PayloadIntegrityError(ValueError):
    """Payload retrieved from QIHSE failed exact content verification."""


class QihseOutageError(RuntimeError):
    """QIHSE service is unreachable or in outage; fail-closed."""


_SHA256_HEX_RE = re.compile(r"^[0-9a-f]{64}$")
_REQUIRED_CUSTODY_HINT_FIELDS = frozenset({
    "binary_sha256",
    "output_sha256",
    "tool_versions",
    "run_id",
    "authorizing_session",
    "verdict",
})


def _normalize_sha256_filter(value: Any, field_name: str) -> str:
    if type(value) is not str:
        raise CustodyValidationError(f"{field_name}: expected string")
    raw = value[len("sha256:") :] if value.startswith("sha256:") else value
    if not _SHA256_HEX_RE.fullmatch(raw):
        raise CustodyValidationError(
            f"{field_name}: expected 64-char lowercase hex SHA-256 digest"
        )
    return raw


def _resolve_tenant(tenant: str | int) -> tuple[int, str]:
    if type(tenant) is int:
        if not 0 < tenant < (1 << 32):
            raise ValueError("tenant_id out of valid range")
        return tenant, str(tenant)
    if type(tenant) is not str:
        raise ValueError("tenant must be a non-empty string or positive integer")
    if not tenant or not tenant.strip() or "\x00" in tenant:
        raise ValueError("tenant must be a non-empty string without NUL bytes")
    if tenant.isdigit():
        val = int(tenant)
        if not 0 < val < (1 << 32):
            raise ValueError("numeric tenant out of valid range")
        return val, tenant
    digest = hashlib.sha256(tenant.encode("utf-8")).digest()
    val = int.from_bytes(digest[:4], "big") & 0x7FFFFFFF
    return (val if val != 0 else 1), tenant


def _parse_compartments(compartments: Sequence[str] | int) -> tuple[int, tuple[str, ...]]:
    if type(compartments) is int:
        if not 0 <= compartments < (1 << 62):
            raise ValueError("sci bitmask out of range")
        return compartments, ()
    if isinstance(compartments, (str, bytes)):
        raise ValueError("compartments must be a sequence of strings")
    sci = 0
    symbolic: set[str] = set()
    for entry in compartments:
        if type(entry) is not str or not entry or not entry.strip() or "\x00" in entry:
            raise ValueError("compartment entries must be non-empty strings without NUL")
        if entry.startswith("sci:") and entry[4:].isdigit():
            val = int(entry[4:])
            if not 0 <= val < (1 << 62):
                raise ValueError("compartment sci value out of range")
            sci |= val
        elif entry.startswith("bit:") and entry[4:].isdigit():
            bit = int(entry[4:])
            if not 0 <= bit < 62:
                raise ValueError("compartment bit index out of range")
            sci |= 1 << bit
        elif entry.startswith("0x"):
            try:
                val = int(entry, 16)
            except ValueError as exc:
                raise ValueError(f"invalid hex compartment {entry!r}") from exc
            if not 0 <= val < (1 << 62):
                raise ValueError("compartment hex value out of range")
            sci |= val
        elif entry.isdigit():
            val = int(entry)
            if not 0 <= val < (1 << 62):
                raise ValueError("compartment numeric value out of range")
            sci |= val
        else:
            symbolic.add(entry)
            bit = 16 + (
                int.from_bytes(hashlib.sha256(entry.encode("utf-8")).digest()[:2], "big") % 46
            )
            sci |= 1 << bit
    return sci, tuple(sorted(symbolic))


@dataclass(frozen=True)
class SearchPrincipal:
    tenant_id: int
    clearance: int
    sci: int = 0
    compartments: tuple[str, ...] = ()
    tenant: str | None = None

    @classmethod
    def for_tenant(
        cls,
        tenant: str | int,
        clearance: int,
        compartments: Sequence[str] = (),
        *,
        sci: int = 0,
    ) -> SearchPrincipal:
        tenant_id, tenant_label = _resolve_tenant(tenant)
        comp_sci, sym_comps = _parse_compartments(compartments)
        return cls(
            tenant_id=tenant_id,
            clearance=clearance,
            sci=sci | comp_sci,
            compartments=sym_comps,
            tenant=tenant_label,
        )

    def effective_tenant_id(self) -> int:
        if self.tenant is not None and self.tenant_id == 0:
            return _resolve_tenant(self.tenant)[0]
        return self.tenant_id

    def effective_sci(self) -> int:
        comp_sci, _ = _parse_compartments(self.compartments)
        return self.sci | comp_sci

    def can_access(
        self,
        record_tenant: int,
        record_clearance: int,
        record_sci: int,
        *,
        record_compartments: Sequence[str] = (),
        record_tenant_label: str | None = None,
    ) -> bool:
        if self.effective_tenant_id() != record_tenant:
            return False
        if self.tenant is not None and record_tenant_label is not None:
            if self.tenant != record_tenant_label:
                return False
        if self.clearance < record_clearance:
            return False
        if record_sci & ~self.effective_sci():
            return False
        if record_compartments:
            _, rec_sym = _parse_compartments(record_compartments)
            if rec_sym and not set(rec_sym).issubset(set(self.compartments)):
                return False
        return True


@dataclass(frozen=True)
class SearchHit:
    object_id: str
    resource_id: str
    qihse_artifact_id: str
    classification: int
    sci: int
    tenant_id: int
    generation: int
    stale: bool
    cursor: int = 0
    freshness: str = "fresh"
    status: str = "complete"
    incomplete: bool = False
    source_artifact_id: str = ""

    def __post_init__(self):
        if not self.source_artifact_id:
            object.__setattr__(self, "source_artifact_id", self.qihse_artifact_id)
        if self.stale and self.freshness == "fresh":
            object.__setattr__(self, "freshness", "stale")
        elif not self.stale and self.freshness == "stale":
            object.__setattr__(self, "freshness", "stale")


def _append_unique_token(tokens: list[str], seen: set[str], value: Any) -> None:
    if value is None:
        return
    text = str(value).strip()
    if text and text not in seen:
        seen.add(text)
        tokens.append(text)


def _extract_custody_candidate(manifest: Mapping[str, Any]) -> dict[str, Any] | None:
    """Validate and normalize custody metadata from a manifest if present."""
    if manifest.get("schema") == CUSTODY_SCHEMA:
        validated = validate_custody_record(manifest)
        validated["record_sha256"] = compute_record_sha256(validated)
        return validated

    nested = manifest.get("custody")
    if isinstance(nested, Mapping):
        candidate = dict(nested)
        if "schema" not in candidate:
            candidate["schema"] = CUSTODY_SCHEMA
        if "created_at_utc" not in candidate and manifest.get("created_at_utc") is not None:
            candidate["created_at_utc"] = manifest["created_at_utc"]
        validated = validate_custody_record(candidate)
        validated["record_sha256"] = compute_record_sha256(validated)
        return validated

    if _REQUIRED_CUSTODY_HINT_FIELDS.issubset(manifest.keys()):
        candidate = {
            "schema": CUSTODY_SCHEMA,
            "binary_sha256": manifest["binary_sha256"],
            "tool_versions": manifest["tool_versions"],
            "envelope_sha256": manifest.get("envelope_sha256"),
            "output_sha256": manifest["output_sha256"],
            "output_manifest": manifest.get("output_manifest"),
            "run_id": manifest["run_id"],
            "authorizing_session": manifest["authorizing_session"],
            "verdict": manifest["verdict"],
            "created_at_utc": manifest.get("created_at_utc") or "1970-01-01T00:00:00Z",
            "metadata": manifest.get("metadata"),
        }
        if manifest.get("record_sha256") is not None:
            candidate["record_sha256"] = manifest["record_sha256"]
        validated = validate_custody_record(candidate)
        validated["record_sha256"] = compute_record_sha256(validated)
        return validated

    return None


def _custody_search_tokens(custody: Mapping[str, Any]) -> list[str]:
    tokens: list[str] = []
    seen: set[str] = set()
    _append_unique_token(tokens, seen, custody.get("schema"))
    rec_sha = custody.get("record_sha256")
    if rec_sha:
        _append_unique_token(tokens, seen, rec_sha)
        _append_unique_token(tokens, seen, f"sha256:{rec_sha}")
    _append_unique_token(tokens, seen, custody.get("binary_sha256"))
    _append_unique_token(tokens, seen, custody.get("envelope_sha256"))
    _append_unique_token(tokens, seen, custody.get("output_sha256"))
    _append_unique_token(tokens, seen, custody.get("run_id"))
    _append_unique_token(tokens, seen, custody.get("authorizing_session"))
    _append_unique_token(tokens, seen, custody.get("verdict"))
    tool_versions = custody.get("tool_versions")
    if isinstance(tool_versions, Mapping):
        for tool_name, entry in sorted(tool_versions.items()):
            _append_unique_token(tokens, seen, tool_name)
            if isinstance(entry, Mapping):
                _append_unique_token(tokens, seen, entry.get("commit"))
                _append_unique_token(tokens, seen, entry.get("version"))
                _append_unique_token(tokens, seen, entry.get("binary_sha256"))
    output_manifest = custody.get("output_manifest")
    if isinstance(output_manifest, Mapping):
        for rel_path, file_sha in sorted(output_manifest.items()):
            _append_unique_token(tokens, seen, rel_path)
            _append_unique_token(tokens, seen, file_sha)
    return tokens


def _extract_manifest_and_custody(
    payload_raw: bytes | str,
    resource_id: str,
    event_type: str,
    is_tombstone: bool,
) -> tuple[str, str, str, int, str, dict[str, Any] | None]:
    """Extract (artifact_id, searchable_text, metadata_text, is_incomplete, status, custody)."""
    if is_tombstone:
        artifact_id = resource_id.split("/")[-1]
        searchable_text = f"{resource_id} {event_type} tombstone".strip()
        return artifact_id, searchable_text, "tombstone", 0, "tombstone", None

    payload_bytes = b""
    if isinstance(payload_raw, str):
        try:
            payload_bytes = base64.b64decode(payload_raw, validate=True)
        except Exception:
            payload_bytes = payload_raw.encode("utf-8", errors="ignore")
    elif isinstance(payload_raw, bytes):
        payload_bytes = payload_raw

    artifact_id = resource_id.split("/")[-1]
    disassembly = ""
    meta_tokens: list[str] = []
    seen_tokens: set[str] = set()
    is_incomplete = 0
    status = "complete"
    custody_record: dict[str, Any] | None = None

    if payload_bytes:
        manifest = None
        try:
            manifest = json.loads(payload_bytes.decode("utf-8"))
        except Exception:
            manifest = None

        if isinstance(manifest, dict):
            custody_record = _extract_custody_candidate(manifest)

            # Authoritative artifact backreference
            if manifest.get("artifact_id"):
                artifact_id = str(manifest["artifact_id"])
            elif manifest.get("qihse_artifact_id"):
                artifact_id = str(manifest["qihse_artifact_id"])
            elif not artifact_id and custody_record is not None:
                artifact_id = f"sha256:{custody_record['record_sha256']}"

            # Permitted disassembly text
            disassembly = str(
                manifest.get("disassembly")
                or manifest.get("disassembly_text")
                or manifest.get("text")
                or ""
            )

            # Permitted analysis metadata
            for key in ("producer", "schema", "fidelity", "verdict"):
                _append_unique_token(meta_tokens, seen_tokens, manifest.get(key))
            if manifest.get("functions"):
                funcs = manifest["functions"]
                if isinstance(funcs, list):
                    for f in funcs:
                        _append_unique_token(meta_tokens, seen_tokens, f)
            if manifest.get("metadata") and isinstance(manifest["metadata"], dict):
                _append_unique_token(
                    meta_tokens,
                    seen_tokens,
                    json.dumps(manifest["metadata"], sort_keys=True, separators=(",", ":")),
                )

            if custody_record is not None:
                for tok in _custody_search_tokens(custody_record):
                    _append_unique_token(meta_tokens, seen_tokens, tok)
                if custody_record.get("metadata") and not manifest.get("metadata"):
                    _append_unique_token(
                        meta_tokens,
                        seen_tokens,
                        json.dumps(
                            custody_record["metadata"],
                            sort_keys=True,
                            separators=(",", ":"),
                        ),
                    )

            # Completion & fidelity status
            completion = str(manifest.get("completion", "")).lower()
            fidelity = str(manifest.get("fidelity", "")).lower()
            if (
                completion in ("partial", "incomplete")
                or fidelity in ("partial", "unassessed")
                or manifest.get("incomplete") is True
            ):
                is_incomplete = 1
                status = "incomplete"
        else:
            try:
                text_content = payload_bytes.decode("utf-8")
                disassembly = text_content
            except Exception:
                pass

    metadata_text = " ".join(meta_tokens).strip()
    search_parts = [resource_id, event_type]
    if disassembly:
        search_parts.append(disassembly)
    if meta_tokens:
        search_parts.extend(meta_tokens)

    searchable_text = " ".join(search_parts).strip()
    return artifact_id, searchable_text, metadata_text, is_incomplete, status, custody_record


def _extract_manifest_and_text(
    payload_raw: bytes | str,
    resource_id: str,
    event_type: str,
    is_tombstone: bool,
) -> tuple[str, str, int, str]:
    """Extract (artifact_id, searchable_text, is_incomplete, status) without storing payload.

    Permitted disassembly text and analysis metadata (including custody tokens) are
    indexed into searchable_text; raw payload bytes are discarded and never kept.
    """
    artifact_id, searchable_text, _metadata_text, is_incomplete, status, _custody = (
        _extract_manifest_and_custody(payload_raw, resource_id, event_type, is_tombstone)
    )
    return artifact_id, searchable_text, is_incomplete, status


class KeystoneAnalysisIndex:
    """Authorized index projection over a DurableFeed SQLite database."""

    def __init__(
        self,
        durable_feed: DurableFeed,
        *,
        custody_store: LocalCustodyStore | None = None,
        payload_resolver: Callable[[SearchPrincipal, str], Any] | None = None,
        controller: Any = None,
    ):
        self.durable = durable_feed
        self.db = durable_feed.db
        self.custody_store = custody_store
        self.payload_resolver = payload_resolver
        self.controller = (
            controller if controller is not None else getattr(durable_feed, "controller", None)
        )
        self._ensure_index_tables()
        # Bind durable feed precommit hook so projection is committed with durable state before ACK
        self.durable._precommit_hook = self._on_precommit

    def _ensure_index_tables(self) -> None:
        in_tx = self.db.in_transaction
        if not in_tx:
            self.db.execute("BEGIN IMMEDIATE")
        try:
            self.db.execute(
                """CREATE TABLE IF NOT EXISTS search_projection (
                    object_id TEXT PRIMARY KEY,
                    resource_id TEXT NOT NULL,
                    qihse_artifact_id TEXT NOT NULL,
                    classification INTEGER NOT NULL,
                    sci INTEGER NOT NULL,
                    tenant_id INTEGER NOT NULL,
                    generation INTEGER NOT NULL,
                    cursor INTEGER NOT NULL DEFAULT 0,
                    freshness TEXT NOT NULL DEFAULT 'fresh',
                    status TEXT NOT NULL DEFAULT 'complete',
                    is_incomplete INTEGER NOT NULL DEFAULT 0,
                    searchable_text TEXT NOT NULL,
                    tombstone INTEGER NOT NULL,
                    metadata_text TEXT NOT NULL DEFAULT '',
                    compartments_json TEXT NOT NULL DEFAULT '[]',
                    tenant_label TEXT
                )"""
            )
            search_cols = {
                row[1]
                for row in self.db.execute("PRAGMA table_info(search_projection)").fetchall()
            }
            if "metadata_text" not in search_cols:
                self.db.execute(
                    "ALTER TABLE search_projection ADD COLUMN metadata_text TEXT NOT NULL DEFAULT ''"
                )
            if "compartments_json" not in search_cols:
                self.db.execute(
                    "ALTER TABLE search_projection ADD COLUMN compartments_json TEXT NOT NULL DEFAULT '[]'"
                )
            if "tenant_label" not in search_cols:
                self.db.execute(
                    "ALTER TABLE search_projection ADD COLUMN tenant_label TEXT"
                )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_search_tenant ON search_projection(tenant_id, classification, sci)"
            )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_search_artifact ON search_projection(qihse_artifact_id)"
            )

            self.db.execute(
                """CREATE TABLE IF NOT EXISTS custody_projection (
                    object_id TEXT PRIMARY KEY,
                    resource_id TEXT NOT NULL,
                    qihse_artifact_id TEXT NOT NULL,
                    tenant_id INTEGER NOT NULL,
                    tenant_label TEXT,
                    classification INTEGER NOT NULL,
                    sci INTEGER NOT NULL,
                    compartments_json TEXT NOT NULL DEFAULT '[]',
                    generation INTEGER NOT NULL,
                    cursor INTEGER NOT NULL DEFAULT 0,
                    schema TEXT NOT NULL,
                    record_sha256 TEXT NOT NULL,
                    binary_sha256 TEXT NOT NULL,
                    envelope_sha256 TEXT,
                    output_sha256 TEXT NOT NULL,
                    output_manifest_json TEXT,
                    run_id TEXT NOT NULL,
                    authorizing_session TEXT NOT NULL,
                    verdict TEXT NOT NULL,
                    tool_commits_json TEXT NOT NULL,
                    created_at_utc TEXT NOT NULL,
                    metadata_json TEXT,
                    tombstone INTEGER NOT NULL DEFAULT 0
                )"""
            )
            custody_cols = {
                row[1]
                for row in self.db.execute("PRAGMA table_info(custody_projection)").fetchall()
            }
            migrations = (
                ("tenant_label", "TEXT"),
                ("compartments_json", "TEXT NOT NULL DEFAULT '[]'"),
                ("output_manifest_json", "TEXT"),
                ("metadata_json", "TEXT"),
                ("tombstone", "INTEGER NOT NULL DEFAULT 0"),
            )
            for col_name, col_def in migrations:
                if col_name not in custody_cols:
                    self.db.execute(
                        f"ALTER TABLE custody_projection ADD COLUMN {col_name} {col_def}"
                    )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_proj_tenant ON custody_projection(tenant_id, classification, sci)"
            )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_proj_binary ON custody_projection(binary_sha256, tenant_id, classification, sci)"
            )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_proj_output ON custody_projection(output_sha256, tenant_id, classification, sci)"
            )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_proj_record ON custody_projection(record_sha256, tenant_id, classification, sci)"
            )
            self.db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_proj_run ON custody_projection(run_id)"
            )
            if not in_tx:
                self.db.execute("COMMIT")
        except Exception:
            if not in_tx and self.db.in_transaction:
                self.db.execute("ROLLBACK")
            raise

    def _project_row(
        self,
        db: sqlite3.Connection,
        *,
        object_id: str,
        resource_id: str,
        payload_raw: bytes | str,
        event_type: str,
        classification: int,
        sci: int,
        tenant_id: int,
        tenant_label: str | None,
        compartments: Sequence[str],
        generation: int,
        cursor_val: int,
        is_tombstone: bool,
    ) -> dict[str, Any] | None:
        art_id, s_text, m_text, is_incomp, status, custody_record = _extract_manifest_and_custody(
            payload_raw, resource_id, event_type, is_tombstone
        )
        compartments_json = json.dumps(list(compartments), separators=(",", ":"))

        db.execute(
            """INSERT INTO search_projection (
                object_id, resource_id, qihse_artifact_id, classification, sci,
                tenant_id, generation, cursor, freshness, status, is_incomplete,
                searchable_text, tombstone, metadata_text, compartments_json, tenant_label
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'fresh', ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(object_id) DO UPDATE SET
                resource_id=excluded.resource_id,
                qihse_artifact_id=excluded.qihse_artifact_id,
                classification=excluded.classification,
                sci=excluded.sci,
                tenant_id=excluded.tenant_id,
                generation=excluded.generation,
                cursor=excluded.cursor,
                freshness='fresh',
                status=excluded.status,
                is_incomplete=excluded.is_incomplete,
                searchable_text=excluded.searchable_text,
                tombstone=excluded.tombstone,
                metadata_text=excluded.metadata_text,
                compartments_json=excluded.compartments_json,
                tenant_label=excluded.tenant_label
            """,
            (
                object_id,
                resource_id,
                art_id,
                classification,
                sci,
                tenant_id,
                generation,
                cursor_val,
                status,
                is_incomp,
                s_text,
                1 if is_tombstone else 0,
                m_text,
                compartments_json,
                tenant_label,
            ),
        )

        if is_tombstone:
            db.execute(
                """UPDATE custody_projection
                   SET tombstone = 1, generation = ?, cursor = ?
                   WHERE object_id = ?""",
                (generation, cursor_val, object_id),
            )
            return None

        if custody_record is None:
            db.execute("DELETE FROM custody_projection WHERE object_id = ?", (object_id,))
            return None

        rec_sha = custody_record["record_sha256"]
        tool_commits_json = json.dumps(
            custody_record["tool_versions"],
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=False,
        )
        output_manifest_json = (
            json.dumps(
                custody_record["output_manifest"],
                sort_keys=True,
                separators=(",", ":"),
                ensure_ascii=False,
            )
            if custody_record.get("output_manifest") is not None
            else None
        )
        metadata_json = (
            json.dumps(
                custody_record["metadata"],
                sort_keys=True,
                separators=(",", ":"),
                ensure_ascii=False,
            )
            if custody_record.get("metadata") is not None
            else None
        )

        db.execute(
            """INSERT INTO custody_projection (
                object_id, resource_id, qihse_artifact_id, tenant_id, tenant_label,
                classification, sci, compartments_json, generation, cursor,
                schema, record_sha256, binary_sha256, envelope_sha256, output_sha256,
                output_manifest_json, run_id, authorizing_session, verdict,
                tool_commits_json, created_at_utc, metadata_json, tombstone
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0)
            ON CONFLICT(object_id) DO UPDATE SET
                resource_id=excluded.resource_id,
                qihse_artifact_id=excluded.qihse_artifact_id,
                tenant_id=excluded.tenant_id,
                tenant_label=excluded.tenant_label,
                classification=excluded.classification,
                sci=excluded.sci,
                compartments_json=excluded.compartments_json,
                generation=excluded.generation,
                cursor=excluded.cursor,
                schema=excluded.schema,
                record_sha256=excluded.record_sha256,
                binary_sha256=excluded.binary_sha256,
                envelope_sha256=excluded.envelope_sha256,
                output_sha256=excluded.output_sha256,
                output_manifest_json=excluded.output_manifest_json,
                run_id=excluded.run_id,
                authorizing_session=excluded.authorizing_session,
                verdict=excluded.verdict,
                tool_commits_json=excluded.tool_commits_json,
                created_at_utc=excluded.created_at_utc,
                metadata_json=excluded.metadata_json,
                tombstone=0
            """,
            (
                object_id,
                resource_id,
                art_id,
                tenant_id,
                tenant_label,
                classification,
                sci,
                compartments_json,
                generation,
                cursor_val,
                custody_record["schema"],
                rec_sha,
                custody_record["binary_sha256"],
                custody_record.get("envelope_sha256"),
                custody_record["output_sha256"],
                output_manifest_json,
                custody_record["run_id"],
                custody_record["authorizing_session"],
                custody_record["verdict"],
                tool_commits_json,
                custody_record["created_at_utc"],
                metadata_json,
            ),
        )
        return custody_record

    def _on_precommit(
        self,
        db: sqlite3.Connection,
        record: FeedRecord,
        staged_record: FeedRecord,
        generation: int,
        cursor: int,
    ) -> None:
        """Invoked inside DurableFeed._apply transaction immediately before COMMIT.

        Guarantees that index-generation publication is durable before KEYSTONE.FEED.ACK.
        """
        is_tombstone = bool(record.flags & TOMBSTONE)
        self._project_row(
            db,
            object_id=record.object_id,
            resource_id=record.resource_id,
            payload_raw=record.payload,
            event_type=record.event_type,
            classification=record.classification,
            sci=record.sci,
            tenant_id=record.tenant_id,
            tenant_label=str(record.tenant_id),
            compartments=(),
            generation=generation,
            cursor_val=cursor,
            is_tombstone=is_tombstone,
        )

    def sync_from_durable(self) -> int:
        """Projects unindexed or updated records from objects table into the search projection."""
        cursor = self.db.cursor()
        cursor.execute("SELECT object_id, record FROM objects")
        rows = cursor.fetchall()
        in_tx = self.db.in_transaction
        if not in_tx:
            self.db.execute("BEGIN IMMEDIATE")
        count = 0
        try:
            for object_id, raw_record in rows:
                record_dict = json.loads(raw_record)
                payload_raw = record_dict.get("payload", "")
                resource_id = record_dict["resource_id"]
                flags = record_dict["flags"]
                is_tombstone = bool(flags & TOMBSTONE)
                self._project_row(
                    self.db,
                    object_id=object_id,
                    resource_id=resource_id,
                    payload_raw=payload_raw,
                    event_type=record_dict["event_type"],
                    classification=record_dict["classification"],
                    sci=record_dict["sci"],
                    tenant_id=record_dict["tenant_id"],
                    tenant_label=str(record_dict["tenant_id"]),
                    compartments=(),
                    generation=record_dict["generation"],
                    cursor_val=record_dict.get("offset", self.durable.cursor),
                    is_tombstone=is_tombstone,
                )
                count += 1
            if not in_tx:
                self.db.execute("COMMIT")
        except Exception:
            if not in_tx and self.db.in_transaction:
                self.db.execute("ROLLBACK")
            raise
        return count

    def ingest_custody_record(
        self,
        *,
        tenant: str | int,
        clearance: int,
        compartments: list[str] | tuple[str, ...] = (),
        artifact_id: str,
        record: Mapping[str, Any] | AnalysisCustodyRecord,
        created_at_utc: str | None = None,
    ) -> dict[str, Any]:
        """Validate and project a custody record directly with MAC isolation enforced."""
        tenant_id, tenant_label = _resolve_tenant(tenant)
        if type(clearance) is not int or not 0 <= clearance < (1 << 16):
            raise ValueError("clearance must be an integer in [0, 65535]")
        if type(artifact_id) is not str or not artifact_id or not artifact_id.strip() or "\x00" in artifact_id:
            raise ValueError("artifact_id must be a non-empty string without NUL bytes")
        sci, sym_compartments = _parse_compartments(compartments)

        if isinstance(record, AnalysisCustodyRecord):
            raw_record = record.to_dict(include_digest=True)
        elif isinstance(record, Mapping):
            raw_record = dict(record)
        else:
            raise CustodyValidationError("record must be a Mapping or AnalysisCustodyRecord")

        if created_at_utc is not None:
            if raw_record.get("created_at_utc") is not None and raw_record["created_at_utc"] != created_at_utc:
                raise CustodyValidationError(
                    "created_at_utc argument conflicts with record['created_at_utc']"
                )
            raw_record["created_at_utc"] = created_at_utc
        elif raw_record.get("created_at_utc") is None:
            raw_record["created_at_utc"] = _utc_now_iso()

        validated = validate_custody_record(raw_record)
        rec_sha = compute_record_sha256(validated)
        validated["record_sha256"] = rec_sha

        resource_id = f"custody/{tenant_label}/{artifact_id}"
        object_id = str(
            uuid.uuid5(
                uuid.NAMESPACE_URL,
                f"keystone-custody:{tenant_label}:{artifact_id}:{rec_sha}",
            )
        )

        envelope_payload = json.dumps(
            {
                "qihse_artifact_id": artifact_id,
                "custody": validated,
            },
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=False,
        ).encode("utf-8")

        in_tx = self.db.in_transaction
        if not in_tx:
            self.db.execute("BEGIN IMMEDIATE")
        try:
            projected = self._project_row(
                self.db,
                object_id=object_id,
                resource_id=resource_id,
                payload_raw=envelope_payload,
                event_type="custody.record",
                classification=clearance,
                sci=sci,
                tenant_id=tenant_id,
                tenant_label=tenant_label,
                compartments=sym_compartments,
                generation=self.durable.generation,
                cursor_val=self.durable.cursor,
                is_tombstone=False,
            )
            if not in_tx:
                self.db.execute("COMMIT")
        except Exception:
            if not in_tx and self.db.in_transaction:
                self.db.execute("ROLLBACK")
            raise

        assert projected is not None
        return {
            "object_id": object_id,
            "resource_id": resource_id,
            "artifact_id": artifact_id,
            "qihse_artifact_id": artifact_id,
            "custody_artifact_id": f"sha256:{rec_sha}",
            "record_sha256": rec_sha,
            "binary_sha256": projected["binary_sha256"],
            "envelope_sha256": projected.get("envelope_sha256"),
            "output_sha256": projected["output_sha256"],
            "output_manifest": projected.get("output_manifest"),
            "verdict": projected["verdict"],
            "run_id": projected["run_id"],
            "authorizing_session": projected["authorizing_session"],
            "tool_versions": projected["tool_versions"],
            "created_at_utc": projected["created_at_utc"],
            "metadata": projected.get("metadata"),
            "schema": projected["schema"],
            "tenant_id": tenant_id,
            "classification": clearance,
            "sci": sci,
            "compartments": list(sym_compartments),
        }

    def search(
        self,
        principal: SearchPrincipal,
        query: str,
        *,
        include_tombstones: bool = False,
    ) -> list[SearchHit]:
        """Authorized candidate search filtering by principal tenant, clearance, and SCI."""
        if not isinstance(principal, SearchPrincipal):
            raise TypeError("principal must be a SearchPrincipal")
        cursor = self.db.cursor()
        tombstone_clause = "" if include_tombstones else "AND tombstone = 0"
        query_pattern = f"%{query}%"
        eff_tenant = principal.effective_tenant_id()

        cursor.execute(
            f"""SELECT object_id, resource_id, qihse_artifact_id, classification, sci,
                       tenant_id, generation, cursor, freshness, status, is_incomplete,
                       tombstone, compartments_json, tenant_label
                FROM search_projection
                WHERE tenant_id = ?
                  AND classification <= ?
                  AND searchable_text LIKE ?
                  {tombstone_clause}
            """,
            (eff_tenant, principal.clearance, query_pattern),
        )

        hits: list[SearchHit] = []
        current_generation = self.durable.generation
        for row in cursor.fetchall():
            (
                obj_id,
                res_id,
                art_id,
                cls,
                sci,
                tenant,
                gen,
                cur,
                fresh,
                stat,
                incomp,
                tomb,
                comp_json,
                tenant_lbl,
            ) = row
            row_comps = json.loads(comp_json) if comp_json else ()
            if not principal.can_access(
                tenant,
                cls,
                sci,
                record_compartments=row_comps,
                record_tenant_label=tenant_lbl,
            ):
                continue
            # Mark candidate as stale if its generation precedes current durable generation
            is_stale = gen < current_generation
            freshness_val = "stale" if is_stale else fresh
            hits.append(
                SearchHit(
                    object_id=obj_id,
                    resource_id=res_id,
                    qihse_artifact_id=art_id,
                    classification=cls,
                    sci=sci,
                    tenant_id=tenant,
                    generation=gen,
                    stale=is_stale,
                    cursor=cur,
                    freshness=freshness_val,
                    status=stat,
                    incomplete=bool(incomp),
                    source_artifact_id=art_id,
                )
            )
        return hits

    def _row_to_custody_entry(self, row: tuple[Any, ...]) -> dict[str, Any]:
        (
            obj_id,
            res_id,
            art_id,
            tenant_id,
            tenant_label,
            cls,
            sci,
            comp_json,
            gen,
            cur,
            schema,
            rec_sha,
            bin_sha,
            env_sha,
            out_sha,
            out_manifest_json,
            run_id,
            auth_sess,
            verdict,
            tool_commits_json,
            created_at_utc,
            metadata_json,
        ) = row

        tool_versions = json.loads(tool_commits_json)
        output_manifest = json.loads(out_manifest_json) if out_manifest_json is not None else None
        metadata = json.loads(metadata_json) if metadata_json is not None else None
        compartments = json.loads(comp_json) if comp_json else []

        reconstructed = {
            "schema": schema,
            "binary_sha256": bin_sha,
            "tool_versions": tool_versions,
            "envelope_sha256": env_sha,
            "output_sha256": out_sha,
            "output_manifest": output_manifest,
            "run_id": run_id,
            "authorizing_session": auth_sess,
            "verdict": verdict,
            "created_at_utc": created_at_utc,
            "metadata": metadata,
        }
        try:
            computed_sha = compute_record_sha256(reconstructed)
        except Exception as exc:
            raise PayloadIntegrityError(
                f"projected custody row {obj_id} failed canonical digest check: {exc}"
            ) from exc
        if computed_sha != rec_sha:
            raise PayloadIntegrityError(
                f"projected custody row {obj_id} record_sha256 mismatch: "
                f"stored={rec_sha}, computed={computed_sha}"
            )

        is_stale = gen < self.durable.generation
        return {
            "object_id": obj_id,
            "resource_id": res_id,
            "artifact_id": art_id,
            "qihse_artifact_id": art_id,
            "custody_artifact_id": f"sha256:{rec_sha}",
            "record_sha256": rec_sha,
            "binary_sha256": bin_sha,
            "envelope_sha256": env_sha,
            "output_sha256": out_sha,
            "output_manifest": output_manifest,
            "verdict": verdict,
            "run_id": run_id,
            "authorizing_session": auth_sess,
            "tool_versions": tool_versions,
            "created_at_utc": created_at_utc,
            "metadata": metadata,
            "schema": schema,
            "tenant_id": tenant_id,
            "tenant_label": tenant_label,
            "classification": cls,
            "sci": sci,
            "compartments": compartments,
            "generation": gen,
            "cursor": cur,
            "stale": is_stale,
        }

    def _query_custody_projection(
        self,
        principal: SearchPrincipal,
        *,
        clauses: list[str],
        params: list[Any],
        limit: int | None = None,
    ) -> list[dict[str, Any]]:
        if not isinstance(principal, SearchPrincipal):
            raise TypeError("principal must be a SearchPrincipal")
        if limit is not None and (type(limit) is not int or limit <= 0):
            raise ValueError("limit must be a positive integer")

        eff_tenant = principal.effective_tenant_id()
        where_clauses = [
            "tenant_id = ?",
            "classification <= ?",
            "tombstone = 0",
            *clauses,
        ]
        sql_params: list[Any] = [eff_tenant, principal.clearance, *params]

        rows = self.db.execute(
            f"""SELECT object_id, resource_id, qihse_artifact_id, tenant_id, tenant_label,
                       classification, sci, compartments_json, generation, cursor,
                       schema, record_sha256, binary_sha256, envelope_sha256, output_sha256,
                       output_manifest_json, run_id, authorizing_session, verdict,
                       tool_commits_json, created_at_utc, metadata_json
                FROM custody_projection
                WHERE {' AND '.join(where_clauses)}
                ORDER BY created_at_utc DESC, generation DESC, record_sha256 ASC
            """,
            sql_params,
        ).fetchall()

        results: list[dict[str, Any]] = []
        for row in rows:
            tenant_id = row[3]
            tenant_label = row[4]
            cls = row[5]
            sci = row[6]
            row_comps = json.loads(row[7]) if row[7] else ()
            if not principal.can_access(
                tenant_id,
                cls,
                sci,
                record_compartments=row_comps,
                record_tenant_label=tenant_label,
            ):
                continue
            results.append(self._row_to_custody_entry(row))
            if limit is not None and len(results) >= limit:
                break
        return results

    def find_by_binary_sha256(
        self,
        principal: SearchPrincipal,
        binary_sha256: str,
        *,
        limit: int = 50,
    ) -> list[dict[str, Any]]:
        """Authorized custody lookup by target binary SHA-256."""
        clean_sha = _normalize_sha256_filter(binary_sha256, "binary_sha256")
        return self._query_custody_projection(
            principal,
            clauses=["binary_sha256 = ?"],
            params=[clean_sha],
            limit=limit,
        )

    def find_by_output_sha256(
        self,
        principal: SearchPrincipal,
        output_sha256: str,
        *,
        limit: int = 50,
    ) -> list[dict[str, Any]]:
        """Authorized custody lookup by analysis output SHA-256."""
        clean_sha = _normalize_sha256_filter(output_sha256, "output_sha256")
        return self._query_custody_projection(
            principal,
            clauses=["output_sha256 = ?"],
            params=[clean_sha],
            limit=limit,
        )

    def _verify_payload_against_entry(
        self,
        payload_data: Any,
        entry: Mapping[str, Any],
    ) -> None:
        if isinstance(payload_data, Mapping):
            try:
                validated = _extract_custody_candidate(payload_data)
            except CustodyValidationError as exc:
                raise PayloadIntegrityError(f"stored custody payload invalid: {exc}") from exc
            if validated is None:
                raise PayloadIntegrityError("stored mapping payload lacks custody fields")
            if validated["record_sha256"] != entry["record_sha256"]:
                raise PayloadIntegrityError(
                    f"stored custody record_sha256 mismatch: {validated['record_sha256']} != {entry['record_sha256']}"
                )
            for field in (
                "binary_sha256",
                "envelope_sha256",
                "output_sha256",
                "verdict",
                "run_id",
                "authorizing_session",
                "tool_versions",
            ):
                if validated.get(field) != entry.get(field):
                    raise PayloadIntegrityError(f"stored custody field mismatch on {field}")
            return

        if not isinstance(payload_data, bytes):
            raise PayloadIntegrityError("resolved payload must be bytes or mapping")

        art_id = str(entry["qihse_artifact_id"])
        digest_checked = False

        if art_id.startswith("sha384_") or art_id.startswith("sha384:"):
            expected_384 = art_id.split(":", 1)[-1].split("_", 1)[-1]
            if len(expected_384) == 96:
                actual_384 = hashlib.sha384(payload_data).hexdigest()
                if actual_384.lower() != expected_384.lower():
                    raise PayloadIntegrityError(
                        f"QIHSE payload SHA-384 mismatch: {actual_384} != {expected_384}"
                    )
                digest_checked = True

        parsed_json: Any = None
        try:
            parsed_json = json.loads(payload_data.decode("utf-8"))
        except Exception:
            parsed_json = None

        if isinstance(parsed_json, Mapping):
            custody_obj = _extract_custody_candidate(parsed_json)
            if custody_obj is not None:
                if custody_obj["record_sha256"] != entry["record_sha256"]:
                    raise PayloadIntegrityError(
                        f"stored JSON custody record_sha256 mismatch: "
                        f"{custody_obj['record_sha256']} != {entry['record_sha256']}"
                    )
                for field in (
                    "binary_sha256",
                    "envelope_sha256",
                    "output_sha256",
                    "verdict",
                    "run_id",
                    "authorizing_session",
                    "tool_versions",
                ):
                    if custody_obj.get(field) != entry.get(field):
                        raise PayloadIntegrityError(f"stored custody field mismatch on {field}")
                return

        if not digest_checked:
            actual_256 = hashlib.sha256(payload_data).hexdigest()
            expected_256_candidates = {
                entry["record_sha256"],
                entry["output_sha256"],
                entry["binary_sha256"],
            }
            if entry.get("envelope_sha256"):
                expected_256_candidates.add(entry["envelope_sha256"])
            if art_id.startswith("sha256:"):
                expected_256_candidates = {art_id[len("sha256:") :]}
            if actual_256 not in expected_256_candidates:
                raise PayloadIntegrityError(
                    f"QIHSE payload SHA-256 mismatch: {actual_256} not in expected digests"
                )

    def _verify_entry_payload(
        self,
        principal: SearchPrincipal,
        entry: Mapping[str, Any],
        *,
        custody_store: LocalCustodyStore | None = None,
        payload_resolver: Callable[[SearchPrincipal, str], Any] | None = None,
    ) -> tuple[bool, str]:
        store = custody_store if custody_store is not None else self.custody_store
        resolver = payload_resolver if payload_resolver is not None else self.payload_resolver
        verified_any = False

        if store is not None:
            try:
                stored = store.get(entry["record_sha256"])
            except KeyError as exc:
                raise PayloadIntegrityError(
                    f"custody_store missing record {entry['record_sha256']}"
                ) from exc
            except CustodyValidationError as exc:
                raise PayloadIntegrityError(str(exc)) from exc
            self._verify_payload_against_entry(stored, entry)
            verified_any = True

        if resolver is not None:
            resolved = resolver(principal, entry["qihse_artifact_id"])
            if resolved is None:
                raise PayloadIntegrityError(
                    f"payload_resolver returned None for {entry['qihse_artifact_id']}"
                )
            self._verify_payload_against_entry(resolved, entry)
            verified_any = True

        ctrl = self.controller
        if ctrl is not None and hasattr(ctrl, "call"):
            art_store = getattr(ctrl, "artifact_store", None)
            sim_outage = bool(getattr(ctrl, "simulate_outage", False))
            has_store = bool(art_store) or sim_outage or art_store is None
            if has_store:
                eff_tenant = principal.effective_tenant_id()
                eff_sci = principal.effective_sci()
                try:
                    reply = ctrl.call(
                        "QIHSE.ARTIFACT.GET",
                        entry["qihse_artifact_id"],
                        str(eff_tenant),
                        str(principal.clearance),
                        str(eff_sci),
                    )
                except Exception as exc:
                    raise QihseOutageError(
                        f"QIHSE service unavailable during custody re-anchoring: {exc}"
                    ) from exc

                kind = getattr(reply, "kind", None)
                val = getattr(reply, "value", None)
                if kind == "error" or val == b"ERR_DENIED":
                    if val == b"ERR_NOT_FOUND":
                        raise PayloadIntegrityError(
                            f"QIHSE artifact missing for {entry['qihse_artifact_id']}"
                        )
                    raise QihseReauthorizationError(
                        "QIHSE denied reauthorization during custody re-anchoring"
                    )
                elif kind == "bulk" and isinstance(val, bytes):
                    self._verify_payload_against_entry(val, entry)
                    verified_any = True
                elif kind == "simple" and val == b"OK" and art_store is None:
                    # Feed-only mock controller returning generic OK without an artifact store
                    pass
                else:
                    raise QihseReauthorizationError(
                        f"QIHSE failed to return valid payload: {reply}"
                    )

        if verified_any:
            return True, "ok"
        return False, "unavailable"

    def reanchor_verdict(
        self,
        principal: SearchPrincipal,
        *,
        record_sha256: str | None = None,
        binary_sha256: str | None = None,
        output_sha256: str | None = None,
        verify_payload: bool = True,
        custody_store: LocalCustodyStore | None = None,
        payload_resolver: Callable[[SearchPrincipal, str], Any] | None = None,
    ) -> list[dict[str, Any]]:
        """Re-anchor verdicts to verified custody chains for an authorized principal."""
        clauses: list[str] = []
        params: list[Any] = []
        if record_sha256 is not None:
            clauses.append("record_sha256 = ?")
            params.append(_normalize_sha256_filter(record_sha256, "record_sha256"))
        if binary_sha256 is not None:
            clauses.append("binary_sha256 = ?")
            params.append(_normalize_sha256_filter(binary_sha256, "binary_sha256"))
        if output_sha256 is not None:
            clauses.append("output_sha256 = ?")
            params.append(_normalize_sha256_filter(output_sha256, "output_sha256"))

        entries = self._query_custody_projection(
            principal,
            clauses=clauses,
            params=params,
        )

        for entry in entries:
            entry["record_integrity"] = "ok"
            if verify_payload:
                verified, p_status = self._verify_entry_payload(
                    principal,
                    entry,
                    custody_store=custody_store,
                    payload_resolver=payload_resolver,
                )
                entry["payload_verified"] = verified
                entry["payload_status"] = p_status
            else:
                entry["payload_verified"] = False
                entry["payload_status"] = "skipped"

        return entries


def retrieve_artifact_payload(
    principal: SearchPrincipal,
    hit: SearchHit,
    qihse_controller: Any,
    *,
    expected_content_digest: str | None = None,
) -> bytes:
    """Retrieve artifact payload bytes requiring QIHSE reauthorization and exact content verification.

    KEYSTONE does not serve payload bytes from its candidate search index.
    The principal clearance and SCI are re-verified, QIHSE authorizes disclosure,
    and the retrieved byte stream is verified against the SHA-384 content digest.
    """
    if not principal.can_access(hit.tenant_id, hit.classification, hit.sci):
        raise SearchAuthorizationError(
            f"Principal lacks necessary clearance/SCI for tenant {hit.tenant_id}"
        )

    try:
        reply = qihse_controller.call(
            "QIHSE.ARTIFACT.GET",
            hit.qihse_artifact_id,
            str(principal.tenant_id),
            str(principal.clearance),
            str(principal.sci),
        )
    except Exception as exc:
        raise QihseOutageError(f"QIHSE service unavailable during reauthorization: {exc}") from exc

    if getattr(reply, "kind", None) == "error" or getattr(reply, "value", None) == b"ERR_DENIED":
        raise QihseReauthorizationError("QIHSE denied reauthorization for payload retrieval")
    if getattr(reply, "kind", None) != "bulk" or not isinstance(reply.value, bytes):
        raise QihseReauthorizationError(f"QIHSE failed to return payload: {reply}")

    payload_bytes = reply.value

    # Exact content verification
    digest = hashlib.sha384(payload_bytes).hexdigest()
    expected = expected_content_digest or hit.qihse_artifact_id
    if expected.startswith("sha384_") or expected.startswith("sha384:"):
        expected = expected.split(":", 1)[-1].split("_", 1)[-1]

    if len(expected) == 96 and digest.lower() != expected.lower():
        raise PayloadIntegrityError(
            f"Exact content verification failed: SHA-384 {digest} != expected {expected}"
        )

    return payload_bytes


class KeystoneFeedConsumer:
    """Consumes QIHSE authenticated KEYSTONE.FEED.* stream into a durable analysis index.

    Handles at-least-once delivery, replay gaps, duplicate/replacement events,
    and ACK only after durable index-generation publication. Supports rebuilding
    equivalent indexes from QIHSE authority without mutating authoritative state.
    """

    def __init__(self, durable_feed: DurableFeed, index: KeystoneAnalysisIndex | None = None):
        self.durable = durable_feed
        self.index = index or KeystoneAnalysisIndex(durable_feed)
        self.controller = durable_feed.controller
        self.last_seen_offset: int | None = self.durable.cursor if self.durable.cursor > 0 else None
        self.replay_gaps: list[tuple[int, int]] = []
        self.duplicate_count: int = 0
        self.consumed_count: int = 0

    def consume_next(self) -> FeedRecord | None:
        """Consumes one feed event, detects replay gaps, and commits projection before ACK."""
        if self.durable.failed or self.durable.feed_id is None:
            raise RuntimeError("feed failed or not open")

        raw = self.controller.call("KEYSTONE.FEED.NEXT", str(self.durable.feed_id))
        from . import parse_next
        record = parse_next(raw)
        if record is None:
            return None

        # Detect replay gap if offset jumped unexpectedly
        if self.last_seen_offset is not None and record.offset > self.last_seen_offset + 1024:
            self.replay_gaps.append((self.last_seen_offset, record.offset))

        # Check for duplicate / at-least-once replay
        if record.event_id in self.durable.stage._event_ids:
            self.duplicate_count += 1

        self.durable._apply(record)
        self.last_seen_offset = record.offset
        self.consumed_count += 1
        return record

    def consume_all(self, max_records: int | None = None) -> int:
        """Consumes records until stream is drained or max_records reached."""
        count = 0
        while max_records is None or count < max_records:
            rec = self.consume_next()
            if rec is None:
                break
            count += 1
        return count

    @classmethod
    def rebuild_from_authority(
        cls,
        controller: Any,
        directory: str | Path,
        *,
        tenant_id: int,
        clearance: int,
        sci: int,
        prefix: str,
        max_objects: int = 10000,
        max_staged_bytes: int = 32 * 1024 * 1024,
    ) -> KeystoneAnalysisIndex:
        """Rebuild an equivalent candidate index from QIHSE authority.

        Opens a clean durable feed at cursor 0 and streams all events to reconstruct
        an equivalent search projection. Authoritative QIHSE artifacts are never altered.
        """
        root = Path(directory)
        root.mkdir(mode=0o700, parents=True, exist_ok=True)
        db_file = root / "generation.sqlite3"
        lock_file = root / "generation.lock"
        if db_file.exists():
            db_file.unlink()
        if lock_file.exists():
            lock_file.unlink()

        feed = DurableFeed(
            controller,
            directory,
            tenant_id=tenant_id,
            clearance=clearance,
            sci=sci,
            prefix=prefix,
            max_objects=max_objects,
            max_staged_bytes=max_staged_bytes,
        )
        idx = KeystoneAnalysisIndex(feed)
        feed.open()
        consumer = cls(feed, idx)
        consumer.consume_all()
        return idx
