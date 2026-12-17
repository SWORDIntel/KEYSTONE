/* Fail-closed source-proof and durable IPC recovery regressions for Stage-F v2. */
#include "keystoned.h"
#include "test_macros.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    keystone_workflow_certification_v2_t current;
    int unavailable;
    unsigned calls;
} source_fixture_t;

static int source_proof(void *context, keystone_workflow_certification_v2_t *out) {
    source_fixture_t *source = context;
    source->calls++;
    if (source->unavailable) return -1;
    *out = source->current;
    return 0;
}

static keystone_workflow_certification_v2_t certificate(void) {
    keystone_workflow_certification_v2_t cert = {0};
    cert.base.version = KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION;
    memset(cert.base.source_id, 1, 32);
    memset(cert.base.group_id, 2, 32);
    memset(cert.base.history_id, 3, 32);
    memset(cert.base.proof_digest, 4, 32);
    memset(cert.prefix_digest, 5, 32);
    memset(cert.qcf1_frame_hash, 6, 32);
    memset(cert.qor1_tip_hash, 7, 32);
    cert.base.writer_epoch = 1;
    cert.base.config_generation = 2;
    cert.base.index_generation = 3;
    cert.base.principal_generation = 4;
    cert.origin_tip_index = cert.base.watermark = 2;
    cert.workflow_global_index = cert.replay_index = 1;
    return cert;
}

static keystone_workflow_event_t event(void) {
    keystone_workflow_event_t ev = {0};
    ev.committed_seq = 1;
    ev.entry.record_id.bytes[0] = 1;
    ev.entry.owner_id.bytes[0] = 2;
    ev.entry.workflow_type = 1;
    ev.entry.tenant = 42;
    ev.entry.due_at = 100;
    return ev;
}

