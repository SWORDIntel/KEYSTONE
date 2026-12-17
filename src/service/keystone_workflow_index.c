/* Metadata-only workflow candidate index.
 * Licensed under SRSL-1.0; see the repository LICENSE. */
#include "keystone_workflow_index.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#error "Workflow checkpoints require O_NOFOLLOW"
#endif

#define SNAPSHOT_VERSION 3u
#define SNAPSHOT_CERTIFIED_VERSION 4u
#define SNAPSHOT_V2_VERSION 5u
#define SNAPSHOT_V2_CERT_SIZE 328u
#define SNAPSHOT_V2_HEADER_SIZE (SNAPSHOT_HEADER_SIZE + SNAPSHOT_V2_CERT_SIZE)
_Static_assert(sizeof(keystone_workflow_certification_v2_t) == SNAPSHOT_V2_CERT_SIZE,
               "v2 certification IPC/checkpoint layout changed");
_Static_assert(offsetof(keystone_workflow_certification_v2_t, prefix_digest) == 176 &&
               offsetof(keystone_workflow_certification_v2_t, qcf1_frame_hash) == 208 &&
               offsetof(keystone_workflow_certification_v2_t, qor1_tip_hash) == 240 &&
               offsetof(keystone_workflow_certification_v2_t, materialized_digest) == 272 &&
               offsetof(keystone_workflow_certification_v2_t, workflow_global_index) == 304 &&
               offsetof(keystone_workflow_certification_v2_t, replay_index) == 312 &&
               offsetof(keystone_workflow_certification_v2_t, origin_tip_index) == 320,
               "v2 certification member offsets changed");
#define SNAPSHOT_HEADER_SIZE 68u
#define SNAPSHOT_CERT_SIZE 176u
#define SNAPSHOT_CERT_HEADER_SIZE (SNAPSHOT_HEADER_SIZE + SNAPSHOT_CERT_SIZE)
_Static_assert(sizeof(keystone_workflow_certification_t) == SNAPSHOT_CERT_SIZE,
               "workflow certification IPC layout must match v1 checkpoint encoding");
#define SNAPSHOT_ENTRY_SIZE 60u
#define SNAPSHOT_TRAILER_SIZE 4u
#define SNAPSHOT_SEAL_SIZE 32u
#define SNAPSHOT_FLAG_AUTHENTICATED 0x00000001u
#define SNAPSHOT_MAX_ENTRIES (8u * 1024u * 1024u)
static const unsigned char snapshot_magic[8] = {'K','W','F','I','D','X','0','3'};
static const unsigned char certified_magic[8] = {'K','W','F','I','D','X','0','4'};
static const unsigned char v2_magic[8] = {'K','W','F','I','D','X','0','5'};

struct keystone_workflow_index {
    pthread_mutex_t lock;
    keystone_workflow_entry_t *entries; /* Tenant, type, owner, opaque ID. */
    size_t count;
    size_t capacity;
    uint64_t watermark;
    unsigned char history_id[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE];
    int history_bound;
    int history_verified;
    int offline_untrusted;
    int needs_prefix_proof;
    int has_seal;
    unsigned char seal[SNAPSHOT_SEAL_SIZE];
    keystone_workflow_certification_t certification;
    int certified;
    int certified_checkpoint;
    keystone_workflow_certification_v2_t certification_v2;
    int v2_certified;
    int v2_checkpoint;
    int v2_durable;
    keystone_workflow_entry_t *stage_entries;
    size_t stage_count;
    size_t stage_capacity;
    uint64_t stage_watermark;
    int stage_active;
    int stage_changed; /* False means stage still shares published entries. */
};

static void put_u32(unsigned char *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(value >> (8 * i));
}

static void put_u64(unsigned char *p, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(value >> (8 * i));
}

static uint32_t get_u32(const unsigned char *p) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static uint64_t get_u64(const unsigned char *p) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= (uint64_t)p[i] << (8 * i);
    return value;
}

static void encode_cert(unsigned char out[SNAPSHOT_CERT_SIZE],
                        const keystone_workflow_certification_t *cert) {
    put_u32(out, cert->version);
    put_u32(out + 4, cert->reserved);
    memcpy(out + 8, cert->source_id, 32);
    memcpy(out + 40, cert->group_id, 32);
    memcpy(out + 72, cert->history_id, 32);
    memcpy(out + 104, cert->proof_digest, 32);
    put_u64(out + 136, cert->writer_epoch);
    put_u64(out + 144, cert->config_generation);
    put_u64(out + 152, cert->index_generation);
    put_u64(out + 160, cert->principal_generation);
    put_u64(out + 168, cert->watermark);
}

static void decode_cert(keystone_workflow_certification_t *cert,
                        const unsigned char in[SNAPSHOT_CERT_SIZE]) {
    memset(cert, 0, sizeof(*cert));
    cert->version = get_u32(in);
    cert->reserved = get_u32(in + 4);
    memcpy(cert->source_id, in + 8, 32);
    memcpy(cert->group_id, in + 40, 32);
    memcpy(cert->history_id, in + 72, 32);
    memcpy(cert->proof_digest, in + 104, 32);
    cert->writer_epoch = get_u64(in + 136);
    cert->config_generation = get_u64(in + 144);
    cert->index_generation = get_u64(in + 152);
    cert->principal_generation = get_u64(in + 160);
    cert->watermark = get_u64(in + 168);
}

static void encode_cert_v2(unsigned char out[SNAPSHOT_V2_CERT_SIZE],
                           const keystone_workflow_certification_v2_t *cert) {
    encode_cert(out, &cert->base);
    memcpy(out + 176, cert->prefix_digest, 32);
    memcpy(out + 208, cert->qcf1_frame_hash, 32);
    memcpy(out + 240, cert->qor1_tip_hash, 32);
    memcpy(out + 272, cert->materialized_digest, 32);
    put_u64(out + 304, cert->workflow_global_index);
    put_u64(out + 312, cert->replay_index);
    put_u64(out + 320, cert->origin_tip_index);
}

static void decode_cert_v2(keystone_workflow_certification_v2_t *cert,
                           const unsigned char in[SNAPSHOT_V2_CERT_SIZE]) {
    memset(cert, 0, sizeof(*cert));
    decode_cert(&cert->base, in);
    memcpy(cert->prefix_digest, in + 176, 32);
    memcpy(cert->qcf1_frame_hash, in + 208, 32);
    memcpy(cert->qor1_tip_hash, in + 240, 32);
    memcpy(cert->materialized_digest, in + 272, 32);
    cert->workflow_global_index = get_u64(in + 304);
    cert->replay_index = get_u64(in + 312);
    cert->origin_tip_index = get_u64(in + 320);
}

static int v2_equal(const keystone_workflow_certification_v2_t *a,
                    const keystone_workflow_certification_v2_t *b) {
    unsigned char left[SNAPSHOT_V2_CERT_SIZE], right[SNAPSHOT_V2_CERT_SIZE];
    encode_cert_v2(left, a);
    encode_cert_v2(right, b);
    return memcmp(left, right, sizeof(left)) == 0;
}

/* The sealed QCF1 hash audits the publication-time signed frame. A fresh
 * nonce-bound challenge changes per request; source identity must not. */
static int v2_same_identity(const keystone_workflow_certification_v2_t *a,
                            const keystone_workflow_certification_v2_t *b) {
    unsigned char left[SNAPSHOT_V2_CERT_SIZE], right[SNAPSHOT_V2_CERT_SIZE];
    encode_cert_v2(left, a);
    encode_cert_v2(right, b);
    memset(left + 208, 0, 32);
    memset(right + 208, 0, 32);
    return memcmp(left, right, sizeof(left)) == 0;
}

static int nonzero32(const unsigned char id[32]) {
    unsigned char bits = 0;
    for (size_t i = 0; i < 32; ++i) bits |= id[i];
    return bits != 0;
}

static int v2_valid(const keystone_workflow_certification_v2_t *cert) {
    if (!cert || cert->base.version != KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION ||
        cert->base.reserved || !cert->base.writer_epoch ||
        !cert->base.config_generation || !cert->base.index_generation ||
        !cert->base.principal_generation || !cert->origin_tip_index ||
        cert->origin_tip_index != cert->base.watermark ||
        cert->workflow_global_index > cert->origin_tip_index ||
        cert->replay_index > cert->workflow_global_index ||
        !nonzero32(cert->base.source_id) || !nonzero32(cert->base.group_id) ||
        !nonzero32(cert->base.history_id) || !nonzero32(cert->base.proof_digest) ||
        !nonzero32(cert->prefix_digest) || !nonzero32(cert->qcf1_frame_hash) ||
        !nonzero32(cert->qor1_tip_hash) || !nonzero32(cert->materialized_digest))
        return 0;
    return 1;
}

