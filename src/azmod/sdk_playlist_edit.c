/* SPDX-License-Identifier: GPL-3.0-only */
struct playlist_edit {
    const az_playlist_edit_v1 *request;
    az_playlist_edit_result_v1 *result;
    void *conn;
    uintptr_t cache;
    unsigned media;
};

static int edit_tree_current(void *conn, uint32_t parent, uint64_t revision, struct playlist_tree *tree) {
    int status = tree_query(conn, parent, tree);
    if (status != AZ_OK)
        return status == AZ_NOT_FOUND ? AZ_STALE : status;
    return tree->order.revision == revision ? AZ_OK : AZ_STALE;
}

static int edit_read_tree(const struct playlist_edit *edit, struct playlist_tree *tree) {
    const az_playlist_edit_v1 *q = edit->request;
    tree->selected_id = q->playlist_id;
    int status = edit_tree_current(edit->conn, q->parent_id, q->revision, tree);
    if (status != AZ_OK || !q->playlist_id)
        return status;
    return tree->selected.id && tree->selected.attribute <= PL_ATTR_FOLDER ? AZ_OK : AZ_STALE;
}

static int edit_named_statement(void *conn, const char *query, const uint32_t *args, unsigned count, const char *name) {
    int (*bind_text)(void *, int, const char *, int, void *);
    *(void **) &bind_text = dlsym(RTLD_DEFAULT, "sqlite3_bind_text");
    if (!bind_text)
        return AZ_UNSUPPORTED;
    void *st = copy_statement(conn, query, args, count);
    if (!st)
        return AZ_FAILED;
    const struct az_library_sql *sql = az_storage_sql();
    int rc = bind_text(st, (int) count + 1, name, -1, NULL);
    if (!rc)
        rc = sql->step(st);
    sql->finalize(st);
    return rc == 101 ? AZ_OK : AZ_FAILED;
}

static int edit_verify_name(void *conn, uint32_t id, const char *name) {
    char current[AZ_PLAYLIST_COPY_NAME_MAX];
    if (!sq_text(conn, "SELECT name FROM playlist WHERE playlist_id=?1", id, current, sizeof current))
        return AZ_INVALID;
    return strcmp(current, name) ? AZ_INVALID : AZ_OK;
}

static int edit_create(const struct playlist_edit *edit) {
    static const char query[] =
        "INSERT INTO playlist(playlist_id,sequenceNo,name,image_id,attribute,playlist_id_parent) "
        "SELECT ?1,(SELECT COALESCE(MAX(sequenceNo),0)+1 FROM playlist WHERE COALESCE(playlist_id_parent,0)=?2), "
        "?4,0,?3,?2 WHERE NOT EXISTS(SELECT 1 FROM playlist WHERE COALESCE(playlist_id_parent,0)=?2 AND name=?4)";
    const az_playlist_edit_v1 *q = edit->request;
    uint32_t id = 0;
    int rc = copy_next_id(edit->conn, &id);
    if (rc != AZ_OK)
        return rc;
    jr_scope_parent(edit->conn, q->parent_id);
    uint32_t args[] = {id, q->parent_id, q->kind == AZ_PLAYLIST_EDIT_NEW_FOLDER};
    rc = edit_named_statement(edit->conn, query, args, 3, q->name);
    if (rc != AZ_OK)
        return rc;
    rc = edit_verify_name(edit->conn, id, q->name);
    if (rc == AZ_OK)
        edit->result->playlist_id = id;
    return rc;
}

static int edit_rename(const struct playlist_edit *edit) {
    static const char query[] =
        "UPDATE playlist SET name=?3 WHERE playlist_id=?1 AND NOT EXISTS "
        "(SELECT 1 FROM playlist WHERE COALESCE(playlist_id_parent,0)=?2 AND name=?3 AND playlist_id<>?1)";
    const az_playlist_edit_v1 *q = edit->request;
    jr_scope_parent(edit->conn, q->parent_id);
    uint32_t args[] = {q->playlist_id, q->parent_id};
    int rc = edit_named_statement(edit->conn, query, args, 2, q->name);
    return rc == AZ_OK ? edit_verify_name(edit->conn, q->playlist_id, q->name) : rc;
}

enum {
    EDIT_TREE_LIMIT = 500
};
struct edit_delete_node {
    uint32_t id;
    bool folder;
};

static bool edit_delete_node_valid(long long id, long long attribute) {
    return id > 0 && id <= INT_MAX && (attribute == PL_ATTR_LIST || attribute == PL_ATTR_FOLDER);
}

