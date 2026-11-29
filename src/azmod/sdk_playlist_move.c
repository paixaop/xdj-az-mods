/* SPDX-License-Identifier: GPL-3.0-only */
/* The JUCE message thread reserves the existing editor slot. EP147's USB
 * library thread performs the edit using the same writer, journal and backup
 * as a knob drop. SDK requests never enter the gesture's UI completion path. */
enum playlist_move_phase {
    PLAYLIST_QUEUED,
    PLAYLIST_ARMED,
    PLAYLIST_TRANSFERRING,
    PLAYLIST_FINISHED
};

enum playlist_job_kind {
    PLAYLIST_MOVE,
    PLAYLIST_COPY,
    PLAYLIST_EDIT
};

struct playlist_job {
    az_playlist_move_v1 request;
    az_playlist_copy_v1 copy;
    az_playlist_edit_v1 edit;
    uint32_t *copy_positions;
    uint32_t stick;
    enum playlist_job_kind kind;
    struct st_source source;
    struct st_source destination;
    uint64_t id;
    long long deadline;
    char owner[33];
    enum playlist_move_phase phase;
    az_playlist_move_result_v1 result;
    az_playlist_copy_result_v1 copy_result;
    az_playlist_edit_result_v1 edit_result;
};

static pthread_mutex_t g_playlist_mu = PTHREAD_MUTEX_INITIALIZER;
static struct playlist_job g_playlist;
static void playlist_finish_cross_copy(void);

static bool playlist_editor_ready(void) {
    return atomic_load_explicit(&g_reorder_enabled, memory_order_acquire) != 0;
}

static bool playlist_positions_valid(const az_playlist_move_v1 *q) {
    return q->from && q->to && q->from != q->to;
}

static bool playlist_move_valid(const az_playlist_move_v1 *q) {
    return q && q->size >= sizeof *q && q->version == AZ_DATA_VERSION &&
           q->stick < 2 && q->playlist_id && playlist_positions_valid(q) && q->revision && q->entry_id;
}

static bool playlist_source_matches(uint32_t stick, uint64_t generation, uint64_t library,
                                    struct st_source *source) {
    return st_source_read((int) stick, source) == AZ_OK &&
           generation == source->ref.source_generation && library == source->ref.library_id;
}

static int playlist_queue_locked(const char *owner, const struct playlist_job *job, uint64_t *receipt) {
    if (g_playlist.id && g_playlist.phase != PLAYLIST_FINISHED)
        return AZ_BUSY;
    if (g_playlist.id == UINT64_MAX)
        return AZ_LIMIT;
    uint64_t id = g_playlist.id + 1;
    g_playlist = *job;
    g_playlist.id = id;
    g_playlist.deadline = drag_now_ms() + MV_DEADLINE_MS;
    g_playlist.phase = PLAYLIST_QUEUED;
    snprintf(g_playlist.owner, sizeof g_playlist.owner, "%s", owner);
    *receipt = id;
    return AZ_PENDING;
}

static int playlist_submit(const char *owner, const struct playlist_job *job, uint64_t *receipt) {
    pthread_mutex_lock(&g_playlist_mu);
    int rc = playlist_queue_locked(owner, job, receipt);
    pthread_mutex_unlock(&g_playlist_mu);
    return rc;
}

static int playlist_queue(const char *owner, const az_playlist_move_v1 *request, uint64_t *receipt) {
    if (!receipt || !playlist_move_valid(request))
        return AZ_INVALID;
    if (!playlist_editor_ready())
        return AZ_UNSUPPORTED;
    struct playlist_job job = {.request = *request, .stick = request->stick};
    if (!playlist_source_matches(job.stick, request->source_generation, request->library_id, &job.source))
        return AZ_STALE;
    return playlist_submit(owner, &job, receipt);
}

static int playlist_poll_locked(const char *owner, uint64_t id, enum playlist_job_kind kind) {
    if (id != g_playlist.id || strcmp(owner, g_playlist.owner) || kind != g_playlist.kind)
        return AZ_STALE;
    return g_playlist.phase == PLAYLIST_FINISHED ? AZ_OK : AZ_PENDING;
}

static int playlist_poll(const char *owner, uint64_t id, az_playlist_move_result_v1 *out) {
    if (!id || !out || out->size < sizeof *out || out->version != AZ_DATA_VERSION)
        return AZ_INVALID;
    pthread_mutex_lock(&g_playlist_mu);
    int rc = playlist_poll_locked(owner, id, PLAYLIST_MOVE);
    if (rc == AZ_OK)
        *out = g_playlist.result;
    pthread_mutex_unlock(&g_playlist_mu);
    return rc;
}

