#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
cd "$(dirname "$0")/.."
task_tmp=$(mktemp -d "${TMPDIR:-/tmp}/az-playlist-order.XXXXXX")
trap 'rm -rf "$task_tmp"' EXIT
flags=(-std=gnu11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -pthread)
case ${SAN:-plain} in
plain|'') ;;
asan) flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer) ;;
tsan) flags+=(-fsanitize=thread -fno-omit-frame-pointer) ;;
*) exit 2 ;;
esac
extract_range() {
    local file=$1 start=$2 stop=$3 first last
    first=$(awk -v pattern="$start" '$0 ~ pattern {print NR; exit}' "$file")
    last=$(awk -v pattern="$stop" -v first="$first" 'NR>first && $0 ~ pattern {print NR-1; exit}' "$file")
    test -n "$first" && test -n "$last"
    first=$((first - ${4:-0}))
    printf '#line %s "%s/%s"\n' "$first" "$PWD" "$file"
    sed -n "${first},${last}p" "$file"
}
{
    extract_range src/azmod/library_db.c '^static int sq_row[(]' '^/[*] "/media/'
    extract_range src/azmod/library_db.c '^static int sq_exec4[(]' '^static int lp_exec[(]'
    extract_range src/azmod/library_edits.c '^struct jpl [{]' '^#include "playlist_undo[.]c"'
    printf '#include "%s/src/azmod/playlist_undo.c"\n' "$PWD"
    extract_range src/azmod/library_edits.c '^static char g_pc_src' '^static int plo_src[(]'
} > "$task_tmp/native.inc"
"${HOST_CC:-cc}" "${flags[@]}" -DSDK_PLAYLIST_NATIVE_INC="\"$task_tmp/native.inc\"" tests/unit/sdkplaylistorder_test.c -lsqlite3 -ldl -o "$task_tmp/test"
"$task_tmp/test" "$task_tmp/library.db"
{
    extract_range src/azmod/library_edits.c '^    CPF_TITLE,$' '^static const char CP_SELECT' 1
    extract_range src/azmod/library_edits.c '^    CP_IDLE,$' '^/[*] source library thread: one track' 1
    extract_range src/azmod/library_edits.c '^static int cp_mkdirs[(]' '^#include "playlist_copy_worker[.]c"'
} > "$task_tmp/worker.inc"
python3 tests/unit/extract_spool.py --prefix-only > "$task_tmp/spool.inc"
"${HOST_CC:-cc}" "${flags[@]}" -DLSAPPLY_INC="\"$task_tmp/spool.inc\"" \
    -DCPWORKER_INC="\"$task_tmp/worker.inc\"" tests/unit/lsapply_test.c -lsqlite3 -o "$task_tmp/spool"
"$task_tmp/spool" "$task_tmp/usb"
