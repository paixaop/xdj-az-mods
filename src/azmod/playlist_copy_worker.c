/* SPDX-License-Identifier: GPL-3.0-only */
static int cp_spool_write(const char *tmp, const char *path, const char *sql) {
    FILE *f = fopen(tmp, "we");
    if (!f)
        return -1;
    int ok = fputs(sql, f) >= 0;
    ok = fflush(f) == 0 && ok;
    ok = fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}
static bool cp_worker_media_current(void) {
    return !g_cp.sdk_media_current || g_cp.sdk_media_current();
}

static int cp_worker_files(FILE *lg) {
    for (int k = 0; k < g_cp.ntrk; k++) {
        if (!cp_worker_media_current())
            return -64;
        int rc = cp_copy_track(&g_cp.trk[k], lg);
        if (rc)
            return rc;
        __atomic_store_n(&g_cp.done_n, k + 1, __ATOMIC_RELEASE);
    }
    return 0;
}

static int cp_wait_spool(const char *path) {
    for (int waited = 0; waited < 300 && access(path, F_OK) == 0; waited++)
        usleep(100000);
    char bad[340];
    snprintf(bad, sizeof bad, "%s.failed", path);
    if (access(bad, F_OK) == 0)
        return -56;
    snprintf(bad, sizeof bad, "%s.rejected", path);
    if (access(bad, F_OK) == 0)
        return -57;
    return access(path, F_OK) == 0 ? -58 : 0;
}

static int cp_publish_spool(const char *tmp, const char *path, const char *sql) {
    if (!g_cp.sdk_destination)
        return cp_spool_write(tmp, path, sql);
    pthread_mutex_lock(&g_cp_spool_mu);
    snprintf(g_cp_sdk.path, sizeof g_cp_sdk.path, "%s", path);
    int rc = cp_spool_write(tmp, path, sql);
    if (rc)
        g_cp_sdk.path[0] = 0;
    pthread_mutex_unlock(&g_cp_spool_mu);
    return rc;
}

static void cp_finish_spool(const char *path, int rc) {
    if (g_cp.sdk_destination) {
        pthread_mutex_lock(&g_cp_spool_mu);
        g_cp_sdk.path[0] = 0;
        if (rc == -58 && access(path, F_OK) == 0)
            unlink(path);
        pthread_mutex_unlock(&g_cp_spool_mu);
    } else if (rc == -58) {
        /* The stock paste keeps waiting in the spool service. */
        __atomic_store_n(&g_ls_leftover, 1, __ATOMIC_RELEASE);
    }
}

static int cp_worker_spool(const char *sql, FILE *lg) {
    if (!cp_worker_media_current())
        return -64;
    char sp_dir[200], spath[300], sptmp[320];
    snprintf(sp_dir, sizeof sp_dir, "%s/PIONEER/azspool/", g_cp.dst_mount);
    cp_mkdirs(sp_dir);
    snprintf(spath, sizeof spath, "%sazcp-%s%04x-%u-%lld.sql", sp_dir,
             g_cp.sdk_destination ? "sdk-" : "", g_cp.src_media,
             g_cp.kind == CPK_TRACK ? g_cp.cid : g_cp.src_pl, drag_now_ms());
    snprintf(sptmp, sizeof sptmp, "%s.tmp", spath);
    if (cp_publish_spool(sptmp, spath, sql) != 0)
        return -55;
    if (lg)
        fprintf(lg, "spool %s (%zu bytes)\n", spath, strlen(sql));
    int rc = cp_wait_spool(spath);
    cp_finish_spool(spath, rc);
    return rc;
}

static int cp_worker_transfer(FILE *lg) {
    int rc = cp_worker_files(lg);
    if (rc)
        return rc;
    size_t cap = (size_t) g_cp.ntrk * 4096 + (size_t) g_cp.nnode * 512 + 8192;
    char *sql = malloc(cap);
    if (!sql)
        return -54;
    rc = cp_build_spool(sql, cap) < 0 ? -54 : cp_worker_spool(sql, lg);
    free(sql);
    return rc;
}

static void cp_clear_transfer(void) {
    free(g_cp.trk);
    g_cp.trk = 0;
    free(g_cp.node);
    g_cp.node = 0;
}

static void *cp_worker(void *arg) {
    (void) arg;
    struct sched_param sp = {0};
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    FILE *lg = azlog_open("/tmp/azmod-copy.log", "a");
    if (lg) {
        setvbuf(lg, NULL, _IONBF, 0);
        fprintf(lg, "COPY kind=%d n=%d %s -> %s pl=%u attr=%u \"%s\"\n", g_cp.kind, g_cp.ntrk,
                g_cp.src_mount, g_cp.dst_mount, g_cp.dst_pl, g_cp.dst_attr, g_cp.dst_name);
    }
    g_cp.rc = cp_worker_transfer(lg);
    cp_clear_transfer();
    if (lg) {
        fprintf(lg, "DONE rc=%d\n", g_cp.rc);
        fclose(lg);
    }
    __atomic_store_n(&g_cp.state, g_cp.sdk_destination ? CP_SDK_DONE : CP_DONE, __ATOMIC_RELEASE);
    return NULL;
}
/* message thread: 0 when no copy is reading or copying, so g_cp may be set up. The callers
 * check it before they write any g_cp field, since a running copy reads them. */
static int cp_busy(void) {
    if (__atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE) != CP_IDLE)
        return -2;
    if (__atomic_load_n(&g_drag_on, __ATOMIC_RELAXED))
        return -1;
    if (__atomic_load_n(&g_mv_state, __ATOMIC_ACQUIRE) != MV_IDLE)
        return -2;
    return 0;
}
/* message thread */
static int cp_arm(unsigned src_media, struct pl_addtgt *t) {
    int busy = cp_busy();
    if (busy)
        return busy;
    g_cp.sdk_media_current = NULL;
    g_cp.sdk_destination = NULL;
    free(g_cp.trk);
    g_cp.trk = 0;
    g_cp.ntrk = 0;
    free(g_cp.node);
    g_cp.node = 0;
    g_cp.nnode = 0;
    g_cp.done_n = 0;
    g_cp.rc = 0;
    g_cp.src_media = src_media;
    g_cp.dst_pl = t->pl;
    g_cp.dst_attr = t->attr;
    utf8_copy(g_cp.dst_name, sizeof g_cp.dst_name, t->name);
    snprintf(g_cp.dst_mount, sizeof g_cp.dst_mount, "%s", t->mount);
    g_mv.op = MV_OP_CPREAD;
    g_mv.pl = 0;
    g_mv.media = src_media;
    g_mv.from = g_mv.to = 0;
    utf8_copy(g_mv.name, sizeof g_mv.name, t->name);
    g_mv.deadline = drag_now_ms() + MV_DEADLINE_MS;
    g_mv.rc = 0;
    __atomic_store_n(&g_mv_state, MV_ARMED, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mv_kick, 1, __ATOMIC_RELEASE);
    return 0;
}