static int cert_valid(const keystone_workflow_certification_t *cert) {
    if (!cert || cert->version != KEYSTONE_WORKFLOW_CERTIFICATION_VERSION ||
        cert->reserved || !cert->writer_epoch || !cert->config_generation ||
        !cert->index_generation || !cert->principal_generation) return 0;
    const unsigned char *ids[] = {cert->source_id, cert->group_id,
                                  cert->history_id, cert->proof_digest};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        int nonzero = 0;
        for (size_t j = 0; j < 32; ++j) nonzero |= ids[i][j];
        if (!nonzero) return 0;
    }
    return 1;
}

static int cert_equal(const keystone_workflow_certification_t *a,
                      const keystone_workflow_certification_t *b) {
    unsigned char left[SNAPSHOT_CERT_SIZE], right[SNAPSHOT_CERT_SIZE];
    encode_cert(left, a);
    encode_cert(right, b);
    return memcmp(left, right, sizeof(left)) == 0;
}

static int cert_transition(const keystone_workflow_index_t *index,
                           const keystone_workflow_certification_t *cert) {
    if (index->certification.version != KEYSTONE_WORKFLOW_CERTIFICATION_VERSION)
        return 1;
    const keystone_workflow_certification_t *old = &index->certification;
    return memcmp(old->source_id, cert->source_id, 32) == 0 &&
           memcmp(old->group_id, cert->group_id, 32) == 0 &&
           cert->writer_epoch >= old->writer_epoch &&
           cert->config_generation >= old->config_generation &&
           cert->index_generation >= old->index_generation &&
           cert->principal_generation >= old->principal_generation &&
           cert->watermark >= old->watermark &&
           (cert->watermark != old->watermark ||
            memcmp(old->proof_digest, cert->proof_digest, 32) == 0);
}

static uint32_t crc_table[256];
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;

static void init_crc_table(void) {
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
        crc_table[i] = crc;
    }
}

static uint32_t crc_bytes(uint32_t crc, const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        crc = crc_table[(crc ^ bytes[i]) & 0xffu] ^ (crc >> 8);
    return crc;
}

static void encode_entry(unsigned char out[SNAPSHOT_ENTRY_SIZE],
                         const keystone_workflow_entry_t *entry) {
    memcpy(out, entry->record_id.bytes, 16);
    memcpy(out + 16, entry->owner_id.bytes, 16);
    put_u32(out + 32, entry->workflow_type);
    put_u32(out + 36, entry->tenant);
    put_u32(out + 40, entry->classification);
    put_u32(out + 44, entry->sci);
    put_u32(out + 48, entry->flags);
    put_u64(out + 52, entry->due_at);
}

static void decode_entry(keystone_workflow_entry_t *entry,
                         const unsigned char in[SNAPSHOT_ENTRY_SIZE]) {
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->record_id.bytes, in, 16);
    memcpy(entry->owner_id.bytes, in + 16, 16);
    entry->workflow_type = get_u32(in + 32);
    entry->tenant = get_u32(in + 36);
    entry->classification = get_u32(in + 40);
    entry->sci = get_u32(in + 44);
    entry->flags = get_u32(in + 48);
    entry->due_at = get_u64(in + 52);
}

