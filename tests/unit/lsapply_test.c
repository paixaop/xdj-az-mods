/* SPDX-License-Identifier: GPL-3.0-only */
/* The library spool's applier (ls_apply_buf and ls_allowed, extracted from
 * guest/azmod/library_edits.c by run.sh; lp_exec from library_db.c), against a real SQLite
 * library. A spool is a file on a stick anyone can write: <stick>/PIONEER/azspool/<name>.sql.
 * The applier is the only gate between it and the user's rekordbox library, so:
 *   - an allowed spool (INSERT / INSERT OR IGNORE / UPDATE on the library tables, one per line,
 *     each ending in ';', blank and "--" lines skipped, CRLF taken) is applied whole, in one
 *     transaction, then deleted, and the lists are re-read;
 *   - any other line (another statement, another table, a table whose name only starts like
 *     one, a second statement after ';', no final ';') rejects the whole file before anything
 *     is written: renamed .rejected;
 *   - the second pass runs exactly the statements the first pass checked: a byte the second
 *     pass would split a line at, or a NUL that would hide the rest of the file, rejects it,
 *     and a trimmed line does not end it early;
 *   - a statement that fails rolls everything back (.failed); EP147 inside a transaction of its
 *     own leaves the spool for later; no backup of the library, nothing applied;
 *   - a file at or over the 1 MB cap is rejected unread.
 * argv[1] = a scratch directory. */
#include <sqlite3.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "check.h"

static struct {
    int (*prepare)(void *, const char *, int, void **, const char **);
    int (*step)(void *);
    int (*finalize)(void *);
    int (*get_autocommit)(void *);
} g_sq;

static int g_backup_rc, g_backups, g_invalidates, g_pdb_syncs, g_art_fixes;
static int lib_backup(void *conn, FILE *lg) {
    (void) conn, (void) lg;
    g_backups++;
    return g_backup_rc;
}
static void lib_invalidate(uintptr_t cache, void *conn, FILE *lg) {
    (void) cache, (void) conn, (void) lg;
    g_invalidates++;
}
static uint32_t ls_pdb_sync(void *conn, const char *spool, const char *hint, FILE *lg);
static int ls_art_fix(void *conn, const char *root, const char *buf, size_t n, FILE *lg) {
    (void) conn, (void) root, (void) buf, (void) n, (void) lg;
    g_art_fixes++;
    return 0;
}
enum {
    AZ_OK
};
#ifndef CPWORKER_INC
enum {
    CPK_FOLDER = 3
};
#define CP_NEW_PLID "(SELECT MAX(16384,COALESCE(MAX(playlist_id),0))+1 FROM playlist)"
static pthread_mutex_t g_cp_spool_mu = PTHREAD_MUTEX_INITIALIZER;
struct cp_trk {
    int unused;
};
struct cp_node {
    int unused;
};
static struct {
    int kind, nnode, ntrk, rc;
    _Atomic int state, done_n;
    uint32_t dst_pl, dst_attr, cid, src_pl, src_media;
    struct cp_trk *trk;
    struct cp_node *node;
    char src_mount[128], dst_mount[128], dst_name[96];
    bool (*sdk_media_current)(void);
    int (*sdk_destination)(void *);
} g_cp;
static struct {
    char path[600];
    uint32_t playlist_id, device_library;
} g_cp_sdk;
#endif
static int sq_row(void *conn, const char *sql, long long first, long long second, long long *out, int ncol) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(conn, sql, -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_int64(st, 1, first);
    if (second >= 0)
        sqlite3_bind_int64(st, 2, second);
    int n = sqlite3_step(st) == SQLITE_ROW ? ncol : 0;
    for (int i = 0; i < n; ++i)
        out[i] = sqlite3_column_int64(st, i);
    sqlite3_finalize(st);
    return n;
}

