"""Content-addressed analysis custody schema, local store, verification, and diffing.

Provides deterministic canonical JSON serialization, SHA-256 content addressing,
strict fail-closed validation, live artifact/directory-manifest verification,
custody-anchored fixture diffing, and a tamper-evident offline local store.
"""

from __future__ import annotations

import argparse
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import sqlite3
import sys
import tempfile
from typing import Any


CUSTODY_SCHEMA = "keystone.analysis.custody.v1"

KNOWN_VERDICTS = frozenset({
    "BYOVD",
    "BYOTC",
    "HARDWARE_GATED",
    "COMPLETE",
    "PARTIAL",
    "INCONCLUSIVE",
    "BENIGN",
    "MALICIOUS",
})

_SHA256_HEX_RE = re.compile(r"^[0-9a-f]{64}$")

_CANONICAL_FIELDS = frozenset({
    "schema",
    "binary_sha256",
    "tool_versions",
    "envelope_sha256",
    "output_sha256",
    "output_manifest",
    "run_id",
    "authorizing_session",
    "verdict",
    "created_at_utc",
    "metadata",
})

_OPTIONAL_CANONICAL_FIELDS = (
    "envelope_sha256",
    "output_manifest",
    "metadata",
)

_ENVELOPE_DIGEST_FIELDS = frozenset({
    "record_sha256",
    "artifact_id",
})

_ALLOWED_TOP_LEVEL_FIELDS = _CANONICAL_FIELDS | _ENVELOPE_DIGEST_FIELDS

_TOOL_VERSION_FIELDS = frozenset({
    "commit",
    "dirty",
    "binary_sha256",
    "version",
})


class CustodyValidationError(ValueError):
    """Raised when a custody record or live artifact fails strict validation."""


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _validate_sha256(value: Any, field_name: str) -> str:
    if type(value) is not str or not _SHA256_HEX_RE.fullmatch(value):
        raise CustodyValidationError(
            f"{field_name}: expected 64-char lowercase hex SHA-256 digest"
        )
    return value


def _validate_nonempty_text(value: Any, field_name: str) -> str:
    if type(value) is not str:
        raise CustodyValidationError(f"{field_name}: expected string")
    if not value or not value.strip():
        raise CustodyValidationError(f"{field_name}: must be non-empty")
    if "\x00" in value:
        raise CustodyValidationError(f"{field_name}: NUL byte not permitted")
    return value


def _validate_utc_timestamp(value: Any, field_name: str = "created_at_utc") -> str:
    text = _validate_nonempty_text(value, field_name)
    try:
        parsed = datetime.fromisoformat(text)
    except ValueError as exc:
        raise CustodyValidationError(
            f"{field_name}: invalid ISO-8601 timestamp"
        ) from exc
    if parsed.tzinfo is None or parsed.utcoffset() != timedelta(0):
        raise CustodyValidationError(
            f"{field_name}: timestamp must specify UTC timezone (Z or +00:00)"
        )
    return text


def _validate_rel_posix_path(value: Any, field_name: str) -> str:
    text = _validate_nonempty_text(value, field_name)
    if "\\" in text or text.startswith("/"):
        raise CustodyValidationError(
            f"{field_name}: manifest path must be relative POSIX path: {text!r}"
        )
    posix = PurePosixPath(text)
    if posix.is_absolute() or ".." in posix.parts or "." in posix.parts:
        raise CustodyValidationError(
            f"{field_name}: invalid relative path segment in {text!r}"
        )
    normalized = posix.as_posix()
    if normalized != text:
        raise CustodyValidationError(
            f"{field_name}: noncanonical manifest path {text!r} (expected {normalized!r})"
        )
    return normalized


def _validate_json_value(value: Any, field_name: str) -> Any:
    if value is None or type(value) in (str, int, float, bool):
        if type(value) is float and (value != value or value in (float("inf"), float("-inf"))):
            raise CustodyValidationError(f"{field_name}: non-finite float not permitted")
        return value
    if isinstance(value, list):
        return [_validate_json_value(item, f"{field_name}[]") for item in value]
    if isinstance(value, Mapping):
        out: dict[str, Any] = {}
        for k, v in value.items():
            if type(k) is not str:
                raise CustodyValidationError(f"{field_name}: object keys must be strings")
            out[k] = _validate_json_value(v, f"{field_name}.{k}")
        return out
    raise CustodyValidationError(
        f"{field_name}: value of type {type(value).__name__} is not JSON-serializable"
    )


def _validate_tool_versions(value: Any) -> dict[str, dict[str, Any]]:
    if not isinstance(value, Mapping) or len(value) == 0:
        raise CustodyValidationError(
            "tool_versions: expected non-empty mapping of tool version records"
        )
    normalized: dict[str, dict[str, Any]] = {}
    for tool_name, entry in value.items():
        name = _validate_nonempty_text(tool_name, "tool_versions key")
        if not isinstance(entry, Mapping):
            raise CustodyValidationError(
                f"tool_versions[{name!r}]: expected mapping"
            )
        unknown = set(entry.keys()) - _TOOL_VERSION_FIELDS
        if unknown:
            raise CustodyValidationError(
                f"tool_versions[{name!r}]: unexpected fields {sorted(unknown)}"
            )
        if "commit" not in entry:
            raise CustodyValidationError(
                f"tool_versions[{name!r}].commit: required field missing"
            )
        commit = _validate_nonempty_text(
            entry["commit"], f"tool_versions[{name!r}].commit"
        )
        dirty_raw = entry.get("dirty", None)
        if dirty_raw is not None and type(dirty_raw) is not bool:
            raise CustodyValidationError(
                f"tool_versions[{name!r}].dirty: expected bool or None"
            )
        bin_sha_raw = entry.get("binary_sha256", None)
        bin_sha = (
            _validate_sha256(bin_sha_raw, f"tool_versions[{name!r}].binary_sha256")
            if bin_sha_raw is not None
            else None
        )
        ver_raw = entry.get("version", None)
        ver = (
            _validate_nonempty_text(ver_raw, f"tool_versions[{name!r}].version")
            if ver_raw is not None
            else None
        )
        normalized[name] = {
            "commit": commit,
            "dirty": dirty_raw,
            "binary_sha256": bin_sha,
            "version": ver,
        }
    return {k: normalized[k] for k in sorted(normalized)}


