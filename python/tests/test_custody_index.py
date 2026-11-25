"""Tests for KEYSTONE custody feed projection, schema migration, MAC isolation, and re-anchoring."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import sqlite3
import sys
from types import SimpleNamespace
import uuid

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from keystone_qihse_feed import TOMBSTONE  # noqa: E402
from keystone_qihse_feed.custody import (  # noqa: E402
    CUSTODY_SCHEMA,
    CustodyValidationError,
    LocalCustodyStore,
    build_custody_record,
)
from keystone_qihse_feed.durable import DurableFeed  # noqa: E402
from keystone_qihse_feed.index import (  # noqa: E402
    KeystoneAnalysisIndex,
    KeystoneFeedConsumer,
    PayloadIntegrityError,
    QihseOutageError,
    QihseReauthorizationError,
    SearchPrincipal,
    _extract_manifest_and_text,
)


def _item(kind: str, value: object) -> SimpleNamespace:
    return SimpleNamespace(kind=kind, value=value)


def _envelope(
    offset: int = 0,
    *,
    event: int = 1,
    obj: int = 200,
    generation: int = 1,
    flags: int = 0,
    payload: bytes = b"{}",
    tenant_id: int = 77,
    clearance: int = 2,
    sci: int = 1,
    resource: str = "suite/custody/rec1",
    event_type: str = "suite.custody",
) -> SimpleNamespace:
    ident = lambda n: str(uuid.UUID(int=n)).encode("ascii")
    return SimpleNamespace(
        kind="array",
        items=[
            _item("int", offset),
            _item("bulk", event_type.encode("ascii")),
            _item("bulk", resource.encode("ascii")),
            _item("int", clearance),
            _item("int", sci),
            _item("int", tenant_id),
            _item("int", generation),
            _item("bulk", payload),
            _item("bulk", ident(event)),
            _item("bulk", ident(100)),
            _item("bulk", ident(obj)),
            _item("int", 1),
            _item("int", 1000 + event),
            _item("int", 0),
            _item("int", flags),
            _item("int", 42),
        ],
    )


class MockController:
    def __init__(self, replies=(), *, artifact_store=None, simulate_outage: bool = False):
        self.replies = iter(replies)
        self.calls: list[tuple] = []
        self.artifact_store = artifact_store if artifact_store is not None else {}
        self.simulate_outage = simulate_outage

    def keystone_feed_open(self, **kwargs):
        self.calls.append(("OPEN", kwargs))
        return SimpleNamespace(feed_id=1)

    def call(self, *args):
        self.calls.append(args)
        cmd = args[0]
        if cmd == "KEYSTONE.FEED.NEXT":
            return next(self.replies)
        if cmd == "QIHSE.ARTIFACT.GET":
            if self.simulate_outage:
                raise ConnectionResetError("simulated QIHSE outage")
            art_id = args[1]
            tenant_id = int(args[2])
            clearance = int(args[3])
            sci = int(args[4])
            if art_id in self.artifact_store:
                entry = self.artifact_store[art_id]
                if entry.get("tenant_id", tenant_id) != tenant_id:
                    return SimpleNamespace(kind="error", value=b"ERR_DENIED")
                if clearance < entry.get("classification", 0):
                    return SimpleNamespace(kind="error", value=b"ERR_DENIED")
                if entry.get("sci", 0) & ~sci:
                    return SimpleNamespace(kind="error", value=b"ERR_DENIED")
                return SimpleNamespace(kind="bulk", value=entry["payload"])
            return SimpleNamespace(kind="error", value=b"ERR_NOT_FOUND")
        return SimpleNamespace(kind="simple", value=b"OK")


def _sample_tools(commit: str = "deadbeefcafebabe1234567890") -> dict[str, dict[str, object]]:
    return {
        "radare3": {
            "commit": commit,
            "dirty": False,
            "binary_sha256": "a" * 64,
            "version": "3.1.0",
        },
        "vexel": {
            "commit": "fedcba9876543210",
            "dirty": False,
            "version": "1.4.2",
        },
    }


def _make_custody_record(
    *,
    bin_char: str = "b",
    env_char: str | None = "c",
    out_char: str = "d",
    run_id: str = "run-custody-001",
    session: str = "sess-auth-001",
    verdict: str = "BYOVD",
    commit: str = "deadbeefcafebabe1234567890",
    created_at_utc: str = "2026-09-30T12:00:00Z",
):
    return build_custody_record(
        binary_sha256=bin_char * 64,
        envelope_sha256=(env_char * 64) if env_char is not None else None,
        output_sha256=out_char * 64,
        tool_versions=_sample_tools(commit=commit),
        run_id=run_id,
        authorizing_session=session,
        verdict=verdict,
        created_at_utc=created_at_utc,
        metadata={"sensor": "kp15-unit"},
    )


def test_extract_manifest_and_text_projects_custody_tokens():
    rec = _make_custody_record(
        run_id="run-extract-99",
        commit="12345678abcdef99",
        verdict="BYOTC",
    )
    payload = json.dumps(rec.to_dict(include_digest=True)).encode("utf-8")
    art_id, s_text, is_incomp, status = _extract_manifest_and_text(
        payload,
        "suite/custody/item1",
        "suite.custody",
        False,
    )
    assert art_id == rec.artifact_id
    assert is_incomp == 0
    assert status == "complete"
    assert rec.record_sha256 in s_text
    assert rec.binary_sha256 in s_text
    assert rec.envelope_sha256 in s_text
    assert rec.output_sha256 in s_text
    assert "run-extract-99" in s_text
    assert "12345678abcdef99" in s_text
    assert "BYOTC" in s_text


def test_durable_feed_custody_projection_search_and_tombstone(tmp_path: Path):
    rec = _make_custody_record(
        bin_char="1",
        env_char="2",
        out_char="3",
        run_id="run-feed-01",
        commit="cafef00d9876",
        verdict="MALICIOUS",
    )
    payload_direct = json.dumps(rec.to_dict(include_digest=True)).encode("utf-8")

    rec_nested = _make_custody_record(
        bin_char="4",
        env_char=None,
        out_char="5",
        run_id="run-feed-02",
        commit="baddcafe1122",
        verdict="HARDWARE_GATED",
    )
    nested_manifest = {
        "schema": "kp14.disassembly.v1",
        "artifact_id": "sha384_" + ("a" * 96),
        "disassembly": "xor eax, eax\nret",
        "custody": rec_nested.to_dict(include_digest=True),
    }
    payload_nested = json.dumps(nested_manifest).encode("utf-8")

    ctrl = MockController([
        _envelope(0, event=1, obj=101, generation=1, payload=payload_direct,
                  clearance=2, sci=1, resource="suite/custody/rec1"),
        _envelope(10, event=2, obj=102, generation=1, payload=payload_nested,
                  clearance=2, sci=1, resource="suite/custody/rec2"),
        _item("int", 0),
    ])

    feed = DurableFeed(ctrl, tmp_path / "feed", tenant_id=77, clearance=3, sci=3, prefix="suite/")
    idx = KeystoneAnalysisIndex(feed)
    feed.open()
    consumer = KeystoneFeedConsumer(feed, idx)
    assert consumer.consume_all() == 2

    principal = SearchPrincipal(tenant_id=77, clearance=2, sci=1)

    # Search finds custody records by binary hash, run_id, and tool commit
    assert len(idx.search(principal, rec.binary_sha256)) == 1
    assert len(idx.search(principal, "run-feed-01")) == 1
    assert len(idx.search(principal, "cafef00d9876")) == 1
    assert len(idx.search(principal, "baddcafe1122")) == 1

    # Authorized lookups
    by_bin = idx.find_by_binary_sha256(principal, rec.binary_sha256)
    assert len(by_bin) == 1
    assert by_bin[0]["record_sha256"] == rec.record_sha256
    assert by_bin[0]["verdict"] == "MALICIOUS"
    assert by_bin[0]["tool_versions"]["radare3"]["commit"] == "cafef00d9876"

    by_out = idx.find_by_output_sha256(principal, rec_nested.output_sha256)
    assert len(by_out) == 1
    assert by_out[0]["artifact_id"] == "sha384_" + ("a" * 96)
    assert by_out[0]["envelope_sha256"] is None
    assert by_out[0]["verdict"] == "HARDWARE_GATED"

    # Re-anchor without wired artifact store returns verified canonical metadata cleanly
    reanchored = idx.reanchor_verdict(principal, binary_sha256=rec.binary_sha256)
    assert len(reanchored) == 1
    assert reanchored[0]["record_integrity"] == "ok"
    assert reanchored[0]["payload_verified"] is False
    assert reanchored[0]["payload_status"] == "unavailable"

    feed.close()

    # Re-open and tombstone obj=101
    ctrl2 = MockController([
        _envelope(20, event=3, obj=101, generation=2, flags=TOMBSTONE, payload=b"gone",
                  clearance=2, sci=1, resource="suite/custody/rec1"),
        _item("int", 0),
    ])
    feed2 = DurableFeed(ctrl2, tmp_path / "feed", tenant_id=77, clearance=3, sci=3, prefix="suite/")
    idx2 = KeystoneAnalysisIndex(feed2)
    feed2.open()
    assert KeystoneFeedConsumer(feed2, idx2).consume_all() == 1

    assert idx2.find_by_binary_sha256(principal, rec.binary_sha256) == []
    assert idx2.reanchor_verdict(principal, record_sha256=rec.record_sha256) == []
    # rec_nested remains active
    assert len(idx2.find_by_binary_sha256(principal, rec_nested.binary_sha256)) == 1
    feed2.close()


def test_invalid_custody_record_in_feed_fails_closed_before_ack(tmp_path: Path):
    bad_payload = json.dumps({
        "schema": CUSTODY_SCHEMA,
        "binary_sha256": "NOT_VALID_HEX",
        "tool_versions": {"radare3": {"commit": "abc"}},
        "output_sha256": "d" * 64,
        "run_id": "run-bad",
        "authorizing_session": "sess-bad",
        "verdict": "BYOVD",
        "created_at_utc": "2026-09-30T12:00:00Z",
    }).encode("utf-8")

    ctrl = MockController([
        _envelope(0, event=1, obj=101, generation=1, payload=bad_payload,
                  clearance=2, sci=1, resource="suite/custody/bad"),
    ])
    feed = DurableFeed(ctrl, tmp_path / "feed", tenant_id=77, clearance=3, sci=3, prefix="suite/")
    idx = KeystoneAnalysisIndex(feed)
    feed.open()

    with pytest.raises(CustodyValidationError):
        KeystoneFeedConsumer(feed, idx).consume_next()

    assert feed.failed is True
    assert not any(c[0] == "KEYSTONE.FEED.ACK" for c in ctrl.calls)
    feed.close()


def test_ingest_custody_record_mac_isolation_tenant_clearance_and_sci(tmp_path: Path):
    feed = DurableFeed(MockController([]), tmp_path / "feed", tenant_id=77, clearance=3, sci=7, prefix="suite/")
    idx = KeystoneAnalysisIndex(feed)

    rec_a1 = _make_custody_record(bin_char="a", out_char="b", run_id="run-t1-low", verdict="BENIGN")
    rec_a2 = _make_custody_record(bin_char="a", out_char="c", run_id="run-t1-high", verdict="BYOVD")
    rec_a3 = _make_custody_record(bin_char="a", out_char="d", run_id="run-t1-sci", verdict="MALICIOUS")
    rec_b1 = _make_custody_record(bin_char="a", out_char="b", run_id="run-t2-other", verdict="BYOTC")

    idx.ingest_custody_record(
        tenant="tenant-alpha",
        clearance=1,
        compartments=(),
        artifact_id="art-a1",
        record=rec_a1.to_dict(include_digest=True),
    )
    idx.ingest_custody_record(
        tenant="tenant-alpha",
        clearance=3,
        compartments=("INTEL",),
        artifact_id="art-a2",
        record=rec_a2.to_dict(include_digest=True),
    )
    idx.ingest_custody_record(
        tenant="tenant-alpha",
        clearance=2,
        compartments=("INTEL", "CYBER"),
        artifact_id="art-a3",
        record=rec_a3.to_dict(include_digest=True),
    )
    idx.ingest_custody_record(
        tenant="tenant-beta",
        clearance=1,
        compartments=(),
        artifact_id="art-b1",
        record=rec_b1.to_dict(include_digest=True),
    )

    # 1. Low clearance in tenant-alpha sees ONLY rec_a1
    p_a_low = SearchPrincipal.for_tenant("tenant-alpha", clearance=1)
    hits_low = idx.find_by_binary_sha256(p_a_low, "a" * 64)
    assert [h["run_id"] for h in hits_low] == ["run-t1-low"]
    assert idx.find_by_output_sha256(p_a_low, "c" * 64) == []
    assert idx.reanchor_verdict(p_a_low, record_sha256=rec_a2.record_sha256) == []

    # 2. High clearance without compartments still CANNOT see compartmented records
    p_a_high_nocomp = SearchPrincipal.for_tenant("tenant-alpha", clearance=3)
    assert [h["run_id"] for h in idx.find_by_binary_sha256(p_a_high_nocomp, "a" * 64)] == ["run-t1-low"]
    assert idx.search(p_a_high_nocomp, "run-t1-high") == []

    # 3. High clearance with only INTEL sees rec_a1 + rec_a2, NOT rec_a3 (missing CYBER)
    p_a_intel = SearchPrincipal.for_tenant("tenant-alpha", clearance=3, compartments=("INTEL",))
    runs_intel = {h["run_id"] for h in idx.find_by_binary_sha256(p_a_intel, "a" * 64)}
    assert runs_intel == {"run-t1-low", "run-t1-high"}
    assert idx.reanchor_verdict(p_a_intel, record_sha256=rec_a3.record_sha256) == []

    # 4. High clearance with both INTEL + CYBER sees all 3 tenant-alpha records, NEVER tenant-beta
    p_a_full = SearchPrincipal.for_tenant("tenant-alpha", clearance=3, compartments=("INTEL", "CYBER"))
    runs_full = {h["run_id"] for h in idx.find_by_binary_sha256(p_a_full, "a" * 64)}
    assert runs_full == {"run-t1-low", "run-t1-high", "run-t1-sci"}
    assert idx.reanchor_verdict(p_a_full, record_sha256=rec_b1.record_sha256) == []

    # 5. Tenant-beta principal sees ONLY tenant-beta record
    p_b = SearchPrincipal.for_tenant("tenant-beta", clearance=3, compartments=("INTEL", "CYBER"))
    hits_b = idx.find_by_binary_sha256(p_b, "a" * 64)
    assert [h["run_id"] for h in hits_b] == ["run-t2-other"]
    assert idx.reanchor_verdict(p_b, record_sha256=rec_a1.record_sha256) == []

    # 6. Limit parameter enforced after authorization filtering
    limited = idx.find_by_binary_sha256(p_a_full, "a" * 64, limit=2)
    assert len(limited) == 2

    feed.close()


def test_numeric_sci_bitmask_enforcement(tmp_path: Path):
    feed = DurableFeed(MockController([]), tmp_path / "feed", tenant_id=77, clearance=3, sci=7, prefix="suite/")
    idx = KeystoneAnalysisIndex(feed)

    rec = _make_custody_record(bin_char="9", out_char="8", run_id="run-bitmask")
    idx.ingest_custody_record(
        tenant="77",
        clearance=2,
        compartments=("sci:3",),  # requires bits 0 and 1
        artifact_id="art-bitmask",
        record=rec.to_dict(include_digest=True),
    )

    p_missing = SearchPrincipal(tenant_id=77, clearance=2, sci=1)
    assert idx.find_by_binary_sha256(p_missing, "9" * 64) == []
    assert idx.reanchor_verdict(p_missing, binary_sha256="9" * 64) == []

    p_ok = SearchPrincipal(tenant_id=77, clearance=2, sci=3)
    res = idx.reanchor_verdict(p_ok, binary_sha256="9" * 64)
    assert len(res) == 1
    assert res[0]["run_id"] == "run-bitmask"
    feed.close()


def test_reanchor_verdict_payload_verification_with_store_resolver_and_controller(tmp_path: Path):
    rec = _make_custody_record(
        bin_char="e",
        env_char="f",
        out_char="0",
        run_id="run-reanchor-01",
        verdict="BYOVD",
    )
    payload_bytes = json.dumps(rec.to_dict(include_digest=True), sort_keys=True).encode("utf-8")
    sha384_hex = hashlib.sha384(payload_bytes).hexdigest()
    art_id = f"sha384_{sha384_hex}"

    # 1. With LocalCustodyStore wired
    store = LocalCustodyStore(tmp_path / "custody_store")
    store.put(rec)

    ctrl = MockController(
        [
            _envelope(
                0,
                event=1,
                obj=501,
                generation=1,
                payload=payload_bytes,
                clearance=2,
                sci=1,
                resource=f"suite/custody/{art_id}",
            ),
            _item("int", 0),
        ],
        artifact_store={
            art_id: {
                "payload": payload_bytes,
                "tenant_id": 77,
                "classification": 2,
                "sci": 1,
            }
        },
    )
    feed = DurableFeed(ctrl, tmp_path / "feed", tenant_id=77, clearance=3, sci=1, prefix="suite/")
    idx = KeystoneAnalysisIndex(feed, custody_store=store)
    feed.open()
    KeystoneFeedConsumer(feed, idx).consume_all()

    p = SearchPrincipal(tenant_id=77, clearance=2, sci=1)
    # Note: payload_direct had rec.artifact_id ("sha256:...") inside JSON so qihse_artifact_id is rec.artifact_id;
    # test both controller key matching and payload_resolver!
    ctrl.artifact_store[rec.artifact_id] = {
        "payload": payload_bytes,
        "tenant_id": 77,
        "classification": 2,
        "sci": 1,
    }

    verified = idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=True)
    assert len(verified) == 1
    assert verified[0]["payload_verified"] is True
    assert verified[0]["payload_status"] == "ok"
    assert verified[0]["record_integrity"] == "ok"

    # Skipped verification
    skipped = idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=False)
    assert skipped[0]["payload_verified"] is False
    assert skipped[0]["payload_status"] == "skipped"

    # Tampered QIHSE payload fails closed
    ctrl.artifact_store[rec.artifact_id]["payload"] = b'{"tampered": true}'
    with pytest.raises(PayloadIntegrityError):
        idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=True)

    # Server-side QIHSE denial fails closed
    ctrl.artifact_store[rec.artifact_id]["payload"] = payload_bytes
    ctrl.artifact_store[rec.artifact_id]["classification"] = 3
    with pytest.raises(QihseReauthorizationError):
        idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=True)

    # Simulated QIHSE outage fails closed
    ctrl.simulate_outage = True
    with pytest.raises(QihseOutageError):
        idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=True)

    # Payload resolver callback tampering fails closed
    ctrl.simulate_outage = False
    ctrl.artifact_store[rec.artifact_id]["classification"] = 2
    bad_resolver = lambda _princ, _aid: b"corrupted"
    with pytest.raises(PayloadIntegrityError):
        idx.reanchor_verdict(
            p,
            record_sha256=rec.record_sha256,
            verify_payload=True,
            payload_resolver=bad_resolver,
        )

    # SQLite projection tampering detected on read
    idx.db.execute(
        "UPDATE custody_projection SET verdict = 'BENIGN' WHERE record_sha256 = ?",
        (rec.record_sha256,),
    )
    with pytest.raises(PayloadIntegrityError, match="record_sha256 mismatch"):
        idx.reanchor_verdict(p, record_sha256=rec.record_sha256, verify_payload=False)

    store.close()
    feed.close()


def test_idempotent_schema_migration_preserves_existing_rows(tmp_path: Path):
    rec = _make_custody_record(bin_char="7", out_char="8", run_id="run-legacy-backfill")
    custody_payload = json.dumps(rec.to_dict(include_digest=True)).encode("utf-8")

    # Seed DurableFeed objects table with 1 legacy non-custody record + 1 custody record
    ctrl = MockController([
        _envelope(0, event=1, obj=11, generation=1, payload=b"legacy disassembly text",
                  clearance=1, sci=1, resource="suite/artifact/legacy_item"),
        _envelope(10, event=2, obj=12, generation=1, payload=custody_payload,
                  clearance=2, sci=1, resource="suite/custody/new_item"),
        _item("int", 0),
    ])
    feed_dir = tmp_path / "feed"
    feed = DurableFeed(ctrl, feed_dir, tenant_id=77, clearance=3, sci=1, prefix="suite/")
    feed.open()
    feed.next()
    feed.next()
    feed.close()

    # Simulate an older pre-migration search_projection table with existing rows and no custody_projection
    db_path = feed_dir / "generation.sqlite3"
    raw_db = sqlite3.connect(db_path)
    raw_db.execute(
        """CREATE TABLE search_projection (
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
            tombstone INTEGER NOT NULL
        )"""
    )
    preexisting_obj_id = str(uuid.UUID(int=999))
    raw_db.execute(
        """INSERT INTO search_projection VALUES (
            ?, 'suite/artifact/preexisting', 'preexisting_art', 1, 1, 77, 1, 0,
            'fresh', 'complete', 0, 'suite/artifact/preexisting legacy_marker', 0
        )""",
        (preexisting_obj_id,),
    )
    raw_db.commit()
    raw_db.close()

    # Open KeystoneAnalysisIndex on migrated DB (twice to verify idempotency)
    feed_reopen = DurableFeed(MockController([]), feed_dir, tenant_id=77, clearance=3, sci=1, prefix="suite/")
    idx1 = KeystoneAnalysisIndex(feed_reopen)
    idx2 = KeystoneAnalysisIndex(feed_reopen)

    # Pre-existing row is still intact!
    p = SearchPrincipal(tenant_id=77, clearance=2, sci=1)
    legacy_hits = idx2.search(p, "legacy_marker")
    assert len(legacy_hits) == 1
    assert legacy_hits[0].object_id == preexisting_obj_id

    # custody_projection exists and sync_from_durable projects the custody record without dropping preexisting row
    assert idx1.sync_from_durable() == 2
    assert len(idx2.search(p, "legacy_marker")) == 1
    assert len(idx2.find_by_binary_sha256(p, "7" * 64)) == 1
    feed_reopen.close()