static int edit_collect_delete(void *conn, uint32_t root, struct edit_delete_node *nodes, unsigned *count) {
    static const char query[] =
        "WITH RECURSIVE branch(id,attribute) AS (SELECT playlist_id,attribute FROM playlist WHERE playlist_id=?1 "
        "UNION SELECT p.playlist_id,p.attribute FROM playlist p JOIN branch b ON p.playlist_id_parent=b.id) "
        "SELECT id,attribute FROM branch LIMIT 501";
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, query, &root, 1);
    if (!st)
        return AZ_FAILED;
    int step;
    while ((step = sql->step(st)) == 100 && *count < EDIT_TREE_LIMIT) {
        long long id = sql->col_int64(st, 0), attribute = sql->col_int64(st, 1);
        if (!edit_delete_node_valid(id, attribute)) {
            sql->finalize(st);
            return AZ_INVALID;
        }
        nodes[(*count)++] = (struct edit_delete_node) {(uint32_t) id, attribute == PL_ATTR_FOLDER};
    }
    sql->finalize(st);
    return step == 101 ? AZ_OK : step == 100 ? AZ_LIMIT
                                             : AZ_FAILED;
}

static int edit_delete_row(void *conn, struct edit_delete_node node) {
    static const char contents[] = "DELETE FROM playlist_content WHERE playlist_id=?1";
    static const char remove[] = "DELETE FROM playlist WHERE playlist_id=?1";
    if (!node.folder && sq_exec4(conn, contents, node.id, 0, 0, 0))
        return AZ_FAILED;
    if (sq_exec4(conn, remove, node.id, 0, 0, 0))
        return AZ_FAILED;
    long long remaining[1];
    const char verify[] = "SELECT (SELECT COUNT(*) FROM playlist WHERE playlist_id=?1)"
                          "+(SELECT COUNT(*) FROM playlist_content WHERE playlist_id=?1)";
    return sq_row(conn, verify, node.id, -1, remaining, 1) == 1 && !remaining[0] ? AZ_OK : AZ_FAILED;
}

static int edit_delete(const struct playlist_edit *edit) {
    const az_playlist_edit_v1 *q = edit->request;
    struct edit_delete_node nodes[EDIT_TREE_LIMIT];
    unsigned count = 0;
    int rc = edit_collect_delete(edit->conn, q->playlist_id, nodes, &count);
    if (rc != AZ_OK)
        return rc;
    if (count > 1 && !(q->flags & AZ_PLAYLIST_EDIT_RECURSIVE))
        return AZ_INVALID;
    jr_scope_parent(edit->conn, q->parent_id);
    for (unsigned i = 0; i < count; ++i) {
        if (nodes[i].folder)
            jr_scope_parent(edit->conn, nodes[i].id);
        else
            jr_scope_pc(edit->conn, nodes[i].id);
    }
    while (count && rc == AZ_OK)
        rc = edit_delete_row(edit->conn, nodes[--count]);
    return rc;
}

static int edit_write_positions(void *conn, const char *query, const uint64_t *ids, uint32_t count, long long start) {
    for (uint32_t i = 0; i < count; ++i)
        if (sq_exec4(conn, query, start + i, (long long) ids[i], 0, 0))
            return AZ_FAILED;
    return AZ_OK;
}

static int edit_resequence(void *conn, uint32_t scope, const uint64_t *ids, uint32_t count, bool tracks) {
    const char *max_query = tracks ? "SELECT COALESCE(MAX(sequenceNo),0) FROM playlist_content WHERE playlist_id=?1"
                                   : "SELECT COALESCE(MAX(sequenceNo),0) FROM playlist WHERE COALESCE(playlist_id_parent,0)=?1";
    const char *update = tracks ? "UPDATE playlist_content SET sequenceNo=?1 WHERE rowid=?2"
                                : "UPDATE playlist SET sequenceNo=?1 WHERE playlist_id=?2";
    long long max[1];
    if (sq_row(conn, max_query, scope, -1, max, 1) != 1)
        return AZ_FAILED;
    long long highest = max[0] > (long long) count ? max[0] : (long long) count;
    if (highest > LLONG_MAX - count)
        return AZ_LIMIT;
    int rc = edit_write_positions(conn, update, ids, count, highest + 1);
    return rc == AZ_OK ? edit_write_positions(conn, update, ids, count, 1) : rc;
}

