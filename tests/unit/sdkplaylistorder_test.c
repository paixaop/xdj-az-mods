/* SPDX-License-Identifier: GPL-3.0-only */
#include <assert.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sqlite3.h>
#include <unistd.h>

#include "../../src/azmod/sdk_playlist_order.c"

static const char *database_path;
static char destination_path[1024];
static sqlite3 *destination_db;
static uint64_t generation = 4, signature = 8;
static bool quiet = true, source_present = true, fail_open;
static const char *native_mount = "/usb";
static bool current_owner = true;
static long long now_ms;
static unsigned moves, syncs;
static unsigned backups, refreshes;
static bool backup_fails, cache_missing;
static int writer_result, sync_result = AZ_PDB_CURRENT;

static int prepare(void *db, const char *sql, int n, void **out, const char **tail) {
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(db, sql, n, &statement, tail);
    *out = statement;
    return rc;
}
static int bind(void *s, int i, long long value) { return sqlite3_bind_int64(s, i, value); }
static int step(void *s) { return sqlite3_step(s); }
static long long integer(void *s, int i) { return sqlite3_column_int64(s, i); }
static const unsigned char *text(void *s, int i) { return sqlite3_column_text(s, i); }
static int finalize(void *s) { return sqlite3_finalize(s); }
static int close_db(void *db) { return sqlite3_close(db); }

