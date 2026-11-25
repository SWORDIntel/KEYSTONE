/*
 * KEYSTONE Analysis Custody Manifest Tests
 *
 * Copyright (c) 2025-2026 SWORDIntel Systems. All rights reserved.
 * SRSL-1.1 License.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../include/keystone_custody.h"
#include "test_macros.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void make_temp_dir(char *out_dir, size_t cap) {
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0') {
        base = ".";
    }
    int n = snprintf(out_dir, cap, "%s/ks_custody_test_XXXXXX", base);
    TEST_ASSERT(n > 0 && (size_t)n < cap);
    TEST_ASSERT(mkdtemp(out_dir) != NULL);
}

static void write_file_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    TEST_ASSERT(f != NULL);
    if (len > 0) {
        TEST_ASSERT(fwrite(data, 1u, len, f) == len);
    }
    TEST_ASSERT(fclose(f) == 0);
}

static void read_file_text(const char *path, char *out_buf, size_t cap, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    TEST_ASSERT(f != NULL);
    size_t n = fread(out_buf, 1u, cap - 1u, f);
    TEST_ASSERT(!ferror(f));
    TEST_ASSERT(fclose(f) == 0);
    out_buf[n] = '\0';
    if (out_len) *out_len = n;
}

static void test_sha256_vectors_and_streaming(void) {
    printf("[*] Testing portable SHA-256 vectors and streaming file hashing...\n");

    char hex[65];
    TEST_ASSERT(keystone_custody_sha256_bytes("", 0, hex) == 0);
    TEST_ASSERT(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    TEST_ASSERT(keystone_custody_sha256_bytes("abc", 3, hex) == 0);
    TEST_ASSERT(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    TEST_ASSERT(keystone_custody_sha256_bytes(NULL, 1, hex) == -1);
    TEST_ASSERT(keystone_custody_sha256_bytes("x", 1, NULL) == -1);

    char dir[256];
    make_temp_dir(dir, sizeof(dir));

    char big_path[320];
    snprintf(big_path, sizeof(big_path), "%s/stream.bin", dir);

    /* 70000 bytes exceeds the 64 KiB streaming chunk size */
    size_t big_len = 70000u;
    unsigned char *big_buf = (unsigned char *)malloc(big_len);
    TEST_ASSERT(big_buf != NULL);
    for (size_t i = 0; i < big_len; ++i) {
        big_buf[i] = (unsigned char)((i * 37u + 13u) & 0xFFu);
    }
    write_file_bytes(big_path, big_buf, big_len);

    char mem_hex[65];
    char file_hex[65];
    TEST_ASSERT(keystone_custody_sha256_bytes(big_buf, big_len, mem_hex) == 0);
    TEST_ASSERT(keystone_custody_sha256_file(big_path, file_hex) == 0);
    TEST_ASSERT(strcmp(mem_hex, file_hex) == 0);

    /* Directory and nonexistent path must fail */
    TEST_ASSERT(keystone_custody_sha256_file(dir, file_hex) == -1);
    TEST_ASSERT(keystone_custody_sha256_file(NULL, file_hex) == -1);
    TEST_ASSERT(keystone_custody_sha256_file("", file_hex) == -1);

    free(big_buf);
    unlink(big_path);
    rmdir(dir);
    printf("    [+] Portable SHA-256 vectors and streaming verified.\n");
}