#ifdef CPWORKER_INC
#include "../../src/azmod/pioneer_dir.h"
#include "cpspool_schema.h"
enum {
    PL_ATTR_LIST,
    PL_ATTR_FOLDER
};
#define PL_TGT_NAME_MAX 96
enum {
    MV_IDLE,
    MV_ARMED,
    MV_OP_CPREAD
};
enum {
    AZ_PDB_NOT_ATTEMPTED,
    AZ_PDB_CURRENT,
    AZ_PDB_FAILED
};
#ifndef SCHED_IDLE
#define SCHED_IDLE SCHED_OTHER
#endif
#define MV_DEADLINE_MS 2500
struct pl_addtgt {
    unsigned pl, attr;
    char name[96], mount[128];
};
static _Atomic int g_mv_state, g_mv_kick, g_drag_on;
static struct {
    unsigned op, pl, media, from, to;
    char name[96];
    long long deadline;
    int rc;
} g_mv;
static long long drag_now_ms(void) { return 25; }
static bool worker_media_current = true;
static int worker_sync_status;
static bool worker_check_media(void) { return worker_media_current; }
static FILE *azlog_open(const char *path, const char *mode) {
    (void) path;
    (void) mode;
    return tmpfile();
}
static void utf8_copy(char *out, size_t cap, const char *text) { snprintf(out, cap, "%s", text); }
static int ls_pdb_sync_root(void *conn, const char *root, const char *src, const char *why, FILE *log) {
    (void) conn;
    (void) root;
    (void) src;
    (void) why;
    (void) log;
    return worker_sync_status;
}
#if defined(__clang__)
#define __atomic_load_n(pointer, order) __c11_atomic_load((pointer), (order))
#define __atomic_store_n(pointer, value, order) __c11_atomic_store((pointer), (value), (order))
#endif
#define ls_pdb_sync native_pdb_sync
#include CPWORKER_INC
#include "../../src/azmod/playlist_copy_worker.c"
#include "../../src/azmod/playlist_copy_sync.c"
#undef ls_pdb_sync
#if defined(__clang__)
#undef __atomic_load_n
#undef __atomic_store_n
#endif
#endif

static uint32_t ls_pdb_sync(void *conn, const char *spool, const char *hint, FILE *lg) {
    ++g_pdb_syncs;
#ifdef CPWORKER_INC
    return strstr(spool, "/azcp-") ? native_pdb_sync(conn, spool, hint, lg) : 1;
#else
    (void) conn, (void) spool, (void) hint, (void) lg;
    return 1;
#endif
}
#include LSAPPLY_INC
#ifdef CPWORKER_INC
#include "../../src/azmod/library_spool_apply.c"
#endif

static sqlite3 *g_db;
static char g_dir[512], g_spool[600];

static const char *SCHEMA =
    "CREATE TABLE content(content_id INTEGER PRIMARY KEY, title, path);"
    "CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY, name, playlist_id_parent DEFAULT 0);"
    "CREATE TABLE playlist_content(playlist_id, content_id, sequenceNo);"
    "CREATE TABLE contentx(a);"
    "CREATE TABLE agentRegistry(registry_id INTEGER PRIMARY KEY, str_1);"
    "INSERT INTO content VALUES(1,'kept','/Contents/a.mp3');"
    "INSERT INTO agentRegistry VALUES(1,'kept');";

static long long count(const char *sql) {
    sqlite3_stmt *st = 0;
    long long v = -1;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}
static void fresh(void) {
    if (g_db)
        sqlite3_close(g_db);
    sqlite3_open(":memory:", &g_db);
    sqlite3_exec(g_db, SCHEMA, 0, 0, 0);
    g_backup_rc = g_backups = g_invalidates = g_pdb_syncs = g_art_fixes = 0;
    char p[700];
    unlink(g_spool);
    snprintf(p, sizeof p, "%s.rejected", g_spool);
    unlink(p);
    snprintf(p, sizeof p, "%s.failed", g_spool);
    unlink(p);
}
static void put(const char *data, size_t n) {
    FILE *f = fopen(g_spool, "wb");
    fwrite(data, 1, n, f);
    fclose(f);
}
static int apply(const char *text) {
    put(text, strlen(text));
    char *buf = malloc(LS_SPOOL_CAP);
    int rc = ls_apply_buf(g_db, 0, g_spool, buf, NULL);
    free(buf);
    return rc;
}
static int exists(const char *suffix) {
    char p[700];
    snprintf(p, sizeof p, "%s%s", g_spool, suffix);
    return access(p, F_OK) == 0;
}
/* the library as fresh() made it: nothing of the spool's written */
static int untouched(void) {
    return count("SELECT count(*) FROM content") == 1 && count("SELECT count(*) FROM playlist") == 0 &&
           count("SELECT count(*) FROM agentRegistry WHERE str_1='kept'") == 1 &&
           count("SELECT count(*) FROM contentx") == 0;
}
/* a refused spool: rejected before the backup, nothing written */
static int rejected(int rc) {
    return rc == -3 && exists(".rejected") && !exists("") && g_backups == 0 && untouched();
}

