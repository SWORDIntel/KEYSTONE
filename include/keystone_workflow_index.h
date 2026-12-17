/* Opaque, metadata-only workflow candidate index.
 * Licensed under SRSL-1.0; see the repository LICENSE. */
#ifndef KEYSTONE_WORKFLOW_INDEX_H
#define KEYSTONE_WORKFLOW_INDEX_H

#include "keystone_federation.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KEYSTONE_WORKFLOW_PAGE_MAX 256u
#define KEYSTONE_WORKFLOW_BATCH_MAX 4096u
#define KEYSTONE_WORKFLOW_HISTORY_ID_SIZE 32u
#define KEYSTONE_WORKFLOW_CERTIFICATION_VERSION 1u
#define KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION 2u

typedef struct keystone_workflow_index keystone_workflow_index_t;

/* Caller-verified source-prefix attestation. IDs and digest are opaque SHA-256
 * values; KEYSTONE does not verify source identity or the upstream proof. */
typedef struct {
    uint32_t version;
    uint32_t reserved;
    uint8_t source_id[32];
    uint8_t group_id[32];
    uint8_t history_id[32];
    uint8_t proof_digest[32];
    uint64_t writer_epoch;
    uint64_t config_generation;
    uint64_t index_generation;
    uint64_t principal_generation;
    uint64_t watermark;
} keystone_workflow_certification_t;

/* V2 is independent of v1: its source fields must come from a trusted,
 * independently provisioned live source-proof provider, not an IPC request. */
typedef struct {
    keystone_workflow_certification_t base; /* version = 2; 176-byte v1 layout */
    uint8_t prefix_digest[32];       /* Canonical QIHSE committed prefix. */
    uint8_t qcf1_frame_hash[32];      /* Signed QCF1 frame: sealed publication audit / current nonce. */
    uint8_t qor1_tip_hash[32];        /* Canonical QOR1 claim/current tip. */
    uint8_t materialized_digest[32];  /* Canonical KEYSTONE candidate rows. */
    uint64_t workflow_global_index;
    uint64_t replay_index;
    uint64_t origin_tip_index; /* Verified current QOR1 commit == QIHSE tip. */
} keystone_workflow_certification_v2_t;

/* Must independently query and verify current QIHSE source and principal;
 * return zero and fill all fields only for fresh, unrevoked proof. Verify a
 * fresh nonce-bound signed QCF1 challenge, independently protected current
 * QIHSE tip, and QOR1 claim.commit_index == tip; verify enrollment/principal
 * generation. Each new frame hash must be independent of the saved frame.
 * Never copy
 * caller-provided bytes. Absent/unavailable provider always denies readiness. */
typedef int (*keystone_workflow_source_proof_v2_fn)(
    void *context, keystone_workflow_certification_v2_t *out);

typedef enum {
    KEYSTONE_WORKFLOW_OK = 0,
    KEYSTONE_WORKFLOW_BAD_ARGUMENT = -1,
    KEYSTONE_WORKFLOW_NO_MEMORY = -2,
    KEYSTONE_WORKFLOW_GAP = -3,
    KEYSTONE_WORKFLOW_DUPLICATE = -4,
    KEYSTONE_WORKFLOW_CONFLICT = -5,
    KEYSTONE_WORKFLOW_STALE = -6,
    KEYSTONE_WORKFLOW_IO_ERROR = -7,
    KEYSTONE_WORKFLOW_CORRUPT = -8
} keystone_workflow_result_t;

/* Candidate entries never accept payload, source key, path, plaintext, or
 * content-derived token; certification identifiers are separate opaque digests. */
typedef struct {
    keystone_uuid_t record_id;
    keystone_uuid_t owner_id;
    uint32_t workflow_type;
    uint32_t tenant;
    uint32_t classification;
    uint32_t sci;             /* Compartment bit mask. */
    uint32_t flags;
    uint64_t due_at;          /* Non-content Unix deadline; zero if unscheduled. */
} keystone_workflow_entry_t;

typedef struct {
    uint64_t committed_seq;
    keystone_workflow_entry_t entry;
    uint32_t tombstone;       /* Zero = upsert; one = delete. */
} keystone_workflow_event_t;

