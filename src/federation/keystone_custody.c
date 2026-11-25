/*
 * KEYSTONE Analysis Custody Manifest Library
 *
 * Copyright (c) 2025-2026 SWORDIntel Systems. All rights reserved.
 * SRSL-1.1 License (see the repository root).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "keystone_custody.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CUSTODY_MAX_JSON_FILE_BYTES 65536u
#define CUSTODY_CANONICAL_BUF_CAP 20480u

/* --- Portable SHA-256 (aligned with keystone_workflow_index.c) --- */

typedef struct {
    uint32_t state[8];
    uint64_t count;
    unsigned char buffer[64];
} custody_sha256_t;

static uint32_t custody_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void custody_sha256_transform(uint32_t state[8], const unsigned char data[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t W[64];
    for (int i = 0; i < 16; ++i) {
        W[i] = ((uint32_t)data[i * 4] << 24) |
               ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) |
               ((uint32_t)data[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = custody_rotr32(W[i - 15], 7u) ^ custody_rotr32(W[i - 15], 18u) ^ (W[i - 15] >> 3);
        uint32_t s1 = custody_rotr32(W[i - 2], 17u) ^ custody_rotr32(W[i - 2], 19u) ^ (W[i - 2] >> 10);
        W[i] = W[i - 16] + s0 + W[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = custody_rotr32(e, 6u) ^ custody_rotr32(e, 11u) ^ custody_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + S1 + ch + K[i] + W[i];
        uint32_t S0 = custody_rotr32(a, 2u) ^ custody_rotr32(a, 13u) ^ custody_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void custody_sha256_init(custody_sha256_t *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->count = 0;
}

static void custody_sha256_update(custody_sha256_t *ctx, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    size_t idx = (size_t)(ctx->count & 63u);
    ctx->count += len;
    while (len > 0) {
        size_t take = 64u - idx;
        if (take > len) take = len;
        memcpy(&ctx->buffer[idx], p, take);
        p += take;
        len -= take;
        idx += take;
        if (idx == 64u) {
            custody_sha256_transform(ctx->state, ctx->buffer);
            idx = 0;
        }
    }
}

static void custody_sha256_final(custody_sha256_t *ctx, unsigned char out[32]) {
    uint64_t total_bits = ctx->count * 8u;
    size_t idx = (size_t)(ctx->count & 63u);
    ctx->buffer[idx++] = 0x80u;
    if (idx > 56u) {
        memset(&ctx->buffer[idx], 0, 64u - idx);
        custody_sha256_transform(ctx->state, ctx->buffer);
        idx = 0;
    }
    memset(&ctx->buffer[idx], 0, 56u - idx);
    for (int i = 0; i < 8; ++i) {
        ctx->buffer[56 + i] = (unsigned char)(total_bits >> ((7 - i) * 8));
    }
    custody_sha256_transform(ctx->state, ctx->buffer);
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(ctx->state[i]);
    }
}

static void custody_digest_to_hex(const unsigned char digest[32], char out_hex[65]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; ++i) {
        out_hex[i * 2u]     = hex[(digest[i] >> 4) & 0x0Fu];
        out_hex[i * 2u + 1] = hex[digest[i] & 0x0Fu];
    }
    out_hex[64] = '\0';
}

int keystone_custody_sha256_bytes(const void *data, size_t len, char out_hex[65]) {
    if (!out_hex || (!data && len > 0)) return -1;
    custody_sha256_t ctx;
    unsigned char digest[32];
    custody_sha256_init(&ctx);
    if (len > 0) {
        custody_sha256_update(&ctx, data, len);
    }
    custody_sha256_final(&ctx, digest);
    custody_digest_to_hex(digest, out_hex);
    return 0;
}

int keystone_custody_sha256_file(const char *path, char out_hex[65]) {
    if (!path || path[0] == '\0' || !out_hex) return -1;

    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    struct stat st;
    if (fstat(fileno(f), &st) != 0 || S_ISDIR(st.st_mode)) {
        fclose(f);
        return -1;
    }

    custody_sha256_t ctx;
    custody_sha256_init(&ctx);
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1u, sizeof(buf), f)) > 0) {
        custody_sha256_update(&ctx, buf, n);
    }
    int err = ferror(f);
    if (fclose(f) != 0) err = 1;
    if (err) return -1;

    unsigned char digest[32];
    custody_sha256_final(&ctx, digest);
    custody_digest_to_hex(digest, out_hex);
    return 0;
}

