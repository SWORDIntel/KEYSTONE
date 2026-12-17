/* Offline-only, opt-in local source checkpoint. Not a keystoned IPC gate. */
#define _POSIX_C_SOURCE 200809L
#include "keystone_workflow_local.h"
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifndef O_NOFOLLOW
#error "Local checkpoints require O_NOFOLLOW"
#endif
#define RECORD_SIZE 256u
static const unsigned char magic[8] = {'K','W','F','L','O','C','0','6'};

static uint64_t get64(const uint8_t *p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}
static void put64(uint8_t *p, uint64_t v) {
    for (unsigned i = 8; i; --i) { p[i-1] = (uint8_t)v; v >>= 8; }
}
static int nonzero(const uint8_t *p, size_t n) {
    uint8_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= p[i];
    return v != 0;
}
static int label_ok(const char label[KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX]) {
    size_t len = strnlen(label, KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX);
    if (!len || len == KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX) return 0;
    for (size_t i = 0; i < len; ++i)
        if ((unsigned char)label[i] < 0x21 || (unsigned char)label[i] > 0x7e)
            return 0;
    return 1;
}
static int config_ok(const keystone_workflow_local_config_t *c) {
    if (!c || !c->group || !c->checkpoint_path || !*c->checkpoint_path ||
        !c->epoch || !c->tip || c->tip > KEYSTONE_WORKFLOW_QLP2_MAX_ROWS ||
        !c->principal_scope || c->principal_role != 0 || !nonzero(c->history, 32) ||
        nonzero(c->principal_id, 12) || !nonzero(c->principal_id + 12, 4) ||
        !nonzero(c->client_key_hash, 32) ||
        !nonzero(c->server_key_hash, 32) || !nonzero(c->checkpoint_key, 32) ||
        !label_ok(c->client_label) || !label_ok(c->server_label)) return 0;
    size_t len = strnlen(c->group, 64);
    if (!len || len == 64) return 0;
    for (size_t i = 0; i < len; ++i)
        if ((unsigned char)c->group[i] < 0x20 || (unsigned char)c->group[i] == 0x7f)
            return 0;
    return 1;
}
/* The stable identity digest prevents a valid checkpoint from another owner,
 * transport pin set, group, epoch, history or privilege scope being reused. */