def _validate_output_manifest(value: Any) -> dict[str, str] | None:
    if value is None:
        return None
    if not isinstance(value, Mapping):
        raise CustodyValidationError("output_manifest: expected mapping or None")
    normalized: dict[str, str] = {}
    for rel_path, digest in value.items():
        clean_path = _validate_rel_posix_path(rel_path, "output_manifest")
        clean_digest = _validate_sha256(digest, f"output_manifest[{clean_path!r}]")
        normalized[clean_path] = clean_digest
    return {k: normalized[k] for k in sorted(normalized)}


def _validate_metadata(value: Any) -> dict[str, Any] | None:
    if value is None:
        return None
    if not isinstance(value, Mapping):
        raise CustodyValidationError("metadata: expected mapping or None")
    validated = _validate_json_value(value, "metadata")
    try:
        json.dumps(validated, sort_keys=True, separators=(",", ":"), allow_nan=False)
    except (TypeError, ValueError) as exc:
        raise CustodyValidationError("metadata: must be strictly JSON-serializable") from exc
    return validated


def _unwrap_record_mapping(record: AnalysisCustodyRecord | Mapping[str, Any]) -> dict[str, Any]:
    if isinstance(record, AnalysisCustodyRecord):
        return record.to_dict(include_digest=True)
    if not isinstance(record, Mapping):
        raise CustodyValidationError("custody record must be a mapping or AnalysisCustodyRecord")
    # Support envelope wrappers of the shape {"record": {...}, ...} when unwrapping canonical bytes.
    if "schema" not in record and isinstance(record.get("record"), Mapping):
        return dict(record["record"])
    return dict(record)


def canonical_json_bytes(record_dict: AnalysisCustodyRecord | Mapping[str, Any]) -> bytes:
    """Serialize a custody record dict to deterministic sorted-key UTF-8 JSON bytes.

    Excludes self-referential digest fields (`record_sha256`, `artifact_id`) and
    any volatile outer envelope wrapper so hashing is invariant before and after
    attaching content-addressable digest metadata.
    """
    raw = _unwrap_record_mapping(record_dict)
    canonical = {k: v for k, v in raw.items() if k not in _ENVELOPE_DIGEST_FIELDS}
    if "schema" in canonical:
        for opt_key in _OPTIONAL_CANONICAL_FIELDS:
            canonical.setdefault(opt_key, None)
        tv = canonical.get("tool_versions")
        if isinstance(tv, Mapping):
            norm_tv: dict[str, Any] = {}
            for tool_name, entry in tv.items():
                if isinstance(entry, Mapping):
                    norm_entry = dict(entry)
                    norm_entry.setdefault("dirty", None)
                    norm_entry.setdefault("binary_sha256", None)
                    norm_entry.setdefault("version", None)
                    norm_tv[tool_name] = norm_entry
                else:
                    norm_tv[tool_name] = entry
            canonical["tool_versions"] = norm_tv
    try:
        encoded = json.dumps(
            canonical,
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=False,
            allow_nan=False,
        )
    except (TypeError, ValueError) as exc:
        raise CustodyValidationError(f"record is not canonical JSON: {exc}") from exc
    return encoded.encode("utf-8")


def compute_record_sha256(record_dict: AnalysisCustodyRecord | Mapping[str, Any]) -> str:
    """Return the 64-char lowercase SHA-256 hex digest of canonical JSON bytes."""
    return hashlib.sha256(canonical_json_bytes(record_dict)).hexdigest()


def compute_artifact_id(record_dict: AnalysisCustodyRecord | Mapping[str, Any]) -> str:
    """Return the content-addressed artifact identifier `sha256:<digest>`."""
    return f"sha256:{compute_record_sha256(record_dict)}"


def hash_file_sha256(path: str | Path) -> str:
    """Compute the SHA-256 hex digest of a regular file."""
    target = Path(path)
    if not target.exists():
        raise FileNotFoundError(f"file does not exist: {target}")
    if target.is_dir():
        raise IsADirectoryError(f"expected regular file, got directory: {target}")
    if not target.is_file():
        raise CustodyValidationError(f"not a regular file: {target}")
    digest = hashlib.sha256()
    with target.open("rb") as handle:
        while chunk := handle.read(65536):
            digest.update(chunk)
    return digest.hexdigest()


def hash_manifest_dict(manifest: Mapping[str, str]) -> str:
    """Compute deterministic SHA-256 over sorted `relpath:sha256\\n` entries."""
    validated = _validate_output_manifest(manifest)
    assert validated is not None
    lines = "".join(f"{rel}:{sha}\n" for rel, sha in sorted(validated.items()))
    return hashlib.sha256(lines.encode("utf-8")).hexdigest()