static void test_native(void) {
    char dir[] = "bin/workflow-v2-native-XXXXXX";
    TEST_ASSERT(mkdtemp(dir) != NULL);
    char path[256];
    TEST_ASSERT(snprintf(path, sizeof(path), "%s/checkpoint", dir) > 0);
    uint8_t key[32], wrong_key[32];
    memset(key, 0x88, sizeof(key));
    memcpy(wrong_key, key, sizeof(key));
    wrong_key[0] ^= 1;
    keystone_workflow_index_t *index = keystone_workflow_index_create(0), *restored = NULL;
    TEST_ASSERT(index != NULL);
    keystone_workflow_certification_v2_t cert = certificate(), bad;
    source_fixture_t source = {.current = cert};
    TEST_ASSERT(keystone_workflow_index_bind_history(index, cert.base.history_id) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_event_t ev = event();
    TEST_ASSERT(keystone_workflow_index_stage_batch(index, 0, 1, &ev, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_materialized_digest_v2(index, 1, cert.materialized_digest) == KEYSTONE_WORKFLOW_OK);
    source.current = cert;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &cert, NULL, NULL, 1) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_stage_watermark(index) == 1);
    bad = cert;
    bad.base.group_id[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_STALE);
    bad = cert;
    bad.qcf1_frame_hash[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_STALE);
    bad = cert;
    bad.qor1_tip_hash[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_STALE);
    bad = cert;
    bad.origin_tip_index--;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    bad = cert;
    bad.workflow_global_index = 3;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    bad = cert;
    bad.replay_index = 2;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_BAD_ARGUMENT);
    bad = cert;
    bad.materialized_digest[0] ^= 1;
    source.current = bad;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &bad, source_proof, &source, 1) == KEYSTONE_WORKFLOW_CONFLICT);
    source.current = cert;
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &cert, source_proof, &source, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(index, "bin/workflow-v2-insecure", key) == KEYSTONE_WORKFLOW_IO_ERROR);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(index, path, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    bad = cert;
    bad.qcf1_frame_hash[0] ^= 1; /* fresh nonce, unchanged immutable source */
    source.current = bad;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &bad, 1, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.current = cert;
    source.unavailable = 1;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.unavailable = 0;
    source.current.base.principal_generation++;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.current = cert;
    source.current.base.proof_digest[0] ^= 1; /* same commit, different digest */
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.current = cert;
    source.current.origin_tip_index = source.current.base.watermark = 1;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.current = cert;
    TEST_ASSERT(keystone_workflow_index_load(path, &restored) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_is_sealed(restored));
    TEST_ASSERT(keystone_workflow_index_unseal_v2(restored, key, NULL, NULL) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_unseal_v2(restored, wrong_key, source_proof, &source) == KEYSTONE_WORKFLOW_CONFLICT);
    source.unavailable = 1;
    TEST_ASSERT(keystone_workflow_index_unseal_v2(restored, key, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.unavailable = 0;
    bad = cert;
    bad.qcf1_frame_hash[0] ^= 1;
    source.current = bad;
    TEST_ASSERT(keystone_workflow_index_unseal_v2(restored, key, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(restored, &bad, 1, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(restored, &cert, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    source.current.prefix_digest[0] ^= 1;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(restored, &source.current, 1, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(restored);
    keystone_workflow_index_destroy(index);
    keystone_workflow_index_t *lagged = keystone_workflow_index_create(0);
    TEST_ASSERT(lagged != NULL);
    TEST_ASSERT(keystone_workflow_index_bind_history(lagged, cert.base.history_id) == KEYSTONE_WORKFLOW_OK);
    bad = cert;
    bad.replay_index = 0;
    TEST_ASSERT(keystone_workflow_index_materialized_digest_v2(lagged, 0, bad.materialized_digest) == KEYSTONE_WORKFLOW_OK);
    source.current = bad;
    TEST_ASSERT(keystone_workflow_index_certify_v2(lagged, &bad, source_proof, &source, 0) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(lagged, path, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(lagged, &bad, 0, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(lagged);
    TEST_ASSERT(unlink(path) == 0);
    TEST_ASSERT(rmdir(dir) == 0);
}

static void test_ipc_recovery(void) {
    char dir[] = "bin/workflow-v2-ipc-XXXXXX";
    TEST_ASSERT(mkdtemp(dir) != NULL);
    char path[256], socket_path[256];
    TEST_ASSERT(snprintf(path, sizeof(path), "%s/checkpoint", dir) > 0);
    TEST_ASSERT(snprintf(socket_path, sizeof(socket_path), "%s/socket", dir) > 0);
    uint8_t key[32];
    memset(key, 0x91, sizeof(key));
    keystone_workflow_certification_v2_t cert = certificate(), bad;
    source_fixture_t source = {.current = cert};
    keystoned_config_t config = {.socket_path = socket_path};
    keystone_security_context_t operator = {.tenant_id = 42,
        .classification = KEYSTONE_CLASSIFICATION_TOP_SECRET,
        .compartment_mask = UINT64_MAX};
    uint64_t watermark = 0;
    keystoned_server_t *server = keystoned_server_create(&config);
    TEST_ASSERT(server != NULL);
    uint8_t empty_key[32] = {0};
    TEST_ASSERT(keystoned_server_configure_workflow_v2(server, path, empty_key, source_proof, &source) == -1);
    TEST_ASSERT(keystoned_server_configure_workflow_v2(server, path, key, source_proof, &source) == 0);
    TEST_ASSERT(keystoned_server_bind_peer_principal(server, geteuid(), &operator) == 0);
    TEST_ASSERT(keystoned_server_start(server) == 0);
    keystoned_client_t *client = keystoned_client_connect(socket_path);
    TEST_ASSERT(client != NULL);
    TEST_ASSERT(keystoned_client_workflow_bind_history(client, &operator, cert.base.history_id, &watermark) == KEYSTONED_STATUS_OK);
    keystone_workflow_event_t ev = event();
    TEST_ASSERT(keystoned_client_workflow_stage(client, &operator, 0, 1, &ev, 1, &watermark) == KEYSTONED_STATUS_OK);
    /* Trusted fixture gets the local digest independently of the IPC request. */
    keystone_workflow_index_t *local = keystone_workflow_index_create(0);
    TEST_ASSERT(local != NULL);
    TEST_ASSERT(keystone_workflow_index_bind_history(local, cert.base.history_id) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_ingest_batch(local, 0, 1, &ev, 1) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_materialized_digest_v2(local, 0, cert.materialized_digest) == KEYSTONE_WORKFLOW_OK);
    keystone_workflow_index_destroy(local);
    source.current = cert;
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &cert, 1) == KEYSTONED_STATUS_STALE_GEN);
    bad = cert;
    bad.prefix_digest[0] ^= 1;
    TEST_ASSERT(keystoned_client_workflow_publish_v2(client, &operator, &bad, &watermark) == KEYSTONED_STATUS_STALE_GEN);
    TEST_ASSERT(keystoned_client_workflow_publish_v2(client, &operator, &cert, &watermark) == KEYSTONED_STATUS_OK);
    TEST_ASSERT(watermark == 1);
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &cert, 1) == KEYSTONED_STATUS_OK);
    bad = cert;
    bad.qcf1_frame_hash[0] ^= 1;
    source.current = bad;
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &bad, 1) == KEYSTONED_STATUS_OK);
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &cert, 1) == KEYSTONED_STATUS_STALE_GEN);
    keystoned_client_disconnect(client);
    keystoned_server_destroy(server);
    server = keystoned_server_create(&config);
    TEST_ASSERT(server != NULL);
    TEST_ASSERT(keystoned_server_configure_workflow_v2(server, path, key, source_proof, &source) == 0);
    TEST_ASSERT(keystoned_server_bind_peer_principal(server, geteuid(), &operator) == 0);
    TEST_ASSERT(keystoned_server_start(server) == 0);
    client = keystoned_client_connect(socket_path);
    TEST_ASSERT(client != NULL);
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &bad, 1) == KEYSTONED_STATUS_OK);
    source.unavailable = 1;
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &cert, 1) == KEYSTONED_STATUS_STALE_GEN);
    source.unavailable = 0;
    source.current.qor1_tip_hash[0] ^= 1;
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &source.current, 1) == KEYSTONED_STATUS_STALE_GEN);
    keystoned_client_disconnect(client);
    keystoned_server_destroy(server);
    server = keystoned_server_create(&config);
    TEST_ASSERT(server != NULL);
    TEST_ASSERT(keystoned_server_configure_workflow_v2(server, path, key, source_proof, &source) == -1);
    keystoned_server_destroy(server);
    source.current = cert;
    server = keystoned_server_create(&config);
    TEST_ASSERT(server != NULL);
    TEST_ASSERT(keystoned_server_configure_workflow_v2(server, path, key, NULL, &source) == -1);
    TEST_ASSERT(keystoned_server_bind_peer_principal(server, geteuid(), &operator) == 0);
    TEST_ASSERT(keystoned_server_start(server) == 0);
    client = keystoned_client_connect(socket_path);
    TEST_ASSERT(client != NULL);
    TEST_ASSERT(keystoned_client_workflow_readiness_v2(client, &operator, &cert, 1) == KEYSTONED_STATUS_STALE_GEN);
    TEST_ASSERT(keystoned_client_workflow_certify_v2(client, &operator, &cert, &watermark) == KEYSTONED_STATUS_STALE_GEN);
    keystoned_client_disconnect(client);
    keystoned_server_destroy(server);
    TEST_ASSERT(unlink(path) == 0);
    TEST_ASSERT(rmdir(dir) == 0);
}

