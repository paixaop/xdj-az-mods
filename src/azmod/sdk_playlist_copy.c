/* SPDX-License-Identifier: GPL-3.0-only */
/* Runs on the same native library thread as other Playlist Editing writes. */
static void *copy_statement(void *conn, const char *query, const uint32_t *values, unsigned count) {
    const struct az_library_sql *sql = az_storage_sql();
    void *statement = NULL;
    if (sql->prepare(conn, query, -1, &statement, NULL) != 0)
        return NULL;
    for (unsigned i = 0; i < count; ++i) {
        if (sql->bind_int64(statement, (int) i + 1, values[i]) != 0) {
            sql->finalize(statement);
            return NULL;
        }
    }
    return statement;
}

static int copy_folder_current(void *conn, const az_playlist_copy_v1 *q) {
    const char query[] = "SELECT name FROM playlist WHERE playlist_id=?1 "
                         "AND COALESCE(playlist_id_parent,0)=?2 AND attribute=1";
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, query, (uint32_t[]) {q->folder_id, q->folder_parent}, 2);
    if (!st)
        return AZ_FAILED;
    int rc = sql->step(st), status = rc == 101 ? AZ_STALE : AZ_FAILED;
    if (rc == 100) {
        const unsigned char *name = sql->col_text(st, 0);
        status = name && !strcmp((const char *) name, q->folder_name) ? AZ_OK : AZ_STALE;
    }
    sql->finalize(st);
    return status;
}

static int copy_read_source(void *conn, const az_playlist_copy_v1 *q, az_playlist_entry_v1 *rows) {
    az_playlist_order_v1 order = {0};
    int rc = playlist_order_query(conn, q->playlist_id, 0, rows, q->count, &order);
    if (rc != AZ_OK)
        return rc == AZ_NOT_FOUND ? AZ_STALE : rc;
    return order.total == q->count && order.revision == q->revision ? AZ_OK : AZ_STALE;
}

static int copy_next_id(void *conn, uint32_t *id) {
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, "SELECT MAX(16384,COALESCE(MAX(playlist_id),0)) FROM playlist", NULL, 0);
    if (!st)
        return AZ_FAILED;
    long long largest = sql->step(st) == 100 ? sql->col_int64(st, 0) : -1;
    sql->finalize(st);
    if (largest < 0)
        return AZ_FAILED;
    if (largest >= INT_MAX)
        return AZ_LIMIT;
    *id = (uint32_t) largest + 1;
    return AZ_OK;
}

static int copy_insert_list(void *conn, const az_playlist_copy_v1 *q, uint32_t id) {
    static const char query[] =
        "WITH RECURSIVE suffix(n) AS (VALUES(0) UNION ALL SELECT n+1 FROM suffix WHERE n<99), "
        "names(n,title) AS (SELECT n,p.name||' (Set)'||CASE WHEN n=0 THEN '' ELSE printf(' (%d)',n) END "
        "FROM playlist p CROSS JOIN suffix WHERE p.playlist_id=?3) "
        "INSERT INTO playlist(playlist_id,sequenceNo,name,image_id,attribute,playlist_id_parent) "
        "SELECT ?1,(SELECT COALESCE(MAX(sequenceNo),0)+1 FROM playlist WHERE playlist_id_parent=?2), "
        "title,0,0,?2 FROM names WHERE NOT EXISTS "
        "(SELECT 1 FROM playlist WHERE playlist_id_parent=?2 AND name=names.title) ORDER BY n LIMIT 1";
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, query, (uint32_t[]) {id, q->folder_id, q->playlist_id}, 3);
    if (!st)
        return AZ_FAILED;
    int rc = sql->step(st);
    sql->finalize(st);
    return rc == 101 ? AZ_OK : AZ_FAILED;
}

static int copy_insert_track(void *st, int (*reset)(void *), uint32_t id, uint32_t track, uint32_t position) {
    const struct az_library_sql *sql = az_storage_sql();
    if (sql->bind_int64(st, 1, id) || sql->bind_int64(st, 2, track) || sql->bind_int64(st, 3, position))
        return AZ_FAILED;
    return sql->step(st) == 101 && reset(st) == 0 ? AZ_OK : AZ_FAILED;
}

static int copy_insert_tracks(void *conn, const az_playlist_copy_v1 *q, uint32_t id,
                              const az_playlist_entry_v1 *rows) {
    static const char query[] =
        "INSERT INTO playlist_content(playlist_id,content_id,sequenceNo) "
        "SELECT ?1,content_id,?3 FROM content WHERE content_id=?2";
    int (*reset)(void *);
    *(void **) &reset = dlsym(RTLD_DEFAULT, "sqlite3_reset");
    if (!reset)
        return AZ_UNSUPPORTED;
    void *st = copy_statement(conn, query, NULL, 0);
    if (!st)
        return AZ_FAILED;
    int status = AZ_OK;
    for (uint32_t i = 0; i < q->count && status == AZ_OK; ++i)
        status = copy_insert_track(st, reset, id, rows[q->positions[i] - 1].track_id, i + 1);
    az_storage_sql()->finalize(st);
    return status;
}

