/* SPDX-License-Identifier: GPL-3.0-only */
static bool playlist_page_valid(const void *entries, uint32_t capacity, const az_playlist_order_v1 *out) {
    return capacity <= AZ_PLAYLIST_PAGE_LIMIT && (!capacity || entries) &&
           out && out->size >= sizeof *out && out->version == AZ_DATA_VERSION;
}

static int sdk_playlist_order(const char *id, int stick, uint32_t playlist, uint32_t offset,
                              az_playlist_entry_v1 *entries, uint32_t capacity, az_playlist_order_v1 *out) {
    if (st_mod_owner(id, CM_RA(), "playlist_order") < 0 || g_cm_on_ui ||
        !playlist || !playlist_page_valid(entries, capacity, out))
        return AZ_INVALID;
    if (!sdk_sq_resolve())
        return AZ_UNSUPPORTED;
    return playlist_snapshot(stick, playlist, offset, entries, capacity, out);
}

static int sdk_playlist_move(const char *id, const az_playlist_move_v1 *request, uint64_t *receipt) {
    if (st_mod_owner(id, CM_RA(), "playlist_move") < 0 || g_cm_on_ui)
        return AZ_INVALID;
    return playlist_queue(id, request, receipt);
}

static int sdk_playlist_move_status(const char *id, uint64_t receipt, az_playlist_move_result_v1 *out) {
    if (st_mod_owner(id, CM_RA(), "playlist_move_status") < 0)
        return AZ_INVALID;
    return playlist_poll(id, receipt, out);
}

static int sdk_playlist_copy(const char *id, const az_playlist_copy_v1 *request, uint64_t *receipt) {
    if (st_mod_owner(id, CM_RA(), "playlist_copy") < 0 || g_cm_on_ui)
        return AZ_INVALID;
    return playlist_copy_queue(id, request, receipt);
}

static int sdk_playlist_copy_status(const char *id, uint64_t receipt, az_playlist_copy_result_v1 *out) {
    if (st_mod_owner(id, CM_RA(), "playlist_copy_status") < 0)
        return AZ_INVALID;
    return playlist_copy_poll(id, receipt, out);
}

static int sdk_playlist_children(const char *id, int stick, uint32_t parent, uint32_t offset,
                                 az_playlist_node_v1 *nodes, uint32_t capacity, az_playlist_order_v1 *out) {
    if (st_mod_owner(id, CM_RA(), "playlist_children") < 0 || g_cm_on_ui ||
        !playlist_page_valid(nodes, capacity, out))
        return AZ_INVALID;
    if (!sdk_sq_resolve())
        return AZ_UNSUPPORTED;
    struct playlist_tree tree = {.page = nodes, .offset = offset, .capacity = capacity};
    int rc = tree_snapshot(stick, parent, &tree);
    if (rc == AZ_OK)
        *out = tree.order;
    return rc;
}

static int sdk_playlist_edit(const char *id, const az_playlist_edit_v1 *request, uint64_t *receipt) {
    if (st_mod_owner(id, CM_RA(), "playlist_edit") < 0 || g_cm_on_ui)
        return AZ_INVALID;
    return playlist_edit_queue(id, request, receipt);
}

static int sdk_playlist_edit_status(const char *id, uint64_t receipt, az_playlist_edit_result_v1 *out) {
    if (st_mod_owner(id, CM_RA(), "playlist_edit_status") < 0)
        return AZ_INVALID;
    return playlist_edit_poll(id, receipt, out);
}