static bool copy_destination_valid(const az_playlist_copy_v1 *q) {
    return q->folder_id && q->folder_name[0] && memchr(q->folder_name, 0, sizeof q->folder_name);
}

static bool copy_request_valid(const az_playlist_copy_v1 *q) {
    return q && q->size >= sizeof *q && q->version == AZ_DATA_VERSION && q->stick < 2 &&
           q->playlist_id && q->revision && q->count && q->positions && copy_destination_valid(q);
}

static bool copy_permutation(const uint32_t *positions, uint32_t count, unsigned char *seen) {
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t position = positions[i];
        if (!position || position > count || seen[position - 1])
            return false;
        seen[position - 1] = 1;
    }
    return true;
}

static int copy_own_positions(struct playlist_job *job, const uint32_t *positions, uint32_t count) {
    size_t bytes = count * sizeof *job->copy_positions;
    job->copy_positions = calloc(1, bytes + count);
    if (!job->copy_positions)
        return AZ_FAILED;
    memcpy(job->copy_positions, positions, bytes);
    unsigned char *seen = (unsigned char *) (job->copy_positions + count);
    return copy_permutation(job->copy_positions, count, seen) ? AZ_OK : AZ_INVALID;
}

static int playlist_copy_queue(const char *owner, const az_playlist_copy_v1 *q, uint64_t *receipt) {
    if (!receipt || !copy_request_valid(q))
        return AZ_INVALID;
    if (q->count > AZ_PLAYLIST_COPY_LIMIT)
        return AZ_LIMIT;
    if (!playlist_editor_ready())
        return AZ_UNSUPPORTED;
    struct playlist_job job = {.copy = *q, .stick = q->stick, .kind = PLAYLIST_COPY};
    if (!playlist_source_matches(job.stick, q->source_generation, q->library_id, &job.source))
        return AZ_STALE;
    int rc = copy_own_positions(&job, q->positions, q->count);
    job.copy.positions = job.copy_positions;
    if (rc == AZ_OK)
        rc = playlist_submit(owner, &job, receipt);
    if (rc != AZ_PENDING)
        free(job.copy_positions);
    return rc;
}

static int playlist_copy_poll(const char *owner, uint64_t id, az_playlist_copy_result_v1 *out) {
    if (!id || !out || out->size < sizeof *out || out->version != AZ_DATA_VERSION)
        return AZ_INVALID;
    pthread_mutex_lock(&g_playlist_mu);
    int rc = playlist_poll_locked(owner, id, PLAYLIST_COPY);
    if (rc == AZ_OK)
        *out = g_playlist.copy_result;
    pthread_mutex_unlock(&g_playlist_mu);
    return rc;
}

static void playlist_complete(int status, unsigned outcome, unsigned pdb) {
    g_playlist.result = (az_playlist_move_result_v1) {.size = sizeof g_playlist.result,
                                                      .version = AZ_DATA_VERSION,
                                                      .status = status,
                                                      .outcome = outcome,
                                                      .device_library = pdb};
    g_playlist.phase = PLAYLIST_FINISHED;
}

static void playlist_finish_positions(void) {
    free(g_playlist.copy_positions);
    g_playlist.copy_positions = NULL;
    g_playlist.copy.positions = NULL;
    g_playlist.edit.positions = NULL;
    g_playlist.phase = PLAYLIST_FINISHED;
}

static void playlist_copy_complete(const az_playlist_copy_result_v1 *result) {
    g_playlist.copy_result = *result;
    playlist_finish_positions();
}

static void playlist_edit_complete(const az_playlist_edit_result_v1 *result) {
    g_playlist.edit_result = *result;
    playlist_finish_positions();
}

static void playlist_expire(void) {
    if (g_playlist.phase == PLAYLIST_ARMED) {
        int armed = MV_SDK_ARMED;
        if (!atomic_compare_exchange_strong(&g_mv_state, &armed, MV_IDLE))
            return;
    }
    if (g_playlist.kind == PLAYLIST_EDIT) {
        az_playlist_edit_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION, .status = AZ_CANCELLED};
        playlist_edit_complete(&result);
    } else if (g_playlist.kind == PLAYLIST_COPY) {
        az_playlist_copy_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION, .status = AZ_CANCELLED};
        playlist_copy_complete(&result);
    } else {
        playlist_complete(AZ_CANCELLED, AZ_PLAYLIST_NOT_MOVED, AZ_PDB_NOT_ATTEMPTED);
    }
}

