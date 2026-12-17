/* Offline, non-authorizing QLP2/v1 -> QWF1/v1 candidate projection. */
#ifndef KEYSTONE_WORKFLOW_QLP2_H
#define KEYSTONE_WORKFLOW_QLP2_H

#include "keystone_workflow_index.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEYSTONE_WORKFLOW_QLP2_MAX_ROWS 64u
#define KEYSTONE_WORKFLOW_QLP2_MAX_BYTES 14000u

/* For PRINCIPAL, the caller supplies QIHSE's canonical QPR1 decoder; without
 * it the projector fails closed. It is a syntax check, NOT source authority. */
typedef int (*keystone_workflow_qlp2_principal_fn)(
    void *context, const uint8_t *body, size_t length);

/* Source bytes and expected pins are UNTRUSTED inputs. A pinned, independently
 * authenticated QIHSE provider and caller serialization of writer/snapshot/auth
 * mutation are external prerequisites, NOT proved by this function. Never use
 * the result as local certification/readiness. Requires a fresh, history-bound
 * empty index; parses the complete prefix before one atomic ingest_batch.
 * A fully parsed frame marks that index offline-untrusted before ingest;
 * even a failed ingest cannot lift the v1/v2 certification, readiness or
 * checkpoint-save fence. */
keystone_workflow_result_t keystone_workflow_qlp2_project(
    keystone_workflow_index_t *index, const uint8_t *frame, size_t length,
    const char *expected_group, const uint8_t expected_history[32],
    uint64_t expected_epoch, const uint8_t expected_nonce[32],
    uint64_t expected_tip, keystone_workflow_qlp2_principal_fn principal_decode,
    void *principal_context);

#ifdef __cplusplus
}
#endif
#endif