const struct az_library_sql *az_storage_sql(void) {
    static const struct az_library_sql api = {
        .prepare = prepare, .bind_int64 = bind, .step = step, .col_int64 = integer, .col_text = text, .finalize = finalize, .close = close_db};
    return &api;
}
int az_storage_sql_ready(void) { return 1; }
void *sdk_db_open(const char *path) {
    sqlite3 *db = NULL;
    if (fail_open)
        return NULL;
    assert(sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    return db;
}
uint64_t st_disk_sig(const char *path) {
    assert(!strcmp(path, database_path) || !strcmp(path, destination_path));
    return signature;
}
int st_database_quiet(const char *path) {
    assert(!strcmp(path, database_path) || !strcmp(path, destination_path));
    return quiet;
}
int st_source_database(const struct st_source *source, char out[1024]) {
    assert(!strcmp(source->mount, "/usb") || !strcmp(source->mount, "/other"));
    snprintf(out, 1024, "%s", !strcmp(source->mount, "/usb") ? database_path : destination_path);
    return 1;
}
int st_source_read(int stick, struct st_source *out) {
    if (stick < 0 || stick > 1 || !source_present || (stick && !destination_db))
        return AZ_STALE;
    struct stat db;
    assert(stat(stick ? destination_path : database_path, &db) == 0);
    *out = (struct st_source) {.ref = {.source_generation = generation, .library_id = (uint64_t) (23 + stick)},
                               .device = (uint64_t) db.st_dev,
                               .inode = (uint64_t) db.st_ino,
                               .mount = "/usb"};
    if (stick)
        strcpy(out->mount, "/other");
    return AZ_OK;
}
int st_resolution_source_equal(const struct st_source *a, const struct st_source *b) {
    return a->ref.source_generation == b->ref.source_generation &&
           a->ref.library_id == b->ref.library_id && a->device == b->device && a->inode == b->inode &&
           !strcmp(a->mount, b->mount);
}

enum {
    MV_IDLE,
    MV_ARMED,
    MV_TAKEN,
    MV_DONE,
    MV_SDK_ARMED,
    MV_SDK_TAKEN,
    MV_OP_MOVE,
    MV_OP_PLCOPY,
    MV_OP_PLMOVE,
    MV_OP_UNDO
};
#define MV_DEADLINE_MS 2500
#define SQLDB_CONN 16
#define SQLITE_MAGIC_Q 24
#define SQLITE_MAGIC_OPEN 0xa5
#define INFOUPD_CACHE 32
#define FD_MAX 500
#define PL_TGT_NAME_MAX 96
#define PL_ATTR_FOLDER 1
#define PL_ATTR_LIST 0
static _Atomic int g_mv_state, g_mv_kick, g_reorder_enabled = 1, g_drag_on;
static struct {
    int op;
    unsigned pl, cid, from, to, media;
    int n;
    char name[PL_TGT_NAME_MAX];
} g_mv;
static int t_pst_own;
static sqlite3 *active;
static int autocommit(void *db) { return sqlite3_get_autocommit(db); }
static const struct {
    int (*get_autocommit)(void *);
    int (*prepare)(void *, const char *, int, void **, const char **);
    int (*bind_int64)(void *, int, long long);
    int (*step)(void *);
    long long (*column_int64)(void *, int);
    const unsigned char *(*column_text)(void *, int);
    int (*finalize)(void *);
} g_sq = {.get_autocommit = autocommit, .prepare = prepare, .bind_int64 = bind, .step = step, .column_int64 = integer, .column_text = text, .finalize = finalize};
static int sq_resolve(void) { return 1; }
static long long drag_now_ms(void) { return now_ms; }
static int mlserver_chain(void *server, uintptr_t *service, uintptr_t *library,
                          uintptr_t *db, unsigned *media) {
    assert(server == active);
    *service = *library = *db = (uintptr_t) active;
    *media = 258;
    return 0;
}
static bool own_q(uintptr_t address, uintptr_t *out) {
    uintptr_t offset = address - (uintptr_t) active;
    if (offset == INFOUPD_CACHE) {
        *out = cache_missing ? 0 : (uintptr_t) active;
        return true;
    }
    *out = offset == SQLDB_CONN ? (uintptr_t) active : SQLITE_MAGIC_OPEN;
    return true;
}
static int lp_exec(void *conn, const char *statement, FILE *log) {
    assert(!log);
    return sqlite3_exec(conn, statement, NULL, NULL, NULL);
}
static int lib_backup(void *conn, FILE *log) {
    assert(conn == active && !log && autocommit(conn));
    ++backups;
    return backup_fails ? -1 : 0;
}
static void lib_invalidate(uintptr_t cache, void *conn, FILE *log) {
    assert(conn == active && cache == (uintptr_t) active && !log && autocommit(conn));
    ++refreshes;
}
static int cp_mount_of(void *conn, char *out, size_t cap) {
    assert(conn == active);
    snprintf(out, cap, "%s", native_mount);
    return 1;
}
static void sql(const char *statement) {
    assert(sqlite3_exec(active, statement, NULL, NULL, NULL) == SQLITE_OK);
}
static void utf8_cut(char *s) { (void) s; } /* Tests use complete, short fixture strings. */
static void utf8_copy(char *out, size_t cap, const char *s) { snprintf(out, cap, "%s", s); }

#if defined(__clang__)
#define __atomic_load_n(pointer, order) __c11_atomic_load((pointer), (order))
#define __atomic_store_n(pointer, value, order) __c11_atomic_store((pointer), (value), (order))
#endif
#include SDK_PLAYLIST_NATIVE_INC
#if defined(__clang__)
#undef __atomic_load_n
#undef __atomic_store_n
#endif

static int test_native_edit(void *server, FILE *log) {
    if (g_mv.op == MV_OP_UNDO)
        return jr_undo((uintptr_t) server, (uintptr_t) server, log);
    jr_clear();
    g_jr.media = g_mv.media;
    int status = g_mv.op == MV_OP_PLCOPY ? mv_plcopy((uintptr_t) server, (uintptr_t) server, log)
                                         : mv_plmove((uintptr_t) server, (uintptr_t) server, log);
    if (!status)
        jr_after(server, 0);
    else
        jr_clear();
    return status;
}

static int mv_execute(void *server, FILE *log) {
    assert(server == active && !log && t_pst_own == 1);
    if (g_mv.op != MV_OP_MOVE)
        return test_native_edit(server, log);
    assert(g_mv.op == MV_OP_MOVE && g_mv.pl == 5 && g_mv.media == 258);
    assert(g_mv.from == 2 && g_mv.to == 3 && g_mv.cid == 11);
    ++moves;
    if (writer_result)
        return writer_result;
    sql("UPDATE playlist_content SET sequenceNo=CASE rowid WHEN 200 THEN 3 WHEN 300 THEN 2 "
        "ELSE sequenceNo END WHERE playlist_id=5");
    return 0;
}
static FILE *azlog_open(const char *path, const char *mode) {
    assert(strstr(path, "azmod-libspool") && !strcmp(mode, "a"));
    return NULL;
}
static int ls_pdb_sync_root(void *conn, const char *root, const char *src, const char *why, FILE *log) {
    assert(conn == active && !t_pst_own && !src && !log);
    assert(!strcmp(root, "/usb") && strstr(why, "edit op "));
    ++syncs;
    return sync_result == AZ_PDB_FAILED ? -1 : 0;
}
#include "../../src/azmod/playlist_device_sync.c"

enum {
    CP_IDLE,
    CP_COPYING,
    CP_SDK_DONE,
    CPK_FOLDER,
    CPK_PLAYLIST
};
static struct {
    atomic_int state, done_n;
    int ntrk, nnode;
    unsigned kind, src_pl, src_media, dst_pl, dst_attr;
    char dst_name[96], dst_mount[128], src_pl_name[96];
    bool (*sdk_media_current)(void);
    int (*sdk_destination)(void *);
    int rc;
} g_cp;
static struct {
    uint32_t playlist_id, device_library;
} g_cp_sdk;
static int cross_prepare_status, cross_thread_status;
static void *cp_worker(void *unused) { return unused; }
static void cp_clear_transfer(void) {}
static int cp_read(uintptr_t conn, FILE *log) {
    assert(conn == (uintptr_t) active && !log);
    return cross_prepare_status;
}
static int az_thread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*worker)(void *), void *arg) {
    if (cross_thread_status)
        return cross_thread_status;
    return pthread_create(thread, attr, worker, arg);
}
#include "../../src/azmod/sdk_playlist_move.c"

