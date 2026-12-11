#define _XOPEN_SOURCE 700
#include "../include/keystone_directeye.h"
#include "../include/keystoned.h"
#include "test_macros.h"

#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef KEYSTONE_ENABLE_DIRECTEYE_QIHSE
#include "test_directeye_qkp_fixture.h"
#endif

static void remove_tree(const char* path) {
    DIR* dir = opendir(path);
    if (!dir) { unlink(path); return; }
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(child);
        else unlink(child);
    }
    closedir(dir);
    rmdir(path);
}

static keystone_directeye_event_t make_event(const char* op, uint64_t cursor,
                                              uint64_t generation, int tombstone,
                                              const char* payload) {
    keystone_directeye_event_t event;
    memset(&event, 0, sizeof(event));
    event.operation_id = op;
    event.record_id = "asset-1";
    event.record_key = "t:7/directeye/canonical/v1/asset-1";
    event.tenant_id = 7;
    event.classification = KEYSTONE_CLASSIFICATION_RESTRICTED;
    event.sci = 2u;
    event.source_generation = generation;
    event.cursor = cursor;
    event.committed_at_ms = 1700000000123ull;
    event.tombstone = tombstone != 0;
    event.payload = payload;
    event.payload_len = payload ? strlen(payload) : 0u;
    return event;
}

static void test_strict_event_decoder(void) {
    const char* payload = "{\"body\":{\"text\":\"escaped \\\\uD83D\\\\uDE00\"}}";
    char json[1024];
    int n = snprintf(json, sizeof(json),
        "{\"schema\":1,\"event_id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\","
        "\"record_id\":\"asset-1\",\"record_key\":\"t:7/directeye/canonical/v1/asset-1\","
        "\"mutation\":\"upsert\",\"tenant\":7,\"classification\":2,\"sci\":2,"
        "\"generation\":4,\"cursor\":9,\"committed_at_ms\":1700000000000,\"record\":%s}", payload);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(json));
    keystone_directeye_decoded_event_t decoded;
    TEST_ASSERT(keystone_directeye_decode_event(json, (size_t)n, &decoded) == 0);
    TEST_ASSERT(decoded.event.tenant_id == 7u && decoded.event.cursor == 9u &&
                decoded.event.source_generation == 4u && !decoded.event.tombstone);
    TEST_ASSERT(decoded.event.payload_len == strlen(payload) &&
                memcmp(decoded.event.payload, payload, decoded.event.payload_len) == 0);

    const char* duplicate_root =
        "{\"schema\":1,\"\\u0073chema\":1,\"event_id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\","
        "\"record_id\":\"asset-1\",\"record_key\":\"t:7/directeye/canonical/v1/asset-1\","
        "\"mutation\":\"delete\",\"tenant\":7,\"classification\":2,\"sci\":2,"
        "\"generation\":4,\"cursor\":9,\"committed_at_ms\":1700000000000,\"record\":null}";
    TEST_ASSERT(keystone_directeye_decode_event(duplicate_root, strlen(duplicate_root), &decoded) == -1);

    n = snprintf(json, sizeof(json),
        "{\"schema\":1,\"event_id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\","
        "\"record_id\":\"asset-1\",\"record_key\":\"t:7/directeye/canonical/v1/asset-1\","
        "\"mutation\":\"upsert\",\"tenant\":7,\"classification\":2,\"sci\":2,"
        "\"generation\":4,\"cursor\":9,\"committed_at_ms\":1700000000000,"
        "\"record\":{\"x\":1,\"x\":2}}}");
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(json));
    TEST_ASSERT(keystone_directeye_decode_event(json, (size_t)n, &decoded) == -1);

    const char* missing_time =
        "{\"schema\":1,\"event_id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\","
        "\"record_id\":\"asset-1\",\"record_key\":\"t:7/directeye/canonical/v1/asset-1\","
        "\"mutation\":\"delete\",\"tenant\":7,\"classification\":2,\"sci\":2,"
        "\"generation\":4,\"cursor\":9,\"record\":null}";
    TEST_ASSERT(keystone_directeye_decode_event(missing_time, strlen(missing_time), &decoded) == -1);
}