def hash_directory_manifest(dir_path: str | Path) -> tuple[str, dict[str, str]]:
    """Hash all regular files under `dir_path` into a canonical manifest.

    Returns `(manifest_sha256, {rel_posix_path: file_sha256})` where
    `manifest_sha256` is the SHA-256 over sorted `relpath:sha256\\n` lines.
    Symlinks inside the directory tree fail closed.
    """
    root = Path(dir_path)
    if not root.exists():
        raise FileNotFoundError(f"directory does not exist: {root}")
    if root.is_symlink() or not root.is_dir():
        raise NotADirectoryError(f"expected non-symlink directory: {root}")

    entries: dict[str, str] = {}
    for current_dir, dirnames, filenames in os.walk(root, followlinks=False):
        current_path = Path(current_dir)
        dirnames.sort()
        for dname in dirnames:
            if (current_path / dname).is_symlink():
                raise CustodyValidationError(
                    f"symlinked directory not permitted in custody manifest: {dname}"
                )
        for fname in sorted(filenames):
            fpath = current_path / fname
            if fpath.is_symlink():
                raise CustodyValidationError(
                    f"symlinked file not permitted in custody manifest: {fname}"
                )
            if not fpath.is_file():
                raise CustodyValidationError(
                    f"non-regular file not permitted in custody manifest: {fname}"
                )
            rel = fpath.relative_to(root).as_posix()
            entries[rel] = hash_file_sha256(fpath)

    sorted_entries = {k: entries[k] for k in sorted(entries)}
    manifest_sha256 = hash_manifest_dict(sorted_entries)
    return manifest_sha256, sorted_entries


def validate_custody_record(
    record_dict: AnalysisCustodyRecord | Mapping[str, Any],
) -> dict[str, Any]:
    """Strictly validate a custody record and return a normalized copy.

    Fails closed on wrong schema version, invalid SHA-256 hex digests, empty
    required identifiers, malformed tool_versions, non-UTC timestamps, unknown
    fields, or mismatched embedded `record_sha256` / `artifact_id`.
    """
    if isinstance(record_dict, AnalysisCustodyRecord):
        raw = record_dict.to_dict(include_digest=True)
    elif isinstance(record_dict, Mapping):
        raw = dict(record_dict)
    else:
        raise CustodyValidationError("custody record must be a mapping or AnalysisCustodyRecord")

    unknown = set(raw.keys()) - _ALLOWED_TOP_LEVEL_FIELDS
    if unknown:
        raise CustodyValidationError(f"unexpected custody record fields: {sorted(unknown)}")

    missing = (
        _CANONICAL_FIELDS - set(_OPTIONAL_CANONICAL_FIELDS)
    ) - set(raw.keys())
    if missing:
        raise CustodyValidationError(f"missing required custody record fields: {sorted(missing)}")

    schema = raw.get("schema")
    if schema != CUSTODY_SCHEMA:
        raise CustodyValidationError(
            f"schema: expected {CUSTODY_SCHEMA!r}, got {schema!r}"
        )

    normalized: dict[str, Any] = {
        "schema": CUSTODY_SCHEMA,
        "binary_sha256": _validate_sha256(raw["binary_sha256"], "binary_sha256"),
        "tool_versions": _validate_tool_versions(raw["tool_versions"]),
        "envelope_sha256": (
            _validate_sha256(raw["envelope_sha256"], "envelope_sha256")
            if raw.get("envelope_sha256") is not None
            else None
        ),
        "output_sha256": _validate_sha256(raw["output_sha256"], "output_sha256"),
        "output_manifest": _validate_output_manifest(raw.get("output_manifest")),
        "run_id": _validate_nonempty_text(raw["run_id"], "run_id"),
        "authorizing_session": _validate_nonempty_text(
            raw["authorizing_session"], "authorizing_session"
        ),
        "verdict": _validate_nonempty_text(raw["verdict"], "verdict"),
        "created_at_utc": _validate_utc_timestamp(raw["created_at_utc"], "created_at_utc"),
        "metadata": _validate_metadata(raw.get("metadata")),
    }

    computed_sha = compute_record_sha256(normalized)
    expected_artifact_id = f"sha256:{computed_sha}"

    if "record_sha256" in raw and raw["record_sha256"] is not None:
        embedded_sha = _validate_sha256(raw["record_sha256"], "record_sha256")
        if embedded_sha != computed_sha:
            raise CustodyValidationError(
                f"record_sha256 mismatch: embedded {embedded_sha}, computed {computed_sha}"
            )
        normalized["record_sha256"] = embedded_sha

    if "artifact_id" in raw and raw["artifact_id"] is not None:
        embedded_art = _validate_nonempty_text(raw["artifact_id"], "artifact_id")
        if embedded_art != expected_artifact_id:
            raise CustodyValidationError(
                f"artifact_id mismatch: embedded {embedded_art}, computed {expected_artifact_id}"
            )
        normalized["artifact_id"] = embedded_art

    return normalized