typedef struct {
    uint32_t workflow_type;
    keystone_uuid_t owner_id; /* Exact; nil matches only nil-owned entries. */
    uint32_t tenant;          /* Exact tenant. */
    uint32_t max_classification;
    uint32_t sci;             /* Authorized compartment bits; entry bits must be a subset. */
    uint64_t required_seq;    /* Reject pages from a replica below this watermark. */
    uint64_t expected_watermark; /* Nonzero follow-up pages require an exact match. */
    uint64_t max_due_at;      /* Inclusive deadline; UINT64_MAX disables bound. */
    uint64_t cursor_due_at;   /* Last returned deadline in the selected direction. */
    keystone_uuid_t cursor;   /* Last returned record_id in the selected direction. */
    uint32_t cursor_valid;
    uint32_t limit;           /* 1..KEYSTONE_WORKFLOW_PAGE_MAX. */
    uint32_t descending;      /* Zero = ascending; one = descending (due_at, record_id). */
} keystone_workflow_query_t;

typedef struct {
    uint64_t watermark;
    uint64_t next_cursor_due_at;
    keystone_uuid_t next_cursor;
    uint32_t next_cursor_valid;
    uint32_t count;
    uint32_t has_more;
} keystone_workflow_page_t;

/* An empty index always starts at zero. Restore nonzero watermarks only from
 * a complete checkpoint, then replay the authenticated feed after it. */
keystone_workflow_index_t *keystone_workflow_index_create(uint64_t initial_watermark);
void keystone_workflow_index_destroy(keystone_workflow_index_t *index);

/* Save a bounded, versioned checkpoint in path's directory with fsync and
 * atomic rename. Refuses symlink directory components and a symlink target.
 * Load builds a new index; *out_index is NULL on every failure. A corrupt or
 * partial checkpoint never supplies a watermark. Loaded indexes are sealed
 * for offline inspection only until an authenticated committed-prefix proof
 * exists; bind_history alone cannot unseal a saved prefix. */
keystone_workflow_result_t keystone_workflow_index_save(
    keystone_workflow_index_t *index, const char *path);
keystone_workflow_result_t keystone_workflow_index_save_authenticated(
    keystone_workflow_index_t *index, const char *path,
    const uint8_t secret_key[32]);
keystone_workflow_result_t keystone_workflow_index_load(
    const char *path, keystone_workflow_index_t **out_index);

/* Unseal a loaded checkpoint with an authenticated proof.
 * Verifies matching history identity, verified watermark, and cryptographic seal.
 * On success, the index transitions from sealed to active (unsealed), allowing
 * live queries and subsequent incremental ingest. */
keystone_workflow_result_t keystone_workflow_index_unseal_with_proof(
    keystone_workflow_index_t *index,
    const uint8_t history_id[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE],
    uint64_t verified_watermark,
    const uint8_t signature_or_hmac[32]);

/* Returns nonzero if the index is currently sealed awaiting proof. */
int keystone_workflow_index_is_sealed(const keystone_workflow_index_t *index);

/* Restore a certified checkpoint only after checking its keyed whole-snapshot
 * seal AND comparing the caller-verified source attestation. Legacy checkpoints
 * cannot acquire certified readiness by unsealing them. */
keystone_workflow_result_t keystone_workflow_index_unseal_certified(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *expected,
    const uint8_t secret_key[32]);

/* Compute the 32-byte HMAC-SHA256 seal for an index given a 32-byte secret key. */
keystone_workflow_result_t keystone_workflow_index_compute_seal(
    const keystone_workflow_index_t *index,
    const uint8_t secret_key[32],
    uint8_t out_seal[32]);

/* Retrieve the history identity bound to this index (or loaded from checkpoint). */
keystone_workflow_result_t keystone_workflow_index_get_history_id(
    const keystone_workflow_index_t *index,
    uint8_t out_identity[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE]);

/* Watermark recorded in the checkpoint, readable even while sealed. */
uint64_t keystone_workflow_index_checkpoint_watermark(
    const keystone_workflow_index_t *index);

/* Bind to SHA-256 of the first committed source row payload. Repeated binds
 * must present the same identity. Loaded checkpoints reject this call until
 * a future API can verify their entire saved committed prefix. */
keystone_workflow_result_t keystone_workflow_index_bind_history(
    keystone_workflow_index_t *index,
    const uint8_t identity[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE]);
int keystone_workflow_index_history_verified(keystone_workflow_index_t *index);

/* Permanently mark a fresh, empty index as offline syntax-only. Its candidates
 * remain queryable but cannot be certified, sealed or saved as a readiness
 * source. An in-process misuse guard, NOT authentication or a source proof. */
