# Certified workflow replay (generic v1)

Date: 2026-12-10  
API version: `KEYSTONE_WORKFLOW_CERTIFICATION_VERSION` = 1

KEYSTONE keeps metadata-only candidate entries. The source system remains the authority for the committed prefix, proof, source identity, and record authorization. A trusted caller verifies that evidence **before** it creates a certification. KEYSTONE checks consistency of the caller's opaque 32-byte source, group, history and proof identifiers with the index and its published watermark; it does not authenticate or parse the upstream proof.

## C API

`include/keystone_workflow_index.h` defines `keystone_workflow_certification_t`. Initialize the struct to zero, set `version` to 1, and set nonzero `source_id`, `group_id`, `history_id`, `proof_digest`, `writer_epoch`, `config_generation`, `index_generation`, and `principal_generation`. The `history_id` must match the index's existing history binding. Set `watermark` to the *complete* committed prefix verified by the caller. Future certificates on the same index cannot decrease the four generation/epoch counters or switch source/group identity. Recertification at the same watermark must retain the exact `proof_digest`; rotating epochs cannot relabel an unchanged indexed prefix with a different digest.

- `keystone_workflow_index_certify(index, &cert)` binds the already published prefix at exactly `cert.watermark`. It rejects an active stage.
- `keystone_workflow_index_publish_certified(index, &cert)` atomically publishes the staged entries, watermark and certificate only when the stage ends at `cert.watermark`.
- `keystone_workflow_index_check_readiness(index, &expected, required_watermark)` returns `KEYSTONE_WORKFLOW_OK` only when the full expected certificate matches the published one, the index is unsealed and verified, and the published prefix meets the required watermark. A stage never counts as ready. Changed source/group/proof or generation values return `KEYSTONE_WORKFLOW_STALE` for readiness.

Legacy ingest and publish remain available, but invalidate certified readiness on success. After such an invalidation, the prior source/group and generation floors still apply, and checkpoint saving refuses the index until the new published prefix is recertified. A caller that changes source authority, configuration, writer epoch, index generation or principal generation must compare a fresh expected certificate before relying on readiness. The index does not observe those external changes itself. Pages remain candidates: reread each record from the authority and reauthorize before use.

## Daemon IPC

`include/keystoned.h` exports `keystoned_client_workflow_certify`, `keystoned_client_workflow_publish_certified`, and `keystoned_client_workflow_readiness` (with matching in-process server calls). IPC request/response types are 76/77, 78/79, and 84/85. The daemon uses its transport-bound peer principal, **not** the client's asserted security context, and requires the dedicated full-clearance operator. Certified publish requires ownership of the staged connection; certification without a stage requires no other stage owner. The daemon accepts the caller's certificate as metadata, not as a cryptographic source proof.

**IPC readiness is volatile.** The daemon stores the certified workflow index in memory and has no IPC operation to save or restore a certified checkpoint. A successful certify or publish response acknowledges only the in-memory publication, **not** durable checkpoint completion or recovery readiness. On daemon restart, the index starts empty; callers must rebuild and recertify it or explicitly integrate the local C checkpoint save/load/unseal calls before relying on readiness. No durable acknowledgment may be inferred from IPC status alone.

## Checkpoint and recovery

`keystone_workflow_index_save_authenticated(index, path, secret_key)` writes certified checkpoints in format v4 when the published prefix is certified. Its HMAC-SHA256 authenticates a SHA-256 digest of the serialized header (including certificate) and **all serialized rows**, not only the watermark and count. Save uses a same-directory temporary file, fsync and atomic rename. A certified index rejects unkeyed `save`.

`keystone_workflow_index_load(path, &index)` loads a v4 checkpoint **sealed**, with no readiness or live ingest. After independently verifying the upstream prefix and acquiring the expected certificate and checkpoint key from trusted storage, call `keystone_workflow_index_unseal_certified(index, &expected, secret_key)`. It compares the expected certificate and verifies the keyed whole-checkpoint seal before allowing reads or incremental ingest. Wrong key, mismatched certificate, or altered rows fail closed. Key custody, proof verification, and choosing a fresh (non-rolled-back) checkpoint are caller responsibilities. The daemon does not automatically load checkpoints on restart; an integrator must perform explicit recovery before serving certified readiness.

Legacy v3 checkpoint encoding and legacy APIs remain available for existing callers. V3 checkpoints do not contain a certification and cannot pass certified readiness; unauthenticated checkpoints cannot be unsealed for live use. No migration or automatic promotion of legacy checkpoints is performed.

## Verification

Run `make -j30` and `make check`. Focused coverage is in `tests/test_workflow_index.c` and `tests/test_workflow_checkpoint_recovery.c`: unbound IPC denial, stage ownership, atomic publication, wrong proof/group/principal generation, wrong key, sealed recovery, and row tampering with a recomputed CRC.