@dataclass(frozen=True)
class AnalysisCustodyRecord:
    """Immutable, validated, content-addressed analysis custody record."""

    binary_sha256: str
    tool_versions: dict[str, dict[str, Any]]
    output_sha256: str
    run_id: str
    authorizing_session: str
    verdict: str
    created_at_utc: str = field(default_factory=_utc_now_iso)
    schema: str = CUSTODY_SCHEMA
    envelope_sha256: str | None = None
    output_manifest: dict[str, str] | None = None
    metadata: dict[str, Any] | None = None
    record_sha256: str | None = None
    artifact_id: str | None = None

    def __post_init__(self) -> None:
        raw: dict[str, Any] = {
            "schema": self.schema,
            "binary_sha256": self.binary_sha256,
            "tool_versions": self.tool_versions,
            "envelope_sha256": self.envelope_sha256,
            "output_sha256": self.output_sha256,
            "output_manifest": self.output_manifest,
            "run_id": self.run_id,
            "authorizing_session": self.authorizing_session,
            "verdict": self.verdict,
            "created_at_utc": self.created_at_utc,
            "metadata": self.metadata,
        }
        if self.record_sha256 is not None:
            raw["record_sha256"] = self.record_sha256
        if self.artifact_id is not None:
            raw["artifact_id"] = self.artifact_id

        validated = validate_custody_record(raw)
        computed_sha = compute_record_sha256(validated)
        computed_artifact_id = f"sha256:{computed_sha}"

        object.__setattr__(self, "schema", validated["schema"])
        object.__setattr__(self, "binary_sha256", validated["binary_sha256"])
        object.__setattr__(self, "tool_versions", validated["tool_versions"])
        object.__setattr__(self, "envelope_sha256", validated["envelope_sha256"])
        object.__setattr__(self, "output_sha256", validated["output_sha256"])
        object.__setattr__(self, "output_manifest", validated["output_manifest"])
        object.__setattr__(self, "run_id", validated["run_id"])
        object.__setattr__(self, "authorizing_session", validated["authorizing_session"])
        object.__setattr__(self, "verdict", validated["verdict"])
        object.__setattr__(self, "created_at_utc", validated["created_at_utc"])
        object.__setattr__(self, "metadata", validated["metadata"])
        object.__setattr__(self, "record_sha256", computed_sha)
        object.__setattr__(self, "artifact_id", computed_artifact_id)

    def canonical_dict(self) -> dict[str, Any]:
        return {
            "schema": self.schema,
            "binary_sha256": self.binary_sha256,
            "tool_versions": {k: dict(v) for k, v in self.tool_versions.items()},
            "envelope_sha256": self.envelope_sha256,
            "output_sha256": self.output_sha256,
            "output_manifest": (
                dict(self.output_manifest) if self.output_manifest is not None else None
            ),
            "run_id": self.run_id,
            "authorizing_session": self.authorizing_session,
            "verdict": self.verdict,
            "created_at_utc": self.created_at_utc,
            "metadata": json.loads(json.dumps(self.metadata)) if self.metadata is not None else None,
        }

    def to_dict(self, *, include_digest: bool = True) -> dict[str, Any]:
        out = self.canonical_dict()
        if include_digest:
            out["record_sha256"] = self.record_sha256
            out["artifact_id"] = self.artifact_id
        return out

    def canonical_bytes(self) -> bytes:
        return canonical_json_bytes(self.canonical_dict())


def build_custody_record(
    *,
    binary_sha256: str | None = None,
    binary_path: str | Path | None = None,
    tool_versions: Mapping[str, Mapping[str, Any]],
    output_sha256: str | None = None,
    output_manifest: Mapping[str, str] | None = None,
    output_path: str | Path | None = None,
    run_id: str,
    authorizing_session: str,
    verdict: str,
    envelope_sha256: str | None = None,
    envelope_path: str | Path | None = None,
    created_at_utc: str | None = None,
    metadata: Mapping[str, Any] | None = None,
    schema: str = CUSTODY_SCHEMA,
) -> AnalysisCustodyRecord:
    """Build and strictly validate an `AnalysisCustodyRecord`.

    Supports computing SHA-256 digests directly from `binary_path`,
    `envelope_path`, and `output_path` (either a single file or a directory
    manifest). When both a path and an explicit digest are supplied, mismatches
    fail closed with `CustodyValidationError`.
    """
    if binary_path is not None:
        try:
            computed_binary = hash_file_sha256(binary_path)
        except OSError as exc:
            raise CustodyValidationError(f"binary_path unreadable: {exc}") from exc
        if binary_sha256 is not None:
            expected_binary = _validate_sha256(binary_sha256, "binary_sha256")
            if computed_binary != expected_binary:
                raise CustodyValidationError(
                    f"binary_sha256 mismatch: path={computed_binary}, explicit={expected_binary}"
                )
        resolved_binary = computed_binary
    elif binary_sha256 is not None:
        resolved_binary = _validate_sha256(binary_sha256, "binary_sha256")
    else:
        raise CustodyValidationError("either binary_sha256 or binary_path is required")

    if envelope_path is not None:
        try:
            computed_envelope = hash_file_sha256(envelope_path)
        except OSError as exc:
            raise CustodyValidationError(f"envelope_path unreadable: {exc}") from exc
        if envelope_sha256 is not None:
            expected_envelope = _validate_sha256(envelope_sha256, "envelope_sha256")
            if computed_envelope != expected_envelope:
                raise CustodyValidationError(
                    f"envelope_sha256 mismatch: path={computed_envelope}, explicit={expected_envelope}"
                )
        resolved_envelope: str | None = computed_envelope
    else:
        resolved_envelope = (
            _validate_sha256(envelope_sha256, "envelope_sha256")
            if envelope_sha256 is not None
            else None
        )

    resolved_manifest: dict[str, str] | None = (
        _validate_output_manifest(output_manifest) if output_manifest is not None else None
    )
    if output_path is not None:
        out_p = Path(output_path)
        try:
            if out_p.is_dir():
                computed_output, computed_manifest = hash_directory_manifest(out_p)
                if resolved_manifest is not None and computed_manifest != resolved_manifest:
                    raise CustodyValidationError(
                        "output_manifest mismatch against output_path directory"
                    )
                resolved_manifest = computed_manifest
            else:
                if resolved_manifest is not None:
                    raise CustodyValidationError(
                        "output_manifest provided but output_path is not a directory"
                    )
                computed_output = hash_file_sha256(out_p)
        except OSError as exc:
            raise CustodyValidationError(f"output_path unreadable: {exc}") from exc

        if output_sha256 is not None:
            expected_output = _validate_sha256(output_sha256, "output_sha256")
            if computed_output != expected_output:
                raise CustodyValidationError(
                    f"output_sha256 mismatch: path={computed_output}, explicit={expected_output}"
                )
        resolved_output = computed_output
    elif output_sha256 is not None:
        resolved_output = _validate_sha256(output_sha256, "output_sha256")
    elif resolved_manifest is not None:
        resolved_output = hash_manifest_dict(resolved_manifest)
    else:
        raise CustodyValidationError(
            "one of output_sha256, output_manifest, or output_path is required"
        )

    timestamp = _utc_now_iso() if created_at_utc is None else created_at_utc

    return AnalysisCustodyRecord(
        schema=schema,
        binary_sha256=resolved_binary,
        tool_versions=dict(tool_versions) if isinstance(tool_versions, Mapping) else tool_versions,
        envelope_sha256=resolved_envelope,
        output_sha256=resolved_output,
        output_manifest=resolved_manifest,
        run_id=run_id,
        authorizing_session=authorizing_session,
        verdict=verdict,
        created_at_utc=timestamp,
        metadata=dict(metadata) if isinstance(metadata, Mapping) else metadata,
    )


