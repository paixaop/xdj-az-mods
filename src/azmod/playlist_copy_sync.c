/* SPDX-License-Identifier: GPL-3.0-only */
static uint32_t ls_pdb_sync(void *conn, const char *spool, const char *hint, FILE *lg) {
    const char *b = strrchr(spool, '/'), *cut = strstr(spool, "/PIONEER/azspool/");
    if (!b || strncmp(b + 1, "azcp-", 5) || !cut)
        return AZ_PDB_NOT_ATTEMPTED; /* not a cross-stick copy's spool */
    char root[300];
    snprintf(root, sizeof root, "%.*s", (int) (cut - spool), spool);
    const char *src = 0;
    if (__atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE) == CP_COPYING &&
        !strcmp(g_cp.dst_mount, root))
        src = g_cp.src_mount;
    else if (hint[0] && strcmp(hint, root))
        src = hint;
    return ls_pdb_sync_root(conn, root, src, b + 1, lg) < 0 ? AZ_PDB_FAILED : AZ_PDB_CURRENT;
}