/* --- Validation helpers --- */

static int custody_bounded_strlen(const char *s, size_t cap, size_t *out_len) {
    if (!s || cap == 0) return -1;
    size_t n = strnlen(s, cap);
    if (n >= cap) return -1;
    if (out_len) *out_len = n;
    return 0;
}

static int custody_copy_bounded(char *dst, size_t dst_cap, const char *src, int allow_empty) {
    if (!dst || !src || dst_cap == 0) return -1;
    size_t len = strlen(src);
    if (!allow_empty && len == 0) return -1;
    if (len >= dst_cap) return -1;
    memcpy(dst, src, len + 1u);
    return 0;
}

static int custody_is_hex64(const char *s, size_t cap) {
    size_t len = 0;
    if (custody_bounded_strlen(s, cap, &len) != 0) return 0;
    if (len != KEYSTONE_CUSTODY_SHA256_HEX_LEN) return 0;
    for (size_t i = 0; i < KEYSTONE_CUSTODY_SHA256_HEX_LEN; ++i) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return 0;
    }
    return 1;
}

static int custody_is_optional_hex64(const char *s, size_t cap) {
    size_t len = 0;
    if (custody_bounded_strlen(s, cap, &len) != 0) return 0;
    if (len == 0) return 1;
    return custody_is_hex64(s, cap);
}

static int custody_ct_equal64(const char *a, const char *b) {
    unsigned char diff = 0;
    for (size_t i = 0; i < KEYSTONE_CUSTODY_SHA256_HEX_LEN; ++i) {
        diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    }
    return diff == 0;
}

static int custody_validate_tool(const keystone_custody_tool_t *t) {
    if (!t) return -1;
    size_t name_len = 0;
    if (custody_bounded_strlen(t->name, sizeof(t->name), &name_len) != 0 || name_len == 0) return -1;
    if (custody_bounded_strlen(t->commit, sizeof(t->commit), NULL) != 0) return -1;
    if (custody_bounded_strlen(t->version, sizeof(t->version), NULL) != 0) return -1;
    if (!custody_is_optional_hex64(t->binary_sha256, sizeof(t->binary_sha256))) return -1;
    if (t->dirty != -1 && t->dirty != 0 && t->dirty != 1) return -1;
    return 0;
}

static int custody_validate_fields(const keystone_custody_record_t *rec, int require_record_hash) {
    if (!rec) return -1;
    if (custody_bounded_strlen(rec->schema, sizeof(rec->schema), NULL) != 0) return -1;
    if (strcmp(rec->schema, KEYSTONE_CUSTODY_SCHEMA) != 0) return -1;

    if (!custody_is_hex64(rec->binary_sha256, sizeof(rec->binary_sha256))) return -1;
    if (!custody_is_optional_hex64(rec->envelope_sha256, sizeof(rec->envelope_sha256))) return -1;
    if (!custody_is_hex64(rec->output_sha256, sizeof(rec->output_sha256))) return -1;

    size_t len = 0;
    if (custody_bounded_strlen(rec->run_id, sizeof(rec->run_id), &len) != 0 || len == 0) return -1;
    if (custody_bounded_strlen(rec->authorizing_session, sizeof(rec->authorizing_session), &len) != 0 || len == 0) return -1;
    if (custody_bounded_strlen(rec->verdict, sizeof(rec->verdict), &len) != 0 || len == 0) return -1;
    if (custody_bounded_strlen(rec->created_at_utc, sizeof(rec->created_at_utc), &len) != 0 || len == 0) return -1;

    if (require_record_hash) {
        if (!custody_is_hex64(rec->record_sha256, sizeof(rec->record_sha256))) return -1;
    }

    if (rec->tool_count > KEYSTONE_CUSTODY_MAX_TOOLS) return -1;
    for (size_t i = 0; i < rec->tool_count; ++i) {
        if (custody_validate_tool(&rec->tools[i]) != 0) return -1;
    }
    return 0;
}