def verify_custody_record(
    record: AnalysisCustodyRecord | Mapping[str, Any],
    *,
    binary_path: str | Path | None = None,
    envelope_path: str | Path | None = None,
    output_path: str | Path | None = None,
) -> dict[str, Any]:
    """Verify record integrity and optional live binary/envelope/output artifacts.

    Raises `CustodyValidationError` on any structural, digest, or live-artifact
    mismatch; otherwise returns a verification summary dict.
    """
    validated = validate_custody_record(record)
    record_sha256 = compute_record_sha256(validated)
    has_embedded_digest = "record_sha256" in validated

    if binary_path is not None:
        try:
            actual_bin = hash_file_sha256(binary_path)
        except OSError as exc:
            raise CustodyValidationError(f"binary_path unreadable: {exc}") from exc
        if actual_bin != validated["binary_sha256"]:
            raise CustodyValidationError(
                f"binary_sha256 mismatch: expected {validated['binary_sha256']}, got {actual_bin}"
            )

    if envelope_path is not None:
        if validated["envelope_sha256"] is None:
            raise CustodyValidationError(
                "envelope_path supplied but custody record has envelope_sha256=None"
            )
        try:
            actual_env = hash_file_sha256(envelope_path)
        except OSError as exc:
            raise CustodyValidationError(f"envelope_path unreadable: {exc}") from exc
        if actual_env != validated["envelope_sha256"]:
            raise CustodyValidationError(
                f"envelope_sha256 mismatch: expected {validated['envelope_sha256']}, got {actual_env}"
            )

    if output_path is not None:
        out_p = Path(output_path)
        try:
            if out_p.is_dir():
                actual_out, actual_manifest = hash_directory_manifest(out_p)
                if actual_out != validated["output_sha256"]:
                    raise CustodyValidationError(
                        f"output_sha256 mismatch: expected {validated['output_sha256']}, got {actual_out}"
                    )
                if (
                    validated["output_manifest"] is not None
                    and actual_manifest != validated["output_manifest"]
                ):
                    raise CustodyValidationError(
                        "output_manifest mismatch against live output directory"
                    )
            else:
                if validated["output_manifest"] is not None:
                    raise CustodyValidationError(
                        "custody record specifies output_manifest directory but output_path is not a directory"
                    )
                actual_out = hash_file_sha256(out_p)
                if actual_out != validated["output_sha256"]:
                    raise CustodyValidationError(
                        f"output_sha256 mismatch: expected {validated['output_sha256']}, got {actual_out}"
                    )
        except OSError as exc:
            raise CustodyValidationError(f"output_path unreadable: {exc}") from exc

    return {
        "verified": True,
        "schema": validated["schema"],
        "record_sha256": record_sha256,
        "artifact_id": f"sha256:{record_sha256}",
        "binary_verified": binary_path is not None,
        "envelope_verified": envelope_path is not None,
        "output_verified": output_path is not None,
        "checks": {
            "record_digest": "ok" if has_embedded_digest else "computed",
            "binary": "ok" if binary_path is not None else "skipped",
            "envelope": "ok" if envelope_path is not None else "skipped",
            "output": "ok" if output_path is not None else "skipped",
        },
    }


def diff_custody_records(
    expected: AnalysisCustodyRecord | Mapping[str, Any],
    actual: AnalysisCustodyRecord | Mapping[str, Any],
) -> dict[str, Any]:
    """Compare two custody records for golden-fixture diff attribution.

    Both records are strictly validated first. Returns exact record SHA-256
    identifiers, match booleans, per-tool commit/hash/version/dirty deltas, and
    output manifest deltas.
    """
    exp = validate_custody_record(expected)
    act = validate_custody_record(actual)

    exp_sha = compute_record_sha256(exp)
    act_sha = compute_record_sha256(act)

    binary_match = exp["binary_sha256"] == act["binary_sha256"]
    envelope_match = exp["envelope_sha256"] == act["envelope_sha256"]
    output_match = (
        exp["output_sha256"] == act["output_sha256"]
        and exp["output_manifest"] == act["output_manifest"]
    )
    verdict_match = exp["verdict"] == act["verdict"]

    tool_deltas: dict[str, dict[str, Any]] = {}
    exp_tools = exp["tool_versions"]
    act_tools = act["tool_versions"]
    for tool_name in sorted(set(exp_tools) | set(act_tools)):
        in_exp = tool_name in exp_tools
        in_act = tool_name in act_tools
        if in_exp and not in_act:
            tool_deltas[tool_name] = {
                "status": "removed",
                "expected": dict(exp_tools[tool_name]),
                "actual": None,
                "changed_fields": {
                    k: {"expected": exp_tools[tool_name][k], "actual": None}
                    for k in ("commit", "dirty", "binary_sha256", "version")
                },
            }
        elif in_act and not in_exp:
            tool_deltas[tool_name] = {
                "status": "added",
                "expected": None,
                "actual": dict(act_tools[tool_name]),
                "changed_fields": {
                    k: {"expected": None, "actual": act_tools[tool_name][k]}
                    for k in ("commit", "dirty", "binary_sha256", "version")
                },
            }
        else:
            exp_t = exp_tools[tool_name]
            act_t = act_tools[tool_name]
            if exp_t != act_t:
                changed = {
                    k: {"expected": exp_t.get(k), "actual": act_t.get(k)}
                    for k in ("commit", "dirty", "binary_sha256", "version")
                    if exp_t.get(k) != act_t.get(k)
                }
                tool_deltas[tool_name] = {
                    "status": "changed",
                    "expected": dict(exp_t),
                    "actual": dict(act_t),
                    "changed_fields": changed,
                }

    manifest_deltas: dict[str, dict[str, Any]] = {}
    if exp["output_manifest"] != act["output_manifest"]:
        exp_m = exp["output_manifest"] or {}
        act_m = act["output_manifest"] or {}
        for rel in sorted(set(exp_m) | set(act_m)):
            if exp_m.get(rel) != act_m.get(rel):
                manifest_deltas[rel] = {
                    "expected": exp_m.get(rel),
                    "actual": act_m.get(rel),
                }

    return {
        "expected_record_sha256": exp_sha,
        "actual_record_sha256": act_sha,
        "expected_artifact_id": f"sha256:{exp_sha}",
        "actual_artifact_id": f"sha256:{act_sha}",
        "record_match": exp_sha == act_sha,
        "binary_match": binary_match,
        "envelope_match": envelope_match,
        "output_match": output_match,
        "verdict_match": verdict_match,
        "tool_deltas": tool_deltas,
        "output_manifest_deltas": manifest_deltas,
        "identical": (
            binary_match
            and envelope_match
            and output_match
            and verdict_match
            and not tool_deltas
        ),
    }


