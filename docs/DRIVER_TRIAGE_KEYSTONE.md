# Driver triage additions — KEYSTONE (evidence custody)

Split from [`DRIVER_TRIAGE_ADDITIONS.md`](https://github.com/SWORDIntel/KP15-SUITE/blob/main/docs/DRIVER_TRIAGE_ADDITIONS.md) (2026-11-22).
Provenance: engagement records had to reconstruct custody by hand (three hashes
per driver, run IDs, authorizing session).

## Content-addressed evidence record per analysis (P2)

**Observed.** Every triage/decompile run's custody was reconstructed manually:
`binary_sha256`, tool versions, envelope hash, output hash, run IDs, and the
authorizing session were reassembled after the fact from notes and shells.

**Change.** Every triage/decompile run emits a record binding:

- `binary_sha256`
- tool versions (`radare3`, METHRA, VEXEL commit hashes)
- envelope hash
- output hash

stored via QIHSE/KEYSTONE. This is the custody layer for the triage profile
([DRIVER_TRIAGE_KP15.md](DRIVER_TRIAGE_KP15.md)) and the golden fixtures: a
fixture diff can cite the exact record that produced the expected output.

**Acceptance.** Any historical triage verdict can be re-anchored to a
content-addressed record without re-running the pipeline.

---

## Implemented (2026-11-25)

All four layers of the custody contract are implemented and verified:

1. **Canonical Python Custody Schema, Verifier & Offline Store (`python/keystone_qihse_feed/custody.py`)**:
   - Schema `keystone.analysis.custody.v1` binding `binary_sha256`, `tool_versions` (`radare3`, `methra`, `vexel`, `sysmonctl` commit/dirty/binary SHA-256/version), optional `envelope_sha256`, `output_sha256` (+ optional `output_manifest`), `run_id`, `authorizing_session`, `verdict`, `created_at_utc`, and canonical `record_sha256` / `artifact_id`.
   - Strict fail-closed validation (`CustodyValidationError`), live file/directory verification (`verify_custody_record()`), golden-fixture diffing (`diff_custody_records()`), tamper-evident `LocalCustodyStore`, and CLI (`python3 -m keystone_qihse_feed.custody verify|diff|put|get|reanchor`).
2. **Authorized Feed Projection & Re-Anchoring (`python/keystone_qihse_feed/index.py`)**:
   - Idempotent SQLite `custody_projection` schema migration and `ingest_custody_record()` / QIHSE feed projection under `SearchPrincipal` tenant, clearance, and SCI compartment MAC isolation.
   - Re-anchoring queries: `find_by_binary_sha256()`, `find_by_output_sha256()`, and `reanchor_verdict()`.
3. **C Manifest Library (`include/keystone_custody.h`, `src/federation/keystone_custody.c`, `tests/test_custody_manifest.c`)**:
   - Portable SHA-256 hashing (`keystone_custody_sha256_file`, `keystone_custody_sha256_bytes`), canonical JSON emission/loading, atomic persistence (`keystone_custody_save`/`load`), and fail-closed `keystone_custody_verify_files()` built into `libkeystone.so`.
4. **Pipeline Emission**:
   - `triage.py`, `decompile.py`, and `mk_finding.py` emit `keystone.analysis.custody.v1` records with live git-commit and binary-SHA-256 provenance from `kp15.py`.

### Verification

```sh
cd python && python3 -m pytest tests/test_custody_record.py tests/test_custody_index.py tests/test_keystone_analysis_index.py -v
make -j 30 lib bin/test_custody_manifest bin/test_manifest && LD_LIBRARY_PATH=./cuda:$LD_LIBRARY_PATH ./bin/test_custody_manifest
```
