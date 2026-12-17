/* Synthetic default and optional real QIHSE QWF1/QLP2 wire fixture. */
#include "keystone_workflow_qlp2.h"
#include <assert.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static uint16_t u16(const unsigned char *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint64_t u64(const unsigned char *p) {
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) n = (n << 8) | p[i];
    return n;
}
static void set16(unsigned char *p, unsigned n) { p[0] = (unsigned char)(n >> 8); p[1] = (unsigned char)n; }
static void set64(unsigned char *p, uint64_t n) {
    for (unsigned i = 8; i; --i) { p[i - 1] = (unsigned char)n; n >>= 8; }
}
static void add64(EVP_MD_CTX *h, uint64_t n) {
    unsigned char bytes[8]; set64(bytes, n);
    assert(EVP_DigestUpdate(h, bytes, sizeof(bytes)) == 1);
}
static void refresh_digest(unsigned char *frame) {
    unsigned char *p = frame + 8;
    size_t group_len = u16(p + 6), row = 122 + group_len;
    uint64_t tip = u64(p + 48 + group_len);
    EVP_MD_CTX *h = EVP_MD_CTX_new(); assert(h);
    assert(EVP_DigestInit_ex(h, EVP_sha256(), NULL) == 1);
    assert(EVP_DigestUpdate(h, "QIHSE-COMMITTED-PREFIX-v1", 25) == 1);
    add64(h, group_len);
    assert(EVP_DigestUpdate(h, p + 8, group_len + 32) == 1);
    add64(h, u64(p + 40 + group_len)); add64(h, tip);
    for (uint64_t i = 0; i < tip; ++i) {
        size_t payload = (size_t)u64(p + row + 64);
        assert(EVP_DigestUpdate(h, p + row, 72 + payload) == 1);
        row += 73 + payload;
    }
    unsigned size = 0;
    assert(EVP_DigestFinal_ex(h, p + 56 + group_len, &size) == 1 && size == 32);
    EVP_MD_CTX_free(h);
}
static void refresh_reference(unsigned char *frame, size_t row_at,
                              size_t body_at, unsigned char kind, size_t body_len) {
    unsigned char *ref = frame + 8 + row_at + 72;
    ref[120] = kind;
    unsigned char *body = frame + body_at;
    unsigned char header[72] = {0}, semantic[16] = {0};
    memcpy(header, "QTX1", 4); memcpy(header + 4, ref + 4, 60);
    set64(header + 64, 16 + body_len);
    set64(ref + 112, 88 + body_len);
    memcpy(semantic, "QSE1", 4); semantic[4] = 1; semantic[5] = kind;
    set64(semantic + 8, body_len);
    EVP_MD_CTX *h = EVP_MD_CTX_new(); assert(h);
    assert(EVP_DigestInit_ex(h, EVP_sha384(), NULL) == 1);
    assert(EVP_DigestUpdate(h, header, sizeof(header)) == 1);
    assert(EVP_DigestUpdate(h, semantic, sizeof(semantic)) == 1);
    assert(EVP_DigestUpdate(h, body, body_len) == 1);
    unsigned size = 0;
    assert(EVP_DigestFinal_ex(h, ref + 64, &size) == 1 && size == 48);
    EVP_MD_CTX_free(h);
    refresh_digest(frame);
}
static keystone_workflow_index_t *new_index(const unsigned char history[32]) {
    keystone_workflow_index_t *index = keystone_workflow_index_create(0);
    assert(index && keystone_workflow_index_bind_history(index, history) == KEYSTONE_WORKFLOW_OK);
    return index;
}
static int supplied_proof(void *context, keystone_workflow_certification_v2_t *out) {
    *out = *(const keystone_workflow_certification_v2_t *)context;
    return 0;
}
static keystone_workflow_result_t project(keystone_workflow_index_t *index,
                                          const unsigned char *frame, size_t length,
                                          uint64_t tip) {
    const unsigned char *p = frame + 8;
    return keystone_workflow_qlp2_project(index, frame, length, "workflow-offline",
        p + 24, 1, p + 104, tip, NULL, NULL);
}
/* Inert canonical vector with the same shape as the optional native C fixture. */
static size_t synthetic_fixture(unsigned char *frame) {
    const size_t prefix_len = 138 + 3 * 193;
    const size_t sidecars = 2 * 82 + 2 + 22;
    memset(frame, 0, 8 + prefix_len + sidecars);
    memcpy(frame, "QLP2\0\1", 6);
    set16(frame + 6, (unsigned)prefix_len);
    unsigned char *prefix = frame + 8;
    memcpy(prefix, "QLP1\0\1", 6);
    set16(prefix + 6, 16);
    memcpy(prefix + 8, "workflow-offline", 16);
    memset(prefix + 24, 'J', 32);
    set64(prefix + 56, 1);
    set64(prefix + 64, 3);
    prefix[104] = 1;
    set16(prefix + 136, 3);
    unsigned char group_hash[48];
    assert(SHA384((const unsigned char *)"workflow-offline", 16, group_hash));
    size_t sidecar_at = 8 + prefix_len;
    for (unsigned i = 0; i < 3; ++i) {
        size_t row_at = 138 + i * 193;
        unsigned char *row = prefix + row_at, *ref = row + 72;
        set64(row, i + 1); set64(row + 8, 1); set64(row + 16, i + 1);
        set64(row + 24, 100 + i);
        set64(row + 40, 90); set64(row + 48, 1);
        set64(row + 64, 120);
        memcpy(ref, "QBR1", 4); memcpy(ref + 4, group_hash, 48);
        set64(ref + 52, i + 1); set16(ref + 60, 90); set16(ref + 62, 1);
        size_t body_len = i == 2 ? 22 : 80;
        set16(frame + sidecar_at, (unsigned)body_len);
        size_t body_at = sidecar_at + 2;
        unsigned char *body = frame + body_at;
        if (i == 2) {
            memcpy(body, "legacy workflow bytes", body_len);
        } else {
            memcpy(body, "QWF1", 4); set16(body + 4, 1);
            body[6] = i == 0 ? 1 : 2;
            set64(body + 8, i + 1);
            body[31] = 21; body[47] = 13;
            body[51] = 4; body[55] = 7; body[59] = 90; body[63] = 1;
            body[67] = 0x80;
            set64(body + 68, UINT64_C(0x0102030405060708));
        }
        refresh_reference(frame, row_at, body_at, 2, body_len);
        sidecar_at = body_at + body_len;
    }
    refresh_digest(frame);
    return sidecar_at;
}