static void test_typed_v2_payload_publication(void) {
    char root_template[] = ".test_directeye_typed.XXXXXX";
    char* root = mkdtemp(root_template);
    TEST_ASSERT(root != NULL);
    char stage[512];
    int n = snprintf(stage, sizeof(stage), "%s/stage", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(stage));
    keystone_publication_t* publication = keystone_publication_create(root);
    TEST_ASSERT(publication != NULL);

    const char* record_id =
        "dq2_dataset_4ffdc3a9cc180905b8c056f5ae5cd2aaaf91caa551b6382de6d0fa9463ce600a";
    const char* payload =
        "{\"schema_version\":2,\"record_type\":\"dataset\",\"record_version\":1,"
        "\"identity\":{\"provider_id\":\"fixture\",\"catalog_id\":\"catalog\","
        "\"native_id\":\"typed/key\"},\"data\":{\"title\":\"typed fixture\"},"
        "\"links\":[],\"provenance\":{\"source_ref\":\"fixture:typed\","
        "\"retrieved_at\":\"2026-11-12T00:00:00Z\",\"mapping_version\":\"1\","
        "\"input_sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"evidence\":\"fixture\"},\"extensions\":[]}";
    keystone_directeye_event_t event = make_event(
        "66666666-6666-4666-8666-666666666666", 1u, 1u, 0, payload);
    event.record_id = record_id;
    char record_key[160];
    n = snprintf(record_key, sizeof(record_key), "t:7/directeye/canonical/v1/%s", record_id);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(record_key));
    event.record_key = record_key;
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &event, 1u, 1u, 42u) == 0);

    keystone_security_context_t allowed = {
        .tenant_id = 7u,
        .classification = KEYSTONE_CLASSIFICATION_SECRET,
        .compartment_mask = 2u
    };
    char readback[2048];
    size_t readback_len = 0u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, record_id,
                                                readback, sizeof(readback), &readback_len) == 0);
    TEST_ASSERT(readback_len == strlen(payload) && memcmp(readback, payload, readback_len) == 0);
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &event, 1u, 1u, 42u) == 0);
    TEST_ASSERT(keystone_publication_active_generation(publication) == 1u);
    keystone_publication_destroy(publication);

    publication = keystone_publication_create(root);
    TEST_ASSERT(publication != NULL);
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, record_id,
                                                readback, sizeof(readback), &readback_len) == 0);
    TEST_ASSERT(readback_len == strlen(payload) && memcmp(readback, payload, readback_len) == 0);
    keystone_security_context_t denied = allowed;
    denied.tenant_id = 8u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &denied, record_id,
                                                readback, sizeof(readback), &readback_len) == 1);
    denied = allowed;
    denied.classification = KEYSTONE_CLASSIFICATION_OPS;
    TEST_ASSERT(keystone_directeye_record_read(publication, &denied, record_id,
                                                readback, sizeof(readback), &readback_len) == 1);
    denied = allowed;
    denied.compartment_mask = 0u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &denied, record_id,
                                                readback, sizeof(readback), &readback_len) == 1);
    keystone_publication_destroy(publication);
    remove_tree(root);
}

#ifdef KEYSTONE_ENABLE_DIRECTEYE_QIHSE
#define TYPED_FIXTURE_MAX_RECORDS 8u
#define TYPED_FIXTURE_MAX_PAYLOAD 8192u

/* consume_once fails from several distinct stages; print the stage so the
 * parent's decoded child exit carries it, not just "returned nonzero". */
