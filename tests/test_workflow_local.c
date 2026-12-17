/* Synthetic proof callback: validates local fencing, not QKP enforcement. */
#define _POSIX_C_SOURCE 200809L
#include "keystone_workflow_local.h"
#include <assert.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static void be16(uint8_t *p, unsigned n) { p[0] = (uint8_t)(n >> 8); p[1] = (uint8_t)n; }
static void be32(uint8_t *p, uint32_t n) {
    for (unsigned i = 4; i; --i) { p[i-1] = (uint8_t)n; n >>= 8; }
}
static uint64_t read_be(const uint8_t *p, size_t len) {
    uint64_t n = 0;
    for (size_t i = 0; i < len; ++i) n = (n << 8) | p[i];
    return n;
}
static void be64(uint8_t *p, uint64_t n) {
    for (unsigned i = 8; i; --i) { p[i-1] = (uint8_t)n; n >>= 8; }
}
static void add64(EVP_MD_CTX *h, uint64_t v) {
    uint8_t b[8]; be64(b, v);
    assert(EVP_DigestUpdate(h, b, sizeof(b)) == 1);
}
static void reference(uint8_t *ref, const uint8_t *body, size_t body_len, uint8_t kind) {
    uint8_t header[72] = {0}, semantic[16] = {0};
    memcpy(header, "QTX1", 4); memcpy(header + 4, ref + 4, 60);
    be64(header + 64, 16 + body_len);
    memcpy(semantic, "QSE1", 4); semantic[4] = 1; semantic[5] = kind;
    be64(semantic + 8, body_len);
    be64(ref + 112, 88 + body_len);
    EVP_MD_CTX *h = EVP_MD_CTX_new(); assert(h);
    assert(EVP_DigestInit_ex(h, EVP_sha384(), NULL) == 1);
    assert(EVP_DigestUpdate(h, header, sizeof(header)) == 1);
    assert(EVP_DigestUpdate(h, semantic, sizeof(semantic)) == 1);
    assert(EVP_DigestUpdate(h, body, body_len) == 1);
    unsigned n = 0;
    assert(EVP_DigestFinal_ex(h, ref + 64, &n) == 1 && n == 48);
    EVP_MD_CTX_free(h);
}
static void prefix_digest(uint8_t *prefix, size_t group_len,
                          const char *group, size_t prefix_size, uint64_t tip) {
    EVP_MD_CTX *h = EVP_MD_CTX_new(); assert(h);
    assert(EVP_DigestInit_ex(h, EVP_sha256(), NULL) == 1);
    assert(EVP_DigestUpdate(h, "QIHSE-COMMITTED-PREFIX-v1", 25) == 1);
    add64(h, group_len);
    assert(EVP_DigestUpdate(h, group, group_len) == 1);
    assert(EVP_DigestUpdate(h, prefix + 8 + group_len, 32) == 1);
    add64(h, 1); add64(h, tip);
    size_t row_at = 122 + group_len;
    for (uint64_t i = 0; i < tip; ++i) {
        size_t payload = 0;
        for (unsigned j = 0; j < 8; ++j) payload = (payload << 8) | prefix[row_at + 64 + j];
        assert(row_at + 73 + payload <= prefix_size);
        assert(EVP_DigestUpdate(h, prefix + row_at, 72 + payload) == 1);
        row_at += 73 + payload;
    }
    assert(row_at == prefix_size);
    unsigned n = 0;
    assert(EVP_DigestFinal_ex(h, prefix + 56 + group_len, &n) == 1 && n == 32);
    EVP_MD_CTX_free(h);
}
static int canonical_qpr1(void *ctx, const uint8_t *body, size_t length,
                           const keystone_workflow_local_proof_t *p) {
    const keystone_workflow_local_config_t *c = ctx;
    return length == 48 && !memcmp(body, "QPR1", 4) &&
        !memcmp(body + 4, c->principal_id, 16) &&
        !memcmp(body + 4, p->principal_id, 16) &&
        body[20] == p->principal_status &&
        read_be(body + 21, 2) == p->principal_role &&
        read_be(body + 23, 2) == p->principal_classification &&
        read_be(body + 25, 2) == p->principal_sci &&
        read_be(body + 27, 4) == p->principal_tenant &&
        read_be(body + 31, 8) == p->principal_generation &&
        read_be(body + 39, 8) == p->principal_scope;
}
typedef struct {
    int unavailable, stale_nonce, denied, wrong_pin, tamper, legacy, oversize,
        stale_tip, changed_principal, changed_registry, missing_qpr1, bad_rows;
} fixture_t;
static int fixture(void *ctx, const keystone_workflow_local_config_t *c,
                   const uint8_t nonce[32], uint8_t frame[KEYSTONE_WORKFLOW_QLP2_MAX_BYTES],
                   size_t *length, keystone_workflow_local_proof_t *p) {
    fixture_t *f = ctx;
    if (f->unavailable) return -1;
    const size_t gl = strlen(c->group), prefix_size = 122 + gl + 193 * 3 + 89;
    const size_t total = 8 + prefix_size + 2 + 48 + 2 + 80 + 2 + 16 + 2;
    assert(*length >= total);
    memset(frame, 0, total);
    memcpy(frame, "QLP2\0\1", 6); be16(frame + 6, (unsigned)prefix_size);
    uint8_t *prefix = frame + 8;
    memcpy(prefix, "QLP1\0\1", 6); be16(prefix + 6, (unsigned)gl);
    memcpy(prefix + 8, c->group, gl);
    memcpy(prefix + 8 + gl, c->history, 32);
    be64(prefix + 40 + gl, c->epoch); be64(prefix + 48 + gl, c->tip);
    memcpy(prefix + 88 + gl, nonce, 32); be16(prefix + 120 + gl, (unsigned)c->tip);
    uint8_t group_hash[48]; assert(SHA384((const uint8_t *)c->group, gl, group_hash));
    size_t row_at = 122 + gl, side = 8 + prefix_size;
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t *row = prefix + row_at;
        size_t payload_len = i == 3 ? 16 : 120;
        be64(row, i + 1); be64(row + 8, 1); be64(row + 16, i + 1);
        be64(row + 24, i + 100);
        if (i < 3) { be64(row + 40, 90); be64(row + 48, 1); be64(row + 56, 0); }
        else be64(row + 56, 1); /* Canonical CONFIG entry, no body. */
        be64(row + 64, payload_len);
        uint8_t *payload = row + 72;
        size_t body_len = i == 0 ? 48 : i == 1 ? 80 : i == 2 ? 16 : 0;
        be16(frame + side, (unsigned)body_len);
        uint8_t *body = frame + side + 2;
        if (i < 3) {
            memcpy(payload, "QBR1", 4); memcpy(payload + 4, group_hash, 48);
            be64(payload + 52, i + 1); be16(payload + 60, 90); be16(payload + 62, 1);
            if (i == 0) {
                memcpy(body, "QPR1", 4); memcpy(body + 4, c->principal_id, 16);
                body[20] = 1;
                be16(body + 21, c->principal_role);
                be16(body + 23, c->principal_classification);
                be16(body + 25, c->principal_sci);
                be32(body + 27, c->principal_tenant);
                be64(body + 31, 1);
                be64(body + 39, c->principal_scope);
            } else if (i == 1) {
                memcpy(body, f->legacy ? "OLD!" : "QWF1", 4);
                be16(body + 4, 1); body[6] = 1; be64(body + 8, i + 1);
                body[31] = 9; body[47] = 7;
                body[51] = 4; body[55] = 7; body[59] = 90; body[63] = 1;
            } else memcpy(body, "commerce payload", 16);
            uint8_t kind = (uint8_t)(i == 0 ? 1 : i == 1 ? 2 : 3);
            payload[120] = kind;
            reference(payload, body, body_len, kind);
        } else memset(payload, 0x33, 16);
        row_at += 73 + payload_len;
        side += 2 + body_len;
    }
    assert(side == total && row_at == prefix_size);
    prefix_digest(prefix, gl, c->group, prefix_size, c->tip);
    memset(p, 0, sizeof(*p));
    p->version = KEYSTONE_WORKFLOW_LOCAL_VERSION;
    memcpy(p->history, c->history, 32);
    p->epoch = c->epoch; p->tip = c->tip;
    p->qpr1_applied_index = 1; p->registry_generation = f->changed_registry ? 2 : 1;
    p->principal_generation = f->changed_principal ? 2 : 1;
    p->principal_status = f->denied ? 2 : 1;
    p->principal_scope = c->principal_scope;
    p->principal_role = c->principal_role;
    p->principal_classification = c->principal_classification;
    p->principal_sci = c->principal_sci;
    p->principal_tenant = c->principal_tenant;
    memcpy(p->principal_id, c->principal_id, 16);
    assert(SHA256(frame + 8 + prefix_size + 2, 48, p->principal_body_digest));
    p->last_workflow_index = 2; p->projected_index = 4;
    memcpy(p->prefix_digest, prefix + 56 + gl, 32);
    memcpy(p->nonce, nonce, 32); p->nonce_evidence[0] = 1;
    memcpy(p->client_label, c->client_label, sizeof(p->client_label));
    memcpy(p->server_label, c->server_label, sizeof(p->server_label));
    memcpy(p->client_key_hash, c->client_key_hash, 32);
    memcpy(p->server_key_hash, c->server_key_hash, 32);
    p->client_uid = c->client_uid; p->server_uid = c->server_uid;
    keystone_workflow_index_t *index = keystone_workflow_index_create(0);
    assert(index && keystone_workflow_index_bind_history(index, c->history) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_event_t event = {0}; event.committed_seq = 2;
    event.entry.record_id.bytes[15] = 9; event.entry.owner_id.bytes[15] = 7;
    event.entry.workflow_type = 4; event.entry.tenant = 7;
    event.entry.classification = 90; event.entry.sci = 1;
    assert(keystone_workflow_index_ingest_batch(index, 0, 4, &event, 1) == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_materialized_digest_v2(index, 0, p->row_digest) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(index);
    if (f->wrong_pin) p->server_key_hash[0] ^= 1;
    if (f->stale_nonce) p->nonce[0] ^= 1;
    if (f->tamper) frame[8 + 122 + gl + 3 * 193 + 72] ^= 1;
    if (f->missing_qpr1) p->principal_body_digest[0] ^= 1;
    if (f->bad_rows) p->row_digest[0] ^= 1;
    if (f->stale_tip) p->tip++;
    *length = f->oversize ? KEYSTONE_WORKFLOW_QLP2_MAX_BYTES + 1 : total;
    return 0;
}
static void snapshot(const char *path, uint8_t out[256]) {
    FILE *in = fopen(path, "rb"); assert(in);
    assert(fread(out, 1, 256, in) == 256);
    assert(fclose(in) == 0);
}
int main(void) {
    char dir[] = "bin/kwfl-local-XXXXXX";
    assert(mkdtemp(dir));
    char path[128]; assert(snprintf(path, sizeof(path), "%s/certificate", dir) > 0);
    keystone_workflow_local_config_t c = {0};
    c.group = "local-fixture"; memset(c.history, 'H', 32);
    c.epoch = 1; c.tip = 4;
    memcpy(c.client_label, "local-client", 13);
    memcpy(c.server_label, "local-server", 13);
    memset(c.client_key_hash, 0x21, 32);
    memset(c.server_key_hash, 0x22, 32);
    c.client_uid = 1000; c.server_uid = 1001;
    c.principal_id[15] = 4; c.principal_scope = 0x10;
    c.principal_role = 0; c.principal_classification = 90;
    c.principal_sci = 1; c.principal_tenant = 7;
    c.checkpoint_path = path; memset(c.checkpoint_key, 0x52, 32);
    fixture_t f = {0};
    keystone_workflow_index_t *index = NULL;
    keystone_workflow_local_proof_t proof;
#define REPLAY() keystone_workflow_local_replay(&c, fixture, &f, canonical_qpr1, &c, &index, &proof)
    assert(keystone_workflow_local_replay(&c, NULL, &f, canonical_qpr1, &c,
        &index, &proof) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    assert(REPLAY() == KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_watermark(index) == 4);
    assert(keystone_workflow_index_is_sealed(index) == 0);
    assert(keystone_workflow_local_check(&c, fixture, &f, canonical_qpr1, &c,
        index, &proof) == KEYSTONE_WORKFLOW_OK);
    uint8_t saved_fixture[256], older_record[256];
    snapshot(path, saved_fixture);
    memcpy(older_record, saved_fixture, sizeof(older_record));
    be64(older_record + 16, 3); /* MAC-valid older tip must not pass inspection. */
    unsigned mac_len = 0;
    assert(HMAC(EVP_sha256(), c.checkpoint_key, 32, older_record, 224,
                older_record + 224, &mac_len) && mac_len == 32);
    FILE *older_file = fopen(path, "r+b"); assert(older_file);
    assert(fwrite(older_record, 1, sizeof(older_record), older_file) == sizeof(older_record) &&
           fflush(older_file) == 0 && fsync(fileno(older_file)) == 0 && fclose(older_file) == 0);
    assert(keystone_workflow_local_check(&c, fixture, &f, canonical_qpr1, &c,
        index, &proof) == KEYSTONE_WORKFLOW_STALE);
    snapshot(path, older_record);
    assert(read_be(older_record + 16, 8) == 3);
    older_file = fopen(path, "r+b"); assert(older_file);
    assert(fwrite(saved_fixture, 1, sizeof(saved_fixture), older_file) == sizeof(saved_fixture) &&
           fflush(older_file) == 0 && fsync(fileno(older_file)) == 0 && fclose(older_file) == 0);
    f.denied = 1;
    assert(keystone_workflow_local_check(&c, fixture, &f, canonical_qpr1, &c,
        index, &proof) != KEYSTONE_WORKFLOW_OK);
    f.denied = 0; f.stale_nonce = 1;
    assert(keystone_workflow_local_check(&c, fixture, &f, canonical_qpr1, &c,
        index, &proof) != KEYSTONE_WORKFLOW_OK);
    f.stale_nonce = 0;
    keystone_workflow_certification_t v1 = {0};
    v1.version = KEYSTONE_WORKFLOW_CERTIFICATION_VERSION;
    assert(keystone_workflow_index_certify(index, &v1) != KEYSTONE_WORKFLOW_OK);
    assert(keystone_workflow_index_save_authenticated(index, path, c.checkpoint_key) != KEYSTONE_WORKFLOW_OK);
    uint8_t before[256], after[256]; snapshot(path, before);
#define NEGATIVE(field) do { f.field = 1; assert(REPLAY() != KEYSTONE_WORKFLOW_OK); \
        assert(index == NULL && proof.version == 0); snapshot(path, after); assert(!memcmp(before, after, 256)); \
        f.field = 0; } while (0)
    keystone_workflow_index_destroy(index); index = NULL;
    NEGATIVE(unavailable); NEGATIVE(stale_nonce); NEGATIVE(denied);
    NEGATIVE(wrong_pin); NEGATIVE(tamper); NEGATIVE(legacy);
    NEGATIVE(oversize); NEGATIVE(stale_tip); NEGATIVE(changed_principal);
    NEGATIVE(changed_registry);
    NEGATIVE(missing_qpr1); NEGATIVE(bad_rows);
    assert(REPLAY() == KEYSTONE_WORKFLOW_OK); /* Fresh restart, same key. */
    keystone_workflow_index_destroy(index); index = NULL;
    snapshot(path, before);
    c.checkpoint_key[0] ^= 1;
    assert(REPLAY() != KEYSTONE_WORKFLOW_OK && index == NULL);
    snapshot(path, after); assert(!memcmp(before, after, 256));
    c.checkpoint_key[0] ^= 1;
    FILE *out = fopen(path, "r+b"); assert(out);
    assert(fseek(out, 140, SEEK_SET) == 0);
    assert(fputc(0, out) != EOF); assert(fclose(out) == 0);
    assert(REPLAY() != KEYSTONE_WORKFLOW_OK && index == NULL);
    /* Recovery must retain the exact rejected bytes before replacement. */
    char rejected[160];
    assert(snprintf(rejected, sizeof(rejected), "%s.rejected", path) > 0);
    snapshot(path, before);
    f.unavailable = 1;
    assert(keystone_workflow_local_recover_rejected(&c, fixture, &f,
        canonical_qpr1, &c, &index, &proof) != KEYSTONE_WORKFLOW_OK);
    assert(access(rejected, F_OK) != 0);
    f.unavailable = 0;
    assert(keystone_workflow_local_recover_rejected(&c, fixture, &f,
        canonical_qpr1, &c, &index, &proof) == KEYSTONE_WORKFLOW_OK);
    snapshot(rejected, after); assert(!memcmp(before, after, 256));
    assert(keystone_workflow_local_check(&c, fixture, &f, canonical_qpr1, &c,
        index, &proof) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(index); index = NULL;
    assert(keystone_workflow_local_recover_rejected(&c, fixture, &f,
        canonical_qpr1, &c, &index, &proof) != KEYSTONE_WORKFLOW_OK);
    assert(index == NULL);
    assert(unlink(rejected) == 0 && unlink(path) == 0 && rmdir(dir) == 0);
    puts("offline local certificate tests passed");
    return 0;
}