#define CM_RA() 1
static int g_cm_on_ui;
static int st_mod_owner(const char *id, uintptr_t caller, const char *name) {
    assert(caller == 1 && name[0]);
    return current_owner && (!strcmp(id, "a") || !strcmp(id, "b")) ? 0 : -1;
}
static int sdk_sq_resolve(void) { return 1; }
#include "../../src/azmod/sdk_playlist_bindings.c"

static az_playlist_order_v1 order(unsigned playlist, unsigned offset, az_playlist_entry_v1 *rows, unsigned capacity) {
    az_playlist_order_v1 out = {.size = sizeof out, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_order("a", 0, playlist, offset, rows, capacity, &out) == AZ_OK);
    return out;
}
static az_playlist_move_v1 prepare_move(void) {
    az_playlist_entry_v1 entry;
    az_playlist_order_v1 before = order(5, 1, &entry, 1);
    assert(before.total == 3 && before.returned == 1 && entry.position == 2 && entry.track_id == 11);
    return (az_playlist_move_v1) {.size = sizeof(az_playlist_move_v1), .version = AZ_DATA_VERSION, .playlist_id = 5, .from = 2, .to = 3, .entry_id = entry.entry_id, .source_generation = before.source_generation, .library_id = before.library_id, .revision = before.revision};
}
static uint64_t submit(const az_playlist_move_v1 *request) {
    uint64_t id;
    assert(sdk_playlist_move("a", request, &id) == AZ_PENDING);
    return id;
}
static az_playlist_move_result_v1 result(uint64_t id, int status) {
    az_playlist_move_result_v1 out = {.size = sizeof out, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_move_status("a", id, &out) == status);
    return out;
}
static void read_guards(void) {
    az_playlist_order_v1 out = {.size = sizeof out, .version = AZ_DATA_VERSION};
    assert(order(6, 0, NULL, 0).total == 0);
    assert(sdk_playlist_order("a", 0, 7, 0, NULL, 0, &out) == AZ_NOT_FOUND);
    assert(sdk_playlist_order("a", 0, 0, 0, NULL, 0, &out) == AZ_INVALID);
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 1, &out) == AZ_INVALID);
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 0, NULL) == AZ_INVALID);
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, AZ_PLAYLIST_PAGE_LIMIT + 1, &out) == AZ_INVALID);
    quiet = false;
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 0, &out) == AZ_BUSY);
    quiet = true;
    fail_open = true;
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 0, &out) == AZ_FAILED);
    fail_open = false;
    source_present = false;
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 0, &out) == AZ_STALE);
    source_present = true;
    g_cm_on_ui = 1;
    assert(sdk_playlist_order("a", 0, 5, 0, NULL, 0, &out) == AZ_INVALID);
    g_cm_on_ui = 0;
}

static void guarded_move(void) {
    az_playlist_move_v1 move = prepare_move();
    uint64_t id = submit(&move), unused = 0;
    assert(sdk_playlist_move("a", &move, &unused) == AZ_BUSY);
    result(id, AZ_PENDING);
    az_playlist_move_result_v1 foreign = {.size = sizeof foreign, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_move_status("b", id, &foreign) == AZ_STALE);
    assert(sdk_playlist_move_status("a", 0, &foreign) == AZ_INVALID);
    atomic_store(&g_drag_on, 1);
    playlist_sdk_tick();
    assert(atomic_load(&g_mv_state) == MV_IDLE);
    atomic_store(&g_drag_on, 0);
    playlist_sdk_tick();
    assert(atomic_load(&g_mv_state) == MV_SDK_ARMED && atomic_load(&g_mv_kick));
    native_mount = "/other";
    playlist_sdk_native(active);
    result(id, AZ_PENDING);
    native_mount = "/usb";
    sync_result = AZ_PDB_FAILED;
    playlist_sdk_native(active);
    az_playlist_move_result_v1 done = result(id, AZ_OK);
    assert(done.status == AZ_OK && done.outcome == AZ_PLAYLIST_MOVED && done.device_library == AZ_PDB_FAILED);
    az_playlist_entry_v1 rows[3];
    az_playlist_order_v1 after = order(5, 0, rows, 3);
    assert(after.revision != move.revision && rows[2].entry_id == move.entry_id);
    assert(rows[0].entry_id == 100 && rows[0].track_id == rows[2].track_id && rows[1].entry_id == 300);
    assert(moves == 1 && syncs == 1 && atomic_load(&g_mv_state) == MV_IDLE);

    id = submit(&move);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    done = result(id, AZ_OK);
    assert(done.status == AZ_STALE && done.outcome == AZ_PLAYLIST_NOT_MOVED && moves == 1);
    sql("UPDATE playlist_content SET sequenceNo=CASE rowid WHEN 200 THEN 2 WHEN 300 THEN 3 ELSE sequenceNo END");
}