static void test_empty_workflow_projection(void) {
    char dir[] = "bin/workflow-v2-empty-XXXXXX";
    TEST_ASSERT(mkdtemp(dir) != NULL);
    char path[256];
    TEST_ASSERT(snprintf(path, sizeof(path), "%s/checkpoint", dir) > 0);
    uint8_t key[32];
    memset(key, 0x82, sizeof(key));
    keystone_workflow_certification_v2_t cert = certificate();
    cert.workflow_global_index = cert.replay_index = 0;
    keystone_workflow_index_t *index = keystone_workflow_index_create(0), *restored = NULL;
    TEST_ASSERT(index != NULL);
    TEST_ASSERT(keystone_workflow_index_bind_history(index, cert.base.history_id) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_materialized_digest_v2(index, 0, cert.materialized_digest) == KEYSTONE_WORKFLOW_OK);
    source_fixture_t source = {.current = cert};
    TEST_ASSERT(keystone_workflow_index_certify_v2(index, &cert, source_proof, &source, 0) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 0, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    TEST_ASSERT(keystone_workflow_index_save_authenticated(index, path, key) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(index, &cert, 0, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_load(path, &restored) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_unseal_v2(restored, key, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    TEST_ASSERT(keystone_workflow_index_readiness_v2(restored, &cert, 0, source_proof, &source) == KEYSTONE_WORKFLOW_OK);
    source.current.origin_tip_index++;
    TEST_ASSERT(keystone_workflow_index_readiness_v2(restored, &cert, 0, source_proof, &source) == KEYSTONE_WORKFLOW_STALE);
    keystone_workflow_index_destroy(restored);
    keystone_workflow_index_destroy(index);
    TEST_ASSERT(unlink(path) == 0);
    TEST_ASSERT(rmdir(dir) == 0);
}

int main(void) {
    test_native();
    test_empty_workflow_projection();
    test_ipc_recovery();
    puts("workflow v2 source-proof and durable recovery tests passed");
    return 0;
}