keystone_workflow_result_t keystone_workflow_index_mark_offline_untrusted(
    keystone_workflow_index_t *index);

/* Convenience for a single event at exactly watermark+1. */
keystone_workflow_result_t keystone_workflow_index_ingest(
    keystone_workflow_index_t *index, const keystone_workflow_event_t *event);

/* Cover one contiguous feed interval, with at most
 * KEYSTONE_WORKFLOW_BATCH_MAX events. Source transaction indexes inside that
 * interval may be sparse. Events are ordered by nondecreasing committed_seq,
 * each in (from_exclusive, through_inclusive]. count=0 covers an interval with
 * no workflow changes. The batch and watermark publish atomically. */
keystone_workflow_result_t keystone_workflow_index_ingest_batch(
    keystone_workflow_index_t *index, uint64_t from_exclusive,
    uint64_t through_inclusive,
    const keystone_workflow_event_t *events, size_t count);

/* Replay a large source backlog in bounded, volatile chunks. The first chunk
 * starts at the published watermark; each subsequent chunk starts at the
 * previous staged watermark. A chunk must end on a committed_seq boundary:
 * events at one committed_seq cannot be split across chunks. Pages, the
 * published watermark, and checkpoints continue to use the old complete
 * index until publish. A failed chunk leaves the stage unchanged. Ordinary
 * ingest is rejected while a stage is active. After restart, replay starts
 * again from the last published checkpoint. */
keystone_workflow_result_t keystone_workflow_index_stage_batch(
    keystone_workflow_index_t *index, uint64_t from_exclusive,
    uint64_t through_inclusive,
    const keystone_workflow_event_t *events, size_t count);

/* Atomically expose all staged entries and exactly expected_target. No stage
 * or a mismatched target is an error; the caller must prove that target is a
 * complete authenticated source prefix before publishing. */
keystone_workflow_result_t keystone_workflow_index_publish(
    keystone_workflow_index_t *index, uint64_t expected_target);

/* Bind an already published prefix, or atomically publish a staged prefix and
 * its certification. Legacy ingest/publish invalidate a prior certification. */
keystone_workflow_result_t keystone_workflow_index_certify(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *certification);
keystone_workflow_result_t keystone_workflow_index_publish_certified(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *certification);
/* Exact certificate match and watermark >= required_watermark are mandatory.
 * Stage state never contributes to readiness. */
keystone_workflow_result_t keystone_workflow_index_check_readiness(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *expected,
    uint64_t required_watermark);
/* V2 publishes only after fresh independent proof and an exact local row
 * digest. The provider is called on each publish, readiness and restore. */
keystone_workflow_result_t keystone_workflow_index_certify_v2(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_v2_t *requested,
    keystone_workflow_source_proof_v2_fn source_proof, void *context,
    int publish_stage);
keystone_workflow_result_t keystone_workflow_index_readiness_v2(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_v2_t *expected,
    uint64_t required_watermark,
    keystone_workflow_source_proof_v2_fn source_proof, void *context);
keystone_workflow_result_t keystone_workflow_index_unseal_v2(
    keystone_workflow_index_t *index,
    const uint8_t secret_key[32],
    keystone_workflow_source_proof_v2_fn source_proof, void *context);
/* Compute the deterministic domain-separated digest of sorted candidate rows
 * and replay watermark, for a trusted source projector to compare externally. */
keystone_workflow_result_t keystone_workflow_index_materialized_digest_v2(
    keystone_workflow_index_t *index, int staged, uint8_t out[32]);
keystone_workflow_result_t keystone_workflow_index_abort_stage(
    keystone_workflow_index_t *index);
/* Zero if no stage exists or its history is unverified. */
uint64_t keystone_workflow_index_stage_watermark(
    keystone_workflow_index_t *index);

/* Returns candidates only. The caller must re-read each ID from QIHSE and
 * enforce current authorization before revealing or acting on any record. */
keystone_workflow_result_t keystone_workflow_index_page(
    keystone_workflow_index_t *index, const keystone_workflow_query_t *query,
    keystone_workflow_entry_t *out_entries, size_t capacity,
    keystone_workflow_page_t *out_page);

uint64_t keystone_workflow_index_watermark(keystone_workflow_index_t *index);

#ifdef __cplusplus
}
#endif
#endif
