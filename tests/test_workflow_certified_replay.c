/* Generic adversarial regression coverage for certified workflow replay. */
#include "keystone.h"
#include "keystone_workflow_index.h"
#include "test_macros.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static keystone_uuid_t id(unsigned n) {
    char text[40];
    keystone_uuid_t value;
    snprintf(text, sizeof(text), "10000000-0000-0000-0000-%012u", n);
    TEST_ASSERT(keystone_uuid_from_string(text, &value) == 0);
    return value;
}

static keystone_workflow_event_t event(uint64_t seq, unsigned n) {
    keystone_workflow_event_t value = {0};
    value.committed_seq = seq;
    value.entry.record_id = id(n);
    value.entry.owner_id = id(100);
    value.entry.workflow_type = 1;
    value.entry.tenant = 42;
    value.entry.due_at = seq * 100;
    return value;
}

static keystone_workflow_certification_t certificate(uint64_t watermark) {
    keystone_workflow_certification_t value = {0};
    value.version = KEYSTONE_WORKFLOW_CERTIFICATION_VERSION;
    memset(value.source_id, 0x11, 32);
    memset(value.group_id, 0x22, 32);
    memset(value.history_id, 0x33, 32);
    memset(value.proof_digest, 0x44, 32);
    value.writer_epoch = 1;
    value.config_generation = 2;
    value.index_generation = 3;
    value.principal_generation = 4;
    value.watermark = watermark;
    return value;
}

static keystone_workflow_index_t *fresh(void) {
    keystone_workflow_index_t *ix = keystone_workflow_index_create(0);
    TEST_ASSERT(ix != NULL);
    keystone_workflow_certification_t cert = certificate(0);
    TEST_ASSERT(keystone_workflow_index_bind_history(ix, cert.history_id) == KEYSTONE_WORKFLOW_OK);
    return ix;
}

static void test_binding_and_transitions(void) {
    keystone_workflow_index_t *ix = fresh();
    keystone_workflow_certification_t cert = certificate(0), changed;
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 0) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_certify(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 1) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 0) == KEYSTONE_WORKFLOW_OK);

#define CHECK_MISMATCH(mutation) do { \
    changed = cert; mutation; \
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &changed, 0) == KEYSTONE_WORKFLOW_STALE); \
} while (0)
    CHECK_MISMATCH(changed.source_id[0] ^= 1);
    CHECK_MISMATCH(changed.group_id[0] ^= 1);
    CHECK_MISMATCH(changed.history_id[0] ^= 1);
    CHECK_MISMATCH(changed.proof_digest[0] ^= 1);
    CHECK_MISMATCH(++changed.writer_epoch);
    CHECK_MISMATCH(++changed.config_generation);
    CHECK_MISMATCH(++changed.index_generation);
    CHECK_MISMATCH(++changed.principal_generation);
    CHECK_MISMATCH(++changed.watermark);
#undef CHECK_MISMATCH
    changed = cert;
    changed.version = 0;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    changed = cert;
    changed.reserved = 1;
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &changed, 0) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    changed = cert;
    memset(changed.proof_digest, 0, 32);
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    changed = cert;
    changed.group_id[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_CONFLICT);
    changed = cert;
    changed.writer_epoch = 0;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    changed = cert;
    changed.proof_digest[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_CONFLICT);
    changed.writer_epoch++;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_CONFLICT);

    keystone_workflow_event_t a = event(1, 1);
    TEST_ASSERT(keystone_workflow_index_ingest_batch(ix, 0, 1, &a, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 0) == KEYSTONE_WORKFLOW_STALE);
    cert.watermark = 1;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    changed = cert;
    changed.writer_epoch = 2;
    changed.index_generation = 2;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &changed) == KEYSTONE_WORKFLOW_CONFLICT);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 1) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(ix);
}