/* --- Canonical JSON serializer --- */

typedef struct {
    char *buf;
    size_t cap;
    size_t pos;
    int overflow;
} custody_writer_t;

static void cw_put_char(custody_writer_t *w, char c) {
    if (w->overflow) return;
    if (w->pos + 1u >= w->cap) {
        w->overflow = 1;
        return;
    }
    w->buf[w->pos++] = c;
}

static void cw_put_raw(custody_writer_t *w, const char *s, size_t len) {
    if (w->overflow) return;
    if (len >= w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (len > 0) {
        memcpy(w->buf + w->pos, s, len);
        w->pos += len;
    }
}

static void cw_put_literal(custody_writer_t *w, const char *s) {
    cw_put_raw(w, s, strlen(s));
}

static void cw_put_json_str(custody_writer_t *w, const char *s) {
    static const char hex[] = "0123456789abcdef";
    cw_put_char(w, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        unsigned char c = *p;
        switch (c) {
            case '"':  cw_put_raw(w, "\\\"", 2u); break;
            case '\\': cw_put_raw(w, "\\\\", 2u); break;
            case '\b': cw_put_raw(w, "\\b", 2u); break;
            case '\f': cw_put_raw(w, "\\f", 2u); break;
            case '\n': cw_put_raw(w, "\\n", 2u); break;
            case '\r': cw_put_raw(w, "\\r", 2u); break;
            case '\t': cw_put_raw(w, "\\t", 2u); break;
            default:
                if (c < 0x20u) {
                    char esc[6] = {
                        '\\', 'u', '0', '0',
                        hex[(c >> 4) & 0x0Fu],
                        hex[c & 0x0Fu]
                    };
                    cw_put_raw(w, esc, 6u);
                } else {
                    cw_put_char(w, (char)c);
                }
                break;
        }
    }
    cw_put_char(w, '"');
}

static void cw_put_int(custody_writer_t *w, int v) {
    char num[32];
    int n = snprintf(num, sizeof(num), "%d", v);
    if (n < 0 || (size_t)n >= sizeof(num)) {
        w->overflow = 1;
        return;
    }
    cw_put_raw(w, num, (size_t)n);
}

static void cw_put_kv_str(custody_writer_t *w, const char *key, const char *val, int comma) {
    if (comma) cw_put_char(w, ',');
    cw_put_json_str(w, key);
    cw_put_char(w, ':');
    cw_put_json_str(w, val);
}

/*
 * Canonical key order (RFC 8785 / lexicographical):
 * Top-level: authorizing_session, binary_sha256, created_at_utc,
 *            envelope_sha256, output_sha256, [record_sha256], run_id,
 *            schema, tools, verdict.
 * Tool item: binary_sha256, commit, dirty, name, version.
 */
static int custody_serialize_json(
    const keystone_custody_record_t *rec,
    int include_record_sha256,
    char *out_buf,
    size_t cap,
    size_t *out_len
) {
    if (!rec || !out_buf || cap == 0) return -1;

    custody_writer_t w;
    w.buf = out_buf;
    w.cap = cap;
    w.pos = 0;
    w.overflow = 0;

    cw_put_char(&w, '{');
    cw_put_kv_str(&w, "authorizing_session", rec->authorizing_session, 0);
    cw_put_kv_str(&w, "binary_sha256", rec->binary_sha256, 1);
    cw_put_kv_str(&w, "created_at_utc", rec->created_at_utc, 1);
    cw_put_kv_str(&w, "envelope_sha256", rec->envelope_sha256, 1);
    cw_put_kv_str(&w, "output_sha256", rec->output_sha256, 1);
    if (include_record_sha256) {
        cw_put_kv_str(&w, "record_sha256", rec->record_sha256, 1);
    }
    cw_put_kv_str(&w, "run_id", rec->run_id, 1);
    cw_put_kv_str(&w, "schema", rec->schema, 1);

    cw_put_literal(&w, ",\"tools\":[");
    for (size_t i = 0; i < rec->tool_count; ++i) {
        const keystone_custody_tool_t *t = &rec->tools[i];
        if (i > 0) cw_put_char(&w, ',');
        cw_put_char(&w, '{');
        cw_put_kv_str(&w, "binary_sha256", t->binary_sha256, 0);
        cw_put_kv_str(&w, "commit", t->commit, 1);
        cw_put_literal(&w, ",\"dirty\":");
        cw_put_int(&w, t->dirty);
        cw_put_kv_str(&w, "name", t->name, 1);
        cw_put_kv_str(&w, "version", t->version, 1);
        cw_put_char(&w, '}');
    }
    cw_put_char(&w, ']');

    cw_put_kv_str(&w, "verdict", rec->verdict, 1);
    cw_put_char(&w, '}');

    if (w.overflow) {
        out_buf[0] = '\0';
        return -1;
    }
    out_buf[w.pos] = '\0';
    if (out_len) *out_len = w.pos;
    return 0;
}

static int custody_compute_record_sha256(const keystone_custody_record_t *rec, char out_hex[65]) {
    char canonical[CUSTODY_CANONICAL_BUF_CAP];
    size_t len = 0;
    if (custody_serialize_json(rec, 0, canonical, sizeof(canonical), &len) != 0) {
        return -1;
    }
    return keystone_custody_sha256_bytes(canonical, len, out_hex);
}

static int custody_verify_record_integrity(const keystone_custody_record_t *rec) {
    if (custody_validate_fields(rec, 1) != 0) return -1;
    char computed[65];
    if (custody_compute_record_sha256(rec, computed) != 0) return -1;
    if (!custody_ct_equal64(computed, rec->record_sha256)) return -1;
    return 0;
}

/* --- Public API: build & serialize --- */

int keystone_custody_build(
    keystone_custody_record_t *rec,
    const char *binary_path,
    const char *envelope_path_opt,
    const char *output_path,
    const char *run_id,
    const char *authorizing_session,
    const char *verdict,
    const keystone_custody_tool_t *tools,
    size_t tool_count
) {
    if (!rec) return -1;
    if (!binary_path || !output_path || !run_id || !authorizing_session || !verdict) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }
    if (tool_count > KEYSTONE_CUSTODY_MAX_TOOLS || (tool_count > 0 && !tools)) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    keystone_custody_record_t tmp;
    memset(&tmp, 0, sizeof(tmp));

    if (custody_copy_bounded(tmp.schema, sizeof(tmp.schema), KEYSTONE_CUSTODY_SCHEMA, 0) != 0 ||
        custody_copy_bounded(tmp.run_id, sizeof(tmp.run_id), run_id, 0) != 0 ||
        custody_copy_bounded(tmp.authorizing_session, sizeof(tmp.authorizing_session), authorizing_session, 0) != 0 ||
        custody_copy_bounded(tmp.verdict, sizeof(tmp.verdict), verdict, 0) != 0) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    if (keystone_custody_sha256_file(binary_path, tmp.binary_sha256) != 0) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    if (envelope_path_opt && envelope_path_opt[0] != '\0') {
        if (keystone_custody_sha256_file(envelope_path_opt, tmp.envelope_sha256) != 0) {
            memset(rec, 0, sizeof(*rec));
            return -1;
        }
    } else {
        tmp.envelope_sha256[0] = '\0';
    }

    if (keystone_custody_sha256_file(output_path, tmp.output_sha256) != 0) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    time_t now = time(NULL);
    struct tm tm_utc;
    if (now == (time_t)-1 || gmtime_r(&now, &tm_utc) == NULL) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }
    if (strftime(tmp.created_at_utc, sizeof(tmp.created_at_utc), "%Y-%m-%dT%H:%M:%SZ", &tm_utc) == 0) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    tmp.tool_count = tool_count;
    for (size_t i = 0; i < tool_count; ++i) {
        if (custody_validate_tool(&tools[i]) != 0) {
            memset(rec, 0, sizeof(*rec));
            return -1;
        }
        tmp.tools[i] = tools[i];
    }

    if (custody_validate_fields(&tmp, 0) != 0 ||
        custody_compute_record_sha256(&tmp, tmp.record_sha256) != 0) {
        memset(rec, 0, sizeof(*rec));
        return -1;
    }

    *rec = tmp;
    return 0;
}