static void refused_moves(void) {
    az_playlist_move_v1 move = prepare_move();
    uint64_t receipt = 0;
    assert(sdk_playlist_move("a", NULL, &receipt) == AZ_INVALID);
    atomic_store(&g_reorder_enabled, 0);
    assert(sdk_playlist_move("a", &move, &receipt) == AZ_UNSUPPORTED);
    atomic_store(&g_reorder_enabled, 1);
    ++generation;
    assert(sdk_playlist_move("a", &move, &receipt) == AZ_STALE);
    move = prepare_move();
    receipt = submit(&move);
    playlist_sdk_tick();
    now_ms += MV_DEADLINE_MS;
    playlist_sdk_native(active);
    playlist_sdk_tick();
    assert(result(receipt, AZ_OK).status == AZ_CANCELLED && moves == 1);

    receipt = submit(&move);
    playlist_sdk_tick();
    sqlite3 *other = NULL;
    assert(sqlite3_open(":memory:", &other) == SQLITE_OK);
    sqlite3 *usb = active;
    active = other;
    playlist_sdk_native(other);
    active = usb;
    assert(result(receipt, AZ_OK).status == AZ_STALE && moves == 1);
    assert(sqlite3_close(other) == SQLITE_OK);

    move.to = 4;
    receipt = submit(&move);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    assert(result(receipt, AZ_OK).status == AZ_INVALID && moves == 1);
    move.to = 3;
    writer_result = -13;
    receipt = submit(&move);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    assert(result(receipt, AZ_OK).outcome == AZ_PLAYLIST_UNCERTAIN && moves == 2);
}

static void replaced_database(void) {
    char moved[1024];
    assert((unsigned) snprintf(moved, sizeof moved, "%s.old", database_path) < sizeof moved);
    assert(rename(database_path, moved) == 0);
    sqlite3 *replacement = NULL;
    assert(sqlite3_open(database_path, &replacement) == SQLITE_OK);
    sqlite3_backup *backup = sqlite3_backup_init(replacement, "main", active, "main");
    assert(backup && sqlite3_backup_step(backup, -1) == SQLITE_DONE);
    assert(sqlite3_backup_finish(backup) == SQLITE_OK);
    struct stat named, prior;
    assert(stat(sqlite3_db_filename(active, "main"), &named) == 0);
    assert(stat(moved, &prior) == 0 && named.st_ino != prior.st_ino);

    ++generation;
    az_playlist_move_v1 move = prepare_move();
    unsigned before = moves;
    uint64_t receipt = submit(&move);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    assert(result(receipt, AZ_OK).status == AZ_STALE && moves == before);

    assert(sqlite3_close(active) == SQLITE_OK && unlink(moved) == 0);
    active = replacement;
    writer_result = 0;
    receipt = submit(&move);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    assert(result(receipt, AZ_OK).outcome == AZ_PLAYLIST_MOVED && moves == before + 1);
}

static az_playlist_copy_v1 prepare_copy(const uint32_t *positions) {
    az_playlist_order_v1 source = order(5, 0, NULL, 0);
    return (az_playlist_copy_v1) {.size = sizeof(az_playlist_copy_v1), .version = AZ_DATA_VERSION, .playlist_id = 5, .folder_id = 7, .count = source.total, .positions = positions, .source_generation = source.source_generation, .library_id = source.library_id, .revision = source.revision, .folder_name = "Folder"};
}

static az_playlist_copy_result_v1 copy_result(uint64_t id, int status) {
    az_playlist_copy_result_v1 out = {.size = sizeof out, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_copy_status("a", id, &out) == status);
    return out;
}

static uint64_t submit_copy(const az_playlist_copy_v1 *request) {
    uint64_t id = 0;
    assert(sdk_playlist_copy("a", request, &id) == AZ_PENDING && id);
    return id;
}

static az_playlist_copy_result_v1 perform_copy(const az_playlist_copy_v1 *request) {
    uint64_t id = submit_copy(request);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    return copy_result(id, AZ_OK);
}

static long long read_integer(const char *query) {
    sqlite3_stmt *statement = NULL;
    assert(sqlite3_prepare_v2(active, query, -1, &statement, NULL) == SQLITE_OK);
    assert(sqlite3_step(statement) == SQLITE_ROW);
    long long value = sqlite3_column_int64(statement, 0);
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    return value;
}