static void test_staged_publication(void) {
    keystone_workflow_index_t *ix = fresh();
    keystone_workflow_certification_t cert = certificate(0);
    TEST_ASSERT(keystone_workflow_index_certify(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_event_t a = event(1, 1), b = event(3, 2);
    TEST_ASSERT(keystone_workflow_index_stage_batch(ix, 0, 1, &a, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_stage_batch(ix, 2, 3, &b, 1) == KEYSTONE_WORKFLOW_GAP);
    TEST_ASSERT(keystone_workflow_index_stage_watermark(ix) == 1);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 1) == KEYSTONE_WORKFLOW_STALE);
    cert.watermark = 2;
    TEST_ASSERT(keystone_workflow_index_publish_certified(ix, &cert) == KEYSTONE_WORKFLOW_CONFLICT);
    TEST_ASSERT(keystone_workflow_index_watermark(ix) == 0);
    cert.watermark = 1;
    cert.group_id[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_publish_certified(ix, &cert) == KEYSTONE_WORKFLOW_CONFLICT);
    cert.group_id[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_publish_certified(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_watermark(ix) == 1);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_ingest_batch(ix, 0, 1, &a, 1) == KEYSTONE_WORKFLOW_DUPLICATE);
    b = event(2, 1);
    b.entry.owner_id = id(101);
    TEST_ASSERT(keystone_workflow_index_stage_batch(ix, 1, 2, &b, 1) == KEYSTONE_WORKFLOW_CONFLICT);
    TEST_ASSERT(keystone_workflow_index_stage_watermark(ix) == 0);
    b = event(2, 2);
    TEST_ASSERT(keystone_workflow_index_stage_batch(ix, 1, 2, &b, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_check_readiness(ix, &cert, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_abort_stage(ix) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_watermark(ix) == 1);
    keystone_workflow_index_destroy(ix);
}

static uint32_t crc32(const unsigned char *buf, size_t length) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; ++i) {
        crc ^= buf[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
    }
    return crc ^ UINT32_MAX;
}

static void test_checkpoint_recovery(void) {
    char path[] = "bin/workflow-certified-XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT(fd >= 0);
    TEST_ASSERT(close(fd) == 0);
    TEST_ASSERT(unlink(path) == 0);
    uint8_t key[32];
    memset(key, 0x65, sizeof(key));
    keystone_workflow_index_t *ix = fresh(), *loaded = NULL;
    keystone_workflow_certification_t cert = certificate(1), wrong;
    keystone_workflow_event_t a = event(1, 1);
    TEST_ASSERT(keystone_workflow_index_ingest_batch(ix, 0, 1, &a, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_certify(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(ix, path, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_load(path, &loaded) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_is_sealed(loaded));
    TEST_ASSERT(keystone_workflow_index_check_readiness(loaded, &cert, 1) == KEYSTONE_WORKFLOW_STALE);
    wrong = cert;
    wrong.source_id[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &wrong, key) == KEYSTONE_WORKFLOW_STALE);
    wrong = cert;
    wrong.writer_epoch++;
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &wrong, key) == KEYSTONE_WORKFLOW_STALE);
    wrong = cert;
    wrong.principal_generation++;
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &wrong, key) == KEYSTONE_WORKFLOW_STALE);
    uint8_t wrong_key[32];
    memcpy(wrong_key, key, 32);
    wrong_key[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &cert, wrong_key) == KEYSTONE_WORKFLOW_CONFLICT);
    TEST_ASSERT(keystone_workflow_index_is_sealed(loaded));
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &cert, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_check_readiness(loaded, &cert, 1) == KEYSTONE_WORKFLOW_OK);
    wrong = cert;
    wrong.proof_digest[0] ^= 1;
    wrong.writer_epoch++;
    TEST_ASSERT(keystone_workflow_index_certify(loaded, &wrong) == KEYSTONE_WORKFLOW_CONFLICT);
    TEST_ASSERT(keystone_workflow_index_check_readiness(loaded, &cert, 1) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(loaded);
    keystone_workflow_index_destroy(ix);

    /* A checksum-valid but semantically inconsistent certificate must not load. */
    FILE *file = fopen(path, "r+b");
    TEST_ASSERT(file != NULL);
    TEST_ASSERT(fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    TEST_ASSERT(size > 248);
    unsigned char *bytes = malloc((size_t)size);
    TEST_ASSERT(bytes != NULL);
    TEST_ASSERT(fseek(file, 0, SEEK_SET) == 0);
    TEST_ASSERT(fread(bytes, 1, (size_t)size, file) == (size_t)size);
    bytes[68 + 168] ^= 1; /* Certification watermark differs from header. */
    uint32_t checksum = crc32(bytes, (size_t)size - 36);
    for (unsigned i = 0; i < 4; ++i)
        bytes[size - 36 + i] = (unsigned char)(checksum >> (8 * i));
    TEST_ASSERT(fseek(file, 0, SEEK_SET) == 0);
    TEST_ASSERT(fwrite(bytes, 1, (size_t)size, file) == (size_t)size);
    TEST_ASSERT(fclose(file) == 0);
    free(bytes);
    loaded = (keystone_workflow_index_t *)(uintptr_t)1;
    TEST_ASSERT(keystone_workflow_index_load(path, &loaded) == KEYSTONE_WORKFLOW_CORRUPT);
    TEST_ASSERT(loaded == NULL);

    /* The index format must reject duplicate IDs even with a valid CRC. */
    ix = fresh();
    keystone_workflow_event_t pair[2] = {event(1, 1), event(2, 2)};
    TEST_ASSERT(keystone_workflow_index_ingest_batch(ix, 0, 2, pair, 2) == KEYSTONE_WORKFLOW_OK);
    cert.watermark = 2;
    TEST_ASSERT(keystone_workflow_index_certify(ix, &cert) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(ix, path, key) == KEYSTONE_WORKFLOW_OK);
    file = fopen(path, "r+b");
    TEST_ASSERT(file != NULL);
    TEST_ASSERT(fseek(file, 0, SEEK_END) == 0);
    size = ftell(file);
    TEST_ASSERT(size >= 244 + 120 + 36);
    bytes = malloc((size_t)size);
    TEST_ASSERT(bytes != NULL);
    TEST_ASSERT(fseek(file, 0, SEEK_SET) == 0);
    TEST_ASSERT(fread(bytes, 1, (size_t)size, file) == (size_t)size);
    memcpy(bytes + 244 + 60, bytes + 244, 16);
    checksum = crc32(bytes, (size_t)size - 36);
    for (unsigned i = 0; i < 4; ++i)
        bytes[size - 36 + i] = (unsigned char)(checksum >> (8 * i));
    TEST_ASSERT(fseek(file, 0, SEEK_SET) == 0);
    TEST_ASSERT(fwrite(bytes, 1, (size_t)size, file) == (size_t)size);
    TEST_ASSERT(fclose(file) == 0);
    free(bytes);
    loaded = (keystone_workflow_index_t *)(uintptr_t)1;
    TEST_ASSERT(keystone_workflow_index_load(path, &loaded) == KEYSTONE_WORKFLOW_CORRUPT);
    TEST_ASSERT(loaded == NULL);

    /* A pre-certification checkpoint cannot be promoted to certified readiness. */
    keystone_workflow_index_destroy(ix);
    ix = fresh();
    TEST_ASSERT(keystone_workflow_index_ingest_batch(ix, 0, 2, pair, 2) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(ix, path, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_load(path, &loaded) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_unseal_certified(loaded, &cert, key) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_check_readiness(loaded, &cert, 2) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(loaded);
    keystone_workflow_index_destroy(ix);
    TEST_ASSERT(unlink(path) == 0);
}

int main(void) {
    test_binding_and_transitions();
    test_staged_publication();
    test_checkpoint_recovery();
    puts("certified workflow replay adversarial tests passed");
    return 0;
}
