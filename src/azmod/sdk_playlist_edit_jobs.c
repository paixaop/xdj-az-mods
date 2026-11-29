/* SPDX-License-Identifier: GPL-3.0-only */
static bool edit_valid_shape(const az_playlist_edit_v1 *q) {
    return q && q->size >= sizeof *q && q->version == AZ_DATA_VERSION && q->stick < 2 && q->revision;
}

static bool edit_valid_name(const az_playlist_edit_v1 *q) {
    return q->name[0] && memchr(q->name, 0, sizeof q->name);
}

static bool edit_needs_destination(const az_playlist_edit_v1 *q) {
    return q->kind == AZ_PLAYLIST_EDIT_COPY || q->kind == AZ_PLAYLIST_EDIT_REPARENT;
}

static bool edit_valid_destination(const az_playlist_edit_v1 *q) {
    return q->playlist_id && q->destination_stick < 2 && q->destination_revision;
}

static bool edit_valid_track_payload(const az_playlist_edit_v1 *q) {
    if (!q->playlist_id)
        return false;
    if (q->kind == AZ_PLAYLIST_EDIT_ADD_TRACK)
        return q->track_id != 0;
    if (q->kind == AZ_PLAYLIST_EDIT_REMOVE_TRACK)
        return q->position && q->entry_id;
    return q->count && q->positions;
}

static bool edit_valid_tree_payload(const az_playlist_edit_v1 *q) {
    if (q->kind == AZ_PLAYLIST_EDIT_NEW_PLAYLIST || q->kind == AZ_PLAYLIST_EDIT_NEW_FOLDER)
        return !q->playlist_id && edit_valid_name(q);
    if (!q->playlist_id)
        return false;
    switch (q->kind) {
    case AZ_PLAYLIST_EDIT_RENAME: return edit_valid_name(q);
    case AZ_PLAYLIST_EDIT_DELETE: return !(q->flags & ~AZ_PLAYLIST_EDIT_RECURSIVE);
    case AZ_PLAYLIST_EDIT_MOVE_NODE: return q->position != 0;
    default: return false;
    }
}

static bool edit_valid_payload(const az_playlist_edit_v1 *q) {
    if (q->kind >= AZ_PLAYLIST_EDIT_ADD_TRACK && q->kind <= AZ_PLAYLIST_EDIT_REORDER)
        return edit_valid_track_payload(q);
    if (q->kind == AZ_PLAYLIST_EDIT_REPARENT)
        return q->destination_stick == q->stick && edit_valid_destination(q);
    if (q->kind == AZ_PLAYLIST_EDIT_COPY)
        return edit_valid_destination(q);
    if (q->kind == AZ_PLAYLIST_EDIT_UNDO)
        return !q->playlist_id && !q->parent_id;
    return edit_valid_tree_payload(q);
}

static bool edit_capture_sources(struct playlist_job *job, const az_playlist_edit_v1 *q) {
    if (!playlist_source_matches(q->stick, q->source_generation, q->library_id, &job->source))
        return false;
    if (!edit_needs_destination(q))
        return true;
    return playlist_source_matches(q->destination_stick, q->destination_generation,
                                   q->destination_library_id, &job->destination);
}

static int playlist_submit_edit(const char *owner, struct playlist_job *job, uint64_t *receipt) {
    const az_playlist_edit_v1 *q = &job->edit;
    int rc = AZ_OK;
    if (q->kind == AZ_PLAYLIST_EDIT_REORDER) {
        rc = copy_own_positions(job, q->positions, q->count);
        job->edit.positions = job->copy_positions;
    }
    if (rc == AZ_OK)
        rc = playlist_submit(owner, job, receipt);
    if (rc != AZ_PENDING)
        free(job->copy_positions);
    return rc;
}

static int validate_edit_submission(const az_playlist_edit_v1 *q, const uint64_t *receipt) {
    if (!receipt || !edit_valid_shape(q) || !edit_valid_payload(q))
        return AZ_INVALID;
    if (q->kind == AZ_PLAYLIST_EDIT_REORDER && q->count > AZ_PLAYLIST_COPY_LIMIT)
        return AZ_LIMIT;
    if (!playlist_editor_ready())
        return AZ_UNSUPPORTED;
    return AZ_OK;
}

static int playlist_edit_queue(const char *owner, const az_playlist_edit_v1 *q, uint64_t *receipt) {
    int rc = validate_edit_submission(q, receipt);
    if (rc != AZ_OK)
        return rc;
    struct playlist_job job = {.edit = *q, .stick = q->stick, .kind = PLAYLIST_EDIT};
    if (!edit_capture_sources(&job, q))
        return AZ_STALE;
    return playlist_submit_edit(owner, &job, receipt);
}

static int playlist_edit_poll(const char *owner, uint64_t id, az_playlist_edit_result_v1 *out) {
    if (!id || !out || out->size < sizeof *out || out->version != AZ_DATA_VERSION)
        return AZ_INVALID;
    pthread_mutex_lock(&g_playlist_mu);
    int rc = playlist_poll_locked(owner, id, PLAYLIST_EDIT);
    if (rc == AZ_OK)
        *out = g_playlist.edit_result;
    pthread_mutex_unlock(&g_playlist_mu);
    return rc;
}