static bool edit_verify_positions(void *conn, const char *query, uint32_t scope, const uint64_t *ids, uint32_t count) {
    const struct az_library_sql *sql = az_storage_sql();
    void *st = copy_statement(conn, query, &scope, 1);
    if (!st)
        return false;
    uint32_t position = 0;
    for (; position < count && sql->step(st) == 100; ++position)
        if ((uint64_t) sql->col_int64(st, 0) != ids[position] || sql->col_int64(st, 1) != position + 1)
            break;
    bool match = position == count && sql->step(st) == 101;
    sql->finalize(st);
    return match;
}

static void move_node_id(uint64_t *ids, uint32_t from, uint32_t to) {
    uint64_t id = ids[from];
    if (from < to)
        memmove(ids + from, ids + from + 1, (to - from) * sizeof *ids);
    else
        memmove(ids + to + 1, ids + to, (from - to) * sizeof *ids);
    ids[to] = id;
}

static int edit_move_node_order(const struct playlist_edit *edit, struct playlist_tree *tree) {
    const az_playlist_edit_v1 *q = edit->request;
    int rc = edit_read_tree(edit, tree);
    if (rc != AZ_OK)
        return rc;
    if (q->position > tree->order.total)
        return AZ_INVALID;
    move_node_id(tree->ids, tree->selected.position - 1, q->position - 1);
    jr_scope_parent(edit->conn, q->parent_id);
    rc = edit_resequence(edit->conn, q->parent_id, tree->ids, tree->order.total, false);
    if (rc != AZ_OK)
        return rc;
    const char query[] = "SELECT playlist_id,sequenceNo FROM playlist WHERE COALESCE(playlist_id_parent,0)=?1 ORDER BY sequenceNo,playlist_id";
    return edit_verify_positions(edit->conn, query, q->parent_id, tree->ids, tree->order.total) ? AZ_OK : AZ_FAILED;
}

static int edit_move_node(const struct playlist_edit *edit) {
    uint64_t *ids = malloc(AZ_PLAYLIST_COPY_LIMIT * sizeof *ids);
    if (!ids)
        return AZ_FAILED;
    struct playlist_tree tree = {.ids = ids};
    int rc = edit_move_node_order(edit, &tree);
    free(ids);
    return rc;
}

static int edit_track_snapshot(const struct playlist_edit *edit, az_playlist_entry_v1 *rows,
                               az_playlist_order_v1 *order) {
    const az_playlist_edit_v1 *q = edit->request;
    int rc = playlist_order_query(edit->conn, q->playlist_id, 0, rows, rows ? AZ_PLAYLIST_COPY_LIMIT : 0, order);
    if (rc != AZ_OK)
        return rc == AZ_NOT_FOUND ? AZ_STALE : rc;
    return order->revision == q->revision ? AZ_OK : AZ_STALE;
}

static int edit_add_track(const struct playlist_edit *edit) {
    const az_playlist_edit_v1 *q = edit->request;
    az_playlist_order_v1 order = {0};
    int rc = edit_track_snapshot(edit, NULL, &order);
    if (rc != AZ_OK)
        return rc;
    if (order.total == AZ_PLAYLIST_COPY_LIMIT)
        return AZ_LIMIT;
    jr_scope_pc(edit->conn, q->playlist_id);
    const char query[] = "INSERT INTO playlist_content(playlist_id,content_id,sequenceNo) "
                         "SELECT ?1,content_id,(SELECT COALESCE(MAX(sequenceNo),0)+1 FROM playlist_content "
                         "WHERE playlist_id=?1) FROM content WHERE content_id=?2";
    if (sq_exec4(edit->conn, query, q->playlist_id, q->track_id, 0, 0))
        return AZ_FAILED;
    az_playlist_order_v1 after = {0};
    az_playlist_entry_v1 entry = {0};
    rc = playlist_order_query(edit->conn, q->playlist_id, order.total, &entry, 1, &after);
    return rc == AZ_OK && after.total == order.total + 1 && entry.track_id == q->track_id ? AZ_OK : AZ_NOT_FOUND;
}