static void test_build_save_load_verify_roundtrip(void) {
    printf("[*] Testing custody build, JSON serialize/save/load, and file verification...\n");

    char dir[256];
    make_temp_dir(dir, sizeof(dir));

    char bin_path[320], env_path[320], out_path[320], json_path[320];
    snprintf(bin_path, sizeof(bin_path), "%s/sample.bin", dir);
    snprintf(env_path, sizeof(env_path), "%s/envelope.qkp", dir);
    snprintf(out_path, sizeof(out_path), "%s/analysis.out", dir);
    snprintf(json_path, sizeof(json_path), "%s/custody.json", dir);

    const char bin_data[] = "\x7f""ELF-mock-binary-payload-v1";
    const char env_data[] = "{\"clearance\":\"OPS\",\"epoch\":42}";
    const char out_data[] = "{\"findings\":[\"none\"],\"score\":0}";

    write_file_bytes(bin_path, bin_data, sizeof(bin_data) - 1u);
    write_file_bytes(env_path, env_data, sizeof(env_data) - 1u);
    write_file_bytes(out_path, out_data, sizeof(out_data) - 1u);

    keystone_custody_tool_t tools[3];
    memset(tools, 0, sizeof(tools));

    snprintf(tools[0].name, sizeof(tools[0].name), "METHRA");
    snprintf(tools[0].commit, sizeof(tools[0].commit), "abc1234def5678");
    snprintf(tools[0].version, sizeof(tools[0].version), "1.4.2");
    TEST_ASSERT(keystone_custody_sha256_bytes("methra-bin", 10, tools[0].binary_sha256) == 0);
    tools[0].dirty = 0;

    snprintf(tools[1].name, sizeof(tools[1].name), "VEXEL");
    snprintf(tools[1].commit, sizeof(tools[1].commit), "deadbeefcafebabe");
    snprintf(tools[1].version, sizeof(tools[1].version), "2.0.0-\"rc1\"\\test");
    tools[1].binary_sha256[0] = '\0';
    tools[1].dirty = 1;

    snprintf(tools[2].name, sizeof(tools[2].name), "radare3");
    snprintf(tools[2].commit, sizeof(tools[2].commit), "unknown");
    snprintf(tools[2].version, sizeof(tools[2].version), "5.9.0\tdev");
    tools[2].dirty = -1;

    keystone_custody_record_t rec;
    TEST_ASSERT(keystone_custody_build(
        &rec,
        bin_path,
        env_path,
        out_path,
        "run-2026-0001",
        "sess-auth-991",
        "benign",
        tools,
        3
    ) == 0);

    TEST_ASSERT(strcmp(rec.schema, KEYSTONE_CUSTODY_SCHEMA) == 0);
    TEST_ASSERT(strlen(rec.binary_sha256) == KEYSTONE_CUSTODY_SHA256_HEX_LEN);
    TEST_ASSERT(strlen(rec.envelope_sha256) == KEYSTONE_CUSTODY_SHA256_HEX_LEN);
    TEST_ASSERT(strlen(rec.output_sha256) == KEYSTONE_CUSTODY_SHA256_HEX_LEN);
    TEST_ASSERT(strlen(rec.record_sha256) == KEYSTONE_CUSTODY_SHA256_HEX_LEN);
    TEST_ASSERT(rec.created_at_utc[0] != '\0');
    TEST_ASSERT(rec.tool_count == 3);

    /* Serialization buffer boundary */
    char tiny[16];
    size_t json_len = 0;
    TEST_ASSERT(keystone_custody_to_json(&rec, tiny, sizeof(tiny), &json_len) == -1);

    char json_buf[8192];
    TEST_ASSERT(keystone_custody_to_json(&rec, json_buf, sizeof(json_buf), &json_len) == 0);
    TEST_ASSERT(json_len == strlen(json_buf));
    TEST_ASSERT(strstr(json_buf, KEYSTONE_CUSTODY_SCHEMA) != NULL);
    TEST_ASSERT(strstr(json_buf, rec.record_sha256) != NULL);

    /* Atomic save & strict load */
    TEST_ASSERT(keystone_custody_save(&rec, json_path) == 0);

    keystone_custody_record_t loaded;
    TEST_ASSERT(keystone_custody_load(json_path, &loaded) == 0);
    TEST_ASSERT(strcmp(loaded.schema, rec.schema) == 0);
    TEST_ASSERT(strcmp(loaded.binary_sha256, rec.binary_sha256) == 0);
    TEST_ASSERT(strcmp(loaded.envelope_sha256, rec.envelope_sha256) == 0);
    TEST_ASSERT(strcmp(loaded.output_sha256, rec.output_sha256) == 0);
    TEST_ASSERT(strcmp(loaded.run_id, rec.run_id) == 0);
    TEST_ASSERT(strcmp(loaded.authorizing_session, rec.authorizing_session) == 0);
    TEST_ASSERT(strcmp(loaded.verdict, rec.verdict) == 0);
    TEST_ASSERT(strcmp(loaded.created_at_utc, rec.created_at_utc) == 0);
    TEST_ASSERT(strcmp(loaded.record_sha256, rec.record_sha256) == 0);
    TEST_ASSERT(loaded.tool_count == rec.tool_count);
    for (size_t i = 0; i < loaded.tool_count; ++i) {
        TEST_ASSERT(strcmp(loaded.tools[i].name, rec.tools[i].name) == 0);
        TEST_ASSERT(strcmp(loaded.tools[i].commit, rec.tools[i].commit) == 0);
        TEST_ASSERT(strcmp(loaded.tools[i].version, rec.tools[i].version) == 0);
        TEST_ASSERT(strcmp(loaded.tools[i].binary_sha256, rec.tools[i].binary_sha256) == 0);
        TEST_ASSERT(loaded.tools[i].dirty == rec.tools[i].dirty);
    }

    /* Full file verification passes; omitting required envelope fails closed */
    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, env_path, out_path) == 0);
    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, NULL, out_path) == -1);
    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, "", out_path) == -1);

    /* Pretty-printed JSON with reordered keys but identical canonical values still loads */
    char pretty_path[320];
    snprintf(pretty_path, sizeof(pretty_path), "%s/pretty.json", dir);
    {
        FILE *pf = fopen(pretty_path, "wb");
        TEST_ASSERT(pf != NULL);
        fprintf(pf,
            "{\n"
            "  \"verdict\": \"%s\",\n"
            "  \"schema\": \"%s\",\n"
            "  \"record_sha256\": \"%s\",\n"
            "  \"binary_sha256\": \"%s\",\n"
            "  \"envelope_sha256\": \"%s\",\n"
            "  \"output_sha256\": \"%s\",\n"
            "  \"run_id\": \"%s\",\n"
            "  \"authorizing_session\": \"%s\",\n"
            "  \"created_at_utc\": \"%s\",\n"
            "  \"tools\": [\n"
            "    {\"name\": \"METHRA\", \"commit\": \"abc1234def5678\", \"version\": \"1.4.2\", \"binary_sha256\": \"%s\", \"dirty\": 0},\n"
            "    {\"name\": \"VEXEL\", \"commit\": \"deadbeefcafebabe\", \"version\": \"2.0.0-\\\"rc1\\\"\\\\test\", \"binary_sha256\": \"\", \"dirty\": 1},\n"
            "    {\"name\": \"radare3\", \"commit\": \"unknown\", \"version\": \"5.9.0\\tdev\", \"binary_sha256\": \"\", \"dirty\": -1}\n"
            "  ]\n"
            "}\n",
            rec.verdict, rec.schema, rec.record_sha256, rec.binary_sha256,
            rec.envelope_sha256, rec.output_sha256, rec.run_id,
            rec.authorizing_session, rec.created_at_utc,
            tools[0].binary_sha256
        );
        TEST_ASSERT(fclose(pf) == 0);
    }
    keystone_custody_record_t pretty_loaded;
    TEST_ASSERT(keystone_custody_load(pretty_path, &pretty_loaded) == 0);
    TEST_ASSERT(keystone_custody_verify_files(&pretty_loaded, bin_path, env_path, out_path) == 0);

    unlink(pretty_path);
    unlink(json_path);
    unlink(out_path);
    unlink(env_path);
    unlink(bin_path);
    rmdir(dir);
    printf("    [+] Build, serialize, save/load, and verification passed.\n");
}