static void copies_preserve_occurrences(void) {
    sql("UPDATE playlist_content SET sequenceNo=CASE rowid WHEN 200 THEN 2 WHEN 300 THEN 3 ELSE sequenceNo END;");
    uint32_t positions[] = {3, 1, 2};
    az_playlist_copy_v1 request = prepare_copy(positions);
    az_playlist_entry_v1 before[3], after[3], saved[3];
    order(5, 0, before, 3);
    uint64_t id = submit_copy(&request), unused = 0;
    positions[0] = 0; /* the worker owns the submitted permutation */
    copy_result(id, AZ_PENDING);
    result(id, AZ_STALE);
    az_playlist_copy_result_v1 foreign = {.size = sizeof foreign, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_copy_status("b", id, &foreign) == AZ_STALE);
    az_playlist_move_v1 move = prepare_move();
    assert(sdk_playlist_move("a", &move, &unused) == AZ_BUSY);
    playlist_sdk_tick();
    sync_result = AZ_PDB_CURRENT;
    playlist_sdk_native(active);
    az_playlist_copy_result_v1 out = copy_result(id, AZ_OK);
    assert(out.status == AZ_OK && out.outcome == AZ_PLAYLIST_CREATED && out.device_library == AZ_PDB_CURRENT);
    assert(out.playlist_id > 16384 && !strcmp(out.name, "Set (Set) (1)"));
    assert(order(out.playlist_id, 0, saved, 3).total == 3);
    assert(saved[0].track_id == 22 && saved[1].track_id == 11 && saved[2].track_id == 11);
    assert(saved[1].entry_id != saved[2].entry_id);
    assert(order(5, 0, after, 3).revision == request.revision && !memcmp(before, after, sizeof before));
    assert(read_integer("SELECT MAX(sequenceNo) FROM playlist WHERE playlist_id_parent=7") == 2);
    assert(refreshes == 1 && backups == 1);

    positions[0] = 3;
    sync_result = AZ_PDB_FAILED;
    out = perform_copy(&request);
    assert(out.outcome == AZ_PLAYLIST_CREATED && out.device_library == AZ_PDB_FAILED);
    assert(!strcmp(out.name, "Set (Set) (2)") && refreshes == 2);
}

static void refused_copies(void) {
    uint32_t positions[] = {1, 1, 3};
    az_playlist_copy_v1 q = prepare_copy(positions);
    uint64_t id = 0;
    assert(sdk_playlist_copy("a", &q, &id) == AZ_INVALID);
    positions[1] = 2;
    q.count = AZ_PLAYLIST_COPY_LIMIT + 1;
    assert(sdk_playlist_copy("a", &q, &id) == AZ_LIMIT);
    q.count = 3;
    assert(sdk_playlist_copy("a", &q, NULL) == AZ_INVALID);
    assert(sdk_playlist_copy_status("a", 0, NULL) == AZ_INVALID);
    assert(sdk_playlist_copy("unknown", &q, &id) == AZ_INVALID);
    atomic_store(&g_reorder_enabled, 0);
    assert(sdk_playlist_copy("a", &q, &id) == AZ_UNSUPPORTED);
    atomic_store(&g_reorder_enabled, 1);
    ++q.source_generation;
    assert(sdk_playlist_copy("a", &q, &id) == AZ_STALE);
    --q.source_generation;
    id = submit_copy(&q);
    assert(sdk_playlist_copy("a", &q, &(uint64_t) {0}) == AZ_BUSY);
    playlist_sdk_tick();
    now_ms += MV_DEADLINE_MS;
    playlist_sdk_tick();
    assert(copy_result(id, AZ_OK).status == AZ_CANCELLED);

    unsigned before = refreshes;
    q.folder_parent = 99;
    assert(perform_copy(&q).status == AZ_STALE);
    q.folder_parent = 0;
    strcpy(q.folder_name, "Old name");
    assert(perform_copy(&q).status == AZ_STALE);
    strcpy(q.folder_name, "Folder");
    ++q.revision;
    assert(perform_copy(&q).status == AZ_STALE);
    --q.revision;
    cache_missing = true;
    assert(perform_copy(&q).status == AZ_FAILED);
    cache_missing = false;
    backup_fails = true;
    assert(perform_copy(&q).status == AZ_FAILED);
    backup_fails = false;
    assert(refreshes == before);
}