#define ASSERT_CONSUME_OK(cfg) do { \
    int consume_rc_ = keystone_directeye_consume_once(cfg); \
    if (consume_rc_ != 0) { \
        const char* consume_stage_ = keystone_directeye_last_stage(); \
        fprintf(stderr, "consume_once rc=%d stage=%s%s\n", consume_rc_, \
                consume_stage_ ? consume_stage_ : "none", \
                consume_stage_ && strcmp(consume_stage_, "unavailable") == 0 \
                    ? " (keystone_directeye.o was compiled without " \
                      "-DKEYSTONE_ENABLE_DIRECTEYE_QIHSE: stale object)" : ""); \
    } \
    TEST_ASSERT(consume_rc_ == 0); \
} while (0)

typedef struct {
    char id[KEYSTONE_DIRECTEYE_RECORD_ID_MAX + 1u];
    char payload[TYPED_FIXTURE_MAX_PAYLOAD + 1u];
    size_t payload_len;
} typed_fixture_record_t;

static int load_typed_fixture(const char* path, typed_fixture_record_t* records) {
    FILE* input = fopen(path, "r");
    if (!input) return -1;
    char line[KEYSTONE_DIRECTEYE_RECORD_ID_MAX + TYPED_FIXTURE_MAX_PAYLOAD + 4u];
    size_t count = 0u;
    int result = -1;
    while (fgets(line, sizeof(line), input)) {
        size_t len = strlen(line);
        if (count == TYPED_FIXTURE_MAX_RECORDS || len < 4u || line[len - 1u] != '\n') goto done;
        line[--len] = '\0';
        char* tab = strchr(line, '\t');
        if (!tab || strchr(tab + 1, '\t')) goto done;
        size_t id_len = (size_t)(tab - line);
        size_t payload_len = len - id_len - 1u;
        if (id_len < 5u || id_len > KEYSTONE_DIRECTEYE_RECORD_ID_MAX ||
            strncmp(line, "dq2_", 4u) != 0 || payload_len < 2u ||
            payload_len > TYPED_FIXTURE_MAX_PAYLOAD || tab[1] != '{' || line[len - 1u] != '}') goto done;
        for (size_t i = 0u; i < id_len; ++i) {
            if (!((line[i] >= 'a' && line[i] <= 'z') ||
                  (line[i] >= '0' && line[i] <= '9') || line[i] == '_')) goto done;
        }
        for (size_t i = 0u; i < count; ++i) {
            if (strlen(records[i].id) == id_len && memcmp(records[i].id, line, id_len) == 0)
                goto done;
        }
        memcpy(records[count].id, line, id_len);
        records[count].id[id_len] = '\0';
        memcpy(records[count].payload, tab + 1, payload_len);
        records[count].payload[payload_len] = '\0';
        records[count].payload_len = payload_len;
        ++count;
    }
    if (!ferror(input) && count >= 3u) result = (int)count;
done:
    fclose(input);
    return result;
}