static int edit_native_status(const struct playlist_edit *edit, void *server) {
    ++t_pst_own;
    int rc = mv_execute(server, NULL);
    --t_pst_own;
    if (rc == -82)
        return AZ_EMPTY;
    if (rc == -80 || rc == -26)
        return AZ_STALE;
    if (rc == -61 || rc == -63)
        return AZ_INVALID;
    edit->result->outcome = rc ? AZ_PLAYLIST_EDIT_UNCERTAIN : AZ_PLAYLIST_EDIT_APPLIED;
    return rc ? AZ_FAILED : AZ_OK;
}

static int edit_undo(const struct playlist_edit *edit, void *server) {
    struct playlist_tree tree = {0};
    int rc = edit_read_tree(edit, &tree);
    if (rc != AZ_OK)
        return rc;
    int entries = atomic_load_explicit(&g_js_n, memory_order_acquire);
    if (!entries)
        return AZ_EMPTY;
    if (g_js[entries - 1].media != edit->media)
        return AZ_STALE;
    g_mv = (typeof(g_mv)) {.op = MV_OP_UNDO, .media = edit->media};
    return edit_native_status(edit, server);
}

static int edit_verify_destination(const struct playlist_edit *edit, uint32_t id) {
    struct playlist_tree actual = {.selected_id = id};
    if (!g_sq.get_autocommit(edit->conn)) {
        lp_exec(edit->conn, "ROLLBACK", NULL);
    } else if (tree_query(edit->conn, edit->request->destination_folder, &actual) == AZ_OK && actual.selected.id) {
        edit->result->playlist_id = id;
        return AZ_OK;
    }
    edit->result->outcome = AZ_PLAYLIST_EDIT_UNCERTAIN;
    return AZ_FAILED;
}

static int edit_same_usb(const struct playlist_edit *edit, void *server) {
    const az_playlist_edit_v1 *q = edit->request;
    struct playlist_tree source = {0}, destination = {0};
    int rc = edit_read_tree(edit, &source);
    if (rc != AZ_OK)
        return rc;
    rc = edit_tree_current(edit->conn, q->destination_folder, q->destination_revision, &destination);
    if (rc != AZ_OK)
        return rc;
    if (strlen(destination.folder_name) >= sizeof g_mv.name)
        return AZ_LIMIT;
    bool copy = q->kind == AZ_PLAYLIST_EDIT_COPY;
    uint32_t id = q->playlist_id;
    if (copy && copy_next_id(edit->conn, &id) != AZ_OK)
        return AZ_LIMIT;
    g_mv = (typeof(g_mv)) {.op = copy ? MV_OP_PLCOPY : MV_OP_PLMOVE, .from = q->playlist_id, .pl = q->destination_folder, .media = edit->media};
    memcpy(g_mv.name, destination.folder_name, strlen(destination.folder_name) + 1);
    rc = edit_native_status(edit, server);
    return rc == AZ_OK ? edit_verify_destination(edit, id) : rc;
}

static bool edit_media_current(uint32_t stick, const struct st_source *source) {
    struct st_source now;
    return st_source_read((int) stick, &now) == AZ_OK && st_resolution_source_equal(source, &now);
}

static bool edit_cross_media_current(void) {
    pthread_mutex_lock(&g_playlist_mu);
    const az_playlist_edit_v1 *q = &g_playlist.edit;
    bool current = edit_media_current(q->stick, &g_playlist.source) &&
                   edit_media_current(q->destination_stick, &g_playlist.destination);
    pthread_mutex_unlock(&g_playlist_mu);
    return current;
}

static int edit_cross_destination(void *conn) {
    pthread_mutex_lock(&g_playlist_mu);
    az_playlist_edit_v1 request = g_playlist.edit;
    struct st_source destination = g_playlist.destination;
    pthread_mutex_unlock(&g_playlist_mu);
    if (!playlist_editor_ready() || !edit_media_current(request.destination_stick, &destination) ||
        !playlist_database_current(conn, &destination))
        return AZ_STALE;
    struct playlist_tree tree = {0};
    return edit_tree_current(conn, request.destination_folder, request.destination_revision, &tree);
}

static int edit_cross_read_target(const struct playlist_job *job, struct playlist_tree *destination) {
    const az_playlist_edit_v1 *q = &job->edit;
    int rc = tree_snapshot((int) q->destination_stick, q->destination_folder, destination);
    if (rc != AZ_OK)
        return rc;
    if (destination->order.revision != q->destination_revision ||
        destination->order.library_id != job->destination.ref.library_id ||
        destination->order.source_generation != job->destination.ref.source_generation)
        return AZ_STALE;
    if (strlen(destination->folder_name) >= sizeof g_cp.dst_name ||
        strlen(job->destination.mount) >= sizeof g_cp.dst_mount)
        return AZ_LIMIT;
    return AZ_OK;
}