int keystone_custody_to_json(
    const keystone_custody_record_t *rec,
    char *out_buf,
    size_t cap,
    size_t *out_len
) {
    if (custody_validate_fields(rec, 1) != 0) return -1;
    return custody_serialize_json(rec, 1, out_buf, cap, out_len);
}

/* --- Atomic save (matching keystone_manifest.c) --- */

static int custody_fsync_parent(const char *path) {
    char parent[4096];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(parent)) return -1;
    memcpy(parent, path, len + 1u);
    char *slash = strrchr(parent, '/');
    if (!slash) {
        strcpy(parent, ".");
    } else if (slash == parent) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    int fd = open(parent, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    int saved_errno = errno;
    if (close(fd) != 0) rc = -1;
    errno = saved_errno;
    return rc;
}

int keystone_custody_save(const keystone_custody_record_t *rec, const char *filepath) {
    if (!rec || !filepath || filepath[0] == '\0') return -1;
    if (custody_verify_record_integrity(rec) != 0) return -1;

    char json_buf[CUSTODY_CANONICAL_BUF_CAP];
    size_t json_len = 0;
    if (custody_serialize_json(rec, 1, json_buf, sizeof(json_buf), &json_len) != 0) {
        return -1;
    }

    char tmp_path[4096];
    int printed = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", filepath, (int)getpid());
    if (printed < 0 || (size_t)printed >= sizeof(tmp_path)) return -1;

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return -1;
    int ok = (fwrite(json_buf, 1u, json_len, f) == json_len);
    if (fflush(f) != 0) ok = 0;
    int fd = fileno(f);
    if (fd < 0 || fsync(fd) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, filepath) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (custody_fsync_parent(filepath) != 0) return -1;
    return 0;
}