static void identity_digest(const keystone_workflow_local_config_t *c, uint8_t out[32]) {
    SHA256_CTX h;
    uint8_t num[8];
    SHA256_Init(&h);
    SHA256_Update(&h, "KEYSTONE-local-identity-v6", 26);
    SHA256_Update(&h, c->group, strlen(c->group) + 1);
    SHA256_Update(&h, c->history, 32);
    put64(num, c->epoch); SHA256_Update(&h, num, 8);
    SHA256_Update(&h, c->client_label, strlen(c->client_label) + 1);
    SHA256_Update(&h, c->server_label, strlen(c->server_label) + 1);
    SHA256_Update(&h, c->client_key_hash, 32);
    SHA256_Update(&h, c->server_key_hash, 32);
    put64(num, c->client_uid); SHA256_Update(&h, num, 8);
    put64(num, c->server_uid); SHA256_Update(&h, num, 8);
    SHA256_Update(&h, c->principal_id, 16);
    put64(num, c->principal_scope); SHA256_Update(&h, num, 8);
    put64(num, c->principal_role); SHA256_Update(&h, num, 8);
    put64(num, c->principal_classification); SHA256_Update(&h, num, 8);
    put64(num, c->principal_sci); SHA256_Update(&h, num, 8);
    put64(num, c->principal_tenant); SHA256_Update(&h, num, 8);
    SHA256_Final(out, &h);
}
static void stable_digest(const uint8_t identity[32],
                          const keystone_workflow_local_proof_t *p, uint8_t out[32]) {
    SHA256_CTX h;
    uint8_t num[8];
    SHA256_Init(&h);
    SHA256_Update(&h, "KEYSTONE-local-proof-v6", 23);
    SHA256_Update(&h, identity, 32);
    put64(num, p->tip); SHA256_Update(&h, num, 8);
    put64(num, p->qpr1_applied_index); SHA256_Update(&h, num, 8);
    put64(num, p->registry_generation); SHA256_Update(&h, num, 8);
    put64(num, p->principal_generation); SHA256_Update(&h, num, 8);
    put64(num, p->principal_status); SHA256_Update(&h, num, 8);
    put64(num, p->principal_scope); SHA256_Update(&h, num, 8);
    put64(num, p->principal_role); SHA256_Update(&h, num, 8);
    put64(num, p->principal_classification); SHA256_Update(&h, num, 8);
    put64(num, p->principal_sci); SHA256_Update(&h, num, 8);
    put64(num, p->principal_tenant); SHA256_Update(&h, num, 8);
    SHA256_Update(&h, p->principal_body_digest, 32);
    put64(num, p->last_workflow_index); SHA256_Update(&h, num, 8);
    put64(num, p->projected_index); SHA256_Update(&h, num, 8);
    SHA256_Update(&h, p->prefix_digest, 32);
    SHA256_Update(&h, p->row_digest, 32);
    SHA256_Final(out, &h);
}
static int proof_ok(const keystone_workflow_local_config_t *c,
                    const keystone_workflow_local_proof_t *p, const uint8_t nonce[32]) {
    return p->version == KEYSTONE_WORKFLOW_LOCAL_VERSION &&
        !memcmp(p->history, c->history, 32) && p->epoch == c->epoch &&
        p->tip == c->tip && p->projected_index == c->tip &&
        p->qpr1_applied_index && p->qpr1_applied_index <= p->tip &&
        p->registry_generation && p->registry_generation <= p->tip &&
        p->principal_generation && p->principal_status == 1 &&
        p->principal_scope == c->principal_scope &&
        p->principal_role == c->principal_role &&
        p->principal_classification == c->principal_classification &&
        p->principal_sci == c->principal_sci &&
        p->principal_tenant == c->principal_tenant &&
        !memcmp(p->principal_id, c->principal_id, 16) &&
        p->last_workflow_index <= p->tip &&
        nonzero(p->principal_body_digest, 32) &&
        nonzero(p->prefix_digest, 32) && nonzero(p->row_digest, 32) &&
        !memcmp(p->nonce, nonce, 32) && nonzero(p->nonce_evidence, 32) &&
        !memcmp(p->client_label, c->client_label, KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX) &&
        !memcmp(p->server_label, c->server_label, KEYSTONE_WORKFLOW_LOCAL_LABEL_MAX) &&
        !memcmp(p->client_key_hash, c->client_key_hash, 32) &&
        !memcmp(p->server_key_hash, c->server_key_hash, 32) &&
        p->client_uid == c->client_uid && p->server_uid == c->server_uid;
}
/* Bound the exact QPR1 row claimed by the provider to the canonical prefix
 * generation/index, and include CONFIG and COMMERCE rows in prefix validation. */
static int inspect_rows(const uint8_t *frame, size_t length,
                        const keystone_workflow_local_proof_t *p) {
    const uint8_t *prefix = frame + 8;
    size_t group_len = (size_t)((prefix[6] << 8) | prefix[7]);
    size_t row_at = 122 + group_len, body_at = 8 + ((size_t)frame[6] << 8 | frame[7]);
    uint64_t last_workflow = 0;
    unsigned matched = 0;
    for (uint64_t i = 1; i <= p->tip; ++i) {
        const uint8_t *row = prefix + row_at;
        uint64_t payload_len = get64(row + 64);
        size_t row_size = 73 + (size_t)payload_len;
        uint8_t kind = row[row_size - 1];
        uint64_t type = get64(row + 56);
        size_t body_len = (size_t)frame[body_at] << 8 | frame[body_at + 1];
        const uint8_t *body = frame + body_at + 2;
        if (type == 0 && kind == 2) last_workflow = i;
        if (type == 0 && kind == 1) {
            uint8_t digest[32];
            if (!SHA256(body, body_len, digest)) return 0;
            if (!CRYPTO_memcmp(digest, p->principal_body_digest, 32)) {
                ++matched;
                /* Row generation is global consensus generation, not the
                 * QPR1 principal generation. The source-scope response owns
                 * the latter; its applied index must cover this QPR1 row. */
                if (p->qpr1_applied_index < i) return 0;
            }
        }
        row_at += row_size;
        body_at += 2 + body_len;
    }
    return matched == 1 && last_workflow == p->last_workflow_index &&
        body_at == length && !memcmp(prefix + 56 + group_len, p->prefix_digest, 32);
}
typedef struct {
    keystone_workflow_local_principal_fn decode;
    void *context;
    const keystone_workflow_local_proof_t *proof;
    uint8_t designated[32];
    unsigned matches;
} principal_check_t;
static int principal_check(void *ctx, const uint8_t *body, size_t length) {
    principal_check_t *p = ctx;
    uint8_t digest[32];
    if (!p->decode(p->context, body, length, p->proof) ||
        !SHA256(body, length, digest)) return 0;
    if (!CRYPTO_memcmp(digest, p->designated, 32)) ++p->matches;
    return 1;
}
/* Reuse the checkpoint path containment pattern: walk parent with O_NOFOLLOW,
 * never follow a target link, and require owner-private directory and file. */
