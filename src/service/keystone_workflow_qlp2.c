/* Offline QLP2/v1 syntax-only projection; never a source-proof provider. */
#include "keystone_workflow_qlp2.h"

#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <string.h>

#define PREFIX_FIXED 122u
#define ROW_FIXED 73u
#define REF_BYTES 120u

static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t be64(const uint8_t *p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}
static int nonzero(const uint8_t *p, size_t n) {
    uint8_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= p[i];
    return v != 0;
}
static int digest_add(EVP_MD_CTX *ctx, const void *data, size_t length) {
    return EVP_DigestUpdate(ctx, data, length) == 1;
}
static int digest_u64(EVP_MD_CTX *ctx, uint64_t n) {
    uint8_t bytes[8];
    for (unsigned i = 8; i; --i) { bytes[i - 1] = (uint8_t)n; n >>= 8; }
    return digest_add(ctx, bytes, sizeof(bytes));
}
static int qbr1_body_matches(const uint8_t *ref, uint8_t kind,
                             const uint8_t *body, size_t body_len,
                             const uint8_t group_hash[48]) {
    if (memcmp(ref + 4, group_hash, 48)) return 0;
    uint8_t header[72] = {0}, semantic[16] = {0}, digest[48];
    memcpy(header, "QTX1", 4);
    memcpy(header + 4, ref + 4, 60);
    uint64_t transaction_len = body_len + sizeof(semantic);
    for (unsigned i = 8; i; --i) {
        header[64 + i - 1] = (uint8_t)transaction_len;
        transaction_len >>= 8;
    }
    memcpy(semantic, "QSE1", 4);
    semantic[4] = 1;
    semantic[5] = kind;
    uint64_t n = body_len;
    for (unsigned i = 8; i; --i) { semantic[8 + i - 1] = (uint8_t)n; n >>= 8; }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return 0;
    unsigned digest_len = 0;
    int ok = EVP_DigestInit_ex(ctx, EVP_sha384(), NULL) == 1 &&
        digest_add(ctx, header, sizeof(header)) &&
        digest_add(ctx, semantic, sizeof(semantic)) &&
        digest_add(ctx, body, body_len) &&
        EVP_DigestFinal_ex(ctx, digest, &digest_len) == 1 &&
        digest_len == sizeof(digest) && !memcmp(digest, ref + 64, sizeof(digest));
    EVP_MD_CTX_free(ctx);
    return ok;
}
static int config_canonical(uint64_t type, const uint8_t *data, size_t size,
                            uint64_t classification, uint64_t sci) {
    if (classification || sci) return 0;
    if (type == 3 || type == 4) return size == 0;
    if (type != 1 && type != 2) return 0;
    if ((size != 16 && !(type == 1 && size == 20)) || !nonzero(data, 16))
        return 0;
    if (size == 20) {
        unsigned weight = (unsigned)data[17] | ((unsigned)data[18] << 8);
        if (data[16] > 2 || weight == 0 || weight > 1000)
            return 0;
    }
    return 1;
}