/* --- Strict JSON parser for load --- */

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} custody_json_t;

static void cj_ws(custody_json_t *p) {
    while (p->pos < p->len) {
        uint8_t c = p->data[p->pos];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        p->pos++;
    }
}

static int cj_hex4(custody_json_t *p, uint32_t *out) {
    if (p->len - p->pos < 4u) return -1;
    uint32_t val = 0;
    for (size_t i = 0; i < 4u; ++i) {
        uint8_t c = p->data[p->pos++];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10u);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10u);
        else return -1;
        val = (val << 4) | d;
    }
    *out = val;
    return 0;
}

static int cj_put_utf8(char *out, size_t cap, size_t *used, uint32_t cp) {
    uint8_t enc[4];
    size_t n;
    if (cp == 0u || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return -1;
    if (cp <= 0x7Fu) {
        enc[0] = (uint8_t)cp;
        n = 1u;
    } else if (cp <= 0x7FFu) {
        enc[0] = (uint8_t)(0xC0u | (cp >> 6));
        enc[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 2u;
    } else if (cp <= 0xFFFFu) {
        enc[0] = (uint8_t)(0xE0u | (cp >> 12));
        enc[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        enc[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 3u;
    } else {
        enc[0] = (uint8_t)(0xF0u | (cp >> 18));
        enc[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        enc[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        enc[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 4u;
    }
    if (*used + n >= cap) return -1;
    memcpy(out + *used, enc, n);
    *used += n;
    return 0;
}

static int cj_read_string(custody_json_t *p, char *out, size_t cap) {
    cj_ws(p);
    if (p->pos >= p->len || p->data[p->pos++] != '"') return -1;
    size_t used = 0;
    while (p->pos < p->len) {
        uint8_t c = p->data[p->pos++];
        if (c == '"') {
            if (used >= cap) return -1;
            out[used] = '\0';
            return 0;
        }
        if (c < 0x20u) return -1;
        if (c == '\\') {
            if (p->pos >= p->len) return -1;
            uint8_t esc = p->data[p->pos++];
            uint32_t cp;
            switch (esc) {
                case '"':  cp = '"'; break;
                case '\\': cp = '\\'; break;
                case '/':  cp = '/'; break;
                case 'b':  cp = '\b'; break;
                case 'f':  cp = '\f'; break;
                case 'n':  cp = '\n'; break;
                case 'r':  cp = '\r'; break;
                case 't':  cp = '\t'; break;
                case 'u':
                    if (cj_hex4(p, &cp) != 0) return -1;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (p->len - p->pos < 2u ||
                            p->data[p->pos] != '\\' ||
                            p->data[p->pos + 1u] != 'u') {
                            return -1;
                        }
                        p->pos += 2u;
                        uint32_t low = 0;
                        if (cj_hex4(p, &low) != 0 || low < 0xDC00u || low > 0xDFFFu) {
                            return -1;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        return -1;
                    }
                    break;
                default:
                    return -1;
            }
            if (cj_put_utf8(out, cap, &used, cp) != 0) return -1;
        } else {
            if (used + 1u >= cap) return -1;
            out[used++] = (char)c;
        }
    }
    return -1;
}

static int cj_read_int(custody_json_t *p, int *out_val) {
    cj_ws(p);
    if (p->pos >= p->len) return -1;
    int neg = 0;
    if (p->data[p->pos] == '-') {
        neg = 1;
        p->pos++;
        if (p->pos >= p->len) return -1;
    }
    uint8_t first = p->data[p->pos];
    if (first < '0' || first > '9') return -1;
    if (first == '0') {
        p->pos++;
        if (p->pos < p->len && p->data[p->pos] >= '0' && p->data[p->pos] <= '9') {
            return -1;
        }
        if (neg) return -1;
        if (p->pos < p->len && (p->data[p->pos] == '.' || p->data[p->pos] == 'e' || p->data[p->pos] == 'E')) {
            return -1;
        }
        *out_val = 0;
        return 0;
    }
    int64_t acc = 0;
    while (p->pos < p->len && p->data[p->pos] >= '0' && p->data[p->pos] <= '9') {
        acc = acc * 10 + (int64_t)(p->data[p->pos] - '0');
        if (acc > 1000000) return -1;
        p->pos++;
    }
    if (p->pos < p->len && (p->data[p->pos] == '.' || p->data[p->pos] == 'e' || p->data[p->pos] == 'E')) {
        return -1;
    }
    int64_t signed_val = neg ? -acc : acc;
    if (signed_val < INT_MIN || signed_val > INT_MAX) return -1;
    *out_val = (int)signed_val;
    return 0;
}

static int cj_parse_tool(custody_json_t *p, keystone_custody_tool_t *tool) {
    memset(tool, 0, sizeof(*tool));
    cj_ws(p);
    if (p->pos >= p->len || p->data[p->pos++] != '{') return -1;

    unsigned seen = 0;
    cj_ws(p);
    if (p->pos < p->len && p->data[p->pos] == '}') return -1;

    for (;;) {
        char key[32];
        if (cj_read_string(p, key, sizeof(key)) != 0) return -1;
        cj_ws(p);
        if (p->pos >= p->len || p->data[p->pos++] != ':') return -1;

        if (strcmp(key, "name") == 0) {
            if (seen & (1u << 0)) return -1;
            seen |= (1u << 0);
            if (cj_read_string(p, tool->name, sizeof(tool->name)) != 0) return -1;
        } else if (strcmp(key, "commit") == 0) {
            if (seen & (1u << 1)) return -1;
            seen |= (1u << 1);
            if (cj_read_string(p, tool->commit, sizeof(tool->commit)) != 0) return -1;
        } else if (strcmp(key, "version") == 0) {
            if (seen & (1u << 2)) return -1;
            seen |= (1u << 2);
            if (cj_read_string(p, tool->version, sizeof(tool->version)) != 0) return -1;
        } else if (strcmp(key, "binary_sha256") == 0) {
            if (seen & (1u << 3)) return -1;
            seen |= (1u << 3);
            if (cj_read_string(p, tool->binary_sha256, sizeof(tool->binary_sha256)) != 0) return -1;
        } else if (strcmp(key, "dirty") == 0) {
            if (seen & (1u << 4)) return -1;
            seen |= (1u << 4);
            if (cj_read_int(p, &tool->dirty) != 0) return -1;
        } else {
            return -1;
        }

        cj_ws(p);
        if (p->pos >= p->len) return -1;
        uint8_t sep = p->data[p->pos++];
        if (sep == '}') break;
        if (sep != ',') return -1;
    }

    if (seen != 0x1Fu) return -1;
    return custody_validate_tool(tool);
}

static int cj_parse_tools(custody_json_t *p, keystone_custody_record_t *rec) {
    cj_ws(p);
    if (p->pos >= p->len || p->data[p->pos++] != '[') return -1;
    cj_ws(p);
    if (p->pos < p->len && p->data[p->pos] == ']') {
        p->pos++;
        rec->tool_count = 0;
        return 0;
    }
    rec->tool_count = 0;
    for (;;) {
        if (rec->tool_count >= KEYSTONE_CUSTODY_MAX_TOOLS) return -1;
        if (cj_parse_tool(p, &rec->tools[rec->tool_count]) != 0) return -1;
        rec->tool_count++;
        cj_ws(p);
        if (p->pos >= p->len) return -1;
        uint8_t sep = p->data[p->pos++];
        if (sep == ']') break;
        if (sep != ',') return -1;
    }
    return 0;
}

static int cj_parse_record(const uint8_t *data, size_t len, keystone_custody_record_t *rec) {
    memset(rec, 0, sizeof(*rec));
    custody_json_t p = { data, len, 0 };

    cj_ws(&p);
    if (p.pos >= p.len || p.data[p.pos++] != '{') return -1;
    cj_ws(&p);
    if (p.pos < p.len && p.data[p.pos] == '}') return -1;

    unsigned seen = 0;
    for (;;) {
        char key[32];
        if (cj_read_string(&p, key, sizeof(key)) != 0) return -1;
        cj_ws(&p);
        if (p.pos >= p.len || p.data[p.pos++] != ':') return -1;

        if (strcmp(key, "schema") == 0) {
            if (seen & (1u << 0)) return -1;
            seen |= (1u << 0);
            if (cj_read_string(&p, rec->schema, sizeof(rec->schema)) != 0) return -1;
        } else if (strcmp(key, "binary_sha256") == 0) {
            if (seen & (1u << 1)) return -1;
            seen |= (1u << 1);
            if (cj_read_string(&p, rec->binary_sha256, sizeof(rec->binary_sha256)) != 0) return -1;
        } else if (strcmp(key, "envelope_sha256") == 0) {
            if (seen & (1u << 2)) return -1;
            seen |= (1u << 2);
            if (cj_read_string(&p, rec->envelope_sha256, sizeof(rec->envelope_sha256)) != 0) return -1;
        } else if (strcmp(key, "output_sha256") == 0) {
            if (seen & (1u << 3)) return -1;
            seen |= (1u << 3);
            if (cj_read_string(&p, rec->output_sha256, sizeof(rec->output_sha256)) != 0) return -1;
        } else if (strcmp(key, "run_id") == 0) {
            if (seen & (1u << 4)) return -1;
            seen |= (1u << 4);
            if (cj_read_string(&p, rec->run_id, sizeof(rec->run_id)) != 0) return -1;
        } else if (strcmp(key, "authorizing_session") == 0) {
            if (seen & (1u << 5)) return -1;
            seen |= (1u << 5);
            if (cj_read_string(&p, rec->authorizing_session, sizeof(rec->authorizing_session)) != 0) return -1;
        } else if (strcmp(key, "verdict") == 0) {
            if (seen & (1u << 6)) return -1;
            seen |= (1u << 6);
            if (cj_read_string(&p, rec->verdict, sizeof(rec->verdict)) != 0) return -1;
        } else if (strcmp(key, "created_at_utc") == 0) {
            if (seen & (1u << 7)) return -1;
            seen |= (1u << 7);
            if (cj_read_string(&p, rec->created_at_utc, sizeof(rec->created_at_utc)) != 0) return -1;
        } else if (strcmp(key, "record_sha256") == 0) {
            if (seen & (1u << 8)) return -1;
            seen |= (1u << 8);
            if (cj_read_string(&p, rec->record_sha256, sizeof(rec->record_sha256)) != 0) return -1;
        } else if (strcmp(key, "tools") == 0) {
            if (seen & (1u << 9)) return -1;
            seen |= (1u << 9);
            if (cj_parse_tools(&p, rec) != 0) return -1;
        } else {
            return -1;
        }

        cj_ws(&p);
        if (p.pos >= p.len) return -1;
        uint8_t sep = p.data[p.pos++];
        if (sep == '}') break;
        if (sep != ',') return -1;
    }

    if (seen != 0x3FFu) return -1;
    cj_ws(&p);
    if (p.pos != p.len) return -1;
    return custody_verify_record_integrity(rec);
}

int keystone_custody_load(const char *filepath, keystone_custody_record_t *out_rec) {
    if (out_rec) memset(out_rec, 0, sizeof(*out_rec));
    if (!filepath || filepath[0] == '\0' || !out_rec) return -1;

    FILE *f = fopen(filepath, "rb");
    if (!f) return -1;

    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > CUSTODY_MAX_JSON_FILE_BYTES) {
        fclose(f);
        return -1;
    }

    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        fclose(f);
        return -1;
    }

    size_t got = fread(buf, 1u, sz, f);
    int extra = fgetc(f);
    int err = ferror(f);
    if (fclose(f) != 0) err = 1;
    if (err || got != sz || extra != EOF) {
        free(buf);
        return -1;
    }

    keystone_custody_record_t parsed;
    int rc = cj_parse_record(buf, sz, &parsed);
    free(buf);
    if (rc != 0) {
        memset(out_rec, 0, sizeof(*out_rec));
        return -1;
    }

    *out_rec = parsed;
    return 0;
}

int keystone_custody_verify_files(
    const keystone_custody_record_t *rec,
    const char *binary_path,
    const char *envelope_path_opt,
    const char *output_path
) {
    if (!rec || !binary_path || binary_path[0] == '\0' || !output_path || output_path[0] == '\0') {
        return -1;
    }
    if (custody_verify_record_integrity(rec) != 0) return -1;

    char hex[65];
    if (keystone_custody_sha256_file(binary_path, hex) != 0 ||
        !custody_ct_equal64(hex, rec->binary_sha256)) {
        return -1;
    }

    if (rec->envelope_sha256[0] == '\0') {
        if (envelope_path_opt && envelope_path_opt[0] != '\0') return -1;
    } else {
        if (!envelope_path_opt || envelope_path_opt[0] == '\0') return -1;
        if (keystone_custody_sha256_file(envelope_path_opt, hex) != 0 ||
            !custody_ct_equal64(hex, rec->envelope_sha256)) {
            return -1;
        }
    }

    if (keystone_custody_sha256_file(output_path, hex) != 0 ||
        !custody_ct_equal64(hex, rec->output_sha256)) {
        return -1;
    }

    return 0;
}