static int parent_open(const char *path, int *dir_out, char **name_out) {
    if (!path || !*path || path[strlen(path)-1] == '/') return -1;
    char *copy = strdup(path);
    if (!copy) return -1;
    char *slash = strrchr(copy, '/');
    char *name = strdup(slash ? slash + 1 : copy);
    if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..")) {
        free(name); free(copy); return -1;
    }
    int dir = open(path[0] == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (slash) {
        *slash = 0;
        char *save = NULL;
        for (char *part = strtok_r(copy, "/", &save); dir >= 0 && part;
             part = strtok_r(NULL, "/", &save)) {
            if (!strcmp(part, ".")) continue;
            if (!strcmp(part, "..")) { close(dir); dir = -1; break; }
            int next = openat(dir, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            close(dir); dir = next;
        }
    }
    free(copy);
    struct stat st;
    if (dir < 0 || fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 077)) {
        if (dir >= 0) close(dir);
        free(name); return -1;
    }
    *name_out = name; *dir_out = dir;
    return 0;
}
static int seal(const uint8_t key[32], uint8_t record[RECORD_SIZE]) {
    unsigned size = 0;
    return HMAC(EVP_sha256(), key, 32, record, RECORD_SIZE - 32,
                record + RECORD_SIZE - 32, &size) && size == 32;
}
static int record_build(const keystone_workflow_local_config_t *c,
                        const keystone_workflow_local_proof_t *p,
                        uint8_t record[RECORD_SIZE]) {
    memset(record, 0, RECORD_SIZE);
    memcpy(record, magic, sizeof(magic));
    record[8] = KEYSTONE_WORKFLOW_LOCAL_VERSION;
    put64(record + 16, p->tip);
    put64(record + 24, p->epoch);
    put64(record + 32, p->qpr1_applied_index);
    put64(record + 40, p->principal_generation);
    put64(record + 48, p->last_workflow_index);
    put64(record + 56, p->projected_index);
    identity_digest(c, record + 64);
    stable_digest(record + 64, p, record + 96);
    memcpy(record + 128, p->prefix_digest, 32);
    memcpy(record + 160, p->row_digest, 32);
    SHA256_CTX h;
    SHA256_Init(&h);
    SHA256_Update(&h, p->nonce, 32);
    SHA256_Update(&h, p->nonce_evidence, 32);
    SHA256_Final(record + 192, &h);
    return seal(c->checkpoint_key, record);
}
static keystone_workflow_result_t checkpoint_check(int dir, const char *name,
                            const uint8_t current[RECORD_SIZE], const uint8_t key[32],
                            int exact) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? KEYSTONE_WORKFLOW_OK : KEYSTONE_WORKFLOW_IO_ERROR;
    struct stat st;
    uint8_t saved[RECORD_SIZE], mac[RECORD_SIZE];
    int valid = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_uid == geteuid() && !(st.st_mode & 077) && st.st_size == RECORD_SIZE;
    if (valid) {
        size_t at = 0;
        while (at < sizeof(saved)) {
            ssize_t got = read(fd, saved + at, sizeof(saved) - at);
            if (got <= 0) { valid = 0; break; }
            at += (size_t)got;
        }
    }
    close(fd);
    if (!valid) return KEYSTONE_WORKFLOW_CORRUPT;
    memcpy(mac, saved, sizeof(mac));
    if (!seal(key, mac) || CRYPTO_memcmp(mac + 224, saved + 224, 32) ||
        memcmp(saved, magic, 8) || saved[8] != KEYSTONE_WORKFLOW_LOCAL_VERSION ||
        memcmp(saved + 9, current + 9, 7) ||
        CRYPTO_memcmp(saved + 64, current + 64, 32)) return KEYSTONE_WORKFLOW_CORRUPT;
    /* Replay may advance a valid older checkpoint; inspection may not. */
    if (exact && CRYPTO_memcmp(saved + 16, current + 16, 176))
        return KEYSTONE_WORKFLOW_STALE;
    if (get64(saved + 16) > get64(current + 16) ||
        get64(saved + 24) != get64(current + 24) ||
        get64(saved + 32) > get64(current + 32) ||
        get64(saved + 40) > get64(current + 40) ||
        get64(saved + 48) > get64(current + 48) ||
        get64(saved + 56) > get64(current + 56)) return KEYSTONE_WORKFLOW_STALE;
    if (get64(saved + 16) == get64(current + 16) &&
        (CRYPTO_memcmp(saved + 96, current + 96, 96) ||
         get64(saved + 32) != get64(current + 32) ||
         get64(saved + 40) != get64(current + 40))) return KEYSTONE_WORKFLOW_STALE;
    return KEYSTONE_WORKFLOW_OK;
}
static keystone_workflow_result_t checkpoint_write(int dir, const char *name,
                                                  const uint8_t record[RECORD_SIZE]) {
    static unsigned long counter;
    char temp[80];
    int fd = -1;
    for (unsigned i = 0; i < 16; ++i) {
        int n = snprintf(temp, sizeof(temp), ".kwfl-%ld-%lu", (long)getpid(),
                         __sync_add_and_fetch(&counter, 1));
        if (n <= 0 || (size_t)n >= sizeof(temp)) return KEYSTONE_WORKFLOW_IO_ERROR;
        fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return KEYSTONE_WORKFLOW_IO_ERROR;
    size_t at = 0;
    int failed = 0;
    while (at < RECORD_SIZE) {
        ssize_t n = write(fd, record + at, RECORD_SIZE - at);
        if (n <= 0) { failed = 1; break; }
        at += (size_t)n;
    }
    if (!failed) failed = fsync(fd) != 0;
    if (close(fd) != 0) failed = 1;
    struct stat st;
    if (!failed && fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0)
        failed = !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077);
    else if (!failed && errno != ENOENT) failed = 1;
    if (!failed) failed = renameat(dir, temp, dir, name) != 0;
    if (!failed) failed = fsync(dir) != 0;
    if (failed) unlinkat(dir, temp, 0);
    return failed ? KEYSTONE_WORKFLOW_IO_ERROR : KEYSTONE_WORKFLOW_OK;
}
static keystone_workflow_result_t fresh_replay(const keystone_workflow_local_config_t *c,
    keystone_workflow_local_fetch_fn fetch, void *context,
    keystone_workflow_local_principal_fn qpr1, void *qpr1_context,
    keystone_workflow_index_t **out, keystone_workflow_local_proof_t *proof) {
    *out = NULL;
    uint8_t nonce[32], frame[KEYSTONE_WORKFLOW_QLP2_MAX_BYTES];
    keystone_workflow_index_t *ix = NULL;
    keystone_workflow_result_t r = KEYSTONE_WORKFLOW_CORRUPT;
    size_t length = sizeof(frame);
    memset(proof, 0, sizeof(*proof));
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) goto done;
    if (fetch(context, c, nonce, frame, &length, proof) != 0 ||
        length > sizeof(frame) || length < 8 || !proof_ok(c, proof, nonce)) {
        r = KEYSTONE_WORKFLOW_STALE;
        goto done;
    }
    ix = keystone_workflow_index_create(0);
    if (!ix) { r = KEYSTONE_WORKFLOW_NO_MEMORY; goto done; }
    r = keystone_workflow_index_bind_history(ix, c->history);
    principal_check_t checker = {.decode = qpr1, .context = qpr1_context,
                                 .proof = proof};
    memcpy(checker.designated, proof->principal_body_digest, 32);
    if (r == KEYSTONE_WORKFLOW_OK)
        r = keystone_workflow_qlp2_project(ix, frame, length, c->group, c->history,
                c->epoch, nonce, c->tip, principal_check, &checker);
    if (r == KEYSTONE_WORKFLOW_OK &&
        (checker.matches != 1 || !inspect_rows(frame, length, proof))) r = KEYSTONE_WORKFLOW_STALE;
    uint8_t digest[32];
    if (r == KEYSTONE_WORKFLOW_OK)
        r = keystone_workflow_index_materialized_digest_v2(ix, 0, digest);
    if (r == KEYSTONE_WORKFLOW_OK && CRYPTO_memcmp(digest, proof->row_digest, 32))
        r = KEYSTONE_WORKFLOW_STALE;
    if (r == KEYSTONE_WORKFLOW_OK) { *out = ix; ix = NULL; }