static int reject_commit(void *unused) {
    (void) unused;
    return 1;
}

static int sdk_target_current(void *conn) {
    return conn == g_db ? AZ_OK : -1;
}

static int sdk_target_changed(void *conn) {
    (void) conn;
    return -1;
}

static void sdk_receipts(void) {
    snprintf(g_spool, sizeof g_spool, "%s/azcp-sdk-fixture.sql", g_dir);
    const char sql[] = "INSERT INTO playlist(playlist_id,name,playlist_id_parent) VALUES(1,'copy',0);\n"
                       "INSERT INTO playlist_content VALUES(1,1,1);\n";
    fresh();
    int rc = apply(sql);
    CHECK("SDK spool without an active request is rejected", rejected(rc));

    fresh();
    snprintf(g_cp_sdk.path, sizeof g_cp_sdk.path, "%s", g_spool);
    g_cp.ntrk = 1;
    g_cp.sdk_destination = sdk_target_changed;
    rc = apply(sql);
    CHECK("SDK spool with changed target rolls back", rc != 0 && untouched() && exists(".failed"));

    fresh();
    g_cp.sdk_destination = sdk_target_current;
    g_cp.ntrk = 2;
    rc = apply(sql);
    CHECK("SDK spool verifies expected count before committing", rc != 0 && untouched() && exists(".failed"));

    fresh();
    g_cp.ntrk = 1;
    rc = apply(sql);
    CHECK("SDK spool reports created row and sync after commit", rc == 0 && !exists("") &&
                                                                     g_cp_sdk.playlist_id == 1 && g_cp_sdk.device_library == 1 &&
                                                                     count("SELECT COUNT(*) FROM playlist_content WHERE playlist_id=1") == 1);
    g_cp_sdk.path[0] = 0;
    snprintf(g_spool, sizeof g_spool, "%s/x.sql", g_dir);
}

#ifdef CPWORKER_INC
static void worker_track(struct cp_trk *track, const char *audio, const char *analysis, const char *title) {
    memset(track->isnull, 1, sizeof track->isnull);
    snprintf(track->f[CPF_PATH], sizeof track->f[CPF_PATH], "%s", audio);
    snprintf(track->f[CPF_ANLZ], sizeof track->f[CPF_ANLZ], "%s", analysis);
    snprintf(track->f[CPF_TITLE], sizeof track->f[CPF_TITLE], "%s", title);
    track->isnull[CPF_PATH] = track->isnull[CPF_ANLZ] = track->isnull[CPF_TITLE] = 0;
}

static void worker_launch(const char *source, const char *root, pthread_t *thread) {
    g_cp.kind = CPK_PLAYLIST;
    g_cp.dst_attr = PL_ATTR_FOLDER;
    g_cp.ntrk = 3;
    g_cp.trk = calloc((size_t) g_cp.ntrk, sizeof *g_cp.trk);
    assert(g_cp.trk);
    worker_track(&g_cp.trk[0], "/Contents/a.mp3", "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT", "first");
    worker_track(&g_cp.trk[1], "/Contents/b.mp3", "", "second");
    g_cp.trk[2] = g_cp.trk[0];
    snprintf(g_cp.src_pl_name, sizeof g_cp.src_pl_name, "%s", "copy");
    snprintf(g_cp.dst_mount, sizeof g_cp.dst_mount, "%s", root);
    snprintf(g_cp.src_mount, sizeof g_cp.src_mount, "%s", source);
    g_cp.sdk_destination = sdk_target_current;
    g_cp.sdk_media_current = worker_check_media;
    g_cp_sdk.playlist_id = 0;
    g_cp_sdk.device_library = AZ_PDB_NOT_ATTEMPTED;
    atomic_store(&g_cp.state, CP_COPYING);
    if (pthread_create(thread, NULL, cp_worker, NULL))
        abort();
}