static int edit_track_ids(const struct playlist_edit *edit, const az_playlist_entry_v1 *rows,
                          uint64_t *ids, uint32_t *count) {
    const az_playlist_edit_v1 *q = edit->request;
    if (q->kind == AZ_PLAYLIST_EDIT_REORDER) {
        if (q->count != *count)
            return AZ_STALE;
        for (uint32_t i = 0; i < *count; ++i)
            ids[i] = rows[q->positions[i] - 1].entry_id;
        return AZ_OK;
    }
    if (q->position > *count || rows[q->position - 1].entry_id != q->entry_id)
        return AZ_STALE;
    if (sq_exec4(edit->conn, "DELETE FROM playlist_content WHERE rowid=?1", (long long) q->entry_id, 0, 0, 0))
        return AZ_FAILED;
    uint32_t written = 0;
    for (uint32_t i = 0; i < *count; ++i)
        if (i + 1 != q->position)
            ids[written++] = rows[i].entry_id;
    *count = written;
    return AZ_OK;
}

static int edit_track_order(const struct playlist_edit *edit, az_playlist_entry_v1 *rows, uint64_t *ids) {
    const az_playlist_edit_v1 *q = edit->request;
    az_playlist_order_v1 order = {0};
    int rc = edit_track_snapshot(edit, rows, &order);
    if (rc != AZ_OK)
        return rc;
    jr_scope_pc(edit->conn, q->playlist_id);
    rc = edit_track_ids(edit, rows, ids, &order.total);
    if (rc != AZ_OK)
        return rc;
    rc = edit_resequence(edit->conn, q->playlist_id, ids, order.total, true);
    if (rc != AZ_OK)
        return rc;
    const char query[] = "SELECT rowid,sequenceNo FROM playlist_content WHERE playlist_id=?1 ORDER BY sequenceNo,rowid";
    return edit_verify_positions(edit->conn, query, q->playlist_id, ids, order.total) ? AZ_OK : AZ_FAILED;
}

static int edit_tracks(const struct playlist_edit *edit) {
    struct edit_track_work {
        az_playlist_entry_v1 rows[AZ_PLAYLIST_COPY_LIMIT];
        uint64_t ids[AZ_PLAYLIST_COPY_LIMIT];
    };
    struct edit_track_work *work = malloc(sizeof *work);
    if (!work)
        return AZ_FAILED;
    int rc = edit_track_order(edit, work->rows, work->ids);
    free(work);
    return rc;
}

static int edit_tree_mutation(const struct playlist_edit *edit) {
    struct playlist_tree tree = {0};
    int rc = edit_read_tree(edit, &tree);
    if (rc != AZ_OK)
        return rc;
    if (edit->request->kind == AZ_PLAYLIST_EDIT_DELETE)
        return edit_delete(edit);
    if (edit->request->kind == AZ_PLAYLIST_EDIT_RENAME)
        return edit_rename(edit);
    return edit_create(edit);
}

static int edit_mutation(const struct playlist_edit *edit) {
    switch (edit->request->kind) {
    case AZ_PLAYLIST_EDIT_MOVE_NODE: return edit_move_node(edit);
    case AZ_PLAYLIST_EDIT_ADD_TRACK: return edit_add_track(edit);
    case AZ_PLAYLIST_EDIT_REMOVE_TRACK:
    case AZ_PLAYLIST_EDIT_REORDER: return edit_tracks(edit);
    default: return edit_tree_mutation(edit);
    }
}

static int edit_rollback(const struct playlist_edit *edit, int rc) {
    if (!g_sq.get_autocommit(edit->conn) && lp_exec(edit->conn, "ROLLBACK", NULL))
        edit->result->outcome = AZ_PLAYLIST_EDIT_UNCERTAIN;
    jr_clear();
    edit->result->playlist_id = 0;
    return rc;
}

static int edit_transaction(const struct playlist_edit *edit) {
    if (lib_backup(edit->conn, NULL))
        return AZ_FAILED;
    if (lp_exec(edit->conn, "BEGIN IMMEDIATE", NULL))
        return AZ_BUSY;
    jr_clear();
    g_jr.media = edit->media;
    snprintf(g_jr_desc, sizeof g_jr_desc, "%s", "Playlist edit");
    int rc = edit_mutation(edit);
    if (rc != AZ_OK)
        return edit_rollback(edit, rc);
    if (lp_exec(edit->conn, "COMMIT", NULL)) {
        edit->result->outcome = AZ_PLAYLIST_EDIT_UNCERTAIN;
        return edit_rollback(edit, AZ_FAILED);
    }
    jr_after(edit->conn, 0);
    lib_invalidate(edit->cache, edit->conn, NULL);
    edit->result->outcome = AZ_PLAYLIST_EDIT_APPLIED;
    return AZ_OK;
}
