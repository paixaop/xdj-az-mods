/* SPDX-License-Identifier: GPL-3.0-only */
#define LS_SPOOL_CAP (1 << 20) /* 1 MB cap per spool */
struct ls_apply {
    void *conn;
    uintptr_t cache;
    const char *path;
    char *buf;
    FILE *log;
    size_t size;
    int statements, done;
    uint32_t sdk_playlist;
    bool sdk;
    char hint[96], verify[6600];
};

static int ls_sdk_begin(struct ls_apply *s) {
    if (!s->sdk)
        return 0;
    if (g_cp.sdk_destination(s->conn) != AZ_OK)
        return -1;
    const char *query = g_cp.kind == CPK_FOLDER ? "SELECT " CP_NEW_PLID
                                                : "SELECT COALESCE(MAX(playlist_id),0)+1 FROM playlist";
    long long id[1];
    if (sq_row(s->conn, query, 0, -1, id, 1) != 1 || id[0] <= 0 || id[0] > INT_MAX)
        return -1;
    s->sdk_playlist = (uint32_t) id[0];
    return 0;
}

static int ls_sdk_verify(struct ls_apply *s) {
    if (!s->sdk)
        return 0;
    static const char query[] =
        "WITH RECURSIVE branch(id) AS (SELECT playlist_id FROM playlist WHERE playlist_id=?1 AND playlist_id_parent=?2 "
        "UNION SELECT p.playlist_id FROM playlist p JOIN branch b ON p.playlist_id_parent=b.id) "
        "SELECT COUNT(*),(SELECT COUNT(*) FROM playlist_content WHERE playlist_id IN (SELECT id FROM branch)) FROM branch";
    long long counts[2];
    if (sq_row(s->conn, query, s->sdk_playlist, g_cp.dst_pl, counts, 2) != 2)
        return -1;
    int nodes = g_cp.kind == CPK_FOLDER ? g_cp.nnode : 1;
    return counts[0] == nodes && counts[1] == g_cp.ntrk ? 0 : -1;
}
static int ls_apply_fail(struct ls_apply *s, const char *suffix, int code) {
    char bad[1100];
    snprintf(bad, sizeof bad, "%s.%s", s->path, suffix);
    if (rename(s->path, bad) && s->log) fprintf(s->log, "FAILED %s: could not record %s outcome\n", s->path, suffix);
    return code;
}
static int ls_apply_read(struct ls_apply *s) {
    FILE *f = fopen(s->path, "re");
    if (!f) return -1;
    s->size = fread(s->buf, 1, LS_SPOOL_CAP - 1, f);
    int failed = ferror(f);
    fclose(f);
    if (failed) return -1;
    s->buf[s->size] = 0;
    if (s->size >= LS_SPOOL_CAP - 1) return ls_apply_fail(s, "rejected", -2);
    if (memchr(s->buf, 0, s->size)) return ls_apply_fail(s, "rejected", -3);
    ls_source_hint(s->buf, s->hint, sizeof s->hint);
    return 0;
}
static int ls_analysis_expectation(struct ls_apply *s) {
    static const char prefix[] = "-- AZMOD analysis-link ";
    if (strncmp(s->buf, prefix, sizeof prefix - 1)) return 0;
    unsigned content = 0;
    char audio[4096], analysis[2048];
    int used = 0;
    if (sscanf(s->buf + sizeof prefix - 1, "%u %4095[0-9a-f] %2047[0-9a-f]%n", &content, audio, analysis, &used) != 3 || !content) return -3;
    if (s->buf[sizeof prefix - 1 + used] != '\n' || strlen(audio) % 2 || strlen(analysis) % 2) return -3;
    int n = snprintf(s->verify, sizeof s->verify,
                     "SELECT 1 FROM content WHERE content_id=%u AND path=CAST(X'%s' AS TEXT) AND analysisDataFilePath=CAST(X'%s' AS TEXT)", content, audio, analysis);
    return n < 0 || n >= (int) sizeof s->verify ? -3 : 0;
}
static char *ls_line_start(char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r') ++line;
    return line;
}
static int ls_line_valid(char *l) {
    size_t k = strlen(l);
    while (k && (l[k - 1] == '\r' || l[k - 1] == ' '))
        k--; /* measured only: preserve the marker search in pass 2 */
    if (!ls_allowed(l) || k < 2 || l[k - 1] != ';' || memchr(l, ';', k - 1) ||
        memchr(l, 0x01, k)) return 0;
    return 1;
}
static int ls_apply_validate(struct ls_apply *s) {
    for (char *line = s->buf; line && *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        char *l = ls_line_start(line);
        if (*l && strncmp(l, "--", 2)) {
            if (!ls_line_valid(l)) return ls_apply_fail(s, "rejected", -3);
            ++s->statements;
        }
        if (end) *end = 0x01;
        line = end ? end + 1 : NULL;
    }
    return 0;
}
static int ls_apply_statements(struct ls_apply *s) {
    for (char *line = s->buf; line && *line;) {
        char *end = strchr(line, 0x01);
        if (end) *end = 0;
        char *l = ls_line_start(line);
        if (*l && strncmp(l, "--", 2)) {
            int rc = lp_exec(s->conn, l, 0);
            if (rc) return rc;
            ++s->done;
        }
        line = end ? end + 1 : NULL;
    }
    return 0;
}
static int ls_apply_verify(struct ls_apply *s) {
    if (!s->verify[0]) return 0;
    void *statement = NULL;
    int rc = g_sq.prepare(s->conn, s->verify, -1, &statement, NULL);
    if (rc || !statement) return rc ? rc : -1;
    int step = g_sq.step(statement);
    rc = g_sq.finalize(statement);
    return rc ? rc : step == 100 ? 0
                                 : -1;
}
static void ls_apply_art(struct ls_apply *s) {
    const char *cut = strstr(s->path, "/PIONEER/azspool/");
    if (!cut) return;
    char root[600];
    snprintf(root, sizeof root, "%.*s", (int) (cut - s->path), s->path);
    if (ls_art_fix(s->conn, root, s->buf, s->size, s->log) < 0 && s->log)
        fprintf(s->log, "  art: a statement failed; the rows before it and the spool's stand\n");
}
static int ls_apply_finish(struct ls_apply *s, int rc) {
    if (!rc) rc = lp_exec(s->conn, "COMMIT", 0);
    if (rc) {
        int rollback = lp_exec(s->conn, "ROLLBACK", 0);
        if (s->log) fprintf(s->log, "FAILED %s rc=%d rollback=%d (%d/%d statements ran)\n", s->path, rc, rollback, s->done, s->statements);
        return ls_apply_fail(s, "failed", -4);
    }
    if (s->log) fprintf(s->log, "APPLIED %s: %d statement(s)\n", s->path, s->statements);
    uint32_t status = ls_pdb_sync(s->conn, s->path, s->hint, s->log);
    if (s->sdk) {
        g_cp_sdk.playlist_id = s->sdk_playlist;
        g_cp_sdk.device_library = status;
    }
    if (unlink(s->path)) return -1;
    lib_invalidate(s->cache, s->conn, s->log);
    return 0;
}
static int ls_apply_transaction(struct ls_apply *s) {
    if (g_sq.get_autocommit(s->conn) != 1) return -4;
    if (lib_backup(s->conn, s->log)) return ls_apply_fail(s, "failed", -4);
    int rc = lp_exec(s->conn, "BEGIN", 0);
    if (!rc) rc = ls_sdk_begin(s);
    if (!rc) rc = ls_apply_statements(s);
    if (!rc) rc = ls_apply_verify(s);
    if (!rc) rc = ls_sdk_verify(s);
    if (!rc) ls_apply_art(s);
    return ls_apply_finish(s, rc);
}
static int ls_apply_run(struct ls_apply *state) {
    int rc = ls_apply_read(state);
    if (rc) return rc;
    if (ls_analysis_expectation(state)) return ls_apply_fail(state, "rejected", -3);
    rc = ls_apply_validate(state);
    return rc ? rc : ls_apply_transaction(state);
}

static int ls_apply_sdk(struct ls_apply *state) {
    pthread_mutex_lock(&g_cp_spool_mu);
    int rc;
    if (strcmp(state->path, g_cp_sdk.path) || !g_cp.sdk_destination)
        rc = ls_apply_fail(state, "rejected", -3);
    else if (g_cp.sdk_destination(state->conn) != AZ_OK)
        rc = ls_apply_fail(state, "failed", -4);
    else
        rc = ls_apply_run(state);
    pthread_mutex_unlock(&g_cp_spool_mu);
    return rc;
}

/* On the owning library thread. A queued file is never itself proof of success. */
static int ls_apply_buf(void *conn, uintptr_t cache, const char *path, char *buf, FILE *lg) {
    const char *name = strrchr(path, '/');
    bool sdk = name && !strncmp(name + 1, "azcp-sdk-", 9);
    struct ls_apply state = {.conn = conn, .cache = cache, .path = path, .buf = buf, .log = lg, .sdk = sdk};
    return sdk ? ls_apply_sdk(&state) : ls_apply_run(&state);
}
