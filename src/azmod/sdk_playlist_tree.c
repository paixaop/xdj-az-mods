/* SPDX-License-Identifier: GPL-3.0-only */
struct playlist_tree {
    az_playlist_order_v1 order;
    uint32_t offset, capacity, selected_id;
    az_playlist_node_v1 *page;
    uint64_t *ids;
    az_playlist_node_v1 selected;
    char folder_name[AZ_PLAYLIST_COPY_NAME_MAX];
};

static void tree_copy_name(char out[AZ_PLAYLIST_COPY_NAME_MAX], const unsigned char *name) {
    snprintf(out, AZ_PLAYLIST_COPY_NAME_MAX, "%s", name ? (const char *) name : "");
}

static int tree_collect(void *st, uint32_t parent, struct playlist_tree *tree) {
    const struct az_library_sql *sql = az_storage_sql();
    long long id = sql->col_int64(st, 2);
    if (!id)
        return AZ_OK; /* LEFT JOIN placeholder for an empty folder */
    if (id < 0 || id > INT_MAX || tree->order.total == AZ_PLAYLIST_COPY_LIMIT)
        return AZ_LIMIT;
    uint32_t position = ++tree->order.total;
    unsigned attribute = (unsigned) sql->col_int64(st, 4);
    const unsigned char *name = sql->col_text(st, 3);
    uint64_t hash = playlist_hash_number(tree->order.revision, playlist_hash_name(name, (uint32_t) id));
    hash = playlist_hash_number(hash, attribute);
    tree->order.revision = playlist_hash_number(hash, (uint64_t) sql->col_int64(st, 5));
    az_playlist_node_v1 node = {.id = (uint32_t) id, .parent = parent, .position = position, .attribute = attribute};
    tree_copy_name(node.name, name);
    if (tree->ids)
        tree->ids[position - 1] = node.id;
    if (node.id == tree->selected_id)
        tree->selected = node;
    if (position > tree->offset && tree->order.returned < tree->capacity)
        tree->page[tree->order.returned++] = node;
    return AZ_OK;
}

static int tree_read_rows(void *st, uint32_t parent, struct playlist_tree *tree) {
    const struct az_library_sql *sql = az_storage_sql();
    int step = sql->step(st);
    if (step != 100)
        return step == 101 ? AZ_NOT_FOUND : AZ_FAILED;
    const unsigned char *name = sql->col_text(st, 0);
    tree_copy_name(tree->folder_name, name);
    tree->order.revision = playlist_hash_number(playlist_hash_name(name, parent), (uint64_t) sql->col_int64(st, 1));
    do {
        int status = tree_collect(st, parent, tree);
        if (status != AZ_OK)
            return status;
        step = sql->step(st);
    } while (step == 100);
    if (!tree->order.revision)
        tree->order.revision = 1;
    return step == 101 ? AZ_OK : AZ_FAILED;
}

static int tree_query(void *conn, uint32_t parent, struct playlist_tree *tree) {
    static const char query[] =
        "WITH folder(name,parent) AS (SELECT '',0 WHERE ?1=0 UNION ALL "
        "SELECT name,playlist_id_parent FROM playlist WHERE playlist_id=?1 AND attribute=1) "
        "SELECT f.name,f.parent,p.playlist_id,p.name,p.attribute,p.sequenceNo FROM folder f "
        "LEFT JOIN playlist p ON COALESCE(p.playlist_id_parent,0)=?1 "
        "ORDER BY p.sequenceNo,p.playlist_id";
    void *st = copy_statement(conn, query, &parent, 1);
    if (!st)
        return AZ_FAILED;
    int rc = tree_read_rows(st, parent, tree);
    az_storage_sql()->finalize(st);
    return rc;
}

static int tree_snapshot_open(const char *path, uint32_t parent, struct playlist_tree *tree) {
    uint64_t before = st_disk_sig(path);
    if (!before || !st_database_quiet(path))
        return AZ_BUSY;
    void *conn = sdk_db_open(path);
    if (!conn)
        return AZ_FAILED;
    int status = tree_query(conn, parent, tree);
    az_storage_sql()->close(conn);
    if (before != st_disk_sig(path) || !st_database_quiet(path))
        return AZ_STALE;
    return status;
}

static int tree_snapshot(int stick, uint32_t parent, struct playlist_tree *tree) {
    struct st_source source, after;
    char path[1024];
    if (st_source_read(stick, &source) != AZ_OK || !st_source_database(&source, path))
        return AZ_STALE;
    int status = tree_snapshot_open(path, parent, tree);
    if (status != AZ_OK)
        return status;
    if (st_source_read(stick, &after) != AZ_OK || !st_resolution_source_equal(&source, &after))
        return AZ_STALE;
    tree->order.size = sizeof tree->order;
    tree->order.version = AZ_DATA_VERSION;
    tree->order.source_generation = after.ref.source_generation;
    tree->order.library_id = after.ref.library_id;
    return AZ_OK;
}