static bool worker_wait(const char *path) {
    for (int i = 0; i < 500 && access(path, F_OK) && atomic_load(&g_cp.state) == CP_COPYING; ++i)
        usleep(10000);
    return access(path, F_OK) == 0;
}

static void copy_fixture_file(const char *root, const char *relative, const void *bytes, size_t length) {
    char path[600];
    assert(snprintf(path, sizeof path, "%s%s", root, relative) < (int) sizeof path);
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(bytes, 1, length, file) == length);
    assert(fclose(file) == 0);
}

static void copy_fixture_directory(const char *root, const char *relative) {
    char path[600];
    assert(snprintf(path, sizeof path, "%s%s", root, relative) < (int) sizeof path);
    assert(mkdir(path, 0755) == 0 || errno == EEXIST);
}

static bool copy_file_matches(const char *root, const char *relative, const void *bytes, size_t length) {
    char path[600];
    unsigned char read_back[32];
    assert(length < sizeof read_back);
    assert(snprintf(path, sizeof path, "%s%s", root, relative) < (int) sizeof path);
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    size_t actual = fread(read_back, 1, sizeof read_back, file);
    bool matches = !ferror(file) && actual == length && !memcmp(read_back, bytes, length);
    return fclose(file) == 0 && matches;
}

static void worker_fresh(void) {
    assert(sqlite3_close(g_db) == SQLITE_OK);
    assert(sqlite3_open(":memory:", &g_db) == SQLITE_OK);
    assert(sqlite3_exec(g_db, COPY_SCHEMA, NULL, NULL, NULL) == SQLITE_OK);
}