static void copy_rolls_back(void) {
    az_playlist_copy_v1 q = prepare_copy((uint32_t[]) {2, 1, 3});
    long long lists = read_integer("SELECT COUNT(*) FROM playlist");
    unsigned before = refreshes;
    sql("CREATE TRIGGER reject_copy BEFORE INSERT ON playlist_content WHEN NEW.playlist_id>16384 AND NEW.sequenceNo=3 "
        "BEGIN SELECT RAISE(ABORT,'failed track'); END");
    az_playlist_copy_result_v1 out = perform_copy(&q);
    assert(out.status == AZ_FAILED && out.outcome == AZ_PLAYLIST_NOT_CREATED && !out.playlist_id);
    assert(read_integer("SELECT COUNT(*) FROM playlist") == lists && refreshes == before);
    sql("DROP TRIGGER reject_copy; DELETE FROM content WHERE content_id=22");
    out = perform_copy(&q);
    assert(out.status == AZ_FAILED && out.outcome == AZ_PLAYLIST_NOT_CREATED);
    assert(read_integer("SELECT COUNT(*) FROM playlist") == lists && refreshes == before);
    sql("INSERT INTO content VALUES(22)");
    sqlite3 *other = NULL;
    assert(sqlite3_open(database_path, &other) == SQLITE_OK);
    assert(sqlite3_exec(other, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
    assert(perform_copy(&q).status == AZ_BUSY);
    assert(sqlite3_close(other) == SQLITE_OK);
    assert(refreshes == before && order(5, 0, NULL, 0).revision == q.revision);
}

static az_playlist_order_v1 children(int stick, uint32_t parent, unsigned offset,
                                     az_playlist_node_v1 *nodes, unsigned capacity) {
    az_playlist_order_v1 out = {.size = sizeof out, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_children("a", stick, parent, offset, nodes, capacity, &out) == AZ_OK);
    return out;
}

static az_playlist_edit_v1 edit_request(unsigned kind, uint32_t id, uint32_t parent) {
    az_playlist_order_v1 before = children(0, parent, 0, NULL, 0);
    return (az_playlist_edit_v1) {.size = sizeof(az_playlist_edit_v1), .version = AZ_DATA_VERSION, .kind = kind, .playlist_id = id, .parent_id = parent, .source_generation = before.source_generation, .library_id = before.library_id, .revision = before.revision};
}

static az_playlist_edit_v1 track_request(unsigned kind, uint32_t id) {
    az_playlist_order_v1 before = order(id, 0, NULL, 0);
    return (az_playlist_edit_v1) {.size = sizeof(az_playlist_edit_v1), .version = AZ_DATA_VERSION, .kind = kind, .playlist_id = id, .source_generation = before.source_generation, .library_id = before.library_id, .revision = before.revision};
}

static void set_edit_destination(az_playlist_edit_v1 *q, int stick, uint32_t parent) {
    az_playlist_order_v1 snap = children(stick, parent, 0, NULL, 0);
    q->destination_folder = parent;
    q->destination_stick = (uint32_t) stick;
    q->destination_generation = snap.source_generation;
    q->destination_library_id = snap.library_id;
    q->destination_revision = snap.revision;
}

static uint64_t submit_edit(const az_playlist_edit_v1 *q) {
    uint64_t id = 0;
    assert(sdk_playlist_edit("a", q, &id) == AZ_PENDING && id);
    return id;
}

static az_playlist_edit_result_v1 edit_result(uint64_t id, int expected) {
    az_playlist_edit_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_edit_status("a", id, &result) == expected);
    return result;
}

static az_playlist_edit_result_v1 perform_edit(const az_playlist_edit_v1 *q, int expected) {
    uint64_t id = submit_edit(q);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    az_playlist_edit_result_v1 result = edit_result(id, AZ_OK);
    assert(result.status == expected);
    if (expected == AZ_OK)
        assert(result.outcome == AZ_PLAYLIST_EDIT_APPLIED);
    return result;
}

static uint32_t create_node(unsigned kind, uint32_t parent, const char *name) {
    az_playlist_edit_v1 q = edit_request(kind, 0, parent);
    snprintf(q.name, sizeof q.name, "%s", name);
    return perform_edit(&q, AZ_OK).playlist_id;
}

static int reject_edit_commit(void *unused) {
    (void) unused;
    return 1;
}

static void verify_track_edits(void) {
    az_playlist_edit_v1 q = track_request(AZ_PLAYLIST_EDIT_ADD_TRACK, 5);
    q.track_id = 999;
    perform_edit(&q, AZ_NOT_FOUND);
    q.track_id = 11;
    perform_edit(&q, AZ_OK);
    az_playlist_entry_v1 before[4], after[4];
    az_playlist_order_v1 source = order(5, 0, before, 4);
    assert(source.total == 4 && before[3].track_id == 11);
    q = track_request(AZ_PLAYLIST_EDIT_REORDER, 5);
    uint32_t positions[] = {4, 2, 3, 1};
    q.count = 4;
    q.positions = positions;
    sql("CREATE TRIGGER reject_edit BEFORE UPDATE ON playlist_content WHEN NEW.sequenceNo=1 "
        "BEGIN SELECT RAISE(ABORT,'failed reorder'); END");
    perform_edit(&q, AZ_FAILED);
    assert(order(5, 0, NULL, 0).revision == source.revision);
    sql("DROP TRIGGER reject_edit");
    uint64_t receipt = submit_edit(&q);
    positions[0] = 99;
    edit_result(receipt, AZ_PENDING);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    assert(edit_result(receipt, AZ_OK).outcome == AZ_PLAYLIST_EDIT_APPLIED);
    order(5, 0, after, 4);
    assert(after[0].entry_id == before[3].entry_id && after[3].entry_id == before[0].entry_id);
    q = track_request(AZ_PLAYLIST_EDIT_REMOVE_TRACK, 5);
    q.position = 1;
    q.entry_id = before[0].entry_id;
    perform_edit(&q, AZ_STALE);
    q.entry_id = before[3].entry_id;
    perform_edit(&q, AZ_OK);
    assert(order(5, 0, after, 4).total == 3 && after[0].entry_id == before[1].entry_id);
    q = edit_request(AZ_PLAYLIST_EDIT_UNDO, 0, 0);
    int journal_size = atomic_load(&g_js_n);
    sqlite3_commit_hook(active, reject_edit_commit, NULL);
    perform_edit(&q, AZ_FAILED);
    sqlite3_commit_hook(active, NULL, NULL);
    assert(order(5, 0, after, 4).total == 3 && atomic_load(&g_js_n) == journal_size);
    perform_edit(&q, AZ_OK);
    assert(order(5, 0, after, 4).total == 4 && after[0].track_id == before[3].track_id);
}

static void verify_tree_edits(void) {
    az_playlist_node_v1 nodes[4];
    assert(children(0, 0, 1, nodes, 1).returned == 1 && nodes[0].id == 6 && nodes[0].position == 2);
    uint32_t folder = create_node(AZ_PLAYLIST_EDIT_NEW_FOLDER, 0, "Archive");
    uint32_t list = create_node(AZ_PLAYLIST_EDIT_NEW_PLAYLIST, folder, "Warmup");
    az_playlist_edit_v1 q = edit_request(AZ_PLAYLIST_EDIT_NEW_PLAYLIST, 0, folder);
    strcpy(q.name, "Warmup");
    perform_edit(&q, AZ_INVALID);
    q = edit_request(AZ_PLAYLIST_EDIT_RENAME, list, folder);
    strcpy(q.name, "Warmup's return");
    perform_edit(&q, AZ_OK);
    perform_edit(&q, AZ_STALE);
    assert(children(0, folder, 0, nodes, 1).total == 1 && !strcmp(nodes[0].name, "Warmup's return"));
    q = edit_request(AZ_PLAYLIST_EDIT_MOVE_NODE, folder, 0);
    q.position = 1;
    perform_edit(&q, AZ_OK);
    assert(children(0, 0, 0, nodes, 1).returned == 1 && nodes[0].id == folder);
    q = edit_request(AZ_PLAYLIST_EDIT_REPARENT, list, folder);
    set_edit_destination(&q, 0, 7);
    perform_edit(&q, AZ_OK);
    assert(children(0, folder, 0, nodes, 1).total == 0);
    q = edit_request(AZ_PLAYLIST_EDIT_COPY, 7, 0);
    set_edit_destination(&q, 0, folder);
    uint32_t copied = perform_edit(&q, AZ_OK).playlist_id;
    assert(children(0, folder, 0, nodes, 1).total == 1 && nodes[0].id == copied);
    assert(children(0, copied, 0, nodes, 4).total == 4);
    q = edit_request(AZ_PLAYLIST_EDIT_DELETE, folder, 0);
    perform_edit(&q, AZ_INVALID);
    q.flags = AZ_PLAYLIST_EDIT_RECURSIVE;
    perform_edit(&q, AZ_OK);
    az_playlist_order_v1 no_folder = {.size = sizeof no_folder, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_children("a", 0, folder, 0, NULL, 0, &no_folder) == AZ_NOT_FOUND);
    q = edit_request(AZ_PLAYLIST_EDIT_UNDO, 0, 0);
    perform_edit(&q, AZ_OK);
    assert(children(0, folder, 0, nodes, 1).total == 1 && nodes[0].id == copied);
}

static void verify_cross_edit_receipts(void) {
    assert(snprintf(destination_path, sizeof destination_path, "%s.target", database_path) > 0);
    assert(sqlite3_open(destination_path, &destination_db) == SQLITE_OK);
    assert(sqlite3_exec(destination_db, "CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY,attribute,name,"
                                        "playlist_id_parent,sequenceNo,image_id); INSERT INTO playlist VALUES(88,1,'Sets',0,1,0)",
                        NULL, NULL, NULL) == SQLITE_OK);
    az_playlist_edit_v1 q = edit_request(AZ_PLAYLIST_EDIT_COPY, 5, 0);
    set_edit_destination(&q, 1, 88);
    ++q.destination_revision;
    perform_edit(&q, AZ_STALE);
    --q.destination_revision;
    atomic_store(&g_cp.state, CP_COPYING);
    perform_edit(&q, AZ_BUSY);
    atomic_store(&g_cp.state, CP_IDLE);
    cross_prepare_status = -46;
    perform_edit(&q, AZ_LIMIT);
    cross_prepare_status = 0;
    cross_thread_status = 1;
    perform_edit(&q, AZ_FAILED);
    cross_thread_status = 0;
    cross_prepare_status = -47;
    g_cp.ntrk = 99;
    g_cp.nnode = 30;
    uint64_t receipt = submit_edit(&q);
    playlist_sdk_tick();
    playlist_sdk_native(active);
    edit_result(receipt, AZ_PENDING);
    assert(g_cp.sdk_media_current() && g_cp.sdk_destination(destination_db) == AZ_OK);
    assert(g_cp.kind == CPK_PLAYLIST && g_cp.src_pl == 5 && g_cp.dst_pl == 88);
    assert(g_cp.ntrk == 0 && g_cp.nnode == 0);
    assert(g_cp.sdk_destination(active) == AZ_STALE);
    g_cp_sdk.playlist_id = 89;
    g_cp_sdk.device_library = AZ_PDB_FAILED;
    atomic_store(&g_cp.state, CP_SDK_DONE);
    playlist_sdk_tick();
    az_playlist_edit_result_v1 out = edit_result(receipt, AZ_OK);
    assert(out.outcome == AZ_PLAYLIST_EDIT_APPLIED && out.playlist_id == 89 && out.device_library == AZ_PDB_FAILED);
    assert(sqlite3_close(destination_db) == SQLITE_OK);
    destination_db = NULL;
    assert(unlink(destination_path) == 0);
}

static void verify_edit_admission(void) {
    az_playlist_edit_v1 q = edit_request(AZ_PLAYLIST_EDIT_NEW_FOLDER, 0, 0);
    uint64_t id = 0;
    assert(sdk_playlist_edit("a", &q, &id) == AZ_INVALID);
    strcpy(q.name, "Later");
    assert(sdk_playlist_edit("a", &q, NULL) == AZ_INVALID);
    atomic_store(&g_reorder_enabled, 0);
    assert(sdk_playlist_edit("a", &q, &id) == AZ_UNSUPPORTED);
    atomic_store(&g_reorder_enabled, 1);
    ++q.source_generation;
    assert(sdk_playlist_edit("a", &q, &id) == AZ_STALE);
    --q.source_generation;
    az_playlist_edit_v1 reorder = track_request(AZ_PLAYLIST_EDIT_REORDER, 5);
    reorder.count = AZ_PLAYLIST_COPY_LIMIT + 1;
    reorder.positions = (uint32_t[]) {1};
    assert(sdk_playlist_edit("a", &reorder, &id) == AZ_LIMIT);
    id = submit_edit(&q);
    az_playlist_edit_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION};
    assert(sdk_playlist_edit_status("b", id, &result) == AZ_STALE);
    playlist_sdk_tick();
    now_ms += MV_DEADLINE_MS;
    playlist_sdk_tick();
    assert(edit_result(id, AZ_OK).status == AZ_CANCELLED);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    database_path = argv[1];
    assert(sqlite3_open(database_path, &active) == SQLITE_OK);
    sql("CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY, attribute INT, name TEXT, "
        "playlist_id_parent INT, sequenceNo INT, image_id INT);"
        "CREATE TABLE playlist_content(playlist_id INT, content_id INT, sequenceNo INT);"
        "CREATE TABLE content(content_id INTEGER PRIMARY KEY); INSERT INTO content VALUES(11),(22);"
        "INSERT INTO playlist VALUES(5,0,'Set',0,1,0),(6,0,'Empty',0,2,0),"
        "(7,1,'Folder',0,3,0),(8,0,'Set (Set)',7,1,0);"
        "INSERT INTO playlist_content(rowid,playlist_id,content_id,sequenceNo)"
        "VALUES(100,5,11,1),(200,5,11,2),(300,5,22,3);");
    read_guards();
    guarded_move();
    refused_moves();
    replaced_database();
    copies_preserve_occurrences();
    refused_copies();
    copy_rolls_back();
    verify_track_edits();
    verify_tree_edits();
    verify_edit_admission();
    verify_cross_edit_receipts();
    for (int i = 0; i < atomic_load(&g_js_n); ++i)
        js_free(&g_js[i]);
    free(g_jr.bpl);
    free(g_jr.apl);
    free(g_jr.bpc);
    free(g_jr.apc);
    assert(sqlite3_close(active) == SQLITE_OK);
    puts("USB playlist SDK snapshots, track and folder edits, undo, and copy receipts passed");
}