static int edit_cross_prepare(const struct playlist_edit *edit, const struct playlist_job *job,
                              struct playlist_tree *source, struct playlist_tree *destination) {
    if (atomic_load_explicit(&g_cp.state, memory_order_acquire) != CP_IDLE)
        return AZ_BUSY;
    int rc = edit_read_tree(edit, source);
    return rc == AZ_OK ? edit_cross_read_target(job, destination) : rc;
}

static int edit_cross_start_worker(const struct playlist_edit *edit) {
    int rc = cp_read((uintptr_t) edit->conn, NULL);
    if (rc && !(rc == -47 && g_cp.kind == CPK_PLAYLIST)) {
        cp_clear_transfer();
        return rc == -46 ? AZ_LIMIT : AZ_FAILED;
    }
    atomic_store(&g_cp.state, CP_COPYING);
    pthread_t worker;
    if (az_thread_create(&worker, NULL, cp_worker, NULL) != 0) {
        atomic_store(&g_cp.state, CP_IDLE);
        cp_clear_transfer();
        return AZ_FAILED;
    }
    pthread_detach(worker);
    return AZ_PENDING;
}

static int playlist_start_cross_copy(const struct playlist_edit *edit, const struct playlist_job *job) {
    struct playlist_tree source = {0}, destination = {0};
    int rc = edit_cross_prepare(edit, job, &source, &destination);
    if (rc != AZ_OK)
        return rc;
    cp_clear_transfer();
    g_cp.ntrk = 0;
    g_cp.nnode = 0;
    g_cp.src_pl_name[0] = 0;
    g_cp.kind = source.selected.attribute == PL_ATTR_FOLDER ? CPK_FOLDER : CPK_PLAYLIST;
    g_cp.src_pl = edit->request->playlist_id;
    g_cp.src_media = edit->media;
    g_cp.dst_pl = edit->request->destination_folder;
    g_cp.dst_attr = PL_ATTR_FOLDER;
    memcpy(g_cp.dst_name, destination.folder_name, strlen(destination.folder_name) + 1);
    memcpy(g_cp.dst_mount, job->destination.mount, strlen(job->destination.mount) + 1);
    atomic_store(&g_cp.done_n, 0);
    g_cp.sdk_media_current = edit_cross_media_current;
    g_cp.sdk_destination = edit_cross_destination;
    g_cp_sdk.playlist_id = 0;
    g_cp_sdk.device_library = AZ_PDB_NOT_ATTEMPTED;
    return edit_cross_start_worker(edit);
}

static void playlist_finish_cross_copy(void) {
    if (atomic_load_explicit(&g_cp.state, memory_order_acquire) != CP_SDK_DONE)
        return;
    az_playlist_edit_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION, .status = AZ_FAILED, .device_library = g_cp_sdk.device_library, .playlist_id = g_cp_sdk.playlist_id};
    if (result.playlist_id) {
        result.status = AZ_OK;
        result.outcome = AZ_PLAYLIST_EDIT_APPLIED;
    } else if (g_cp.rc == -64) {
        result.status = AZ_STALE;
    } else if (g_cp.rc == 0 || g_cp.rc == -56) {
        result.outcome = AZ_PLAYLIST_EDIT_UNCERTAIN;
    }
    playlist_edit_complete(&result);
    atomic_store_explicit(&g_cp.state, CP_IDLE, memory_order_release);
}

static int edit_run(const struct playlist_edit *edit, void *server, const struct playlist_job *job) {
    const az_playlist_edit_v1 *q = edit->request;
    if (!edit->cache)
        return AZ_FAILED;
    if (q->kind == AZ_PLAYLIST_EDIT_UNDO)
        return edit_undo(edit, server);
    if (!edit_needs_destination(q))
        return edit_transaction(edit);
    if (q->destination_stick != q->stick)
        return playlist_start_cross_copy(edit, job);
    return edit_same_usb(edit, server);
}

static void playlist_execute_edit(void *server, void *conn, unsigned media, const struct playlist_job *job, uintptr_t cache) {
    az_playlist_edit_result_v1 result = {.size = sizeof result, .version = AZ_DATA_VERSION};
    struct playlist_edit edit = {.request = &job->edit, .result = &result, .conn = conn, .cache = cache, .media = media};
    result.status = playlist_write_ready(conn, job);
    if (result.status == AZ_OK)
        result.status = edit_run(&edit, server, job);
    if (result.outcome == AZ_PLAYLIST_EDIT_APPLIED) {
        result.device_library = (unsigned) mv_pdb_sync_status(server);
        if (!result.playlist_id && !edit_needs_destination(&job->edit))
            result.playlist_id = job->edit.playlist_id;
    }
    pthread_mutex_lock(&g_playlist_mu);
    if (result.status == AZ_PENDING)
        g_playlist.phase = PLAYLIST_TRANSFERRING;
    else
        playlist_edit_complete(&result);
    atomic_store(&g_mv_state, MV_IDLE);
    pthread_mutex_unlock(&g_playlist_mu);
}