static void test_optional_null_envelope(void) {
    printf("[*] Testing optional NULL/empty envelope handling...\n");

    char dir[256];
    make_temp_dir(dir, sizeof(dir));

    char bin_path[320], extra_env[320], out_path[320], json_path[320];
    snprintf(bin_path, sizeof(bin_path), "%s/bin.dat", dir);
    snprintf(extra_env, sizeof(extra_env), "%s/extra.env", dir);
    snprintf(out_path, sizeof(out_path), "%s/out.dat", dir);
    snprintf(json_path, sizeof(json_path), "%s/custody_noenv.json", dir);

    write_file_bytes(bin_path, "binary-bytes", 12u);
    write_file_bytes(extra_env, "unexpected-env", 14u);
    write_file_bytes(out_path, "output-bytes", 12u);

    keystone_custody_record_t rec;
    TEST_ASSERT(keystone_custody_build(
        &rec,
        bin_path,
        NULL,
        out_path,
        "run-no-env",
        "sess-no-env",
        "suspicious",
        NULL,
        0
    ) == 0);
    TEST_ASSERT(rec.envelope_sha256[0] == '\0');
    TEST_ASSERT(rec.tool_count == 0);

    TEST_ASSERT(keystone_custody_save(&rec, json_path) == 0);

    keystone_custody_record_t loaded;
    TEST_ASSERT(keystone_custody_load(json_path, &loaded) == 0);
    TEST_ASSERT(loaded.envelope_sha256[0] == '\0');
    TEST_ASSERT(loaded.tool_count == 0);

    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, NULL, out_path) == 0);
    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, "", out_path) == 0);
    /* Fail-closed: supplying an envelope when record had none must fail */
    TEST_ASSERT(keystone_custody_verify_files(&loaded, bin_path, extra_env, out_path) == -1);

    unlink(json_path);
    unlink(out_path);
    unlink(extra_env);
    unlink(bin_path);
    rmdir(dir);
    printf("    [+] Optional NULL envelope verified.\n");
}

