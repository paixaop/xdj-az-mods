/* SPDX-License-Identifier: GPL-3.0-only */
static bool jr_playlist_equal(const struct jpl *a, const struct jpl *b) {
    return a->id == b->id && a->seq == b->seq && a->img == b->img &&
           a->attr == b->attr && a->parent == b->parent && !strcmp(a->name, b->name);
}

static bool jr_same_playlists(struct jpl *a, struct jpl *b, int count) {
    if (count > 1) {
        qsort(a, (size_t) count, sizeof *a, jr_cmp_pl);
        qsort(b, (size_t) count, sizeof *b, jr_cmp_pl);
    }
    for (int i = 0; i < count; ++i)
        if (!jr_playlist_equal(&a[i], &b[i]))
            return false;
    return true;
}

static bool jr_same_tracks(struct jpc *a, struct jpc *b, int count) {
    if (count > 1) {
        qsort(a, (size_t) count, sizeof *a, jr_cmp_pc);
        qsort(b, (size_t) count, sizeof *b, jr_cmp_pc);
    }
    for (int i = 0; i < count; ++i)
        if (jr_cmp_pc(&a[i], &b[i]))
            return false;
    return true;
}

static int jr_same(struct jpl *a, int na, struct jpl *b, int nb, struct jpc *c, int nc,
                   struct jpc *d, int nd) {
    return na == nb && nc == nd && jr_same_playlists(a, b, na) && jr_same_tracks(c, d, nc);
}
static void lib_invalidate(uintptr_t cache, void *conn, FILE *lg);
static int lp_exec(void *conn, const char *sql, FILE *lg);
static int sq_exec4(void *conn, const char *sql, long long a, long long b, long long c,
                    long long d);
/* the rows of an entry's scopes as they are now (jr_read_now, for a stored entry) */
static int js_read_now(void *c, struct jentry *e, struct jpl **pl, int *npl, int *cpl,
                       struct jpc **pc, int *npc, int *cpc) {
    *npl = *npc = 0;
    for (int i = 0; i < e->n_par; i++)
        if (jr_read_pl(c, e->sc_par[i], pl, npl, cpl))
            return -1;
    for (int i = 0; i < e->n_pc; i++)
        if (jr_read_pc(c, e->sc_pc[i], pc, npc, cpc))
            return -1;
    return 0;
}
struct jr_undo_work {
    void *conn;
    FILE *log;
    struct jentry *entry;
    int (*bind_text)(void *, int, const char *, int, void *);
    struct jpl *playlists;
    struct jpc *tracks;
    int npl, cpl, npc, cpc;
};

static int jr_undo_verify(struct jr_undo_work *work, bool before) {
    struct jentry *e = work->entry;
    if (js_read_now(work->conn, e, &work->playlists, &work->npl, &work->cpl,
                    &work->tracks, &work->npc, &work->cpc))
        return -1;
    bool same = jr_same(work->playlists, work->npl, before ? e->bpl : e->apl,
                        before ? e->nbpl : e->napl, work->tracks, work->npc,
                        before ? e->bpc : e->apc, before ? e->nbpc : e->napc);
    return same ? 0 : before ? -81
                             : -80;
}

static int jr_undo_clear_after(const struct jr_undo_work *work) {
    const struct jentry *e = work->entry;
    for (int i = 0; i < e->n_pc; ++i)
        if (sq_exec4(work->conn, "DELETE FROM playlist_content WHERE playlist_id = ?1",
                     e->sc_pc[i], 0, 0, 0))
            return -43;
    for (int i = 0; i < e->napl; ++i)
        if (sq_exec4(work->conn, "DELETE FROM playlist WHERE playlist_id = ?1",
                     e->apl[i].id, 0, 0, 0))
            return -43;
    return 0;
}

static int jr_undo_insert_playlist(const struct jr_undo_work *work, const struct jpl *row) {
    static const char query[] =
        "INSERT INTO playlist(playlist_id,sequenceNo,name,image_id,attribute,playlist_id_parent) "
        "VALUES(?1,?2,?6,?3,?4,?5)";
    void *st = NULL;
    if (g_sq.prepare(work->conn, query, -1, &st, NULL) != 0 || !st)
        return -42;
    const long long values[] = {row->id, row->seq, row->img, row->attr, row->parent};
    int rc = 0;
    for (unsigned i = 0; i < sizeof values / sizeof values[0] && !rc; ++i)
        rc = g_sq.bind_int64(st, (int) i + 1, values[i]);
    if (!rc)
        rc = work->bind_text(st, 6, row->name, -1, NULL);
    if (!rc)
        rc = g_sq.step(st);
    g_sq.finalize(st);
    return rc == 101 ? 0 : -43;
}

static int jr_undo_restore(const struct jr_undo_work *work) {
    const struct jentry *e = work->entry;
    for (int i = 0; i < e->nbpl; ++i) {
        int rc = jr_undo_insert_playlist(work, &e->bpl[i]);
        if (rc)
            return rc;
    }
    for (int i = 0; i < e->nbpc; ++i)
        if (sq_exec4(work->conn, "INSERT INTO playlist_content(playlist_id,content_id,sequenceNo) VALUES(?1,?2,?3)",
                     e->bpc[i].pl, e->bpc[i].cid, e->bpc[i].seq, 0))
            return -43;
    return 0;
}

static int jr_undo_apply(struct jr_undo_work *work) {
    int rc = lp_exec(work->conn, "BEGIN IMMEDIATE", work->log);
    if (rc)
        return -43;
    rc = jr_undo_verify(work, false);
    if (!rc)
        rc = jr_undo_clear_after(work);
    if (!rc)
        rc = jr_undo_restore(work);
    if (!rc)
        rc = jr_undo_verify(work, true);
    if (!rc && lp_exec(work->conn, "COMMIT", work->log))
        rc = -43;
    if (rc && !g_sq.get_autocommit(work->conn))
        lp_exec(work->conn, "ROLLBACK", work->log);
    return rc;
}

static void jr_undo_finish(struct jr_undo_work *work, uintptr_t cache, int count, int rc) {
    struct jentry *e = work->entry;
    if (work->log)
        fprintf(work->log, "UNDO [%d] \"%s\" rc=%d (rows: playlist %d -> %d, tracks %d -> %d)\n",
                count, e->desc, rc, e->napl, e->nbpl, e->napc, e->nbpc);
    if (!rc)
        lib_invalidate(cache, work->conn, work->log);
    if (!rc || rc == -80) {
        js_free(e);
        atomic_store_explicit(&g_js_n, count - 1, memory_order_release);
        jr_clear();
    }
    free(work->playlists);
    free(work->tracks);
}

static int jr_undo(uintptr_t conn, uintptr_t cache, FILE *lg) {
    struct jr_undo_work work = {.conn = (void *) conn, .log = lg};
    *(void **) &work.bind_text = dlsym(RTLD_DEFAULT, "sqlite3_bind_text");
    if (!work.bind_text || !cache)
        return -40;
    int count = atomic_load_explicit(&g_js_n, memory_order_acquire);
    if (count < 1)
        return -82;
    work.entry = &g_js[count - 1];
    snprintf(g_js_undone, sizeof g_js_undone, "%s", work.entry->desc);
    int rc = jr_undo_apply(&work);
    jr_undo_finish(&work, cache, count, rc);
    return rc;
}