class LocalCustodyStore:
    """Offline content-addressed custody store backed by objects/ + index.sqlite.

    Records are stored at `<store_dir>/objects/<sha[:2]>/<sha>.json` and
    indexed in `<store_dir>/index.sqlite`. Every read re-verifies canonical
    `record_sha256` and rejects tampered objects or inconsistent index entries.
    """

    def __init__(self, store_dir: str | Path):
        self.root = Path(store_dir)
        if self.root.is_symlink():
            raise CustodyValidationError("store_dir cannot be a symlink")
        self.root.mkdir(parents=True, exist_ok=True)
        self.objects_dir = self.root / "objects"
        if self.objects_dir.is_symlink():
            raise CustodyValidationError("objects directory cannot be a symlink")
        self.objects_dir.mkdir(exist_ok=True)

        self.db_path = self.root / "index.sqlite"
        if self.db_path.is_symlink():
            raise CustodyValidationError("index.sqlite cannot be a symlink")
        self._db = sqlite3.connect(self.db_path, isolation_level=None)
        try:
            self._db.execute("PRAGMA journal_mode=DELETE")
            self._db.execute("PRAGMA synchronous=FULL")
            self._db.execute("PRAGMA trusted_schema=OFF")
            if self._db.execute("PRAGMA quick_check").fetchone() != ("ok",):
                raise CustodyValidationError("custody index.sqlite failed quick_check")
            self._init_schema()
        except Exception:
            self._db.close()
            raise

    def _init_schema(self) -> None:
        self._db.execute("BEGIN IMMEDIATE")
        try:
            self._db.execute(
                """
                CREATE TABLE IF NOT EXISTS custody_records (
                    record_sha256 TEXT PRIMARY KEY,
                    artifact_id TEXT NOT NULL,
                    schema TEXT NOT NULL,
                    binary_sha256 TEXT NOT NULL,
                    envelope_sha256 TEXT,
                    output_sha256 TEXT NOT NULL,
                    run_id TEXT NOT NULL,
                    authorizing_session TEXT NOT NULL,
                    verdict TEXT NOT NULL,
                    created_at_utc TEXT NOT NULL,
                    object_relpath TEXT NOT NULL
                )
                """
            )
            self._db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_binary ON custody_records(binary_sha256)"
            )
            self._db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_output ON custody_records(output_sha256)"
            )
            self._db.execute(
                "CREATE INDEX IF NOT EXISTS idx_custody_created ON custody_records(created_at_utc)"
            )
            self._db.execute("COMMIT")
        except Exception:
            self._db.execute("ROLLBACK")
            raise

    def close(self) -> None:
        if getattr(self, "_db", None) is not None:
            self._db.close()
            self._db = None  # type: ignore[assignment]

    def __enter__(self) -> LocalCustodyStore:
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def _object_relpath(self, record_sha256: str) -> str:
        return f"objects/{record_sha256[:2]}/{record_sha256}.json"

    def _object_path(self, record_sha256: str) -> Path:
        return self.objects_dir / record_sha256[:2] / f"{record_sha256}.json"

    def _atomic_write_json(self, target: Path, payload: bytes) -> None:
        parent = target.parent
        if parent.is_symlink():
            raise CustodyValidationError("object bucket directory cannot be a symlink")
        parent.mkdir(parents=True, exist_ok=True)
        if target.is_symlink():
            raise CustodyValidationError("object file cannot be a symlink")

        fd, tmp_name = tempfile.mkstemp(
            prefix=".custody-", suffix=".tmp", dir=str(parent)
        )
        try:
            with os.fdopen(fd, "wb") as handle:
                handle.write(payload)
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(tmp_name, target)
            dir_fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(dir_fd)
            finally:
                os.close(dir_fd)
        except Exception:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass
            raise

    def put(self, record: AnalysisCustodyRecord | Mapping[str, Any]) -> str:
        """Validate, atomically persist, and index a custody record."""
        validated = validate_custody_record(record)
        record_sha256 = compute_record_sha256(validated)
        artifact_id = f"sha256:{record_sha256}"

        stored = dict(validated)
        stored["record_sha256"] = record_sha256
        stored["artifact_id"] = artifact_id

        payload = (
            json.dumps(
                stored,
                sort_keys=True,
                separators=(",", ":"),
                ensure_ascii=False,
                allow_nan=False,
            ).encode("utf-8")
            + b"\n"
        )

        obj_path = self._object_path(record_sha256)
        if obj_path.exists():
            # Verify existing object is intact rather than silently trusting it.
            self.get(record_sha256)
        else:
            self._atomic_write_json(obj_path, payload)

        relpath = self._object_relpath(record_sha256)
        self._db.execute("BEGIN IMMEDIATE")
        try:
            self._db.execute(
                """
                INSERT INTO custody_records (
                    record_sha256, artifact_id, schema, binary_sha256,
                    envelope_sha256, output_sha256, run_id,
                    authorizing_session, verdict, created_at_utc, object_relpath
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(record_sha256) DO UPDATE SET
                    artifact_id = excluded.artifact_id,
                    schema = excluded.schema,
                    binary_sha256 = excluded.binary_sha256,
                    envelope_sha256 = excluded.envelope_sha256,
                    output_sha256 = excluded.output_sha256,
                    run_id = excluded.run_id,
                    authorizing_session = excluded.authorizing_session,
                    verdict = excluded.verdict,
                    created_at_utc = excluded.created_at_utc,
                    object_relpath = excluded.object_relpath
                """,
                (
                    record_sha256,
                    artifact_id,
                    stored["schema"],
                    stored["binary_sha256"],
                    stored["envelope_sha256"],
                    stored["output_sha256"],
                    stored["run_id"],
                    stored["authorizing_session"],
                    stored["verdict"],
                    stored["created_at_utc"],
                    relpath,
                ),
            )
            self._db.execute("COMMIT")
        except Exception:
            self._db.execute("ROLLBACK")
            raise
        return record_sha256

    def get(self, record_sha256: str) -> dict[str, Any]:
        """Load and tamper-verify a stored custody record by `record_sha256`."""
        sha = _validate_sha256(record_sha256, "record_sha256")
        obj_path = self._object_path(sha)
        if obj_path.is_symlink():
            raise CustodyValidationError(f"stored object cannot be a symlink: {sha}")
        if not obj_path.exists():
            raise KeyError(f"custody record not found: {sha}")
        if not obj_path.is_file():
            raise CustodyValidationError(f"stored object is not a regular file: {sha}")

        try:
            raw_text = obj_path.read_text(encoding="utf-8")
            loaded = json.loads(raw_text)
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise CustodyValidationError(f"corrupt custody object {sha}: {exc}") from exc

        validated = validate_custody_record(loaded)
        computed = compute_record_sha256(validated)
        if computed != sha:
            raise CustodyValidationError(
                f"stored custody object hash mismatch: path={sha}, computed={computed}"
            )
        if validated.get("record_sha256") != sha:
            raise CustodyValidationError(
                f"stored custody object missing or mismatched record_sha256 for {sha}"
            )
        validated["record_sha256"] = sha
        validated["artifact_id"] = f"sha256:{sha}"
        return validated

    def find_by_binary(self, binary_sha256: str) -> list[dict[str, Any]]:
        """Return all verified custody records matching `binary_sha256`."""
        sha = _validate_sha256(binary_sha256, "binary_sha256")
        rows = self._db.execute(
            """
            SELECT record_sha256 FROM custody_records
            WHERE binary_sha256 = ?
            ORDER BY created_at_utc DESC, record_sha256 ASC
            """,
            (sha,),
        ).fetchall()
        results: list[dict[str, Any]] = []
        for (rec_sha,) in rows:
            try:
                rec = self.get(rec_sha)
            except KeyError as exc:
                raise CustodyValidationError(
                    f"index references missing object {rec_sha}"
                ) from exc
            if rec["binary_sha256"] != sha:
                raise CustodyValidationError(
                    f"index binary_sha256 mismatch for {rec_sha}"
                )
            results.append(rec)
        return results

    def find_by_output(self, output_sha256: str) -> list[dict[str, Any]]:
        """Return all verified custody records matching `output_sha256`."""
        sha = _validate_sha256(output_sha256, "output_sha256")
        rows = self._db.execute(
            """
            SELECT record_sha256 FROM custody_records
            WHERE output_sha256 = ?
            ORDER BY created_at_utc DESC, record_sha256 ASC
            """,
            (sha,),
        ).fetchall()
        results: list[dict[str, Any]] = []
        for (rec_sha,) in rows:
            try:
                rec = self.get(rec_sha)
            except KeyError as exc:
                raise CustodyValidationError(
                    f"index references missing object {rec_sha}"
                ) from exc
            if rec["output_sha256"] != sha:
                raise CustodyValidationError(
                    f"index output_sha256 mismatch for {rec_sha}"
                )
            results.append(rec)
        return results

    def reanchor(
        self,
        record_sha256: str | None = None,
        binary_sha256: str | None = None,
        output_sha256: str | None = None,
    ) -> list[dict[str, Any]]:
        """Re-anchor / query verified custody records by exact or artifact digests."""
        clauses: list[str] = []
        params: list[str] = []
        clean_rec = (
            _validate_sha256(record_sha256, "record_sha256")
            if record_sha256 is not None
            else None
        )
        clean_bin = (
            _validate_sha256(binary_sha256, "binary_sha256")
            if binary_sha256 is not None
            else None
        )
        clean_out = (
            _validate_sha256(output_sha256, "output_sha256")
            if output_sha256 is not None
            else None
        )

        if clean_rec is not None:
            clauses.append("record_sha256 = ?")
            params.append(clean_rec)
        if clean_bin is not None:
            clauses.append("binary_sha256 = ?")
            params.append(clean_bin)
        if clean_out is not None:
            clauses.append("output_sha256 = ?")
            params.append(clean_out)

        where_sql = f"WHERE {' AND '.join(clauses)}" if clauses else ""
        rows = self._db.execute(
            f"""
            SELECT record_sha256 FROM custody_records
            {where_sql}
            ORDER BY created_at_utc DESC, record_sha256 ASC
            """,
            params,
        ).fetchall()

        results: list[dict[str, Any]] = []
        for (rec_sha,) in rows:
            try:
                rec = self.get(rec_sha)
            except KeyError as exc:
                raise CustodyValidationError(
                    f"index references missing object {rec_sha}"
                ) from exc
            if clean_bin is not None and rec["binary_sha256"] != clean_bin:
                raise CustodyValidationError(
                    f"index binary_sha256 mismatch for {rec_sha}"
                )
            if clean_out is not None and rec["output_sha256"] != clean_out:
                raise CustodyValidationError(
                    f"index output_sha256 mismatch for {rec_sha}"
                )
            results.append(rec)
        return results