static void test_qkp_consumer_end_to_end(void) {
    char root_template[] = ".test_directeye_qkp.XXXXXX";
    char* root = mkdtemp(root_template);
    TEST_ASSERT(root != NULL && chmod(root, 0700) == 0);
    pid_t child = fork();
    TEST_ASSERT(child >= 0);
    if (child != 0) {
        int status = 0;
        TEST_ASSERT(waitpid(child, &status, 0) == child);
        remove_tree(root);
        /* A child-stage TEST_ASSERT aborts with SIGABRT; report the decoded
         * exit/signal instead of an opaque WIFEXITED expression. */
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (WIFSIGNALED(status))
                fprintf(stderr,
                        "ASSERTION FAILED: qkp consumer child stage killed by signal %d%s; "
                        "real child-stage failure is the ASSERTION FAILED line above "
                        "at %s:%d in %s\n",
                        WTERMSIG(status), WTERMSIG(status) == SIGABRT ? " (SIGABRT)" : "",
                        __FILE__, __LINE__, __func__);
            else
                fprintf(stderr,
                        "ASSERTION FAILED: qkp consumer child stage exited with status %d "
                        "at %s:%d in %s\n",
                        WEXITSTATUS(status), __FILE__, __LINE__, __func__);
            abort();
        }
        return;
    }
    char pub_dir[512], stage_dir[512], client_keys[512], server_pub[512];
    TEST_ASSERT(snprintf(pub_dir, sizeof(pub_dir), "%s/publication", root) > 0);
    TEST_ASSERT(snprintf(stage_dir, sizeof(stage_dir), "%s/stage", root) > 0);
    qkp_fixture_t* fixture = qkp_fixture_create(root, client_keys, sizeof(client_keys),
                                                 server_pub, sizeof(server_pub));
    TEST_ASSERT(fixture != NULL);
    keystone_publication_t* publication = keystone_publication_create(pub_dir);
    TEST_ASSERT(publication != NULL);
    const char* trusted_server[] = {server_pub};
    keystone_directeye_qihse_config_t config = {
        .host = "127.0.0.1",
        .port = qkp_fixture_port(fixture),
        .username = "keystone-indexer-7702",
        .password = "NativeProjectionIndexer123!",
        .qkp_identity_dir = client_keys,
        .trusted_server_pubs = trusted_server,
        .trusted_server_pub_count = 1u,
        .qkp_peer_node_id = "native-directeye-server-fixture",
        .publication = publication,
        .staging_directory = stage_dir,
        .page_limit = 16u,
        .stable_node_id = 77u
    };
    keystone_security_context_t caller = {
        .tenant_id = 77u,
        .classification = KEYSTONE_CLASSIFICATION_TOP_SECRET,
        .compartment_mask = 2u
    };
    char payload[2048];
    size_t payload_len = 0u;
    ASSERT_CONSUME_OK(&config);
    TEST_ASSERT(qkp_fixture_ack_is_durable(fixture));
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, "asset-1",
                                                payload, sizeof(payload), &payload_len) == 0);
    TEST_ASSERT(payload_len == strlen("{\"value\":\"first\"}") &&
                memcmp(payload, "{\"value\":\"first\"}", payload_len) == 0);
    const char* typed_id =
        "dq2_dataset_4ffdc3a9cc180905b8c056f5ae5cd2aaaf91caa551b6382de6d0fa9463ce600a";
    const char* typed_path = getenv("DIRECTEYE_TYPED_FIXTURE_PATH");
    typed_fixture_record_t* generated = NULL;
    int generated_count = 0;
    if (typed_path) {
        generated = calloc(TYPED_FIXTURE_MAX_RECORDS, sizeof(*generated));
        TEST_ASSERT(generated != NULL);
        generated_count = load_typed_fixture(typed_path, generated);
        TEST_ASSERT(generated_count >= 3);
        for (int i = 0; i < generated_count; ++i) {
            TEST_ASSERT(strcmp(generated[i].id, typed_id) != 0);
            char operation_id[37];
            int n = snprintf(operation_id, sizeof(operation_id),
                             "77777777-7777-4777-8777-%012x", (unsigned)(i + 1));
            TEST_ASSERT(n == 36);
            TEST_ASSERT(qkp_fixture_mutate_record(fixture, generated[i].id, operation_id,
                                                   "UPSERT", "0", generated[i].payload) > 0u);
        }
        ASSERT_CONSUME_OK(&config);
        TEST_ASSERT(qkp_fixture_ack_is_durable(fixture));
        for (int i = 0; i < generated_count; ++i) {
            char readback[TYPED_FIXTURE_MAX_PAYLOAD + 1u];
            size_t readback_len = 0u;
            TEST_ASSERT(keystone_directeye_record_read(publication, &caller, generated[i].id,
                                                        readback, sizeof(readback), &readback_len) == 0);
            TEST_ASSERT(readback_len == generated[i].payload_len &&
                        memcmp(readback, generated[i].payload, readback_len) == 0);
        }
    }
    const char* typed_payload =
        "{\"schema_version\":2,\"record_type\":\"dataset\",\"record_version\":1,"
        "\"identity\":{\"provider_id\":\"fixture\",\"catalog_id\":\"catalog\","
        "\"native_id\":\"typed/key\"},\"data\":{\"title\":\"typed fixture\"},"
        "\"links\":[],\"provenance\":{\"source_ref\":\"fixture:typed\","
        "\"retrieved_at\":\"2026-11-12T00:00:00Z\",\"mapping_version\":\"1\","
        "\"input_sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"evidence\":\"fixture\"},\"extensions\":[]}";
    uint64_t typed_sequence = qkp_fixture_mutate_record(
        fixture, typed_id, "66666666-6666-4666-8666-666666666666", "UPSERT", "0", typed_payload);
    TEST_ASSERT(typed_sequence > 0u);
    ASSERT_CONSUME_OK(&config);
    TEST_ASSERT(qkp_fixture_ack_is_durable(fixture));
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, typed_id,
                                                payload, sizeof(payload), &payload_len) == 0);
    TEST_ASSERT(payload_len == strlen(typed_payload) &&
                memcmp(payload, typed_payload, payload_len) == 0);

    uint64_t sequence = qkp_fixture_mutate(fixture, "22222222-2222-4222-8222-222222222222",
                                           "UPSERT", "1", "{\"value\":\"second\"}");
    TEST_ASSERT(sequence > 1u);
    ASSERT_CONSUME_OK(&config);
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, "asset-1",
                                                payload, sizeof(payload), &payload_len) == 0);
    TEST_ASSERT(payload_len == strlen("{\"value\":\"second\"}") &&
                memcmp(payload, "{\"value\":\"second\"}", payload_len) == 0);

    char socket_path[512];
    int socket_len = snprintf(socket_path, sizeof(socket_path), "%s/keystoned.sock", root);
    TEST_ASSERT(socket_len > 0 && (size_t)socket_len < sizeof(socket_path));
    keystoned_config_t daemon_config = {
        .socket_path = socket_path,
        .cache_capacity = 64u,
        .initial_fencing_epoch = 1u,
        .enable_security_audit = 0,
        .directeye_publication = publication
    };
    keystoned_server_t* daemon = keystoned_server_create(&daemon_config);
    TEST_ASSERT(daemon != NULL && keystoned_server_start(daemon) == 0);
    keystoned_client_t* daemon_client = keystoned_client_connect(socket_path);
    TEST_ASSERT(daemon_client != NULL);
    char daemon_payload[2048];
    size_t daemon_payload_len = 0u;
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &caller, "asset-1", daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_OK);
    TEST_ASSERT(daemon_payload_len == strlen("{\"value\":\"second\"}") &&
                memcmp(daemon_payload, "{\"value\":\"second\"}", daemon_payload_len) == 0);
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &caller, typed_id, daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_OK);
    TEST_ASSERT(daemon_payload_len == strlen(typed_payload) &&
                memcmp(daemon_payload, typed_payload, daemon_payload_len) == 0);
    keystone_security_context_t denied = caller;
    denied.tenant_id = 78u;
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &denied, "asset-1", daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_NOT_FOUND);
    denied = caller;
    denied.classification = KEYSTONE_CLASSIFICATION_SECRET;
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &denied, "asset-1", daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_NOT_FOUND);
    denied = caller;
    denied.compartment_mask = 0u;
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &denied, "asset-1", daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_NOT_FOUND);

    char expected_sequence[32];
    snprintf(expected_sequence, sizeof(expected_sequence), "%llu",
             (unsigned long long)sequence);
    TEST_ASSERT(qkp_fixture_mutate(fixture, "33333333-3333-4333-8333-333333333333",
                                   "DELETE", expected_sequence, NULL) > sequence);
    ASSERT_CONSUME_OK(&config);
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, "asset-1",
                                                payload, sizeof(payload), &payload_len) == 1);
    TEST_ASSERT(keystoned_client_directeye_record_get(
        daemon_client, &caller, "asset-1", daemon_payload,
        sizeof(daemon_payload), &daemon_payload_len) == KEYSTONED_STATUS_NOT_FOUND);
    keystoned_client_disconnect(daemon_client);
    keystoned_server_destroy(daemon);
    keystone_publication_destroy(publication);
    publication = keystone_publication_create(pub_dir);
    TEST_ASSERT(publication != NULL);
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, "asset-1",
                                                payload, sizeof(payload), &payload_len) == 1);
    TEST_ASSERT(keystone_directeye_record_read(publication, &caller, typed_id,
                                                payload, sizeof(payload), &payload_len) == 0);
    TEST_ASSERT(payload_len == strlen(typed_payload) &&
                memcmp(payload, typed_payload, payload_len) == 0);
    if (generated) {
        keystone_security_context_t denied = caller;
        denied.tenant_id = 78u;
        for (int i = 0; i < generated_count; ++i) {
            char readback[TYPED_FIXTURE_MAX_PAYLOAD + 1u];
            size_t readback_len = 0u;
            TEST_ASSERT(keystone_directeye_record_read(publication, &caller, generated[i].id,
                                                        readback, sizeof(readback), &readback_len) == 0);
            TEST_ASSERT(readback_len == generated[i].payload_len &&
                        memcmp(readback, generated[i].payload, readback_len) == 0);
            TEST_ASSERT(keystone_directeye_record_read(publication, &denied, generated[i].id,
                                                        readback, sizeof(readback), &readback_len) == 1);
        }
        free(generated);
    }
    keystone_publication_destroy(publication);
    qkp_fixture_destroy(fixture);
    fflush(NULL);
    _exit(0);
}
#endif