static void playlist_dispatch(void) {
    if (g_playlist.phase == PLAYLIST_TRANSFERRING) {
        playlist_finish_cross_copy();
        return;
    }
    if (!g_playlist.id || g_playlist.phase == PLAYLIST_FINISHED)
        return;
    if (drag_now_ms() >= g_playlist.deadline || !playlist_editor_ready()) {
        playlist_expire();
        return;
    }
    if (g_playlist.phase == PLAYLIST_QUEUED && atomic_load(&g_mv_state) == MV_IDLE &&
        !atomic_load_explicit(&g_drag_on, memory_order_acquire)) {
        g_playlist.phase = PLAYLIST_ARMED;
        atomic_store(&g_mv_state, MV_SDK_ARMED);
        atomic_store(&g_mv_kick, 1);
    }
}

static void playlist_sdk_tick(void) {
    if (pthread_mutex_trylock(&g_playlist_mu) != 0)
        return;
    playlist_dispatch();
    pthread_mutex_unlock(&g_playlist_mu);
}

static void *playlist_connection(void *server, unsigned *media) {
    uintptr_t svc = 0, lib = 0, db = 0, conn = 0, magic = 0;
    if (mlserver_chain(server, &svc, &lib, &db, media) ||
        !own_q(db + SQLDB_CONN, &conn) || !conn ||
        !own_q(conn + SQLITE_MAGIC_Q, &magic) || (unsigned) magic != SQLITE_MAGIC_OPEN)
        return NULL;
    return (void *) conn;
}

static bool playlist_claim_locked(void *conn, struct playlist_job *job) {
    if (atomic_load(&g_mv_state) != MV_SDK_ARMED || drag_now_ms() >= g_playlist.deadline)
        return false;
    char mount[1024];
    if (!cp_mount_of(conn, mount, sizeof mount) || strcmp(mount, g_playlist.source.mount))
        return false;
    *job = g_playlist;
    atomic_store(&g_mv_state, MV_SDK_TAKEN);
    return true;
}

static bool playlist_claim(void *conn, struct playlist_job *job) {
    if (!conn || pthread_mutex_trylock(&g_playlist_mu) != 0)
        return false;
    bool claimed = playlist_claim_locked(conn, job);
    pthread_mutex_unlock(&g_playlist_mu);
    return claimed;
}

static bool playlist_connection_current(void *conn) {
    int (*file_control)(void *, const char *, int, void *);
    *(void **) &file_control = dlsym(RTLD_DEFAULT, "sqlite3_file_control");
    int moved = 1;
    return file_control && file_control(conn, "main", 20 /* SQLITE_FCNTL_HAS_MOVED */, &moved) == 0 && !moved;
}

static bool playlist_database_current(void *conn, const struct st_source *source) {
    const char *(*filename)(void *, const char *);
    *(void **) &filename = dlsym(RTLD_DEFAULT, "sqlite3_db_filename");
    const char *path = filename ? filename(conn, "main") : NULL;
    struct stat disk;
    /* A new export can occupy the same path while the native server retains
     * its old open database. Check the backing SQLite file as well. */
    return path && stat(path, &disk) == 0 && (uint64_t) disk.st_dev == source->device &&
           (uint64_t) disk.st_ino == source->inode && playlist_connection_current(conn);
}

static bool playlist_current(void *conn, const struct playlist_job *job) {
    struct st_source current;
    return st_source_read((int) job->stick, &current) == AZ_OK &&
           st_resolution_source_equal(&current, &job->source) &&
           playlist_database_current(conn, &current);
}

static int playlist_verify_order(void *conn, const az_playlist_move_v1 *q, az_playlist_entry_v1 *entry) {
    az_playlist_order_v1 order = {0};
    int rc = playlist_order_query(conn, q->playlist_id, q->from - 1, entry, 1, &order);
    if (rc != AZ_OK)
        return rc;
    if (order.revision != q->revision || !order.returned || entry->entry_id != q->entry_id)
        return AZ_STALE;
    return q->to <= order.total ? AZ_OK : AZ_INVALID;
}

static int playlist_write_ready(void *conn, const struct playlist_job *job) {
    if (!playlist_editor_ready() || !playlist_current(conn, job))
        return AZ_STALE;
    if (atomic_load_explicit(&g_drag_on, memory_order_acquire) ||
        !az_storage_sql_ready() || !sq_resolve() || g_sq.get_autocommit(conn) != 1)
        return AZ_BUSY;
    return AZ_OK;
}
static bool playlist_moved(void *conn, const az_playlist_move_v1 *q) {
    az_playlist_order_v1 order = {0};
    az_playlist_entry_v1 entry = {0};
    return playlist_order_query(conn, q->playlist_id, q->to - 1, &entry, 1, &order) == AZ_OK &&
           order.returned == 1 && entry.entry_id == q->entry_id;
}