static void sdk_worker_receipts(const char *root) {
    pthread_t thread;
    char path[600], source[128], target_audio[600];
    static const unsigned char audio_a[] = {1, 0, 2, 255};
    static const unsigned char audio_b[] = {3, 0, 5, 4};
    static const unsigned char anlz_dat[] = {255, 0, 255, 7, 2};
    static const unsigned char anlz_ext[] = {0, 2, 0, 7};
    static const unsigned char conflict[] = {9, 8, 7};
    const char *analysis_dat = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
    const char *analysis_ext = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.EXT";
    assert(snprintf(source, sizeof source, "%s/in", root) < (int) sizeof source);
    snprintf(path, sizeof path, "%s/azcp-sdk-0000-0-25.sql", g_dir);
    assert(snprintf(target_audio, sizeof target_audio, "%s/Contents/a.mp3", root) < (int) sizeof target_audio);
    copy_fixture_directory(source, "");
    copy_fixture_directory(source, "/Contents");
    copy_fixture_directory(source, "/PIONEER");
    copy_fixture_directory(source, "/PIONEER/USBANLZ");
    copy_fixture_directory(source, "/PIONEER/USBANLZ/P001");
    copy_fixture_directory(source, "/PIONEER/USBANLZ/P001/00000001");
    copy_fixture_file(source, "/Contents/a.mp3", audio_a, sizeof audio_a);
    copy_fixture_file(source, "/Contents/b.mp3", audio_b, sizeof audio_b);
    copy_fixture_file(source, analysis_dat, anlz_dat, sizeof anlz_dat);
    copy_fixture_file(source, analysis_ext, anlz_ext, sizeof anlz_ext);
    worker_fresh();
    worker_sync_status = -1;
    worker_launch(source, root, &thread);
    assert(worker_wait(path));
    char *buf = malloc(LS_SPOOL_CAP);
    int rc = ls_apply_buf(g_db, 0, path, buf, NULL);
    assert(pthread_join(thread, NULL) == 0);
    CHECK("SDK copy worker publishes and retains the destination receipt", rc == 0 &&
                                                                               atomic_load(&g_cp.state) == CP_SDK_DONE && !g_cp.rc && g_cp_sdk.playlist_id == 1 &&
                                                                               g_cp_sdk.device_library == AZ_PDB_FAILED);
    CHECK("SDK copy worker transfers both audio files byte-for-byte",
          copy_file_matches(root, "/Contents/a.mp3", audio_a, sizeof audio_a) &&
              copy_file_matches(root, "/Contents/b.mp3", audio_b, sizeof audio_b));
    CHECK("SDK copy worker transfers the analysis files referenced by the committed content",
          copy_file_matches(root, analysis_dat, anlz_dat, sizeof anlz_dat) &&
              copy_file_matches(root, analysis_ext, anlz_ext, sizeof anlz_ext) &&
              count("SELECT COUNT(*) FROM content WHERE path='/Contents/a.mp3' AND "
                    "analysisDataFilePath='/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT'") == 1);
    CHECK("SDK copy commits exact track occurrences in their one-based order",
          count("SELECT COUNT(*) FROM playlist WHERE playlist_id=1 AND name='copy'") == 1 &&
              count("SELECT COUNT(*) FROM content") == 2 &&
              count("SELECT COUNT(*) FROM playlist_content WHERE playlist_id=1") == 3 &&
              count("SELECT count(*) FROM playlist_content pc JOIN content c USING(content_id) "
                    "WHERE pc.playlist_id=1 AND ((c.title='first' AND sequenceNo IN (1,3)) OR "
                    "(c.title='second' AND sequenceNo=2))") == 3 &&
              count("SELECT COUNT(DISTINCT sequenceNo) FROM playlist_content WHERE playlist_id=1") == 3);
    free(buf);

    if (!access(path, F_OK) || cp_spool_write(g_spool, path, "-- still queued\n"))
        abort();
    cp_finish_spool(path, -58);
    CHECK("expired SDK copy removes its queued spool", access(path, F_OK) && !g_cp_sdk.path[0]);

    assert(unlink(target_audio) == 0 || errno == ENOENT);
    worker_media_current = false;
    worker_launch(source, root, &thread);
    assert(pthread_join(thread, NULL) == 0);
    CHECK("SDK copy worker refuses replaced media before copying files",
          g_cp.rc == -64 && access(path, F_OK) && access(target_audio, F_OK));
    worker_media_current = true;
    worker_fresh();
    copy_fixture_directory(root, "/Contents");
    copy_fixture_file(root, "/Contents/a.mp3", conflict, sizeof conflict);
    worker_launch(source, root, &thread);
    bool published = worker_wait(path);
    if (published) {
        char *unexpected = malloc(LS_SPOOL_CAP);
        assert(unexpected);
        ls_apply_buf(g_db, 0, path, unexpected, NULL);
        free(unexpected);
    }
    assert(pthread_join(thread, NULL) == 0);
    CHECK("SDK copy refuses an audio collision without overwriting or publishing rows",
          !published && g_cp.rc == -50 && access(path, F_OK) && count("SELECT COUNT(*) FROM playlist") == 0 &&
              count("SELECT COUNT(*) FROM content") == 0 &&
              copy_file_matches(root, "/Contents/a.mp3", conflict, sizeof conflict));

    atomic_store(&g_cp.state, CP_IDLE);
    struct pl_addtgt target = {.pl = 5};
    CHECK("stock copy starts with the stock spool policy", !cp_arm(258, &target) &&
                                                               !g_cp.sdk_destination && !g_cp.sdk_media_current);
    atomic_store(&g_ls_leftover, 0);
    cp_finish_spool(path, -58);
    CHECK("stock copy keeps its retry policy", atomic_load(&g_ls_leftover));
    worker_sync_status = 0;
    CHECK("a late stock copy can sync using its source hint", native_pdb_sync(g_db, path, "/source", NULL) == AZ_PDB_CURRENT);
    CHECK("a non-copy spool still skips this sync path", native_pdb_sync(g_db, g_spool, "", NULL) == AZ_PDB_NOT_ATTEMPTED);
}
#endif
int main(int argc, char **argv) {
    ut_suite = "spool apply";
    if (argc < 2)
        return 2;
    snprintf(g_dir, sizeof g_dir, "%s/PIONEER/azspool", argv[1]);
    char mk[600];
    snprintf(mk, sizeof mk, "%s/PIONEER", argv[1]);
    mkdir(argv[1], 0755);
    mkdir(mk, 0755);
    mkdir(g_dir, 0755);
    snprintf(g_spool, sizeof g_spool, "%s/x.sql", g_dir);
    *(void **) &g_sq.prepare = (void *) sqlite3_prepare_v2;
    *(void **) &g_sq.step = (void *) sqlite3_step;
    *(void **) &g_sq.finalize = (void *) sqlite3_finalize;
    *(void **) &g_sq.get_autocommit = (void *) sqlite3_get_autocommit;
    sdk_receipts();
#ifdef CPWORKER_INC
    sdk_worker_receipts(argv[1]);
#endif

    /* ---- normal use */
    fresh();
    int rc = apply("-- AZMOD cross-stick copy from /media/usb/STICK\n"
                   "\n"
                   "INSERT INTO content VALUES(2,'two','/Contents/b.mp3');\r\n"
                   "  INSERT OR IGNORE INTO content VALUES(1,'dup','/x');\n"
                   "INSERT INTO playlist(playlist_id, name) VALUES(5,'new list');\n"
                   "INSERT INTO playlist_content VALUES(5,2,1);\n"
                   "UPDATE content SET title='renamed' WHERE content_id=1;\n");
    CHECK("an allowed spool is applied: 0", rc == 0);
    CHECK("its rows are in the library", count("SELECT count(*) FROM content") == 2 &&
                                             count("SELECT count(*) FROM playlist_content") == 1 &&
                                             count("SELECT count(*) FROM content WHERE title='renamed'") == 1);
    CHECK("INSERT OR IGNORE keeps the existing row", count("SELECT count(*) FROM content WHERE title='dup'") == 0);
    CHECK("the applied spool is deleted", !exists("") && !exists(".rejected") && !exists(".failed"));
    CHECK("after the backup, the export.pdb sync and the lists' re-read, once each",
          g_backups == 1 && g_pdb_syncs == 1 && g_invalidates == 1 && g_art_fixes == 1);
    fresh();
    rc = apply("-- only a comment\n\n");
    CHECK("a spool of comments and blank lines applies nothing and is deleted", rc == 0 && !exists("") && untouched());

    /* ---- refused before anything is written */
    fresh();
    CHECK("DELETE: rejected, nothing written",
          rejected(apply("INSERT INTO content VALUES(3,'x','/c');\nDELETE FROM content;\n")));
    fresh();
    CHECK("DROP TABLE: rejected", rejected(apply("DROP TABLE content;\n")));
    fresh();
    CHECK("a table outside the library's list: rejected",
          rejected(apply("UPDATE agentRegistry SET str_1='x';\n")));
    fresh();
    CHECK("a table whose name only starts like an allowed one: rejected",
          rejected(apply("INSERT INTO contentx VALUES(1);\n")));
    fresh();
    CHECK("INSERT OR REPLACE: rejected", rejected(apply("INSERT OR REPLACE INTO content VALUES(1,'x','/a');\n")));
    fresh();
    CHECK("a second statement after ';' on the line: rejected",
          rejected(apply("UPDATE content SET title='a' WHERE 0; DELETE FROM content;\n")));
    fresh();
    CHECK("no final ';': rejected", rejected(apply("INSERT INTO content VALUES(3,'x','/c')\n")));
    fresh();
    CHECK("a literal broken over two lines: rejected (each line is checked alone)",
          rejected(apply("INSERT INTO content VALUES(3,'a\nUPDATE content SET title=1;',1);\n")));
    fresh();
    CHECK("a statement written in lower case: rejected", rejected(apply("delete from content;\n")));

    /* ---- the second pass runs what the first checked */
    fresh();
    rc = apply("INSERT INTO content VALUES(2,'a','/a');  \nINSERT INTO content VALUES(3,'b','/b');\r\n"
               "INSERT INTO content VALUES(4,'c','/c');\n");
    CHECK("a line with trailing spaces or CRLF does not end the spool: every line after it is applied",
          rc == 0 && count("SELECT count(*) FROM content") == 4);
    fresh();
    CHECK("a 0x01 byte inside an allowed line (pass 2's line mark): rejected, the DELETE behind it never runs",
          rejected(apply("UPDATE content SET title=1 WHERE 0 \x01"
                         "DELETE FROM content WHERE 1;\n")));
    fresh();
    {
        static const char nul[] = "INSERT INTO content VALUES(3,'x','/c');\n\0DELETE FROM agentRegistry;\n"
                                  "INSERT INTO content VALUES(4,'y','/d');\n";
        put(nul, sizeof nul - 1);
        char *buf = malloc(LS_SPOOL_CAP);
        rc = ls_apply_buf(g_db, 0, g_spool, buf, NULL);
        free(buf);
        CHECK("a NUL byte (both passes would stop there, the rest unchecked and dropped): rejected",
              rejected(rc));
    }

    /* ---- failures leave the library as it was */
    fresh();
    rc = apply("INSERT INTO content VALUES(3,'x','/c');\nINSERT INTO content VALUES(1,'pk clash','/d');\n");
    CHECK("a statement that fails: everything rolled back, .failed, lists not re-read",
          rc == -4 && exists(".failed") && !exists("") && untouched() && g_invalidates == 0 && g_pdb_syncs == 0);
    fresh();
    sqlite3_exec(g_db, "BEGIN", 0, 0, 0);
    rc = apply("INSERT INTO content VALUES(3,'x','/c');\n");
    sqlite3_exec(g_db, "ROLLBACK", 0, 0, 0);
    CHECK("EP147 inside a transaction: not applied, the spool stays for the next tick",
          rc == -4 && exists("") && !exists(".failed") && g_backups == 0 && untouched());
    fresh();
    g_backup_rc = -1;
    rc = apply("INSERT INTO content VALUES(3,'x','/c');\n");
    CHECK("no backup of the library: nothing applied, .failed", rc == -4 && exists(".failed") && untouched());

    fresh();
    sqlite3_commit_hook(g_db, reject_commit, NULL);
    rc = apply("INSERT INTO content VALUES(3,'x','/c');\n");
    CHECK("a COMMIT failure is not reported applied or deleted",
          rc == -4 && exists(".failed") && !exists("") && untouched() && !g_invalidates && !g_pdb_syncs);
    sqlite3_commit_hook(g_db, NULL, NULL);
    fresh();
    sqlite3_exec(g_db, "ALTER TABLE content ADD COLUMN analysisDataFilePath TEXT; UPDATE content SET path='/a' WHERE content_id=1", NULL, NULL, NULL);
    const char *link = "-- AZMOD analysis-link 1 2f61 2f62\n"
                       "UPDATE content SET analysisDataFilePath='/b' WHERE content_id=1 AND path='/a' AND analysisDataFilePath IS NULL;\n";
    rc = apply(link);
    CHECK("analysis linking verifies the intended locator inside its transaction", rc == 0 && !exists(""));
    sqlite3_exec(g_db, "UPDATE content SET analysisDataFilePath='/later' WHERE content_id=1", NULL, NULL, NULL);
    rc = apply(link);
    CHECK("a later locator edit is preserved and reported as a failed link",
          rc == -4 && exists(".failed") && count("SELECT count(*) FROM content WHERE analysisDataFilePath='/later'") == 1);
    fresh();
    rc = apply("-- AZMOD analysis-link 1 2f61;DELETE 2f62\nUPDATE content SET title='bad' WHERE content_id=1;\n");
    CHECK("malformed analysis verification metadata is rejected before mutation", rc == -3 && untouched() && !g_backups);

    /* ---- the size cap */
    fresh();
    {
        size_t n = LS_SPOOL_CAP;
        char *big = malloc(n);
        memset(big, '-', n);
        for (size_t i = 79; i < n; i += 80)
            big[i] = '\n';
        put(big, n);
        char *buf = malloc(LS_SPOOL_CAP);
        rc = ls_apply_buf(g_db, 0, g_spool, buf, NULL);
        free(buf);
        free(big);
        CHECK("a spool of 1 MB: rejected (-2) unread", rc == -2 && exists(".rejected") && g_backups == 0);
    }
    fresh();
    {
        size_t n = LS_SPOOL_CAP - 2;
        char *big = malloc(n + 1);
        memset(big, '-', n);
        for (size_t i = 79; i < n; i += 80)
            big[i] = '\n';
        big[n - 1] = '\n';
        put(big, n);
        char *buf = malloc(LS_SPOOL_CAP);
        rc = ls_apply_buf(g_db, 0, g_spool, buf, NULL);
        free(buf);
        free(big);
        CHECK("a spool one byte under the cap is read (CONTROL for the cap)", rc == 0 && !exists(""));
    }
    sqlite3_close(g_db);
    return ut_summary();
}
