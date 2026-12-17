/* Optional single-writer, offline-only QLP2 projection and local checkpoint.
 * Neither the provider nor this API is wired to keystoned readiness or IPC. */
#ifndef KEYSTONE_WORKFLOW_LOCAL_H
#define KEYSTONE_WORKFLOW_LOCAL_H
#include "keystone_workflow_qlp2.h"

#define KEYSTONE_WORKFLOW_LOCAL_VERSION 6u
#define KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX 64u

/* Provision from a trusted operator, never from an IPC request. The provider
 * must independently enforce both QKP peer pins and authenticate QIHSE custody;
 * comparing its returned assertions here cannot verify transport security. */
typedef struct {
    const char *group;
    uint8_t history[32];
    uint64_t epoch;
    uint64_t tip;
    char client_label[KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX];
    char server_label[KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX];
    uint8_t client_key_hash[32];
    uint8_t server_key_hash[32];
    uint32_t client_uid;
    uint32_t server_uid;
    uint8_t principal_id[16]; /* 12 zero bytes + BE32 QIHSE principal ID. */
    uint64_t principal_scope;
    uint16_t principal_role, principal_classification, principal_sci; /* QIHSE Operator role is 0. */
    uint32_t principal_tenant;
    const char *checkpoint_path;
    uint8_t checkpoint_key[32]; /* KEYSTONE-only owner provision; never QIHSE key. */
} keystone_workflow_local_config_t;

typedef struct {
    uint32_t version;
    uint8_t history[32];
    uint64_t epoch, tip, qpr1_applied_index, registry_generation, principal_generation;
    uint32_t principal_status; /* 1: active and privileged; anything else denies. */
    uint64_t principal_scope;
    uint16_t principal_role, principal_classification, principal_sci; /* QIHSE Operator role is 0. */
    uint32_t principal_tenant;
    uint8_t principal_id[16];
    uint8_t principal_body_digest[32]; /* SHA-256 of canonical QPR1 body. */
    uint64_t last_workflow_index, projected_index;
    uint8_t prefix_digest[32], row_digest[32];
    uint8_t nonce[32], nonce_evidence[32]; /* Fresh provider-authenticated evidence. */
    char client_label[KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX];
    char server_label[KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX];
    uint8_t client_key_hash[32], server_key_hash[32];
    uint32_t client_uid, server_uid;
} keystone_workflow_local_proof_t;

/* Canonical QPR1 decoder must verify the designated identity/generation/status
 * and complete scope against proof, not merely accept syntactically valid QPR1. */
typedef int (*keystone_workflow_local_principal_fn)(void *context,
    const uint8_t *body, size_t length,
    const keystone_workflow_local_proof_t *proof);

/* Return 0 only after authenticating full-prefix custody and current tip under
 * the provisioned QKP pins. Fill frame (<= 14000 bytes) and proof; this C
 * callback alone does NOT implement QKP pin enforcement. A canonical QPR1
 * decoder is mandatory even when the frame contains no principal row. */
typedef int (*keystone_workflow_local_fetch_fn)(void *context,
    const keystone_workflow_local_config_t *pins, const uint8_t nonce[32],
    uint8_t frame[KEYSTONE_WORKFLOW_QLP2_MAX_BYTES], size_t *length,
    keystone_workflow_local_proof_t *proof);

/* Fresh fetch and full replay precede any checkpoint replacement. Existing
 * checkpoint is checked with the provisioned key; malformed/wrong/stale
 * checkpoint is retained unchanged. No independent anti-rollback guarantee. */
keystone_workflow_result_t keystone_workflow_local_replay(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t **out_index,
    keystone_workflow_local_proof_t *out_proof);

/* Explicit recovery after verified fresh replay. A rejected existing checkpoint
 * is first copied to an immutable owner-private *.rejected file with O_EXCL and
 * fsync; retention failure refuses replacement. Never invoked by readiness. */
keystone_workflow_result_t keystone_workflow_local_recover_rejected(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t **out_index,
    keystone_workflow_local_proof_t *out_proof);

/* Fresh provider fetch and prior digest check; intact checkpoint required.
 * Offline inspection only, never a live IPC/readiness authorization gate. */
keystone_workflow_result_t keystone_workflow_local_check(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t *index,
    const keystone_workflow_local_proof_t *prior);
#endif