static void test_tamper_detection(void) {
    printf("[*] Testing JSON tamper detection, hostile inputs, and file tamper detection...\n");

    char dir[256];
    make_temp_dir(dir, sizeof(dir));

    char bin_path[320], env_path[320], out_path[320], json_path[320], bad_path[320];
    snprintf(bin_path, sizeof(bin_path), "%s/bin.dat", dir);
    snprintf(env_path, sizeof(env_path), "%s/env.dat", dir);
    snprintf(out_path, sizeof(out_path), "%s/out.dat", dir);
    snprintf(json_path, sizeof(json_path), "%s/custody.json", dir);
    snprintf(bad_path, sizeof(bad_path), "%s/bad.json", dir);

    write_file_bytes(bin_path, "original-binary", 15u);
    write_file_bytes(env_path, "original-envelope", 17u);
    write_file_bytes(out_path, "original-output", 15u);

    keystone_custody_tool_t tool;
    memset(&tool, 0, sizeof(tool));
    snprintf(tool.name, sizeof(tool.name), "ISANITY");
    snprintf(tool.commit, sizeof(tool.commit), "01234567");
    snprintf(tool.version, sizeof(tool.version), "1.0");
    tool.dirty = 0;

    keystone_custody_record_t rec;
    TEST_ASSERT(keystone_custody_build(
        &rec, bin_path, env_path, out_path,
        "run-tamper", "sess-tamper", "clean", &tool, 1
    ) == 0);
    TEST_ASSERT(keystone_custody_save(&rec, json_path) == 0);

    char orig_json[8192];
    size_t orig_len = 0;
    read_file_text(json_path, orig_json, sizeof(orig_json), &orig_len);

    keystone_custody_record_t loaded;

    /* 1. Tamper verdict field in JSON */
    char tampered[8192];
    memcpy(tampered, orig_json, orig_len + 1u);
    char *vpos = strstr(tampered, "\"verdict\":\"clean\"");
    TEST_ASSERT(vpos != NULL);
    memcpy(vpos, "\"verdict\":\"dirty\"", 17u);
    write_file_bytes(bad_path, tampered, strlen(tampered));
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    /* 2. Tamper record_sha256 in JSON */
    memcpy(tampered, orig_json, orig_len + 1u);
    char *rpos = strstr(tampered, "\"record_sha256\":\"");
    TEST_ASSERT(rpos != NULL);
    rpos += strlen("\"record_sha256\":\"");
    rpos[0] = (rpos[0] == 'a') ? 'b' : 'a';
    write_file_bytes(bad_path, tampered, strlen(tampered));
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    /* 3. Tamper tool dirty flag in JSON */
    memcpy(tampered, orig_json, orig_len + 1u);
    char *dpos = strstr(tampered, "\"dirty\":0");
    TEST_ASSERT(dpos != NULL);
    memcpy(dpos, "\"dirty\":1", 9u);
    write_file_bytes(bad_path, tampered, strlen(tampered));
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    /* 4. Hostile JSON: trailing garbage, truncation, extra unknown key */
    memcpy(tampered, orig_json, orig_len + 1u);
    strcat(tampered, " trailing");
    write_file_bytes(bad_path, tampered, strlen(tampered));
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    write_file_bytes(bad_path, orig_json, orig_len - 5u);
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    memcpy(tampered, orig_json, orig_len + 1u);
    tampered[orig_len - 1u] = '\0';
    strcat(tampered, ",\"extra\":\"x\"}");
    write_file_bytes(bad_path, tampered, strlen(tampered));
    TEST_ASSERT(keystone_custody_load(bad_path, &loaded) == -1);

    /* 5. In-memory record tampering fails verify_files and save */
    keystone_custody_record_t mem_tampered = rec;
    snprintf(mem_tampered.verdict, sizeof(mem_tampered.verdict), "forged");
    TEST_ASSERT(keystone_custody_verify_files(&mem_tampered, bin_path, env_path, out_path) == -1);
    TEST_ASSERT(keystone_custody_save(&mem_tampered, bad_path) == -1);

    /* 6. Output file tampering fails verify_files */
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == 0);
    write_file_bytes(out_path, "tampered-output", 15u);
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == -1);
    write_file_bytes(out_path, "original-output", 15u);
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == 0);

    /* 7. Binary and envelope file tampering fail verify_files */
    write_file_bytes(bin_path, "tampered-binary", 15u);
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == -1);
    write_file_bytes(bin_path, "original-binary", 15u);

    write_file_bytes(env_path, "tampered-envelope", 17u);
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == -1);
    write_file_bytes(env_path, "original-envelope", 17u);
    TEST_ASSERT(keystone_custody_verify_files(&rec, bin_path, env_path, out_path) == 0);

    /* 8. Validation rejects out-of-range tool counts and dirty flags */
    keystone_custody_tool_t bad_tool = tool;
    bad_tool.dirty = 2;
    TEST_ASSERT(keystone_custody_build(
        &mem_tampered, bin_path, NULL, out_path, "r", "s", "v", &bad_tool, 1
    ) == -1);
    keystone_custody_tool_t many[KEYSTONE_CUSTODY_MAX_TOOLS + 1];
    for (size_t i = 0; i < KEYSTONE_CUSTODY_MAX_TOOLS + 1; ++i) many[i] = tool;
    TEST_ASSERT(keystone_custody_build(
        &mem_tampered, bin_path, NULL, out_path, "r", "s", "v", many, KEYSTONE_CUSTODY_MAX_TOOLS + 1
    ) == -1);

    unlink(bad_path);
    unlink(json_path);
    unlink(out_path);
    unlink(env_path);
    unlink(bin_path);
    rmdir(dir);
    printf("    [+] Tamper detection and fail-closed checks passed.\n");
}

int main(void) {
    printf("=== KEYSTONE Analysis Custody Manifest Tests ===\n");
    test_sha256_vectors_and_streaming();
    test_build_save_load_verify_roundtrip();
    test_optional_null_envelope();
    test_tamper_detection();
    printf("ALL CUSTODY MANIFEST TESTS PASSED.\n");
    return 0;
}