static int write_all(int fd, const void *buffer, size_t size) {
    const unsigned char *p = buffer;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buffer, size_t size) {
    unsigned char *p = buffer;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* Walk directory components without following symlinks. The final component
 * is opened relative to the resulting descriptor, also with O_NOFOLLOW. */
static int snapshot_parent(const char *path, int *dir_out, char **name_out) {
    if (!path || !*path || path[strlen(path) - 1] == '/') return -1;
    char *copy = strdup(path);
    if (!copy) return -1;
    char *slash = strrchr(copy, '/');
    char *name = strdup(slash ? slash + 1 : copy);
    if (!name || !*name || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0) {
        free(name);
        free(copy);
        return -1;
    }
    int dir = open(path[0] == '/' ? "/" : ".",
                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) { free(name); free(copy); return -1; }
    if (slash) {
        *slash = '\0';
        char *save = NULL;
        for (char *part = strtok_r(copy, "/", &save); part;
             part = strtok_r(NULL, "/", &save)) {
            if (strcmp(part, ".") == 0) continue;
            if (strcmp(part, "..") == 0) { close(dir); free(name); free(copy); return -1; }
            int next = openat(dir, part,
                              O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (next < 0) { close(dir); free(name); free(copy); return -1; }
            close(dir);
            dir = next;
        }
    }
    free(copy);
    *dir_out = dir;
    *name_out = name;
    return 0;
}

static int uuid_compare(const keystone_uuid_t *a, const keystone_uuid_t *b) {
    return memcmp(a->bytes, b->bytes, sizeof(a->bytes));
}

static int uuid_nil(const keystone_uuid_t *id) {
    static const keystone_uuid_t nil = {{0}};
    return uuid_compare(id, &nil) == 0;
}

static int entry_compare(const keystone_workflow_entry_t *a,
                         const keystone_workflow_entry_t *b) {
    if (a->tenant != b->tenant) return a->tenant < b->tenant ? -1 : 1;
    if (a->workflow_type != b->workflow_type)
        return a->workflow_type < b->workflow_type ? -1 : 1;
    int owner = uuid_compare(&a->owner_id, &b->owner_id);
    if (owner) return owner;
    if (a->due_at != b->due_at) return a->due_at < b->due_at ? -1 : 1;
    return uuid_compare(&a->record_id, &b->record_id);
}

static size_t lower_bound(const keystone_workflow_entry_t *entries,
                          size_t count, const keystone_workflow_entry_t *key) {
    size_t left = 0, right = count;
    while (left < right) {
        size_t mid = left + (right - left) / 2;
        if (entry_compare(&entries[mid], key) < 0) left = mid + 1;
        else right = mid;
    }
    return left;
}

static int same_identity(const keystone_workflow_entry_t *a,
                         const keystone_workflow_entry_t *b) {
    return uuid_compare(&a->owner_id, &b->owner_id) == 0 &&
           a->workflow_type == b->workflow_type && a->tenant == b->tenant;
}

static keystone_workflow_result_t apply_event(
    keystone_workflow_entry_t *entries, size_t *count,
    const keystone_workflow_event_t *event,
    keystone_workflow_entry_t *old_entry, int *had_old) {
    const keystone_workflow_entry_t *candidate = &event->entry;
    /* Record IDs must remain globally unique, even if a later event claims a
     * different partition. Writes can be linear; reads must stay bounded. */
    size_t pos = 0;
    for (; pos < *count; ++pos)
        if (uuid_compare(&entries[pos].record_id, &candidate->record_id) == 0)
            break;
    int found = pos < *count;
    if (found && !same_identity(&entries[pos], candidate))
        return KEYSTONE_WORKFLOW_CONFLICT;
    if (had_old) *had_old = found;
    if (found && old_entry) *old_entry = entries[pos];
    if (event->tombstone) {
        if (found) {
            memmove(&entries[pos], &entries[pos + 1],
                    (*count - pos - 1) * sizeof(*entries));
            --*count;
        }
    } else if (found) {
        /* An updated deadline changes the sorted key. Reinsert it. */
        memmove(&entries[pos], &entries[pos + 1],
                (*count - pos - 1) * sizeof(*entries));
        --*count;
        pos = lower_bound(entries, *count, candidate);
        memmove(&entries[pos + 1], &entries[pos],
                (*count - pos) * sizeof(*entries));
        entries[pos] = *candidate;
        ++*count;
    } else {
        pos = lower_bound(entries, *count, candidate);
        memmove(&entries[pos + 1], &entries[pos],
                (*count - pos) * sizeof(*entries));
        entries[pos] = *candidate;
        ++*count;
    }
    return KEYSTONE_WORKFLOW_OK;
}

keystone_workflow_index_t *keystone_workflow_index_create(
    uint64_t initial_watermark) {
    /* A nonzero empty index would falsely claim that historical rows exist. */
    if (initial_watermark != 0) return NULL;
    keystone_workflow_index_t *index = calloc(1, sizeof(*index));
    if (!index) return NULL;
    if (pthread_mutex_init(&index->lock, NULL) != 0) {
        free(index);
        return NULL;
    }
    return index;
}

void keystone_workflow_index_destroy(keystone_workflow_index_t *index) {
    if (!index) return;
    pthread_mutex_destroy(&index->lock);
    free(index->entries);
    free(index->stage_entries);
    free(index);
}

keystone_workflow_result_t keystone_workflow_index_bind_history(
    keystone_workflow_index_t *index,
    const uint8_t identity[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE]) {
    if (!index || !identity) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    if (index->history_bound &&
        memcmp(index->history_id, identity, sizeof(index->history_id)) != 0) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_CONFLICT;
    }
    /* Matching genesis alone does not attest the saved committed prefix.
     * Until an authenticated prefix proof is implemented, offline-loaded
     * checkpoints cannot be unsealed for live reads or writes. */
    if (index->needs_prefix_proof) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (!index->history_bound) {
        memcpy(index->history_id, identity, sizeof(index->history_id));
        index->history_bound = 1;
    }
    index->history_verified = 1;
    pthread_mutex_unlock(&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

int keystone_workflow_index_history_verified(keystone_workflow_index_t *index) {
    if (!index) return 0;
    pthread_mutex_lock(&index->lock);
    int verified = index->history_verified;
    pthread_mutex_unlock(&index->lock);
    return verified;
}

keystone_workflow_result_t keystone_workflow_index_mark_offline_untrusted(
    keystone_workflow_index_t *index) {
    if (!index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_STALE;
    if (index->history_bound && index->history_verified &&
        !index->needs_prefix_proof && !index->watermark && !index->count &&
        !index->stage_active && !index->certified && !index->v2_certified &&
        !index->certification.version && !index->certification_v2.base.version) {
        index->offline_untrusted = 1;
        result = KEYSTONE_WORKFLOW_OK;
    }
    pthread_mutex_unlock(&index->lock);
    return result;
}

static keystone_workflow_result_t validate_batch(
    uint64_t from_exclusive, uint64_t through_inclusive,
    const keystone_workflow_event_t *events, size_t count) {
    if ((count && !events) || count > KEYSTONE_WORKFLOW_BATCH_MAX ||
        through_inclusive <= from_exclusive)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    for (size_t i = 0; i < count; ++i) {
        if (events[i].committed_seq <= from_exclusive ||
            events[i].committed_seq > through_inclusive ||
            (i && events[i].committed_seq < events[i - 1].committed_seq) ||
            uuid_nil(&events[i].entry.record_id) ||
            events[i].entry.workflow_type == 0 || events[i].tombstone > 1)
            return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
        for (size_t j = 0; j < i; ++j)
            if (events[i].committed_seq == events[j].committed_seq &&
                uuid_compare(&events[i].entry.record_id,
                             &events[j].entry.record_id) == 0)
                return KEYSTONE_WORKFLOW_CONFLICT;
    }
    return KEYSTONE_WORKFLOW_OK;
}

keystone_workflow_result_t keystone_workflow_index_ingest_batch(
    keystone_workflow_index_t *index, uint64_t from_exclusive,
    uint64_t through_inclusive,
    const keystone_workflow_event_t *events, size_t count) {
    if (!index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    keystone_workflow_result_t validity =
        validate_batch(from_exclusive, through_inclusive, events, count);
    if (validity != KEYSTONE_WORKFLOW_OK) return validity;

    pthread_mutex_lock(&index->lock);
    if (!index->history_verified) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (index->stage_active) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_CONFLICT;
    }
    if (through_inclusive <= index->watermark) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_DUPLICATE;
    }
    if (from_exclusive != index->watermark) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_GAP;
    }
    if (count == 0) {
        index->watermark = through_inclusive;
        index->certified = 0;
        index->v2_certified = index->v2_durable = 0;
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_OK;
    }
    if (count > (SIZE_MAX / sizeof(*index->entries)) - index->count) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_NO_MEMORY;
    }
    size_t capacity = index->count + count;
    keystone_workflow_entry_t *staged = malloc(capacity * sizeof(*staged));
    if (!staged) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_NO_MEMORY;
    }
    if (index->count)
        memcpy(staged, index->entries, index->count * sizeof(*staged));
    size_t staged_count = index->count;
    keystone_workflow_result_t status = KEYSTONE_WORKFLOW_OK;
    for (size_t i = 0; i < count; ++i) {
        status = apply_event(staged, &staged_count, &events[i], NULL, NULL);
        if (status != KEYSTONE_WORKFLOW_OK) break;
    }
    if (status == KEYSTONE_WORKFLOW_OK) {
        free(index->entries);
        index->entries = staged;
        index->capacity = capacity;
        index->count = staged_count;
        index->watermark = through_inclusive;
        index->certified = 0;
        index->v2_certified = index->v2_durable = 0;
    } else {
        free(staged);
    }
    pthread_mutex_unlock(&index->lock);
    return status;
}