static void test_projection_replay_tombstone_authorization(void) {
    keystone_directeye_qihse_config_t unconfigured = {0};
    TEST_ASSERT(keystone_directeye_consume_once(&unconfigured) == -1);

    char root_template[] = ".test_directeye_projection.XXXXXX";
    char* root = mkdtemp(root_template);
    TEST_ASSERT(root != NULL);
    char stage[512];
    int n = snprintf(stage, sizeof(stage), "%s/stage", root);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(stage));
    keystone_publication_t* publication = keystone_publication_create(root);
    TEST_ASSERT(publication != NULL);

    const char* payload1 = "{\"value\":\"first\"}";
    keystone_directeye_event_t first = make_event(
        "11111111-1111-4111-8111-111111111111", 1u, 1u, 0, payload1);
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &first, 1u, 1u, 42u) == 0);

    keystone_exact_index_t* exact = NULL;
    keystone_temporal_index_t* temporal = NULL;
    keystone_index_manifest_t manifest;
    TEST_ASSERT(keystone_publication_open_latest(publication, &exact, &temporal, &manifest) == 0);
    TEST_ASSERT(manifest.source_cursor == 1u && manifest.index_generation == 1u);
    TEST_ASSERT(keystone_exact_index_count(exact) == 1u);
    TEST_ASSERT(keystone_temporal_index_count(temporal) == 1u);
    keystone_exact_index_destroy(exact);
    keystone_temporal_index_destroy(temporal);

    keystone_directeye_event_t conflicting_reuse = first;
    conflicting_reuse.record_id = "asset-other";
    conflicting_reuse.record_key = "t:7/directeye/canonical/v1/asset-other";
    conflicting_reuse.cursor = 2u;
    conflicting_reuse.source_generation = 2u;
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &conflicting_reuse,
                                                 1u, 2u, 42u) == -1);
    TEST_ASSERT(keystone_publication_active_generation(publication) == 1u);

    keystone_security_context_t allowed = {
        .tenant_id = 7u,
        .classification = KEYSTONE_CLASSIFICATION_SECRET,
        .compartment_mask = 2u
    };
    char readback[128];
    size_t readback_len = 0u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 0);
    TEST_ASSERT(readback_len == strlen(payload1) && memcmp(readback, payload1, readback_len) == 0);
    keystone_security_context_t low_clearance = allowed;
    low_clearance.classification = KEYSTONE_CLASSIFICATION_OPS;
    TEST_ASSERT(keystone_directeye_record_read(publication, &low_clearance, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 1);
    keystone_security_context_t missing_sci = allowed;
    missing_sci.compartment_mask = 0u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &missing_sci, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 1);
    keystone_security_context_t other_tenant = allowed;
    other_tenant.tenant_id = 8u;
    TEST_ASSERT(keystone_directeye_record_read(publication, &other_tenant, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 1);

    const char* payload2 = "{\"value\":\"replacement\"}";
    keystone_directeye_event_t replacement = make_event(
        "22222222-2222-4222-8222-222222222222", 2u, 2u, 0, payload2);
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &replacement, 1u, 2u, 42u) == 0);
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 0);
    TEST_ASSERT(readback_len == strlen(payload2) && memcmp(readback, payload2, readback_len) == 0);
    exact = NULL;
    temporal = NULL;
    TEST_ASSERT(keystone_publication_open_latest(publication, &exact, &temporal, &manifest) == 0);
    TEST_ASSERT(manifest.source_cursor == 2u && manifest.index_generation == 2u);
    TEST_ASSERT(keystone_temporal_index_count(temporal) == 2u);
    const keystone_temporal_entry_t* history = keystone_temporal_index_entries(temporal);
    TEST_ASSERT(history && history[0].hlc.physical_ms == first.committed_at_ms &&
                history[1].hlc.physical_ms == first.committed_at_ms &&
                history[0].hlc.logical == 0u && history[1].hlc.logical == 1u);
    keystone_exact_index_destroy(exact);
    keystone_temporal_index_destroy(temporal);

    keystone_directeye_event_t deletion = make_event(
        "33333333-3333-4333-8333-333333333333", 3u, 3u, 1, NULL);
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &deletion, 1u, 3u, 42u) == 0);
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 1);
    keystone_publication_destroy(publication);

    publication = keystone_publication_create(root);
    TEST_ASSERT(publication != NULL);
    TEST_ASSERT(keystone_directeye_record_read(publication, &allowed, "asset-1",
                                                readback, sizeof(readback), &readback_len) == 1);
    uint64_t active = keystone_publication_active_generation(publication);
    keystone_directeye_event_t malformed = make_event(
        "44444444-4444-4444-8444-444444444444", 4u, 4u, 0, payload1);
    malformed.committed_at_ms = 0u;
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &malformed, 1u, 4u, 42u) == -1);
    malformed.committed_at_ms = first.committed_at_ms - 1u;
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &malformed, 1u, 4u, 42u) == -1);
    keystone_directeye_event_t replay = deletion;
    TEST_ASSERT(keystone_directeye_project_page(publication, stage, &replay, 1u, 3u, 42u) == 0);
    TEST_ASSERT(keystone_publication_active_generation(publication) == active);

    keystone_publication_destroy(publication);
    remove_tree(root);
}

int main(void) {
    test_strict_event_decoder();
    test_projection_replay_tombstone_authorization();
    test_typed_v2_payload_publication();
#ifdef KEYSTONE_ENABLE_DIRECTEYE_QIHSE
    test_qkp_consumer_end_to_end();
#endif
#ifdef KEYSTONE_ENABLE_DIRECTEYE_QIHSE
    puts("DIRECTEYE native projection: typed-v2 payloads, read-back, replay, authorization, restart, and QKP consumption passed");
#else
    puts("DIRECTEYE native projection: typed-v2 payloads, read-back, replay, authorization, restart and v1 envelope cases passed");
#endif
    return 0;
}