def _load_json_file(path: str | Path) -> dict[str, Any]:
    p = Path(path)
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise CustodyValidationError(f"failed to load JSON {p}: {exc}") from exc
    if not isinstance(data, dict):
        raise CustodyValidationError(f"expected JSON object in {p}")
    return data


def _strip_sha256_prefix(value: str | None) -> str | None:
    if value is None:
        return None
    if value.startswith("sha256:"):
        return value[len("sha256:") :]
    return value


def _build_cli_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python3 -m keystone_qihse_feed.custody",
        description="KEYSTONE analysis custody verification, fixture diff, and local store CLI.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_verify = sub.add_parser("verify", help="Verify a custody record JSON file.")
    p_verify.add_argument("record_json", help="Path to custody record JSON file.")
    p_verify.add_argument("--binary", dest="binary_path", default=None, help="Live binary file.")
    p_verify.add_argument("--envelope", dest="envelope_path", default=None, help="Live envelope file.")
    p_verify.add_argument("--output", dest="output_path", default=None, help="Live output file or dir.")

    p_diff = sub.add_parser("diff", help="Diff expected vs actual custody record JSON files.")
    p_diff.add_argument("expected_json", help="Expected golden custody record JSON.")
    p_diff.add_argument("actual_json", help="Actual custody record JSON.")
    p_diff.add_argument(
        "--fail-on-diff",
        action="store_true",
        help="Exit non-zero when expected and actual differ.",
    )

    default_store = os.environ.get("KEYSTONE_CUSTODY_STORE")

    p_put = sub.add_parser("put", help="Store a validated custody record in a local store.")
    p_put.add_argument(
        "--store",
        required=default_store is None,
        default=default_store,
        help="Local custody store directory (or set KEYSTONE_CUSTODY_STORE).",
    )
    p_put.add_argument("record_json", help="Path to custody record JSON file.")

    p_get = sub.add_parser("get", help="Retrieve and tamper-verify a record by record_sha256.")
    p_get.add_argument(
        "--store",
        required=default_store is None,
        default=default_store,
        help="Local custody store directory (or set KEYSTONE_CUSTODY_STORE).",
    )
    p_get.add_argument("record_sha256", help="Record SHA-256 hex digest (or sha256:<hex>).")

    p_reanchor = sub.add_parser("reanchor", help="Re-anchor/query records in a local store.")
    p_reanchor.add_argument(
        "--store",
        required=default_store is None,
        default=default_store,
        help="Local custody store directory (or set KEYSTONE_CUSTODY_STORE).",
    )
    p_reanchor.add_argument("--record-sha256", default=None, help="Filter by record_sha256.")
    p_reanchor.add_argument("--binary-sha256", default=None, help="Filter by binary_sha256.")
    p_reanchor.add_argument("--output-sha256", default=None, help="Filter by output_sha256.")

    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_cli_parser()
    args = parser.parse_args(list(argv) if argv is not None else None)
    try:
        if args.command == "verify":
            record = _load_json_file(args.record_json)
            summary = verify_custody_record(
                record,
                binary_path=args.binary_path,
                envelope_path=args.envelope_path,
                output_path=args.output_path,
            )
            print(json.dumps(summary, indent=2, sort_keys=True))
            return 0

        if args.command == "diff":
            exp = _load_json_file(args.expected_json)
            act = _load_json_file(args.actual_json)
            delta = diff_custody_records(exp, act)
            print(json.dumps(delta, indent=2, sort_keys=True))
            if args.fail_on_diff and not delta["identical"]:
                return 1
            return 0

        if args.command == "put":
            record = _load_json_file(args.record_json)
            with LocalCustodyStore(args.store) as store:
                sha = store.put(record)
            print(
                json.dumps(
                    {"record_sha256": sha, "artifact_id": f"sha256:{sha}"},
                    indent=2,
                    sort_keys=True,
                )
            )
            return 0

        if args.command == "get":
            sha = _strip_sha256_prefix(args.record_sha256)
            with LocalCustodyStore(args.store) as store:
                rec = store.get(sha or "")
            print(json.dumps(rec, indent=2, sort_keys=True))
            return 0

        if args.command == "reanchor":
            with LocalCustodyStore(args.store) as store:
                recs = store.reanchor(
                    record_sha256=_strip_sha256_prefix(args.record_sha256),
                    binary_sha256=_strip_sha256_prefix(args.binary_sha256),
                    output_sha256=_strip_sha256_prefix(args.output_sha256),
                )
            print(
                json.dumps(
                    {"count": len(recs), "records": recs},
                    indent=2,
                    sort_keys=True,
                )
            )
            return 0

        parser.error(f"unknown command: {args.command}")
        return 2
    except (CustodyValidationError, KeyError, FileNotFoundError) as exc:
        print(json.dumps({"error": str(exc)}, sort_keys=True), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