int main(void) {
    unsigned char fixture[14001], valid[14001], bad[14001];
    size_t size = synthetic_fixture(fixture);
    assert(size == 913);
    const char *path = getenv("QIHSE_LOCAL_QWF1_FIXTURE");
    if (path) {
        FILE *input = fopen(path, "rb");
        assert(input && "explicit native QIHSE fixture is required");
        size = fread(fixture, 1, sizeof(fixture), input);
        assert(fclose(input) == 0 && size == 913 &&
               !memcmp(fixture, "QLP2\0\1", 6));
    }
    const unsigned char *p = fixture + 8;
    assert(u16(fixture + 6) == 717 && u16(p + 120 + 16) == 3);
    keystone_workflow_index_t *index = new_index(p + 24);
    /* QIHSE fixture carries a third, intentionally legacy WORKFLOW row. */
    assert(project(index, fixture, size, 3) == KEYSTONE_WORKFLOW_CORRUPT);
    assert(keystone_workflow_index_watermark(index) == 0);
    keystone_workflow_index_destroy(index);

    /* Extract QIHSE's genuine first two committed QWF1 rows into an offline
     * prefix-shaped test vector. This is NOT a proof of the live source tip. */
    size_t prefix = 138 + 2 * (73 + 120), body = 2 * (2 + 80);
    memcpy(valid, fixture, 8 + prefix);
    set16(valid + 6, (unsigned)prefix);
    set64(valid + 8 + 48 + 16, 2);
    set16(valid + 8 + 120 + 16, 2);
    memcpy(valid + 8 + prefix, fixture + 8 + u16(fixture + 6), body);
    size_t length = 8 + prefix + body;
    refresh_digest(valid);
    index = new_index(p + 24);
    assert(project(index, valid, length, 2) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_watermark(index) == 2);
    assert(project(index, valid, length, 2) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_certification_t v1 = {0};
    v1.version = KEYSTONE_WORKFLOW_CERTIFICATION_VERSION;
    memset(v1.source_id, 1, 32); memset(v1.group_id, 2, 32);
    memcpy(v1.history_id, p + 24, 32);
    memset(v1.proof_digest, 3, 32);
    v1.writer_epoch = v1.config_generation = v1.index_generation =
        v1.principal_generation = 1;
    v1.watermark = 2;
    assert(keystone_workflow_index_certify(index, &v1) == KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_publish_certified(index, &v1) == KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_check_readiness(index, &v1, 2) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_certification_v2_t v2 = {0};
    v2.base = v1; v2.base.version = KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION;
    memset(v2.prefix_digest, 4, 32); memset(v2.qcf1_frame_hash, 5, 32);
    memset(v2.qor1_tip_hash, 6, 32);
    assert(keystone_workflow_index_materialized_digest_v2(index, 0,
        v2.materialized_digest) == KEYSTONE_WORKFLOW_OK);
    v2.origin_tip_index = v2.workflow_global_index = v2.replay_index = 2;
    assert(keystone_workflow_index_certify_v2(index, &v2,
        supplied_proof, &v2, 0) == KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_readiness_v2(index, &v2,
        2, supplied_proof, &v2) == KEYSTONE_WORKFLOW_STALE);
    uint8_t key[32], seal[32]; memset(key, 7, sizeof(key));
    assert(keystone_workflow_index_compute_seal(index, key, seal) == KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_save(index, "bin/qlp2-untrusted-must-not-exist") ==
        KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_save_authenticated(index,
        "bin/qlp2-untrusted-must-not-exist", key) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_t *already_certified = new_index(p + 24);
    keystone_workflow_certification_t empty_cert = v1;
    empty_cert.watermark = 0;
    assert(keystone_workflow_index_certify(already_certified, &empty_cert) ==
        KEYSTONE_WORKFLOW_OK);
    assert(project(already_certified, valid, length, 2) == KEYSTONE_WORKFLOW_STALE);
    assert(keystone_workflow_index_watermark(already_certified) == 0);
    keystone_workflow_index_destroy(already_certified);
    keystone_workflow_certification_v2_t no_proof = {0};
    assert(keystone_workflow_index_readiness_v2(index, &no_proof, 2, NULL, NULL) !=
           KEYSTONE_WORKFLOW_OK);
    keystone_workflow_query_t query = {0};
    query.workflow_type = 4; query.tenant = 7;
    query.owner_id.bytes[15] = 13;
    query.max_classification = 90; query.sci = 1;
    query.limit = 4; query.max_due_at = UINT64_MAX;
    keystone_workflow_entry_t entries[4];
    keystone_workflow_page_t page;
    /* First upsert then same-identity tombstone leaves no candidates. */
    assert(keystone_workflow_index_page(index, &query, entries, 4, &page) == KEYSTONE_WORKFLOW_OK);
    assert(page.count == 0);
    keystone_workflow_index_destroy(index);

    /* The same QIHSE first row projects an upsert; subsequent same-identity
     * update/delete and conflicting identity use the ordinary index logic. */
    unsigned char first[14001];
    const size_t first_prefix = 138 + 73 + 120;
    const size_t first_length = 8 + first_prefix + 82;
    memcpy(first, valid, 8 + first_prefix);
    set16(first + 6, (unsigned)first_prefix);
    set64(first + 8 + 48 + 16, 1);
    set16(first + 8 + 120 + 16, 1);
    memcpy(first + 8 + first_prefix, valid + 8 + prefix, 82);
    refresh_digest(first);
    index = new_index(p + 24);
    assert(project(index, first, first_length, 1) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_page(index, &query, entries, 4, &page) == KEYSTONE_WORKFLOW_OK);
    assert(page.count == 1 && entries[0].record_id.bytes[15] == 21 &&
           entries[0].due_at == UINT64_C(0x0102030405060708));
    keystone_workflow_index_destroy(index);

    /* Offline restart replays the complete prefix into a new process-local
     * index; mismatched nonce and legacy bodies leave it unchanged. */
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        keystone_workflow_index_t *replayed = new_index(p + 24);
        uint8_t stale_nonce[32];
        memcpy(stale_nonce, p + 104, sizeof(stale_nonce));
        stale_nonce[1] ^= 1;
        assert(keystone_workflow_qlp2_project(replayed, first, first_length,
            "workflow-offline", p + 24, 1, stale_nonce, 1, NULL, NULL) ==
            KEYSTONE_WORKFLOW_CORRUPT);
        assert(project(replayed, fixture, size, 3) == KEYSTONE_WORKFLOW_CORRUPT);
        assert(keystone_workflow_index_watermark(replayed) == 0);
        assert(project(replayed, first, first_length, 1) == KEYSTONE_WORKFLOW_OK);
        assert(keystone_workflow_index_page(replayed, &query, entries, 4, &page) ==
               KEYSTONE_WORKFLOW_OK);
        assert(page.count == 1 && entries[0].record_id.bytes[15] == 21);
        assert(keystone_workflow_index_readiness_v2(replayed, &no_proof,
            1, NULL, NULL) != KEYSTONE_WORKFLOW_OK);
        keystone_workflow_index_destroy(replayed);
        _exit(0);
    }
    int child_status = 0;
    assert(waitpid(child, &child_status, 0) == child &&
           WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

    memcpy(bad, valid, length);
    bad[8 + prefix + 82 + 2 + 6] = 1; /* second QWF1 is an update */
    bad[8 + prefix + 82 + 2 + 75] = 9;
    refresh_reference(bad, 138 + 193, 8 + prefix + 82 + 2, 2, 80);
    index = new_index(p + 24);
    assert(project(index, bad, length, 2) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_page(index, &query, entries, 4, &page) == KEYSTONE_WORKFLOW_OK);
    assert(page.count == 1 && entries[0].due_at == UINT64_C(0x0102030405060709));
    keystone_workflow_index_destroy(index);
    bad[8 + prefix + 82 + 2 + 47] ^= 1; /* identity changes at same ID */
    refresh_reference(bad, 138 + 193, 8 + prefix + 82 + 2, 2, 80);
    index = new_index(p + 24);
    assert(project(index, bad, length, 2) == KEYSTONE_WORKFLOW_CONFLICT);
    assert(keystone_workflow_index_watermark(index) == 0);
    assert(keystone_workflow_index_certify(index, &empty_cert) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(index);

    /* Typed COMMERCE (opaque QIHSE body) is not projected as WORKFLOW;
     * PRINCIPAL requires the external QIHSE QPR1 canonical decoder. */
    memcpy(bad, valid, length);
    refresh_reference(bad, 138 + 193, 8 + prefix + 82 + 2, 3, 80);
    index = new_index(p + 24);
    assert(project(index, bad, length, 2) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_page(index, &query, entries, 4, &page) == KEYSTONE_WORKFLOW_OK);
    assert(page.count == 1 && entries[0].record_id.bytes[15] == 21);
    keystone_workflow_index_destroy(index);
    refresh_reference(bad, 138 + 193, 8 + prefix + 82 + 2, 1, 80);
    index = new_index(p + 24);
    assert(project(index, bad, length, 2) == KEYSTONE_WORKFLOW_CORRUPT);
    assert(keystone_workflow_index_watermark(index) == 0);
    keystone_workflow_index_destroy(index);

    /* Config ADD/REMOVE rows are interleaved in the same global prefix;
     * this synthetic syntax vector is not QIHSE source authority. */
    unsigned char config[14001];
    size_t config_prefix = prefix + 2 * (73 + 16);
    size_t config_length = 8 + config_prefix + body + 4;
    memcpy(config, valid, 8 + prefix);
    memset(config + 8 + prefix, 0, config_prefix - prefix);
    for (unsigned row = 0; row < 2; ++row) {
        unsigned char *r = config + 8 + prefix + row * 89;
        set64(r, 3 + row); set64(r + 8, 1); set64(r + 16, 3 + row);
        set64(r + 56, 1 + row); set64(r + 64, 16);
        r[72 + 15] = 9;
    }
    memcpy(config + 8 + config_prefix, valid + 8 + prefix, body);
    memset(config + 8 + config_prefix + body, 0, 4);
    set16(config + 6, (unsigned)config_prefix);
    set64(config + 8 + 48 + 16, 4);
    set16(config + 8 + 120 + 16, 4);
    refresh_digest(config);
    index = new_index(p + 24);
    assert(project(index, config, config_length, 4) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_watermark(index) == 4);
    keystone_workflow_index_destroy(index);
    /* QIHSE also accepts ADD UUID + role + little-endian weight + pad.
     * A unit-weight voter and nonzero pad are valid in its source codec. */
    unsigned char weighted[14001];
    size_t inserted = 8 + prefix + 88;
    memcpy(weighted, config, inserted);
    memcpy(weighted + inserted + 4, config + inserted, config_length - inserted);
    weighted[inserted] = 0; weighted[inserted + 1] = 1;
    weighted[inserted + 2] = 0; weighted[inserted + 3] = 7;
    set64(weighted + 8 + prefix + 64, 20);
    set16(weighted + 6, (unsigned)(config_prefix + 4));
    refresh_digest(weighted);
    index = new_index(p + 24);
    assert(project(index, weighted, config_length + 4, 4) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(index);
    weighted[inserted + 1] = 0; /* zero voting weight */
    refresh_digest(weighted);
    index = new_index(p + 24);
    assert(project(index, weighted, config_length + 4, 4) == KEYSTONE_WORKFLOW_CORRUPT);
    keystone_workflow_index_destroy(index);
    config[8 + prefix + 72 + 15] = 0; /* nil config UUID */
    refresh_digest(config);
    index = new_index(p + 24);
    assert(project(index, config, config_length, 4) == KEYSTONE_WORKFLOW_CORRUPT);
    keystone_workflow_index_destroy(index);

    #define DENY(mut, expected) do { \
        memcpy(bad, valid, length); mut; \
        index = new_index(p + 24); \
        assert(project(index, bad, length, 2) == expected); \
        assert(keystone_workflow_index_watermark(index) == 0); \
        keystone_workflow_index_destroy(index); \
    } while (0)
    DENY(bad[8 + 138 + 72] = 0, KEYSTONE_WORKFLOW_CORRUPT); /* kind */
    DENY(bad[8 + 138 + 72 + 120 + 1] ^= 1, KEYSTONE_WORKFLOW_CORRUPT); /* row digest */
    DENY(bad[8 + prefix + 2 + 7] = 1, KEYSTONE_WORKFLOW_CORRUPT); /* QWF1 reserved */
    DENY(bad[8 + prefix + 2 + 67] ^= 1, KEYSTONE_WORKFLOW_CORRUPT); /* valid QWF1, broken QBR1 hash */
    DENY(bad[8 + prefix + 2 + 8 + 7] = 3, KEYSTONE_WORKFLOW_CORRUPT); /* row index */
    DENY(bad[8 + prefix + 2 + 56 + 3] ^= 1, KEYSTONE_WORKFLOW_CORRUPT); /* class */
    DENY(bad[8 + prefix + 2 + 60 + 3] ^= 1, KEYSTONE_WORKFLOW_CORRUPT); /* SCI */
    DENY(set16(bad + 8 + 120 + 16, 1), KEYSTONE_WORKFLOW_CORRUPT); /* missing row */
    DENY(bad[8 + prefix + 2] = 'X', KEYSTONE_WORKFLOW_CORRUPT); /* legacy */
    #undef DENY
    index = new_index(p + 24);
    assert(project(index, valid, length - 1, 2) == KEYSTONE_WORKFLOW_CORRUPT);
    assert(project(index, valid, length, 3) == KEYSTONE_WORKFLOW_CORRUPT);
    assert(keystone_workflow_qlp2_project(index, valid, length,
        "workflow-offline", p + 24, 1, p + 104, 65, NULL, NULL) ==
        KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    assert(keystone_workflow_qlp2_project(index, valid, 14001,
        "workflow-offline", p + 24, 1, p + 104, 2, NULL, NULL) ==
        KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    assert(keystone_workflow_index_watermark(index) == 0);
    keystone_workflow_index_destroy(index);
    unsigned char wrong[32]; memset(wrong, 3, sizeof(wrong));
    index = new_index(wrong);
    assert(project(index, valid, length, 2) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(index);
    puts("PASS QIHSE QLP2 legacy denial, canonical QWF1 prefix, atomic candidate projection, negative bounds");
    return 0;
}
