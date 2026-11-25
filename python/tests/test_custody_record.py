"""Tests for keystone_qihse_feed.custody schema, verification, diffing, store, and CLI."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys

import pytest

from keystone_qihse_feed.custody import (
    CUSTODY_SCHEMA,
    AnalysisCustodyRecord,
    CustodyValidationError,
    LocalCustodyStore,
    build_custody_record,
    canonical_json_bytes,
    compute_artifact_id,
    compute_record_sha256,
    diff_custody_records,
    hash_directory_manifest,
    hash_file_sha256,
    main,
    validate_custody_record,
    verify_custody_record,
)


def _sample_tools(**overrides) -> dict[str, dict]:
    tools = {
        "radare3": {
            "commit": "1111111abcdef",
            "dirty": False,
            "binary_sha256": "a" * 64,
            "version": "3.1.0",
        },
        "methra": {
            "commit": "2222222abcdef",
            "dirty": None,
            "binary_sha256": None,
            "version": "0.9.4",
        },
    }
    tools.update(overrides)
    return tools


def _sample_record_dict(**overrides) -> dict:
    base = {
        "schema": CUSTODY_SCHEMA,
        "binary_sha256": "b" * 64,
        "tool_versions": _sample_tools(),
        "envelope_sha256": "c" * 64,
        "output_sha256": "d" * 64,
        "output_manifest": None,
        "run_id": "run-2026-0001",
        "authorizing_session": "session:operator-1",
        "verdict": "BYOVD",
        "created_at_utc": "2026-04-01T12:00:00Z",
        "metadata": {"binary_name": "evil_drv.sys", "device": "npu0", "blocklisted": True},
    }
    base.update(overrides)
    return base


class TestCustodySchemaAndCanonical:
    def test_build_record_and_canonical_invariance(self) -> None:
        rec = build_custody_record(
            binary_sha256="b" * 64,
            tool_versions=_sample_tools(),
            envelope_sha256="c" * 64,
            output_sha256="d" * 64,
            run_id="run-1",
            authorizing_session="sess-1",
            verdict="COMPLETE",
            created_at_utc="2026-04-01T00:00:00Z",
            metadata={"binary_name": "sample.bin", "note": "café"},
        )
        assert isinstance(rec, AnalysisCustodyRecord)
        assert rec.schema == CUSTODY_SCHEMA
        assert rec.record_sha256 == compute_record_sha256(rec)
        assert rec.artifact_id == f"sha256:{rec.record_sha256}"

        canonical = canonical_json_bytes(rec)
        assert b"\n" not in canonical
        assert b": " not in canonical
        assert b"record_sha256" not in canonical
        assert b"artifact_id" not in canonical
        assert "café".encode("utf-8") in canonical

        # Hashing must be identical with or without embedded digest/wrapper or omitted optionals.
        plain = rec.to_dict(include_digest=False)
        sealed = rec.to_dict(include_digest=True)
        wrapped = {"envelope_version": 1, "record": plain}
        assert compute_record_sha256(plain) == rec.record_sha256
        assert compute_record_sha256(sealed) == rec.record_sha256
        assert compute_record_sha256(wrapped) == rec.record_sha256
        assert compute_artifact_id(plain) == rec.artifact_id

        # Omitted optional fields and omitted optional tool subkeys normalize identically.
        sparse = {
            "schema": CUSTODY_SCHEMA,
            "binary_sha256": "b" * 64,
            "tool_versions": {"radare3": {"commit": "1111111abcdef"}},
            "output_sha256": "d" * 64,
            "run_id": "run-1",
            "authorizing_session": "sess-1",
            "verdict": "COMPLETE",
            "created_at_utc": "2026-04-01T00:00:00Z",
        }
        sparse_sha = compute_record_sha256(sparse)
        sparse["record_sha256"] = sparse_sha
        validated = validate_custody_record(sparse)
        assert validated["record_sha256"] == sparse_sha
        assert compute_record_sha256(validated) == sparse_sha

    def test_default_created_at_utc_is_valid_utc(self) -> None:
        rec = build_custody_record(
            binary_sha256="b" * 64,
            tool_versions=_sample_tools(),
            output_sha256="d" * 64,
            run_id="run-auto-ts",
            authorizing_session="sess-auto",
            verdict="PARTIAL",
        )
        assert rec.created_at_utc.endswith("Z")
        validated = validate_custody_record(rec)
        assert validated["created_at_utc"] == rec.created_at_utc

    @pytest.mark.parametrize(
        "patch",
        [
            {"schema": "keystone.analysis.custody.v0"},
            {"binary_sha256": "A" * 64},
            {"binary_sha256": "b" * 63},
            {"binary_sha256": "g" * 64},
            {"envelope_sha256": "bad"},
            {"output_sha256": "1234"},
            {"run_id": ""},
            {"run_id": "   "},
            {"run_id": "bad\x00id"},
            {"authorizing_session": ""},
            {"verdict": ""},
            {"tool_versions": {}},
            {"tool_versions": {"radare3": {"commit": ""}}},
            {"tool_versions": {"radare3": {"commit": "abc", "dirty": 1}}},
            {"tool_versions": {"radare3": {"commit": "abc", "binary_sha256": "Z" * 64}}},
            {"tool_versions": {"radare3": {"commit": "abc", "extra": "nope"}}},
            {"created_at_utc": "2026-04-01T12:00:00"},
            {"created_at_utc": "2026-04-01T12:00:00+02:00"},
            {"created_at_utc": "not-a-timestamp"},
            {"output_manifest": {"../escape.txt": "e" * 64}},
            {"output_manifest": {"/abs/path.txt": "e" * 64}},
            {"output_manifest": {"sub\\win.txt": "e" * 64}},
            {"output_manifest": {"./dot.txt": "e" * 64}},
            {"output_manifest": {"ok.txt": "E" * 64}},
            {"metadata": {"bad": float("nan")}},
            {"unexpected_field": 123},
        ],
    )
    def test_validate_rejects_invalid_fields(self, patch: dict) -> None:
        bad = _sample_record_dict(**patch)
        with pytest.raises(CustodyValidationError):
            validate_custody_record(bad)

    def test_validate_rejects_missing_required_field(self) -> None:
        bad = _sample_record_dict()
        del bad["run_id"]
        with pytest.raises(CustodyValidationError):
            validate_custody_record(bad)

    def test_validate_rejects_tampered_record_sha256_or_artifact_id(self) -> None:
        rec = build_custody_record(
            binary_sha256="b" * 64,
            tool_versions=_sample_tools(),
            output_sha256="d" * 64,
            run_id="run-1",
            authorizing_session="sess-1",
            verdict="BYOVD",
            created_at_utc="2026-04-01T00:00:00Z",
        )
        tampered = rec.to_dict(include_digest=True)
        tampered["verdict"] = "BENIGN"
        with pytest.raises(CustodyValidationError, match="record_sha256 mismatch"):
            validate_custody_record(tampered)

        bad_art = rec.to_dict(include_digest=True)
        bad_art["artifact_id"] = "sha256:" + ("0" * 64)
        with pytest.raises(CustodyValidationError, match="artifact_id mismatch"):
            validate_custody_record(bad_art)


class TestHashingAndLiveVerification:
    def test_hash_directory_manifest_determinism_and_symlink_rejection(
        self, tmp_path: Path
    ) -> None:
        dir_a = tmp_path / "dir_a"
        dir_b = tmp_path / "dir_b"
        (dir_a / "sub").mkdir(parents=True)
        (dir_b / "sub").mkdir(parents=True)

        # Create files in reverse order in dir_b.
        (dir_a / "alpha.json").write_text('{"k":1}\n', encoding="utf-8")
        (dir_a / "sub" / "beta.txt").write_bytes(b"hello-beta")
        (dir_b / "sub" / "beta.txt").write_bytes(b"hello-beta")
        (dir_b / "alpha.json").write_text('{"k":1}\n', encoding="utf-8")

        sha_a, man_a = hash_directory_manifest(dir_a)
        sha_b, man_b = hash_directory_manifest(dir_b)
        assert sha_a == sha_b
        assert man_a == man_b
        assert list(man_a.keys()) == ["alpha.json", "sub/beta.txt"]

        expected_lines = (
            f"alpha.json:{hash_file_sha256(dir_a / 'alpha.json')}\n"
            f"sub/beta.txt:{hash_file_sha256(dir_a / 'sub' / 'beta.txt')}\n"
        ).encode("utf-8")
        assert sha_a == hashlib.sha256(expected_lines).hexdigest()

        # Symlink inside directory fails closed.
        (dir_a / "link.txt").symlink_to(dir_a / "alpha.json")
        with pytest.raises(CustodyValidationError, match="symlink"):
            hash_directory_manifest(dir_a)

    def test_build_and_verify_with_live_files_and_directory(self, tmp_path: Path) -> None:
        bin_file = tmp_path / "driver.sys"
        env_file = tmp_path / "envelope.bin"
        out_dir = tmp_path / "outputs"
        (out_dir / "nested").mkdir(parents=True)
        bin_file.write_bytes(b"MZ_FAKE_BINARY")
        env_file.write_bytes(b"ENVELOPE_PAYLOAD")
        (out_dir / "summary.json").write_text('{"verdict":"BYOTC"}\n', encoding="utf-8")
        (out_dir / "nested" / "trace.log").write_text("line1\n", encoding="utf-8")

        rec = build_custody_record(
            binary_path=bin_file,
            envelope_path=env_file,
            output_path=out_dir,
            tool_versions=_sample_tools(),
            run_id="run-live-1",
            authorizing_session="sess-live",
            verdict="BYOTC",
            metadata={"binary_name": "driver.sys"},
        )
        assert rec.output_manifest is not None
        assert set(rec.output_manifest) == {"nested/trace.log", "summary.json"}

        summary = verify_custody_record(
            rec,
            binary_path=bin_file,
            envelope_path=env_file,
            output_path=out_dir,
        )
        assert summary["verified"] is True
        assert summary["record_sha256"] == rec.record_sha256
        assert summary["binary_verified"] is True
        assert summary["envelope_verified"] is True
        assert summary["output_verified"] is True

        # Modify binary -> fails closed.
        bin_file.write_bytes(b"MZ_TAMPERED")
        with pytest.raises(CustodyValidationError, match="binary_sha256 mismatch"):
            verify_custody_record(rec, binary_path=bin_file)
        bin_file.write_bytes(b"MZ_FAKE_BINARY")

        # Modify envelope -> fails closed.
        env_file.write_bytes(b"TAMPERED_ENV")
        with pytest.raises(CustodyValidationError, match="envelope_sha256 mismatch"):
            verify_custody_record(rec, envelope_path=env_file)
        env_file.write_bytes(b"ENVELOPE_PAYLOAD")

        # Modify output directory -> fails closed.
        (out_dir / "extra.txt").write_text("extra", encoding="utf-8")
        with pytest.raises(CustodyValidationError, match="output_sha256 mismatch"):
            verify_custody_record(rec, output_path=out_dir)

        # Single output file instead of directory when output_manifest is set -> fails closed.
        single_out = tmp_path / "single.txt"
        single_out.write_text("single", encoding="utf-8")
        with pytest.raises(CustodyValidationError, match="output_manifest"):
            verify_custody_record(rec, output_path=single_out)

    def test_build_mismatch_between_path_and_explicit_digest_fails(
        self, tmp_path: Path
    ) -> None:
        bin_file = tmp_path / "bin.dat"
        out_file = tmp_path / "out.dat"
        bin_file.write_bytes(b"abc")
        out_file.write_bytes(b"xyz")

        with pytest.raises(CustodyValidationError, match="binary_sha256 mismatch"):
            build_custody_record(
                binary_path=bin_file,
                binary_sha256="0" * 64,
                output_path=out_file,
                tool_versions=_sample_tools(),
                run_id="r1",
                authorizing_session="s1",
                verdict="COMPLETE",
            )

        rec = build_custody_record(
            binary_path=bin_file,
            output_path=out_file,
            tool_versions=_sample_tools(),
            run_id="r2",
            authorizing_session="s1",
            verdict="COMPLETE",
        )
        assert verify_custody_record(rec, binary_path=bin_file, output_path=out_file)["verified"]

        # Envelope path supplied when record has envelope_sha256=None fails closed.
        with pytest.raises(CustodyValidationError, match="envelope_sha256=None"):
            verify_custody_record(rec, envelope_path=bin_file)


class TestDiffCustodyRecords:
    def test_diff_identical_and_changed_tools_and_artifacts(self) -> None:
        expected = build_custody_record(
            binary_sha256="1" * 64,
            envelope_sha256="2" * 64,
            output_manifest={"a.json": "3" * 64, "b.json": "4" * 64},
            tool_versions={
                "radare3": {
                    "commit": "aaaa111",
                    "dirty": False,
                    "binary_sha256": "5" * 64,
                    "version": "3.0.0",
                },
                "methra": {
                    "commit": "bbbb111",
                    "dirty": False,
                    "binary_sha256": "6" * 64,
                    "version": "1.0.0",
                },
            },
            run_id="golden-run",
            authorizing_session="sess-golden",
            verdict="HARDWARE_GATED",
            created_at_utc="2026-04-01T00:00:00Z",
        )

        # Same artifacts/tools/verdict across a different run_id/timestamp.
        same_semantics = build_custody_record(
            binary_sha256="1" * 64,
            envelope_sha256="2" * 64,
            output_manifest={"a.json": "3" * 64, "b.json": "4" * 64},
            tool_versions=expected.tool_versions,
            run_id="ci-run-42",
            authorizing_session="sess-ci",
            verdict="HARDWARE_GATED",
            created_at_utc="2026-04-02T00:00:00Z",
        )
        d_same = diff_custody_records(expected, same_semantics)
        assert d_same["expected_record_sha256"] == expected.record_sha256
        assert d_same["actual_record_sha256"] == same_semantics.record_sha256
        assert d_same["record_match"] is False
        assert d_same["identical"] is True
        assert d_same["binary_match"] is True
        assert d_same["envelope_match"] is True
        assert d_same["output_match"] is True
        assert d_same["verdict_match"] is True
        assert d_same["tool_deltas"] == {}

        # Divergent run: changed radare3 commit/dirty, removed methra, added vexel, changed output/verdict.
        actual = build_custody_record(
            binary_sha256="1" * 64,
            envelope_sha256="9" * 64,
            output_manifest={"a.json": "3" * 64, "b.json": "8" * 64},
            tool_versions={
                "radare3": {
                    "commit": "aaaa222",
                    "dirty": True,
                    "binary_sha256": "5" * 64,
                    "version": "3.0.1",
                },
                "vexel": {
                    "commit": "cccc111",
                    "dirty": False,
                    "binary_sha256": "7" * 64,
                    "version": "2.0.0",
                },
            },
            run_id="ci-run-43",
            authorizing_session="sess-ci",
            verdict="COMPLETE",
            created_at_utc="2026-04-02T01:00:00Z",
        )
        delta = diff_custody_records(expected, actual)
        assert delta["identical"] is False
        assert delta["binary_match"] is True
        assert delta["envelope_match"] is False
        assert delta["output_match"] is False
        assert delta["verdict_match"] is False
        assert set(delta["tool_deltas"]) == {"methra", "radare3", "vexel"}
        assert delta["tool_deltas"]["methra"]["status"] == "removed"
        assert delta["tool_deltas"]["vexel"]["status"] == "added"
        assert delta["tool_deltas"]["radare3"]["status"] == "changed"
        assert delta["tool_deltas"]["radare3"]["changed_fields"] == {
            "commit": {"expected": "aaaa111", "actual": "aaaa222"},
            "dirty": {"expected": False, "actual": True},
            "version": {"expected": "3.0.0", "actual": "3.0.1"},
        }
        assert delta["output_manifest_deltas"] == {
            "b.json": {"expected": "4" * 64, "actual": "8" * 64}
        }


class TestLocalCustodyStore:
    def test_put_get_find_reanchor_and_tamper_detection(self, tmp_path: Path) -> None:
        store_dir = tmp_path / "custody_store"
        rec1 = build_custody_record(
            binary_sha256="a" * 64,
            output_sha256="1" * 64,
            tool_versions=_sample_tools(),
            run_id="run-1",
            authorizing_session="sess-1",
            verdict="BYOVD",
            created_at_utc="2026-04-01T10:00:00Z",
        )
        rec2 = build_custody_record(
            binary_sha256="a" * 64,
            output_sha256="2" * 64,
            tool_versions=_sample_tools(),
            run_id="run-2",
            authorizing_session="sess-1",
            verdict="COMPLETE",
            created_at_utc="2026-04-01T11:00:00Z",
        )
        rec3 = build_custody_record(
            binary_sha256="b" * 64,
            output_sha256="2" * 64,
            tool_versions=_sample_tools(),
            run_id="run-3",
            authorizing_session="sess-2",
            verdict="PARTIAL",
            created_at_utc="2026-04-01T12:00:00Z",
        )

        with LocalCustodyStore(store_dir) as store:
            sha1 = store.put(rec1)
            sha1_again = store.put(rec1.to_dict(include_digest=False))
            assert sha1 == sha1_again == rec1.record_sha256
            sha2 = store.put(rec2)
            sha3 = store.put(rec3)

            obj_path1 = store_dir / "objects" / sha1[:2] / f"{sha1}.json"
            assert obj_path1.is_file()
            assert (store_dir / "index.sqlite").is_file()

            loaded1 = store.get(sha1)
            assert loaded1["record_sha256"] == sha1
            assert loaded1["artifact_id"] == f"sha256:{sha1}"
            assert loaded1["run_id"] == "run-1"

            by_bin = store.find_by_binary("a" * 64)
            assert [r["run_id"] for r in by_bin] == ["run-2", "run-1"]

            by_out = store.find_by_output("2" * 64)
            assert [r["run_id"] for r in by_out] == ["run-3", "run-2"]

            assert [r["run_id"] for r in store.reanchor(record_sha256=sha1)] == ["run-1"]
            assert [
                r["run_id"]
                for r in store.reanchor(binary_sha256="a" * 64, output_sha256="2" * 64)
            ] == ["run-2"]
            assert len(store.reanchor()) == 3
            assert store.reanchor(record_sha256="0" * 64) == []

            with pytest.raises(KeyError):
                store.get("0" * 64)

            # Tamper with stored object on disk -> get / find / reanchor all fail closed.
            tampered_data = json.loads(obj_path1.read_text(encoding="utf-8"))
            tampered_data["verdict"] = "BENIGN"
            obj_path1.write_text(json.dumps(tampered_data), encoding="utf-8")

            with pytest.raises(CustodyValidationError):
                store.get(sha1)
            with pytest.raises(CustodyValidationError):
                store.find_by_binary("a" * 64)
            with pytest.raises(CustodyValidationError):
                store.reanchor(record_sha256=sha1)

            # Swapping another valid object into sha3's path also fails closed.
            obj_path3 = store_dir / "objects" / sha3[:2] / f"{sha3}.json"
            obj_path2 = store_dir / "objects" / sha2[:2] / f"{sha2}.json"
            obj_path3.write_text(obj_path2.read_text(encoding="utf-8"), encoding="utf-8")
            with pytest.raises(CustodyValidationError, match="hash mismatch"):
                store.get(sha3)

    def test_sqlite_index_tampering_rejected_on_read(self, tmp_path: Path) -> None:
        store_dir = tmp_path / "tampered_idx_store"
        rec = build_custody_record(
            binary_sha256="a" * 64,
            output_sha256="1" * 64,
            tool_versions=_sample_tools(),
            run_id="run-idx",
            authorizing_session="sess-idx",
            verdict="COMPLETE",
        )
        with LocalCustodyStore(store_dir) as store:
            sha = store.put(rec)

        db = sqlite3.connect(store_dir / "index.sqlite")
        db.execute(
            "UPDATE custody_records SET binary_sha256 = ? WHERE record_sha256 = ?",
            ("f" * 64, sha),
        )
        db.commit()
        db.close()

        with LocalCustodyStore(store_dir) as store:
            with pytest.raises(CustodyValidationError, match="index binary_sha256 mismatch"):
                store.find_by_binary("f" * 64)


class TestCustodyCLI:
    def test_cli_put_get_reanchor_verify_diff_roundtrip(self, tmp_path: Path) -> None:
        store_dir = tmp_path / "cli_store"
        bin_file = tmp_path / "target.sys"
        out_file = tmp_path / "report.json"
        bin_file.write_bytes(b"TARGET_BYTES")
        out_file.write_text('{"status":"ok"}\n', encoding="utf-8")

        rec_a = build_custody_record(
            binary_path=bin_file,
            output_path=out_file,
            tool_versions=_sample_tools(),
            run_id="cli-run-1",
            authorizing_session="sess-cli",
            verdict="COMPLETE",
            created_at_utc="2026-04-01T00:00:00Z",
        )
        rec_b = build_custody_record(
            binary_path=bin_file,
            output_path=out_file,
            tool_versions=_sample_tools(
                radare3={
                    "commit": "9999999abcdef",
                    "dirty": False,
                    "binary_sha256": "a" * 64,
                    "version": "3.2.0",
                }
            ),
            run_id="cli-run-2",
            authorizing_session="sess-cli",
            verdict="BYOVD",
            created_at_utc="2026-04-01T01:00:00Z",
        )
        rec_a_path = tmp_path / "rec_a.json"
        rec_b_path = tmp_path / "rec_b.json"
        rec_a_path.write_text(json.dumps(rec_a.to_dict()), encoding="utf-8")
        rec_b_path.write_text(json.dumps(rec_b.to_dict()), encoding="utf-8")

        pkg_root = Path(__file__).resolve().parent.parent
        env = dict(os.environ)
        env["PYTHONPATH"] = str(pkg_root)

        def run_cli(*args: str, check_zero: bool = True) -> subprocess.CompletedProcess[str]:
            proc = subprocess.run(
                [sys.executable, "-m", "keystone_qihse_feed.custody", *args],
                cwd=str(pkg_root),
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            if check_zero:
                assert proc.returncode == 0, f"stderr={proc.stderr}"
            return proc

        put_res = json.loads(
            run_cli("put", "--store", str(store_dir), str(rec_a_path)).stdout
        )
        assert put_res["record_sha256"] == rec_a.record_sha256

        get_res = json.loads(
            run_cli("get", "--store", str(store_dir), rec_a.artifact_id or "").stdout
        )
        assert get_res["run_id"] == "cli-run-1"

        reanchor_res = json.loads(
            run_cli(
                "reanchor",
                "--store",
                str(store_dir),
                "--binary-sha256",
                rec_a.binary_sha256,
            ).stdout
        )
        assert reanchor_res["count"] == 1
        assert reanchor_res["records"][0]["record_sha256"] == rec_a.record_sha256

        verify_res = json.loads(
            run_cli(
                "verify",
                str(rec_a_path),
                "--binary",
                str(bin_file),
                "--output",
                str(out_file),
            ).stdout
        )
        assert verify_res["verified"] is True

        diff_res = json.loads(
            run_cli("diff", str(rec_a_path), str(rec_b_path)).stdout
        )
        assert diff_res["identical"] is False
        assert diff_res["verdict_match"] is False
        assert "radare3" in diff_res["tool_deltas"]

        diff_fail = run_cli(
            "diff", str(rec_a_path), str(rec_b_path), "--fail-on-diff", check_zero=False
        )
        assert diff_fail.returncode == 1

        # Tampered file verification fails closed via main() as well.
        bin_file.write_bytes(b"MODIFIED")
        assert (
            main(["verify", str(rec_a_path), "--binary", str(bin_file)]) == 2
        )
