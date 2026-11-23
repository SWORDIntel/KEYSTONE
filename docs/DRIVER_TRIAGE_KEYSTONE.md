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