keystone_workflow_result_t keystone_workflow_index_stage_batch(
    keystone_workflow_index_t *index, uint64_t from_exclusive,
    uint64_t through_inclusive,
    const keystone_workflow_event_t *events, size_t count) {
    if (!index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    keystone_workflow_result_t validity =
        validate_batch(from_exclusive, through_inclusive, events, count);
    if (validity != KEYSTONE_WORKFLOW_OK) return validity;
    pthread_mutex_lock(&index->lock);
    if (!index->history_verified) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    uint64_t current = index->stage_active ? index->stage_watermark
                                           : index->watermark;
    if (through_inclusive <= current) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_DUPLICATE;
    }
    if (from_exclusive != current) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_GAP;
    }
    if (count) {
        size_t base_count = index->stage_changed ? index->stage_count
                                                 : index->count;
        if (count > (SIZE_MAX / sizeof(*index->entries)) - base_count ||
            count > SIZE_MAX / sizeof(keystone_workflow_entry_t)) {
            pthread_mutex_unlock(&index->lock);
            return KEYSTONE_WORKFLOW_NO_MEMORY;
        }
        /* A failed chunk must leave the prior stage intact. Keep one undo
         * record per event instead of copying the entire staged index. */
        struct workflow_undo {
            keystone_workflow_entry_t before;
            int existed;
        };
        struct workflow_undo *undo = calloc(count, sizeof(*undo));
        if (!undo) {
            pthread_mutex_unlock(&index->lock);
            return KEYSTONE_WORKFLOW_NO_MEMORY;
        }
        keystone_workflow_entry_t *next = index->stage_entries;
        size_t capacity = index->stage_capacity;
        if (!index->stage_changed) {
            capacity = base_count + count;
            next = malloc(capacity * sizeof(*next));
            if (next && base_count)
                memcpy(next, index->entries, base_count * sizeof(*next));
        } else if (capacity < base_count + count) {
            size_t needed = base_count + count;
            size_t increment = capacity / 8;
            if (increment < KEYSTONE_WORKFLOW_BATCH_MAX)
                increment = KEYSTONE_WORKFLOW_BATCH_MAX;
            if (increment > SIZE_MAX / sizeof(*next) - capacity)
                capacity = needed;
            else {
                capacity += increment;
                if (capacity < needed) capacity = needed;
            }
            next = realloc(next, capacity * sizeof(*next));
        }
        if (!next) {
            free(undo);
            pthread_mutex_unlock(&index->lock);
            return KEYSTONE_WORKFLOW_NO_MEMORY;
        }
        /* realloc may have moved a previously staged buffer. Its logical
         * state and watermark remain unchanged until the whole chunk passes. */
        if (index->stage_changed) {
            index->stage_entries = next;
            index->stage_capacity = capacity;
        }
        size_t next_count = base_count;
        keystone_workflow_result_t result = KEYSTONE_WORKFLOW_OK;
        size_t applied = 0;
        for (; applied < count; ++applied) {
            result = apply_event(next, &next_count, &events[applied],
                                 &undo[applied].before,
                                 &undo[applied].existed);
            if (result != KEYSTONE_WORKFLOW_OK) break;
        }
        if (result != KEYSTONE_WORKFLOW_OK) {
            while (applied) {
                --applied;
                keystone_workflow_event_t reverse = {
                    .entry = undo[applied].existed
                        ? undo[applied].before : events[applied].entry,
                    .tombstone = !undo[applied].existed,
                };
                /* Reversing successful events in order cannot conflict, and
                 * the buffer already has room for the pre-chunk state. */
                (void)apply_event(next, &next_count, &reverse, NULL, NULL);
            }
            if (!index->stage_changed) free(next);
            free(undo);
            pthread_mutex_unlock(&index->lock);
            return result;
        }
        free(undo);
        index->stage_entries = next;
        index->stage_count = next_count;
        index->stage_capacity = capacity;
        index->stage_changed = 1;
    } else if (!index->stage_active) {
        index->stage_count = index->count;
    }
    index->stage_watermark = through_inclusive;
    index->stage_active = 1;
    pthread_mutex_unlock(&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

static keystone_workflow_result_t publish_locked(
    keystone_workflow_index_t *index, uint64_t expected_target) {
    if (!expected_target) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    if (!index->history_verified) return KEYSTONE_WORKFLOW_STALE;
    if (!index->stage_active || index->stage_watermark != expected_target)
        return KEYSTONE_WORKFLOW_CONFLICT;
    if (index->stage_changed) {
        free(index->entries);
        index->entries = index->stage_entries;
        index->capacity = index->stage_count;
        index->count = index->stage_count;
        index->stage_entries = NULL;
    }
    index->watermark = expected_target;
    index->stage_count = 0;
    index->stage_capacity = 0;
    index->stage_watermark = 0;
    index->stage_active = 0;
    index->stage_changed = 0;
    return KEYSTONE_WORKFLOW_OK;
}

keystone_workflow_result_t keystone_workflow_index_publish(
    keystone_workflow_index_t *index, uint64_t expected_target) {
    if (!index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = publish_locked(index, expected_target);
    if (result == KEYSTONE_WORKFLOW_OK) { index->certified = 0; index->v2_certified = 0; index->v2_durable = 0; }
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_certify(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *cert) {
    if (!index || !cert_valid(cert)) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_OK;
    if (!index->history_verified || index->needs_prefix_proof || index->offline_untrusted)
        result = KEYSTONE_WORKFLOW_STALE;
    else if (index->stage_active || cert->watermark != index->watermark ||
             memcmp(cert->history_id, index->history_id, 32) != 0 ||
             !cert_transition(index, cert))
        result = KEYSTONE_WORKFLOW_CONFLICT;
    else { index->certification = *cert; index->certified = 1; index->v2_certified = 0; index->v2_durable = 0; }
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_publish_certified(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *cert) {
    if (!index || !cert_valid(cert)) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result;
    if (index->offline_untrusted) result = KEYSTONE_WORKFLOW_STALE;
    else if (memcmp(cert->history_id, index->history_id, 32) != 0 ||
        !cert_transition(index, cert))
        result = KEYSTONE_WORKFLOW_CONFLICT;
    else {
        result = publish_locked(index, cert->watermark);
        if (result == KEYSTONE_WORKFLOW_OK) {
            index->certification = *cert;
            index->certified = 1;
            index->v2_certified = 0;
            index->v2_durable = 0;
        }
    }
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_check_readiness(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *expected,
    uint64_t required_watermark) {
    if (!index || !cert_valid(expected)) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result =
        index->history_verified && !index->needs_prefix_proof &&
        !index->offline_untrusted && index->certified &&
        index->watermark >= required_watermark &&
        index->watermark == index->certification.watermark &&
        cert_equal(&index->certification, expected)
        ? KEYSTONE_WORKFLOW_OK : KEYSTONE_WORKFLOW_STALE;
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_abort_stage(
    keystone_workflow_index_t *index) {
    if (!index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    free(index->stage_entries);
    index->stage_entries = NULL;
    index->stage_count = 0;
    index->stage_capacity = 0;
    index->stage_watermark = 0;
    index->stage_active = 0;
    index->stage_changed = 0;
    pthread_mutex_unlock(&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

uint64_t keystone_workflow_index_stage_watermark(
    keystone_workflow_index_t *index) {
    if (!index) return 0;
    pthread_mutex_lock(&index->lock);
    uint64_t watermark = index->history_verified && index->stage_active
        ? index->stage_watermark : 0;
    pthread_mutex_unlock(&index->lock);
    return watermark;
}

keystone_workflow_result_t keystone_workflow_index_ingest(
    keystone_workflow_index_t *index, const keystone_workflow_event_t *event) {
    if (!index || !event || event->committed_seq == 0)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    uint64_t current = keystone_workflow_index_watermark(index);
    if (event->committed_seq <= current) return KEYSTONE_WORKFLOW_DUPLICATE;
    if (current == UINT64_MAX || event->committed_seq != current + 1)
        return KEYSTONE_WORKFLOW_GAP;
    return keystone_workflow_index_ingest_batch(index, current,
                                                event->committed_seq, event, 1);
}

keystone_workflow_result_t keystone_workflow_index_page(
    keystone_workflow_index_t *index, const keystone_workflow_query_t *query,
    keystone_workflow_entry_t *out_entries, size_t capacity,
    keystone_workflow_page_t *out_page) {
    if (!index || !query || !out_entries || !out_page ||
        query->limit == 0 || query->limit > KEYSTONE_WORKFLOW_PAGE_MAX ||
        capacity < query->limit || query->cursor_valid > 1 ||
        query->descending > 1 ||
        (query->cursor_valid && query->expected_watermark == 0) ||
        query->workflow_type == 0)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    memset(out_page, 0, sizeof(*out_page));
    pthread_mutex_lock(&index->lock);
    if (!index->history_verified) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    out_page->watermark = index->watermark;
    if (index->watermark < query->required_seq) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (query->expected_watermark &&
        index->watermark != query->expected_watermark) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    keystone_workflow_entry_t seek = {0};
    seek.tenant = query->tenant;
    seek.workflow_type = query->workflow_type;
    seek.owner_id = query->owner_id;
    if (query->cursor_valid) {
        seek.due_at = query->cursor_due_at;
        seek.record_id = query->cursor;
    } else if (query->descending) {
        seek.due_at = query->max_due_at;
        memset(seek.record_id.bytes, 0xff, sizeof(seek.record_id.bytes));
    }
    size_t start = lower_bound(index->entries, index->count, &seek);
    if ((query->cursor_valid != query->descending) &&
        start < index->count &&
        entry_compare(&index->entries[start], &seek) == 0)
        ++start;
    size_t i = start;
    while (query->descending ? i > 0 : i < index->count) {
        const keystone_workflow_entry_t *entry =
            &index->entries[query->descending ? --i : i++];
        if (entry->tenant != query->tenant ||
            entry->workflow_type != query->workflow_type ||
            uuid_compare(&entry->owner_id, &query->owner_id) != 0)
            break;
        if (entry->due_at > query->max_due_at) {
            if (query->descending) continue;
            break;
        }
        if (entry->classification > query->max_classification ||
            ((entry->flags & KEYSTONE_RECORD_FLAG_SECURITY_SENSITIVE) &&
             query->max_classification < KEYSTONE_CLASSIFICATION_SECRET) ||
            (entry->sci & ~query->sci) != 0)
            continue;
        if (out_page->count == query->limit) {
            out_page->has_more = 1;
            break;
        }
        out_entries[out_page->count++] = *entry;
        out_page->next_cursor = entry->record_id;
        out_page->next_cursor_due_at = entry->due_at;
        out_page->next_cursor_valid = 1;
    }
    pthread_mutex_unlock(&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

uint64_t keystone_workflow_index_watermark(keystone_workflow_index_t *index) {
    if (!index) return 0;
    pthread_mutex_lock(&index->lock);
    uint64_t watermark = index->history_verified ? index->watermark : 0;
    pthread_mutex_unlock(&index->lock);
    return watermark;
}

/* Standard portable SHA-256 and HMAC-SHA256 for checkpoint authentication */
typedef struct {
    uint32_t state[8];
    uint64_t count;
    unsigned char buffer[64];
} ks_sha256_t;

static uint32_t ks_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static void ks_sha256_transform(uint32_t state[8], const unsigned char data[64]) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t W[64];
    for (int i = 0; i < 16; ++i) {
        W[i] = ((uint32_t)data[i * 4] << 24) |
               ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) |
               ((uint32_t)data[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ks_rotr32(W[i - 15], 7) ^ ks_rotr32(W[i - 15], 18) ^ (W[i - 15] >> 3);
        uint32_t s1 = ks_rotr32(W[i - 2], 17) ^ ks_rotr32(W[i - 2], 19) ^ (W[i - 2] >> 10);
        W[i] = W[i - 16] + s0 + W[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ks_rotr32(e, 6) ^ ks_rotr32(e, 11) ^ ks_rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + S1 + ch + K[i] + W[i];
        uint32_t S0 = ks_rotr32(a, 2) ^ ks_rotr32(a, 13) ^ ks_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void ks_sha256_init(ks_sha256_t *ctx) {
    ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
    ctx->count = 0;
}

static void ks_sha256_update(ks_sha256_t *ctx, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    size_t idx = (size_t)(ctx->count & 63);
    ctx->count += len;
    while (len > 0) {
        size_t take = 64 - idx;
        if (take > len) take = len;
        memcpy(&ctx->buffer[idx], p, take);
        p += take;
        len -= take;
        idx += take;
        if (idx == 64) {
            ks_sha256_transform(ctx->state, ctx->buffer);
            idx = 0;
        }
    }
}

static void ks_sha256_final(ks_sha256_t *ctx, unsigned char out[32]) {
    uint64_t total_bits = ctx->count * 8;
    size_t idx = (size_t)(ctx->count & 63);
    ctx->buffer[idx++] = 0x80;
    if (idx > 56) {
        memset(&ctx->buffer[idx], 0, 64 - idx);
        ks_sha256_transform(ctx->state, ctx->buffer);
        idx = 0;
    }
    memset(&ctx->buffer[idx], 0, 56 - idx);
    for (int i = 0; i < 8; ++i) {
        ctx->buffer[56 + i] = (unsigned char)(total_bits >> ((7 - i) * 8));
    }
    ks_sha256_transform(ctx->state, ctx->buffer);
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(ctx->state[i]);
    }
}

static void v2_rows_digest(const keystone_workflow_entry_t *entries, size_t count,
                           uint64_t watermark, unsigned char out[32]) {
    static const char domain[] = "KEYSTONE-workflow-v2-materialized";
    ks_sha256_t hash;
    unsigned char row[SNAPSHOT_ENTRY_SIZE], numeric[8];
    ks_sha256_init(&hash);
    ks_sha256_update(&hash, domain, sizeof(domain));
    put_u64(numeric, watermark);
    ks_sha256_update(&hash, numeric, sizeof(numeric));
    put_u64(numeric, count);
    ks_sha256_update(&hash, numeric, sizeof(numeric));
    for (size_t i = 0; i < count; ++i) {
        encode_entry(row, &entries[i]);
        ks_sha256_update(&hash, row, sizeof(row));
    }
    ks_sha256_final(&hash, out);
}

keystone_workflow_result_t keystone_workflow_index_materialized_digest_v2(
    keystone_workflow_index_t *index, int staged, uint8_t out[32]) {
    if (!index || !out) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_OK;
    if (!index->history_verified || index->needs_prefix_proof ||
        (staged && !index->stage_active)) result = KEYSTONE_WORKFLOW_STALE;
    else v2_rows_digest(staged && index->stage_changed ? index->stage_entries : index->entries,
                        staged ? index->stage_count : index->count,
                        staged ? index->stage_watermark : index->watermark, out);
    pthread_mutex_unlock(&index->lock);
    return result;
}

static int v2_base_transition(const keystone_workflow_certification_t *old,
                              const keystone_workflow_certification_v2_t *cert) {
    if (memcmp(old->source_id, cert->base.source_id, 32) ||
        memcmp(old->group_id, cert->base.group_id, 32) ||
        memcmp(old->history_id, cert->base.history_id, 32) ||
        cert->base.writer_epoch < old->writer_epoch ||
        cert->base.config_generation < old->config_generation ||
        cert->base.index_generation < old->index_generation ||
        cert->base.principal_generation < old->principal_generation ||
        cert->base.watermark < old->watermark ||
        (cert->base.watermark == old->watermark &&
         memcmp(old->proof_digest, cert->base.proof_digest, 32))) return 0;
    return 1;
}

static int v2_transition(const keystone_workflow_index_t *index,
                         const keystone_workflow_certification_v2_t *cert) {
    if (index->certification.version == KEYSTONE_WORKFLOW_CERTIFICATION_VERSION &&
        !v2_base_transition(&index->certification, cert)) return 0;
    if (index->certification_v2.base.version == KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION) {
        const keystone_workflow_certification_v2_t *previous = &index->certification_v2;
        if (!v2_base_transition(&previous->base, cert)) return 0;
        if (cert->workflow_global_index < previous->workflow_global_index ||
            cert->replay_index < previous->replay_index ||
            (cert->replay_index == previous->replay_index &&
             memcmp(cert->materialized_digest, previous->materialized_digest, 32)) ||
            (cert->base.watermark == previous->base.watermark &&
             (memcmp(cert->prefix_digest, previous->prefix_digest, 32) ||
              memcmp(cert->qor1_tip_hash, previous->qor1_tip_hash, 32)))) return 0;
    }
    return 1;
}

keystone_workflow_result_t keystone_workflow_index_certify_v2(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_v2_t *requested,
    keystone_workflow_source_proof_v2_fn source_proof, void *context,
    int publish_stage) {
    if (!index || !v2_valid(requested) || (publish_stage != 0 && publish_stage != 1))
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    if (!source_proof) return KEYSTONE_WORKFLOW_STALE;
    keystone_workflow_certification_v2_t verified = {0};
    if (source_proof(context, &verified) != 0 || !v2_valid(&verified) ||
        !v2_equal(&verified, requested)) return KEYSTONE_WORKFLOW_STALE;
    pthread_mutex_lock(&index->lock);
    unsigned char digest[32];
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_STALE;
    if (!index->history_verified || index->needs_prefix_proof ||
        index->offline_untrusted) goto done_v2_cert;
    if (memcmp(index->history_id, verified.base.history_id, 32) ||
        !v2_transition(index, &verified) ||
        (publish_stage ? (!index->stage_active ||
                          index->stage_watermark != verified.replay_index)
                       : (index->stage_active ||
                          index->watermark != verified.replay_index))) {
        result = KEYSTONE_WORKFLOW_CONFLICT;
        goto done_v2_cert;
    }
    v2_rows_digest(publish_stage && index->stage_changed ? index->stage_entries : index->entries,
                   publish_stage ? index->stage_count : index->count,
                   verified.replay_index, digest);
    if (memcmp(digest, verified.materialized_digest, 32)) {
        result = KEYSTONE_WORKFLOW_CONFLICT;
        goto done_v2_cert;
    }
    if (publish_stage) {
        result = publish_locked(index, verified.replay_index);
        if (result != KEYSTONE_WORKFLOW_OK) goto done_v2_cert;
    }
    index->certification_v2 = verified;
    index->v2_certified = 1;
    index->v2_durable = 0;
    index->certified = 0;
    result = KEYSTONE_WORKFLOW_OK;
done_v2_cert:
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_readiness_v2(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_v2_t *expected,
    uint64_t required_watermark,
    keystone_workflow_source_proof_v2_fn source_proof, void *context) {
    if (!index || !v2_valid(expected)) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    if (!source_proof) return KEYSTONE_WORKFLOW_STALE;
    keystone_workflow_certification_v2_t verified = {0};
    if (source_proof(context, &verified) != 0 || !v2_valid(&verified) ||
        !v2_equal(&verified, expected)) return KEYSTONE_WORKFLOW_STALE;
    pthread_mutex_lock(&index->lock);
    unsigned char digest[32];
    v2_rows_digest(index->entries, index->count, index->watermark, digest);
    keystone_workflow_result_t result = index->history_verified &&
        !index->needs_prefix_proof && !index->offline_untrusted &&
        index->v2_certified && index->v2_durable &&
        index->watermark >= required_watermark &&
        index->watermark == verified.replay_index &&
        verified.replay_index == verified.workflow_global_index &&
        memcmp(index->history_id, verified.base.history_id, 32) == 0 &&
        memcmp(digest, verified.materialized_digest, 32) == 0 &&
        v2_same_identity(&index->certification_v2, &verified)
        ? KEYSTONE_WORKFLOW_OK : KEYSTONE_WORKFLOW_STALE;
    pthread_mutex_unlock(&index->lock);
    return result;
}

static void ks_hmac_sha256(const unsigned char *key, size_t key_len,
                           const unsigned char *msg, size_t msg_len,
                           unsigned char out[32]) {
    unsigned char k_pad[64];
    unsigned char tk[32];
    if (key_len > 64) {
        ks_sha256_t t_ctx;
        ks_sha256_init(&t_ctx);
        ks_sha256_update(&t_ctx, key, key_len);
        ks_sha256_final(&t_ctx, tk);
        key = tk;
        key_len = 32;
    }
    memset(k_pad, 0x36, sizeof(k_pad));
    for (size_t i = 0; i < key_len; ++i) k_pad[i] ^= key[i];
    ks_sha256_t ctx;
    ks_sha256_init(&ctx);
    ks_sha256_update(&ctx, k_pad, 64);
    ks_sha256_update(&ctx, msg, msg_len);
    unsigned char inner_hash[32];
    ks_sha256_final(&ctx, inner_hash);

    memset(k_pad, 0x5c, sizeof(k_pad));
    for (size_t i = 0; i < key_len; ++i) k_pad[i] ^= key[i];
    ks_sha256_init(&ctx);
    ks_sha256_update(&ctx, k_pad, 64);
    ks_sha256_update(&ctx, inner_hash, 32);
    ks_sha256_final(&ctx, out);
}

static void certified_header(unsigned char header[SNAPSHOT_CERT_HEADER_SIZE],
                             uint64_t watermark, size_t count,
                             const unsigned char history_id[32],
                             const keystone_workflow_certification_t *cert) {
    memset(header, 0, SNAPSHOT_CERT_HEADER_SIZE);
    memcpy(header, certified_magic, sizeof(certified_magic));
    put_u32(header + 8, SNAPSHOT_CERTIFIED_VERSION);
    put_u64(header + 12, watermark);
    put_u64(header + 20, count);
    put_u32(header + 28, SNAPSHOT_ENTRY_SIZE);
    put_u32(header + 32, SNAPSHOT_FLAG_AUTHENTICATED);
    memcpy(header + 36, history_id, 32);
    encode_cert(header + SNAPSHOT_HEADER_SIZE, cert);
}

static void certified_seal(const uint8_t secret_key[32],
                           const unsigned char *header, size_t header_size,
                           const keystone_workflow_entry_t *entries, size_t count,
                           unsigned char seal[32]) {
    ks_sha256_t hash;
    unsigned char digest[32], row[SNAPSHOT_ENTRY_SIZE];
    ks_sha256_init(&hash);
    ks_sha256_update(&hash, header, header_size);
    for (size_t i = 0; i < count; ++i) {
        encode_entry(row, &entries[i]);
        ks_sha256_update(&hash, row, sizeof(row));
    }
    ks_sha256_final(&hash, digest);
    ks_hmac_sha256(secret_key, 32, digest, sizeof(digest), seal);
}

keystone_workflow_result_t keystone_workflow_index_compute_seal(
    const keystone_workflow_index_t *index,
    const uint8_t secret_key[32],
    uint8_t out_seal[32]) {
    if (!index || !secret_key || !out_seal) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock((pthread_mutex_t *)&index->lock);
    if (index->offline_untrusted ||
        (!index->certified && !index->v2_certified &&
        (index->certification.version == KEYSTONE_WORKFLOW_CERTIFICATION_VERSION ||
         index->certification_v2.base.version == KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION))) {
        pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (index->v2_certified) {
        unsigned char header[SNAPSHOT_V2_HEADER_SIZE] = {0};
        memcpy(header, v2_magic, sizeof(v2_magic));
        put_u32(header + 8, SNAPSHOT_V2_VERSION);
        put_u64(header + 12, index->watermark);
        put_u64(header + 20, index->count);
        put_u32(header + 28, SNAPSHOT_ENTRY_SIZE);
        put_u32(header + 32, SNAPSHOT_FLAG_AUTHENTICATED);
        memcpy(header + 36, index->history_id, 32);
        encode_cert_v2(header + SNAPSHOT_HEADER_SIZE, &index->certification_v2);
        certified_seal(secret_key, header, sizeof(header), index->entries, index->count, out_seal);
    } else if (index->certified) {
        unsigned char header[SNAPSHOT_CERT_HEADER_SIZE];
        certified_header(header, index->watermark, index->count,
                         index->history_id, &index->certification);
        certified_seal(secret_key, header, sizeof(header), index->entries, index->count, out_seal);
    } else {
        unsigned char msg[48];
        memcpy(msg, index->history_id, 32);
        put_u64(msg + 32, index->watermark);
        put_u64(msg + 40, (uint64_t)index->count);
        ks_hmac_sha256(secret_key, 32, msg, sizeof(msg), out_seal);
    }
    pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

static keystone_workflow_result_t save_snapshot_internal(
    keystone_workflow_index_t *index, const char *path,
    const uint8_t secret_key[32]) {
    if (!index || !path || !*path || sizeof(((keystone_uuid_t *)0)->bytes) != 16)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    if (!index->history_verified || !index->history_bound ||
        index->offline_untrusted ||
        (!index->certified && !index->v2_certified &&
         (index->certification.version == KEYSTONE_WORKFLOW_CERTIFICATION_VERSION ||
          index->certification_v2.base.version == KEYSTONE_WORKFLOW_CERTIFICATION_V2_VERSION))) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    size_t count = index->count;
    uint64_t watermark = index->watermark;
    unsigned char history_id[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE];
    memcpy(history_id, index->history_id, sizeof(history_id));
    int certified = index->certified;
    int v2 = index->v2_certified;
    keystone_workflow_certification_t cert = index->certification;
    keystone_workflow_certification_v2_t cert_v2 = index->certification_v2;
    if ((certified || v2) && !secret_key) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (count > SNAPSHOT_MAX_ENTRIES) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    }
    keystone_workflow_entry_t *copy = count ? malloc(count * sizeof(*copy)) : NULL;
    if (count && !copy) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_NO_MEMORY;
    }
    if (count) memcpy(copy, index->entries, count * sizeof(*copy));
    pthread_mutex_unlock(&index->lock);

    unsigned char seal[SNAPSHOT_SEAL_SIZE] = {0};
    uint32_t flags = 0;
    if (secret_key && !certified) {
        flags |= SNAPSHOT_FLAG_AUTHENTICATED;
        unsigned char msg[48];
        memcpy(msg, history_id, 32);
        put_u64(msg + 32, watermark);
        put_u64(msg + 40, (uint64_t)count);
        ks_hmac_sha256(secret_key, 32, msg, sizeof(msg), seal);
    }

    int dir = -1, fd = -1;
    char *name = NULL;
    if (snapshot_parent(path, &dir, &name) != 0) {
        free(copy);
        return KEYSTONE_WORKFLOW_IO_ERROR;
    }
    struct stat target, parent;
    if (v2 && (fstat(dir, &parent) != 0 || parent.st_uid != geteuid() ||
               (parent.st_mode & 077) != 0)) {
        close(dir); free(name); free(copy);
        return KEYSTONE_WORKFLOW_IO_ERROR;
    }
    int stat_result = fstatat(dir, name, &target, AT_SYMLINK_NOFOLLOW);
    if ((stat_result == 0 && !S_ISREG(target.st_mode)) ||
        (stat_result < 0 && errno != ENOENT)) {
        close(dir); free(name); free(copy);
        return KEYSTONE_WORKFLOW_IO_ERROR;
    }
    char temporary[80] = {0};
    static unsigned long serial;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        unsigned long value = __sync_add_and_fetch(&serial, 1);
        int length = snprintf(temporary, sizeof(temporary),
                              ".kwfi-%ld-%lu", (long)getpid(), value);
        if (length < 0 || (size_t)length >= sizeof(temporary)) break;
        fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_EXCL |
                    O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        close(dir); free(name); free(copy);
        return KEYSTONE_WORKFLOW_IO_ERROR;
    }
    pthread_once(&crc_once, init_crc_table);
    unsigned char header[SNAPSHOT_V2_HEADER_SIZE] = {0};
    size_t header_size = v2 ? SNAPSHOT_V2_HEADER_SIZE :
                         certified ? SNAPSHOT_CERT_HEADER_SIZE : SNAPSHOT_HEADER_SIZE;
    if (v2) {
        memcpy(header, v2_magic, sizeof(v2_magic));
        put_u32(header + 8, SNAPSHOT_V2_VERSION);
        put_u64(header + 12, watermark);
        put_u64(header + 20, count);
        put_u32(header + 28, SNAPSHOT_ENTRY_SIZE);
        put_u32(header + 32, SNAPSHOT_FLAG_AUTHENTICATED);
        memcpy(header + 36, history_id, 32);
        encode_cert_v2(header + SNAPSHOT_HEADER_SIZE, &cert_v2);
        certified_seal(secret_key, header, header_size, copy, count, seal);
        flags = SNAPSHOT_FLAG_AUTHENTICATED;
    } else if (certified) {
        certified_header(header, watermark, count, history_id, &cert);
        certified_seal(secret_key, header, header_size, copy, count, seal);
        flags = SNAPSHOT_FLAG_AUTHENTICATED;
    } else {
        memcpy(header, snapshot_magic, sizeof(snapshot_magic));
        put_u32(header + 8, SNAPSHOT_VERSION);
        put_u64(header + 12, watermark);
        put_u64(header + 20, count);
        put_u32(header + 28, SNAPSHOT_ENTRY_SIZE);
        put_u32(header + 32, flags);
        memcpy(header + 36, history_id, sizeof(history_id));
    }
    uint32_t crc = crc_bytes(UINT32_MAX, header, header_size);
    int failed = write_all(fd, header, header_size) != 0;
    for (size_t i = 0; i < count && !failed; ++i) {
        unsigned char row[SNAPSHOT_ENTRY_SIZE];
        encode_entry(row, &copy[i]);
        crc = crc_bytes(crc, row, sizeof(row));
        failed = write_all(fd, row, sizeof(row)) != 0;
    }
    unsigned char trailer[SNAPSHOT_TRAILER_SIZE];
    put_u32(trailer, crc ^ UINT32_MAX);
    if (!failed) failed = write_all(fd, trailer, sizeof(trailer)) != 0;
    if (!failed && (flags & SNAPSHOT_FLAG_AUTHENTICATED)) {
        failed = write_all(fd, seal, sizeof(seal)) != 0;
    }
    if (!failed) failed = fsync(fd) != 0;
    if (close(fd) != 0) failed = 1;
    if (!failed) {
        stat_result = fstatat(dir, name, &target, AT_SYMLINK_NOFOLLOW);
        if (stat_result == 0 && !S_ISREG(target.st_mode)) failed = 1;
        else if (stat_result < 0 && errno != ENOENT) failed = 1;
    }
    if (!failed) failed = renameat(dir, temporary, dir, name) != 0;
    if (!failed) failed = fsync(dir) != 0;
    if (failed) unlinkat(dir, temporary, 0);
    if (v2) {
        pthread_mutex_lock(&index->lock);
        if (!failed && index->v2_certified && index->watermark == watermark &&
            v2_equal(&index->certification_v2, &cert_v2)) index->v2_durable = 1;
        pthread_mutex_unlock(&index->lock);
    }
    close(dir);
    free(name);
    free(copy);
    return failed ? KEYSTONE_WORKFLOW_IO_ERROR : KEYSTONE_WORKFLOW_OK;
}

keystone_workflow_result_t keystone_workflow_index_save(
    keystone_workflow_index_t *index, const char *path) {
    return save_snapshot_internal(index, path, NULL);
}

keystone_workflow_result_t keystone_workflow_index_save_authenticated(
    keystone_workflow_index_t *index, const char *path,
    const uint8_t secret_key[32]) {
    if (!secret_key) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    return save_snapshot_internal(index, path, secret_key);
}

typedef struct { unsigned char bytes[16]; } checkpoint_id_t;

static int checkpoint_id_compare(const void *a, const void *b) {
    return memcmp(a, b, sizeof(checkpoint_id_t));
}

keystone_workflow_result_t keystone_workflow_index_load(
    const char *path, keystone_workflow_index_t **out_index) {
    if (!out_index) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    *out_index = NULL;
    if (!path || !*path || sizeof(((keystone_uuid_t *)0)->bytes) != 16)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    int dir = -1;
    char *name = NULL;
    if (snapshot_parent(path, &dir, &name) != 0)
        return KEYSTONE_WORKFLOW_IO_ERROR;
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat parent_stat;
    int parent_ok = fstat(dir, &parent_stat) == 0 &&
                    parent_stat.st_uid == geteuid() &&
                    (parent_stat.st_mode & 077) == 0;
    close(dir);
    free(name);
    if (fd < 0) return KEYSTONE_WORKFLOW_IO_ERROR;
    struct stat st;
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_CORRUPT;
    keystone_workflow_index_t *loaded = NULL;
    checkpoint_id_t *ids = NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        result = KEYSTONE_WORKFLOW_IO_ERROR;
        goto done;
    }
    if (st.st_size < (off_t)(SNAPSHOT_HEADER_SIZE + SNAPSHOT_TRAILER_SIZE) ||
        st.st_size > (off_t)(SNAPSHOT_V2_HEADER_SIZE +
                             (uint64_t)SNAPSHOT_MAX_ENTRIES * SNAPSHOT_ENTRY_SIZE +
                             SNAPSHOT_TRAILER_SIZE + SNAPSHOT_SEAL_SIZE))
        goto done;
    unsigned char header[SNAPSHOT_V2_HEADER_SIZE];
    if (read_all(fd, header, SNAPSHOT_HEADER_SIZE) != 0) goto done;
    int certified = memcmp(header, certified_magic, sizeof(certified_magic)) == 0 &&
                    get_u32(header + 8) == SNAPSHOT_CERTIFIED_VERSION;
    int v2 = memcmp(header, v2_magic, sizeof(v2_magic)) == 0 &&
             get_u32(header + 8) == SNAPSHOT_V2_VERSION;
    if (v2 && (!parent_ok || st.st_uid != geteuid() || (st.st_mode & 077) != 0)) goto done;
    size_t header_size = v2 ? SNAPSHOT_V2_HEADER_SIZE :
                         certified ? SNAPSHOT_CERT_HEADER_SIZE : SNAPSHOT_HEADER_SIZE;
    if ((certified || v2) && read_all(fd, header + SNAPSHOT_HEADER_SIZE,
                                      header_size - SNAPSHOT_HEADER_SIZE) != 0) goto done;
    uint64_t watermark = get_u64(header + 12);
    uint64_t count64 = get_u64(header + 20);
    uint32_t flags = get_u32(header + 32);
    if ((flags & ~SNAPSHOT_FLAG_AUTHENTICATED) != 0) goto done;
    uint64_t expected_size = header_size + count64 * SNAPSHOT_ENTRY_SIZE + SNAPSHOT_TRAILER_SIZE;
    if (flags & SNAPSHOT_FLAG_AUTHENTICATED) {
        expected_size += SNAPSHOT_SEAL_SIZE;
    }
    if ((!certified && !v2 && (memcmp(header, snapshot_magic, sizeof(snapshot_magic)) != 0 ||
                        get_u32(header + 8) != SNAPSHOT_VERSION)) ||
        ((certified || v2) && !(flags & SNAPSHOT_FLAG_AUTHENTICATED)) ||
        get_u32(header + 28) != SNAPSHOT_ENTRY_SIZE ||
        count64 > SNAPSHOT_MAX_ENTRIES ||
        (uint64_t)st.st_size != expected_size ||
        (count64 && watermark == 0))
        goto done;
    size_t count = (size_t)count64;
    loaded = keystone_workflow_index_create(0);
    if (!loaded) { result = KEYSTONE_WORKFLOW_NO_MEMORY; goto done; }
    memcpy(loaded->history_id, header + 36, sizeof(loaded->history_id));
    loaded->history_bound = 1;
    loaded->history_verified = 0;
    loaded->needs_prefix_proof = 1;
    if (v2) {
        decode_cert_v2(&loaded->certification_v2, header + SNAPSHOT_HEADER_SIZE);
        if (!v2_valid(&loaded->certification_v2) ||
            loaded->certification_v2.replay_index != watermark ||
            memcmp(loaded->certification_v2.base.history_id, loaded->history_id, 32))
            goto done;
        loaded->v2_certified = 1;
        loaded->v2_checkpoint = 1;
    } else if (certified) {
        decode_cert(&loaded->certification, header + SNAPSHOT_HEADER_SIZE);
        if (!cert_valid(&loaded->certification) ||
            loaded->certification.watermark != watermark ||
            memcmp(loaded->certification.history_id, loaded->history_id, 32) != 0)
            goto done;
        loaded->certified = 1;
        loaded->certified_checkpoint = 1;
    }
    if (count) {
        loaded->entries = calloc(count, sizeof(*loaded->entries));
        ids = malloc(count * sizeof(*ids));
        if (!loaded->entries || !ids) {
            result = KEYSTONE_WORKFLOW_NO_MEMORY;
            goto done;
        }
    }
    pthread_once(&crc_once, init_crc_table);
    uint32_t crc = crc_bytes(UINT32_MAX, header, header_size);
    for (size_t i = 0; i < count; ++i) {
        unsigned char row[SNAPSHOT_ENTRY_SIZE];
        if (read_all(fd, row, sizeof(row)) != 0) goto done;
        crc = crc_bytes(crc, row, sizeof(row));
        decode_entry(&loaded->entries[i], row);
        if (uuid_nil(&loaded->entries[i].record_id) ||
            loaded->entries[i].workflow_type == 0 ||
            (i && entry_compare(&loaded->entries[i - 1],
                                &loaded->entries[i]) >= 0))
            goto done;
        memcpy(ids[i].bytes, loaded->entries[i].record_id.bytes, 16);
    }
    unsigned char trailer[SNAPSHOT_TRAILER_SIZE];
    if (read_all(fd, trailer, sizeof(trailer)) != 0 ||
        get_u32(trailer) != (crc ^ UINT32_MAX))
        goto done;
    if (flags & SNAPSHOT_FLAG_AUTHENTICATED) {
        if (read_all(fd, loaded->seal, SNAPSHOT_SEAL_SIZE) != 0) goto done;
        loaded->has_seal = 1;
    }
    if (count) qsort(ids, count, sizeof(*ids), checkpoint_id_compare);
    for (size_t i = 1; i < count; ++i)
        if (checkpoint_id_compare(&ids[i - 1], &ids[i]) == 0) goto done;
    loaded->count = count;
    loaded->capacity = count;
    loaded->watermark = watermark;
    if (v2) {
        unsigned char digest[32];
        v2_rows_digest(loaded->entries, loaded->count, loaded->watermark, digest);
        if (memcmp(digest, loaded->certification_v2.materialized_digest, 32)) goto done;
    }
    *out_index = loaded;
    loaded = NULL;
    result = KEYSTONE_WORKFLOW_OK;
done:
    free(ids);
    keystone_workflow_index_destroy(loaded);
    close(fd);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_unseal_with_proof(
    keystone_workflow_index_t *index,
    const uint8_t history_id[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE],
    uint64_t verified_watermark,
    const uint8_t signature_or_hmac[32]) {
    if (!index || !history_id || !signature_or_hmac) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    if (!index->needs_prefix_proof && index->history_verified) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_OK;
    }
    if (index->watermark != verified_watermark) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_CONFLICT;
    }
    if (memcmp(index->history_id, history_id, KEYSTONE_WORKFLOW_HISTORY_ID_SIZE) != 0) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_CONFLICT;
    }
    if (index->certified_checkpoint || !index->has_seal) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    if (memcmp(index->seal, signature_or_hmac, SNAPSHOT_SEAL_SIZE) != 0) {
        pthread_mutex_unlock(&index->lock);
        return KEYSTONE_WORKFLOW_CONFLICT;
    }
    index->needs_prefix_proof = 0;
    index->history_verified = 1;
    pthread_mutex_unlock(&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

keystone_workflow_result_t keystone_workflow_index_unseal_v2(
    keystone_workflow_index_t *index, const uint8_t secret_key[32],
    keystone_workflow_source_proof_v2_fn source_proof, void *context) {
    if (!index || !secret_key) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    if (!source_proof) return KEYSTONE_WORKFLOW_STALE;
    keystone_workflow_certification_v2_t verified = {0};
    if (source_proof(context, &verified) != 0 || !v2_valid(&verified))
        return KEYSTONE_WORKFLOW_STALE;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_STALE;
    if (index->v2_checkpoint && index->needs_prefix_proof && index->has_seal &&
        v2_same_identity(&index->certification_v2, &verified)) {
        unsigned char header[SNAPSHOT_V2_HEADER_SIZE] = {0}, seal[32], digest[32];
        memcpy(header, v2_magic, sizeof(v2_magic));
        put_u32(header + 8, SNAPSHOT_V2_VERSION);
        put_u64(header + 12, index->watermark);
        put_u64(header + 20, index->count);
        put_u32(header + 28, SNAPSHOT_ENTRY_SIZE);
        put_u32(header + 32, SNAPSHOT_FLAG_AUTHENTICATED);
        memcpy(header + 36, index->history_id, 32);
        encode_cert_v2(header + SNAPSHOT_HEADER_SIZE, &index->certification_v2);
        certified_seal(secret_key, header, sizeof(header), index->entries, index->count, seal);
        v2_rows_digest(index->entries, index->count, index->watermark, digest);
        unsigned char different = 0;
        for (size_t i = 0; i < sizeof(seal); ++i)
            different |= seal[i] ^ index->seal[i];
        for (size_t i = 0; i < sizeof(digest); ++i)
            different |= digest[i] ^ verified.materialized_digest[i];
        if (!different) {
            index->needs_prefix_proof = 0;
            index->history_verified = 1;
            index->v2_durable = 1;
            result = KEYSTONE_WORKFLOW_OK;
        } else result = KEYSTONE_WORKFLOW_CONFLICT;
    }
    pthread_mutex_unlock(&index->lock);
    return result;
}

keystone_workflow_result_t keystone_workflow_index_unseal_certified(
    keystone_workflow_index_t *index,
    const keystone_workflow_certification_t *expected,
    const uint8_t secret_key[32]) {
    if (!index || !cert_valid(expected) || !secret_key)
        return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock(&index->lock);
    keystone_workflow_result_t result = KEYSTONE_WORKFLOW_STALE;
    if (index->certified_checkpoint && index->needs_prefix_proof &&
        index->has_seal && cert_equal(&index->certification, expected)) {
        unsigned char header[SNAPSHOT_CERT_HEADER_SIZE], seal[32];
        certified_header(header, index->watermark, index->count,
                         index->history_id, &index->certification);
        certified_seal(secret_key, header, sizeof(header), index->entries, index->count, seal);
        unsigned char different = 0;
        for (size_t i = 0; i < sizeof(seal); ++i)
            different |= seal[i] ^ index->seal[i];
        if (!different) {
            index->needs_prefix_proof = 0;
            index->history_verified = 1;
            result = KEYSTONE_WORKFLOW_OK;
        } else result = KEYSTONE_WORKFLOW_CONFLICT;
    }
    pthread_mutex_unlock(&index->lock);
    return result;
}

int keystone_workflow_index_is_sealed(const keystone_workflow_index_t *index) {
    if (!index) return 1;
    pthread_mutex_lock((pthread_mutex_t *)&index->lock);
    int sealed = index->needs_prefix_proof || !index->history_verified;
    pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
    return sealed;
}

keystone_workflow_result_t keystone_workflow_index_get_history_id(
    const keystone_workflow_index_t *index,
    uint8_t out_identity[KEYSTONE_WORKFLOW_HISTORY_ID_SIZE]) {
    if (!index || !out_identity) return KEYSTONE_WORKFLOW_BAD_ARGUMENT;
    pthread_mutex_lock((pthread_mutex_t *)&index->lock);
    if (!index->history_bound) {
        pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
        return KEYSTONE_WORKFLOW_STALE;
    }
    memcpy(out_identity, index->history_id, KEYSTONE_WORKFLOW_HISTORY_ID_SIZE);
    pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
    return KEYSTONE_WORKFLOW_OK;
}

uint64_t keystone_workflow_index_checkpoint_watermark(
    const keystone_workflow_index_t *index) {
    if (!index) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&index->lock);
    uint64_t wm = index->watermark;
    pthread_mutex_unlock((pthread_mutex_t *)&index->lock);
    return wm;
}