static int copy_read_name(void *conn, uint32_t id, uint32_t folder, char name[AZ_PLAYLIST_COPY_NAME_MAX]) {
    const char query[] = "SELECT name FROM playlist WHERE playlist_id=?1 AND playlist_id_parent=?2 AND attribute=0";
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, query, (uint32_t[]) {id, folder}, 2);
    if (!st)
        return AZ_FAILED;
    int rc = sql->step(st);
    const unsigned char *title = rc == 100 ? sql->col_text(st, 0) : NULL;
    if (title)
        snprintf(name, AZ_PLAYLIST_COPY_NAME_MAX, "%s", (const char *) title);
    sql->finalize(st);
    return rc == 101 ? AZ_LIMIT : name[0] ? AZ_OK
                                          : AZ_FAILED;
}

static bool copy_rows_match(void *st, const az_playlist_copy_v1 *q, const az_playlist_entry_v1 *rows) {
    const struct az_library_sql *sql = az_storage_sql();
    for (uint32_t i = 0; i < q->count; ++i)
        if (sql->step(st) != 100 || sql->col_int64(st, 0) != rows[q->positions[i] - 1].track_id ||
            sql->col_int64(st, 1) != i + 1)
            return false;
    return sql->step(st) == 101;
}

static int copy_verify(void *conn, const az_playlist_copy_v1 *q, uint32_t id,
                       const az_playlist_entry_v1 *rows) {
    const char query[] = "SELECT content_id,sequenceNo FROM playlist_content "
                         "WHERE playlist_id=?1 ORDER BY sequenceNo,rowid";
    void *st = copy_statement(conn, query, &id, 1);
    if (!st)
        return AZ_FAILED;
    bool match = copy_rows_match(st, q, rows);
    az_storage_sql()->finalize(st);
    return match ? AZ_OK : AZ_FAILED;
}

static int copy_build(void *conn, const az_playlist_copy_v1 *q, az_playlist_entry_v1 *rows,
                      az_playlist_copy_result_v1 *result) {
    int status = copy_folder_current(conn, q);
    if (status == AZ_OK)
        jr_scope_parent(conn, q->folder_id);
    if (status == AZ_OK)
        status = copy_read_source(conn, q, rows);
    if (status == AZ_OK)
        status = copy_next_id(conn, &result->playlist_id);
    if (status == AZ_OK)
        status = copy_insert_list(conn, q, result->playlist_id);
    if (status == AZ_OK)
        status = copy_read_name(conn, result->playlist_id, q->folder_id, result->name);
    if (status == AZ_OK)
        status = copy_insert_tracks(conn, q, result->playlist_id, rows);
    if (status == AZ_OK)
        status = copy_verify(conn, q, result->playlist_id, rows);
    return status;
}

static int copy_rollback(void *conn, az_playlist_copy_result_v1 *result, int status) {
    if (!g_sq.get_autocommit(conn) && lp_exec(conn, "ROLLBACK", NULL) != 0) {
        result->outcome = AZ_PLAYLIST_CREATE_UNCERTAIN;
        return AZ_FAILED;
    }
    result->playlist_id = 0;
    result->name[0] = '\0';
    return status;
}

static int copy_transaction(void *conn, const az_playlist_copy_v1 *q, az_playlist_entry_v1 *rows,
                            az_playlist_copy_result_v1 *result) {
    if (lp_exec(conn, "BEGIN IMMEDIATE", NULL) != 0)
        return AZ_BUSY;
    int status = copy_build(conn, q, rows, result);
    if (status != AZ_OK)
        return copy_rollback(conn, result, status);
    if (lp_exec(conn, "COMMIT", NULL) != 0) {
        result->outcome = AZ_PLAYLIST_CREATE_UNCERTAIN;
        return copy_rollback(conn, result, AZ_FAILED);
    }
    result->outcome = AZ_PLAYLIST_CREATED;
    return AZ_OK;
}

static int playlist_copy_write(void *conn, const az_playlist_copy_v1 *q, az_playlist_copy_result_v1 *result) {
    if (lib_backup(conn, NULL) != 0)
        return AZ_FAILED;
    az_playlist_entry_v1 *rows = malloc(q->count * sizeof *rows);
    if (!rows)
        return AZ_FAILED;
    int status = copy_transaction(conn, q, rows, result);
    free(rows);
    return status;
}