keystone_workflow_result_t keystone_workflow_qlp2_project(
    keystone_workflow_index_t *index, const uint8_t *frame, size_t length,
    const char *expected_group, const uint8_t expected_history[32],
    uint64_t expected_epoch, const uint8_t expected_nonce[32],
    uint64_t expected_tip, keystone_workflow_qlp2_principal_fn principal_decode,
    void *principal_context) {
    if (!index || !frame || !expected_group || !expected_history ||
        !expected_nonce || !expected_epoch || !expected_tip ||
        expected_tip > KEYSTONE_WORKFLOW_QLP2_MAX_ROWS ||
        length < 8 + PREFIX_FIXED + 1 ||
        length > KEYSTONE_WORKFLOW_QLP2_MAX_BYTES ||
        memcmp(frame, "QLP2", 4) || be16(frame + 4) != 1)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    size_t group_len = strnlen(expected_group, 64);
    if (!group_len || group_len > 63 || !nonzero(expected_history, 32) ||
        !nonzero(expected_nonce, 32)) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    for (size_t i = 0; i < group_len; ++i)
        if ((uint8_t)expected_group[i] < 0x20 || (uint8_t)expected_group[i] == 0x7f)
            return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    uint8_t group_hash[48];
    if (!SHA384((const unsigned char *)expected_group, group_len, group_hash))
        return KEYSTONE_WORKFLOW_CORRUPT;
    size_t prefix_len = be16(frame + 6);
    if (prefix_len < PREFIX_FIXED + group_len || prefix_len > length - 8)
        return KEYSTONE_WORKFLOW_CORRUPT;
    const uint8_t *prefix = frame + 8;
    if (memcmp(prefix, "QLP1", 4) || be16(prefix + 4) != 1 ||
        be16(prefix + 6) != group_len ||
        memcmp(prefix + 8, expected_group, group_len) ||
        memcmp(prefix + 8 + group_len, expected_history, 32) ||
        be64(prefix + 40 + group_len) != expected_epoch ||
        be64(prefix + 48 + group_len) != expected_tip ||
        memcmp(prefix + 88 + group_len, expected_nonce, 32) ||
        be16(prefix + 120 + group_len) != expected_tip)
        return KEYSTONE_WORKFLOW_CORRUPT;

    /* QIHSE-COMMITTED-PREFIX-v1 covers ordered row fields and references;
     * QBR1's SHA-384 binds each reconstructed QTX1/QSE1 body. Neither hash
     * proves freshness, authentic source custody or a current QIHSE tip. */
    static const char domain[] = "QIHSE-COMMITTED-PREFIX-v1";
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    if (!hash) return KEYSTONE_WORKFLOW_NO_MEMORY;
    int ok = EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1 &&
        digest_add(hash, domain, sizeof(domain) - 1) &&
        digest_u64(hash, group_len) && digest_add(hash, expected_group, group_len) &&
        digest_add(hash, expected_history, 32) &&
        digest_u64(hash, expected_epoch) && digest_u64(hash, expected_tip);
    size_t row_at = PREFIX_FIXED + group_len, body_at = 8 + prefix_len;
    uint64_t previous_generation = 0;
    keystone_workflow_event_t events[KEYSTONE_WORKFLOW_QLP2_MAX_ROWS] = {{0}};
    size_t event_count = 0;
    for (uint64_t i = 1; ok && i <= expected_tip; ++i) {
        if (row_at > prefix_len || prefix_len - row_at < ROW_FIXED ||
            body_at > length || length - body_at < 2) { ok = 0; break; }
        const uint8_t *row = prefix + row_at;
        uint64_t fields[9];
        for (unsigned j = 0; j < 9; ++j) fields[j] = be64(row + 8 * j);
        uint64_t payload_len = fields[8], type = fields[7];
        if (fields[0] != i || !fields[1] ||
            fields[2] <= previous_generation || fields[5] > UINT16_MAX ||
            fields[6] > UINT16_MAX || type > 4 ||
            payload_len > prefix_len - row_at - ROW_FIXED) { ok = 0; break; }
        previous_generation = fields[2];
        size_t row_size = ROW_FIXED + (size_t)payload_len;
        const uint8_t *payload = row + 72;
        uint8_t kind = row[row_size - 1];
        size_t body_len = be16(frame + body_at);
        body_at += 2;
        if (body_len > length - body_at) { ok = 0; break; }
        const uint8_t *body = frame + body_at;
        if (type == 0) {
            if (payload_len != REF_BYTES || memcmp(payload, "QBR1", 4) ||
                be64(payload + 52) != fields[2] ||
                be16(payload + 60) != fields[5] ||
                be16(payload + 62) != fields[6] ||
                be64(payload + 112) != body_len + 88u ||
                (kind != 1 && kind != 2 && kind != 3) || !body_len ||
                !qbr1_body_matches(payload, kind, body, body_len, group_hash)) {
                ok = 0; break;
            }
            if (kind == 2) {
                if (body_len != 80 || memcmp(body, "QWF1", 4) ||
                    be16(body + 4) != 1 || (body[6] != 1 && body[6] != 2) ||
                    body[7] || be32(body + 76) || be64(body + 8) != i ||
                    !nonzero(body + 16, 16) || !be32(body + 48) ||
                    be32(body + 56) != fields[5] ||
                    be32(body + 60) != fields[6]) { ok = 0; break; }
                keystone_workflow_event_t *event = &events[event_count++];
                event->committed_seq = i;
                memcpy(event->entry.record_id.bytes, body + 16, 16);
                memcpy(event->entry.owner_id.bytes, body + 32, 16);
                event->entry.workflow_type = be32(body + 48);
                event->entry.tenant = be32(body + 52);
                event->entry.classification = be32(body + 56);
                event->entry.sci = be32(body + 60);
                event->entry.flags = be32(body + 64);
                event->entry.due_at = be64(body + 68);
                event->tombstone = body[6] == 2;
            } else if (kind == 1) {
                if (!principal_decode || !principal_decode(principal_context, body, body_len))
                    { ok = 0; break; }
            } else if ((body_len >= 3 && !memcmp(body, "QPR", 3)) ||
                       (body_len >= 4 && !memcmp(body, "QSE1", 4))) {
                ok = 0; break;
            }
        } else if (kind || body_len ||
                   !config_canonical(type, payload, (size_t)payload_len,
                                     fields[5], fields[6])) { ok = 0; break; }
        ok = digest_add(hash, row, 72 + (size_t)payload_len);
        row_at += row_size;
        body_at += body_len;
    }
    uint8_t digest[32];
    unsigned digest_len = 0;
    ok = ok && row_at == prefix_len && body_at == length &&
        EVP_DigestFinal_ex(hash, digest, &digest_len) == 1 &&
        digest_len == sizeof(digest) &&
        memcmp(digest, prefix + 56 + group_len, sizeof(digest)) == 0;
    EVP_MD_CTX_free(hash);
    if (!ok) return KEYSTONE_WORKFLOW_CORRUPT;
    uint8_t bound_history[32];
    if (keystone_workflow_index_get_history_id(index, bound_history) != KEYSTONE_WORKFLOW_OK ||
        memcmp(bound_history, expected_history, sizeof(bound_history)))
        return KEYSTONE_WORKFLOW_STALE;
    /* Syntax-only rows must never be upgraded by the ordinary v1/v2 certify,
     * seal or checkpoint APIs. This in-process fence is not source proof. */
    keystone_workflow_result_t marked =
        keystone_workflow_index_mark_offline_untrusted(index);
    if (marked != KEYSTONE_WORKFLOW_OK) return marked;
    return keystone_workflow_index_ingest_batch(index, 0, expected_tip,
                                                 events, event_count);
}