done:
    keystone_workflow_index_destroy(ix);
    OPENSSL_cleanse(frame, sizeof(frame));
    OPENSSL_cleanse(nonce, sizeof(nonce));
    if (r != KEYSTONE_WORKFLOW_OK) memset(proof, 0, sizeof(*proof));
    return r;
}
keystone_workflow_result_t keystone_workflow_local_replay(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t **out_index, keystone_workflow_local_proof_t *out_proof) {
    if (!out_index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    *out_index = NULL;
    if (out_proof) memset(out_proof, 0, sizeof(*out_proof));
    if (!config_ok(config) || !fetch || !canonical_qpr1 || !out_proof)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    int dir;
    char *name;
    if (parent_open(config->checkpoint_path, &dir, &name)) return KEYSTONE_WORKFLOW_IO_ERROR;
    keystone_workflow_local_proof_t proof;
    keystone_workflow_index_t *ix = NULL;
    keystone_workflow_result_t r = fresh_replay(config, fetch, fetch_context,
                                               canonical_qpr1, qpr1_context, &ix, &proof);
    if (r == KEYSTONE_WORKFLOW_OK) {
        uint8_t record[RECORD_SIZE];
        if (!record_build(config, &proof, record)) r = KEYSTONE_WORKFLOW_CORRUPT;
        else r = checkpoint_check(dir, name, record, config->checkpoint_key, 0);
        if (r == KEYSTONE_WORKFLOW_OK) r = checkpoint_write(dir, name, record);
    }
    close(dir); free(name);
    if (r == KEYSTONE_WORKFLOW_OK) { *out_index = ix; *out_proof = proof; }
    else keystone_workflow_index_destroy(ix);
    return r;
}
/* shortcut: 1 MiB rejected-file retention ceiling; raise only if the v6
 * checkpoint format grows beyond the fixed 256-byte record. */
static keystone_workflow_result_t retain_rejected(int dir, const char *name) {
    size_t name_len = strlen(name);
    if (name_len > SIZE_MAX - 10) return KEYSTONE_WORKFLOW_IO_ERROR;
    char *rejected = malloc(name_len + 10);
    if (!rejected) return KEYSTONE_WORKFLOW_NO_MEMORY;
    memcpy(rejected, name, name_len);
    memcpy(rejected + name_len, ".rejected", 10);
    int source = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (source < 0) { free(rejected); return KEYSTONE_WORKFLOW_IO_ERROR; }
    struct stat st;
    if (fstat(source, &st) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077) ||
        st.st_size < 1 || st.st_size > 1024 * 1024) {
        close(source); free(rejected); return KEYSTONE_WORKFLOW_IO_ERROR;
    }
    int target = openat(dir, rejected, O_WRONLY | O_CREAT | O_EXCL |
                        O_CLOEXEC | O_NOFOLLOW, 0600);
    if (target < 0) { close(source); free(rejected); return KEYSTONE_WORKFLOW_IO_ERROR; }
    char bytes[4096];
    off_t remaining = st.st_size;
    int failed = 0;
    while (remaining && !failed) {
        size_t wanted = remaining < (off_t)sizeof(bytes) ? (size_t)remaining : sizeof(bytes);
        ssize_t got = read(source, bytes, wanted);
        if (got <= 0) { failed = 1; break; }
        size_t at = 0;
        while (at < (size_t)got) {
            ssize_t written = write(target, bytes + at, (size_t)got - at);
            if (written <= 0) { failed = 1; break; }
            at += (size_t)written;
        }
        remaining -= got;
    }
    struct stat again;
    if (!failed && (fstat(source, &again) || again.st_size != st.st_size ||
                    again.st_mtim.tv_sec != st.st_mtim.tv_sec ||
                    again.st_mtim.tv_nsec != st.st_mtim.tv_nsec)) failed = 1;
    if (!failed) failed = fsync(target) != 0;
    if (close(target) != 0) failed = 1;
    close(source);
    if (!failed) failed = fsync(dir) != 0;
    if (failed) unlinkat(dir, rejected, 0);
    free(rejected);
    return failed ? KEYSTONE_WORKFLOW_IO_ERROR : KEYSTONE_WORKFLOW_OK;
}
keystone_workflow_result_t keystone_workflow_local_recover_rejected(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t **out_index, keystone_workflow_local_proof_t *out_proof) {
    if (!out_index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    *out_index = NULL;
    if (out_proof) memset(out_proof, 0, sizeof(*out_proof));
    if (!config_ok(config) || !fetch || !canonical_qpr1 || !out_proof)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    int dir;
    char *name;
    if (parent_open(config->checkpoint_path, &dir, &name)) return KEYSTONE_WORKFLOW_IO_ERROR;
    keystone_workflow_index_t *ix = NULL;
    keystone_workflow_local_proof_t proof;
    keystone_workflow_result_t r = fresh_replay(config, fetch, fetch_context,
                                               canonical_qpr1, qpr1_context, &ix, &proof);
    if (r == KEYSTONE_WORKFLOW_OK) {
        uint8_t record[RECORD_SIZE];
        if (!record_build(config, &proof, record)) r = KEYSTONE_WORKFLOW_CORRUPT;
        else {
            keystone_workflow_result_t old = checkpoint_check(dir, name, record,
                                                              config->checkpoint_key, 0);
            if (old == KEYSTONE_WORKFLOW_OK) r = KEYSTONE_WORKFLOW_STALE;
            else if ((r = retain_rejected(dir, name)) == KEYSTONE_WORKFLOW_OK)
                r = checkpoint_write(dir, name, record);
        }
    }
    close(dir); free(name);
    if (r == KEYSTONE_WORKFLOW_OK) { *out_index = ix; *out_proof = proof; }
    else keystone_workflow_index_destroy(ix);
    return r;
}
keystone_workflow_result_t keystone_workflow_local_check(
    const keystone_workflow_local_config_t *config,
    keystone_workflow_local_fetch_fn fetch, void *fetch_context,
    keystone_workflow_local_principal_fn canonical_qpr1, void *qpr1_context,
    keystone_workflow_index_t *index, const keystone_workflow_local_proof_t *prior) {
    if (!config_ok(config) || !fetch || !canonical_qpr1 || !index || !prior)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    int dir;
    char *name;
    if (parent_open(config->checkpoint_path, &dir, &name)) return KEYSTONE_WORKFLOW_IO_ERROR;
    keystone_workflow_index_t *fresh = NULL;
    keystone_workflow_local_proof_t now;
    keystone_workflow_result_t r = fresh_replay(config, fetch, fetch_context,
                                               canonical_qpr1, qpr1_context, &fresh, &now);
    if (r == KEYSTONE_WORKFLOW_OK) {
        uint8_t previous[RECORD_SIZE], current[RECORD_SIZE], digest[32];
        if (!record_build(config, prior, previous) || !record_build(config, &now, current))
            r = KEYSTONE_WORKFLOW_CORRUPT;
        else if (memcmp(previous + 16, current + 16, 176) ||
                 keystone_workflow_index_materialized_digest_v2(index, 0, digest) != KEYSTONE_WORKFLOW_OK ||
                 CRYPTO_memcmp(digest, now.row_digest, 32)) r = KEYSTONE_WORKFLOW_STALE;
        else r = checkpoint_check(dir, name, current, config->checkpoint_key, 1);
        /* A missing checkpoint cannot make local readiness true. */
        if (r == KEYSTONE_WORKFLOW_OK) {
            int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) r = KEYSTONE_WORKFLOW_STALE;
            else close(fd);
        }
    }
    keystone_workflow_index_destroy(fresh);
    close(dir); free(name);
    return r;
}
