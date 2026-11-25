/*
 * KEYSTONE Analysis Custody Manifest Library
 *
 * Content-addressed evidence custody records binding analyzed binary,
 * optional security envelope, tool provenance, and output artifacts using
 * canonical JSON and SHA-256 verification.
 *
 * Copyright (c) 2025-2026 SWORDIntel Systems. All rights reserved.
 * SRSL-1.1 License (see the repository root).
 */

#ifndef KEYSTONE_CUSTODY_H
#define KEYSTONE_CUSTODY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEYSTONE_CUSTODY_SCHEMA "keystone.analysis.custody.v1"
#define KEYSTONE_CUSTODY_SHA256_HEX_LEN 64
#define KEYSTONE_CUSTODY_MAX_TOOLS 8

typedef struct {
    char name[32];
    char commit[64];
    char version[64];
    char binary_sha256[65];
    int dirty; /* 0 = clean, 1 = dirty, -1 = unknown */
} keystone_custody_tool_t;

typedef struct {
    char schema[48];
    char binary_sha256[65];
    char envelope_sha256[65]; /* empty if none */
    char output_sha256[65];
    char run_id[128];
    char authorizing_session[128];
    char verdict[64];
    char created_at_utc[40];
    char record_sha256[65]; /* SHA-256 of canonical JSON payload */
    size_t tool_count;
    keystone_custody_tool_t tools[KEYSTONE_CUSTODY_MAX_TOOLS];
} keystone_custody_record_t;

/* Compute lowercase hex SHA-256 of a file using streaming reads.
 * Returns 0 on success, -1 on error. */
int keystone_custody_sha256_file(const char *path, char out_hex[65]);

/* Compute lowercase hex SHA-256 of an in-memory buffer.
 * Returns 0 on success, -1 on error. */
int keystone_custody_sha256_bytes(const void *data, size_t len, char out_hex[65]);

/* Build a custody record by hashing input/output artifacts and sealing
 * canonical JSON into record_sha256. envelope_path_opt may be NULL or "".
 * Returns 0 on success, -1 on error. */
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
);

/* Serialize a custody record to JSON. Sets *out_len (excluding NUL) if non-NULL.
 * Returns 0 on success, -1 if arguments are invalid or cap is too small. */
int keystone_custody_to_json(
    const keystone_custody_record_t *rec,
    char *out_buf,
    size_t cap,
    size_t *out_len
);

/* Atomically write a verified custody record JSON file (tmp + fsync + rename).
 * Returns 0 on success, -1 on error. */
int keystone_custody_save(const keystone_custody_record_t *rec, const char *filepath);

/* Load and verify a custody record JSON file (strict schema + record_sha256).
 * Returns 0 on success, -1 on parse or verification failure. */
int keystone_custody_load(const char *filepath, keystone_custody_record_t *out_rec);

/* Fail-closed verification of record_sha256 and all referenced file SHA-256s.
 * Returns 0 when record and files match, -1 on any mismatch or error. */
int keystone_custody_verify_files(
    const keystone_custody_record_t *rec,
    const char *binary_path,
    const char *envelope_path_opt,
    const char *output_path
);

#ifdef __cplusplus
}
#endif

#endif /* KEYSTONE_CUSTODY_H */