static int playlist_run_native(void *server, unsigned media, const az_playlist_move_v1 *q, uint32_t track) {
    g_mv = (typeof(g_mv)) {.op = MV_OP_MOVE, .pl = q->playlist_id, .cid = track, .from = q->from, .to = q->to, .media = media};
    t_pst_own++;
    int rc = mv_execute(server, NULL);
    t_pst_own--;
    return rc;
}

static void playlist_execute(void *server, void *conn, unsigned media, const struct playlist_job *job) {
    az_playlist_entry_v1 entry = {0};
    int status = playlist_write_ready(conn, job);
    if (status == AZ_OK)
        status = playlist_verify_order(conn, &job->request, &entry);
    unsigned outcome = AZ_PLAYLIST_NOT_MOVED, pdb = AZ_PDB_NOT_ATTEMPTED;
    if (status == AZ_OK) {
        outcome = AZ_PLAYLIST_UNCERTAIN;
        status = AZ_FAILED;
        if (playlist_run_native(server, media, &job->request, entry.track_id) == 0) {
            pdb = (unsigned) mv_pdb_sync_status(server);
            if (playlist_moved(conn, &job->request)) {
                outcome = AZ_PLAYLIST_MOVED;
                status = AZ_OK;
            }
        }
    }
    pthread_mutex_lock(&g_playlist_mu);
    playlist_complete(status, outcome, pdb);
    atomic_store(&g_mv_state, MV_IDLE);
    pthread_mutex_unlock(&g_playlist_mu);
}

#include "sdk_playlist_copy.c"
#include "sdk_playlist_tree.c"
#include "sdk_playlist_edit.c"
#include "sdk_playlist_edit_jobs.c"

static uintptr_t playlist_copy_cache(void *server) {
    uintptr_t svc = 0, lib = 0, db = 0, cache = 0;
    unsigned media = 0;
    if (mlserver_chain(server, &svc, &lib, &db, &media) || !own_q(svc + INFOUPD_CACHE, &cache))
        return 0;
    return cache;
}

static void playlist_publish_copy(void *server, void *conn, uintptr_t cache,
                                  az_playlist_copy_result_v1 *result) {
    lib_invalidate(cache, conn, NULL);
    g_mv.op = MV_OP_PLCOPY;
    result->device_library = (unsigned) mv_pdb_sync_status(server);
}

static int playlist_write_copy(void *conn, const struct playlist_job *job, unsigned media,
                               az_playlist_copy_result_v1 *result) {
    jr_clear();
    g_jr.media = media;
    snprintf(g_jr_desc, sizeof g_jr_desc, "%s", "Save ordered playlist");
    int status = playlist_copy_write(conn, &job->copy, result);
    if (result->outcome == AZ_PLAYLIST_CREATED)
        jr_after(conn, 0);
    else
        jr_clear();
    return status;
}

static void playlist_execute_copy(void *server, void *conn, unsigned media, const struct playlist_job *job) {
    az_playlist_copy_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION};
    result.status = playlist_write_ready(conn, job);
    if (result.status == AZ_OK) {
        uintptr_t cache = playlist_copy_cache(server);
        result.status = cache ? playlist_write_copy(conn, job, media, &result) : AZ_FAILED;
        if (result.outcome == AZ_PLAYLIST_CREATED)
            playlist_publish_copy(server, conn, cache, &result);
    }
    pthread_mutex_lock(&g_playlist_mu);
    playlist_copy_complete(&result);
    atomic_store(&g_mv_state, MV_IDLE);
    pthread_mutex_unlock(&g_playlist_mu);
}

static void playlist_sdk_native(void *server) {
    if (atomic_load(&g_mv_state) != MV_SDK_ARMED)
        return;
    unsigned media = 0;
    void *conn = playlist_connection(server, &media);
    struct playlist_job job;
    if (!playlist_claim(conn, &job))
        return;
    if (job.kind == PLAYLIST_EDIT)
        playlist_execute_edit(server, conn, media, &job, playlist_copy_cache(server));
    else if (job.kind == PLAYLIST_COPY)
        playlist_execute_copy(server, conn, media, &job);
    else
        playlist_execute(server, conn, media, &job);
}
