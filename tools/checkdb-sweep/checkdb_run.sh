#!/bin/bash
# checkdb_run.sh [-S|-C] [--label <text>] [--wait <sec>] [--no-lock] <db>
#
# Runs `cubrid checkdb` on one database of the active install ($CUBRID) twice — every default check (file tracker,
# heap, catalog, B-tree structure, class names, B-tree entries <-> heap) and then --check-prev-link, which the
# default leaves out — and judges each pass. CBRD-28553 (sub-task of CBRD-27931).
#
#   -S  stand-alone (default). The database's server must be down: SA opens the volumes itself.
#   -C  online, through the running server. Concurrent updates can make it report what -S would not — when the two
#       disagree, -S is the reference and -C is counted as a false-positive candidate.
#
# Verdict per pass (one line each to stdout and to $CHECKDB_OUT/ledger.tsv):
#   ok            rc 0 and no "inconsistencies were detected"
#   INCONSISTENT  checkdb printed its inconsistency message (rc 1) — the error codes come from the log lines the
#                 pass added: the utility's own log ($CUBRID/log/<db>_checkdb.err) and, with -C, the server log
#   ERROR         any other non-zero rc (could not start, could not connect, crashed) — not a judgement of the DB
# The raw output and the log lines each pass added stay in $CHECKDB_OUT/runs/<time>-<db>-<mode>/.
#
# Locking: takes the shared environment lock (claude-workspace tools/lib/envlock.sh, H-05) so a goto build or a CTP
# run does not stop servers or switch $CUBRID in the middle. --wait waits for it (a sweep that yields to other work),
# the default fails at once. A caller that already holds it passes ENVLOCK_HELD_BY, or --no-lock.
# Does not change the database: no -r / --repair-prev-link.
set -u
CHECKDB_OUT=${CHECKDB_OUT:-$HOME/dev/scratch/checkdb-sweep}
ENVLOCK_LIB=${ENVLOCK_LIB:-$HOME/dev/docs/claude-workspace/tools/lib/envlock.sh}

mode=S label= wait= lock=1 db=
while [ $# -gt 0 ]; do
    case $1 in
        -S) mode=S ;;
        -C) mode=C ;;
        --label) label=$2; shift ;;
        --wait) wait=$2; shift ;;
        --no-lock) lock= ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        -*) echo "unknown option $1" >&2; exit 2 ;;
        *) db=$1 ;;
    esac
    shift
done
[ -n "$db" ] || { echo "usage: checkdb_run.sh [-S|-C] [--label <text>] [--wait <sec>] [--no-lock] <db>" >&2; exit 2; }
[ -n "${CUBRID:-}" ] && command -v cubrid > /dev/null || { echo "no CUBRID environment" >&2; exit 2; }

if [ -n "$lock" ]; then
    . "$ENVLOCK_LIB"
    if [ -n "$wait" ]; then envlock_acquire "checkdb $db -$mode" --wait "$wait" || exit 3
    else envlock_acquire "checkdb $db -$mode" || exit 3; fi
fi

server_up () { cubrid server status 2>/dev/null | grep -q "Server $db (" ; }
if [ $mode = S ] && server_up; then
    echo "server $db is running — stop it first for -S, or use -C" >&2; exit 2
fi
if [ $mode = C ] && ! server_up; then
    echo "server $db is not running — start it for -C, or use -S" >&2; exit 2
fi

rev=$(sed -n '1s/^[^:]*: *\([0-9a-f]\{7,\}\).*/\1/p' "$CUBRID/BUILD_REV" 2>/dev/null)
[ -n "$rev" ] || rev=$(basename "$(readlink -f "$CUBRID")")
stamp=$(date '+%Y%m%d-%H%M%S')
run=$CHECKDB_OUT/runs/$stamp-$db-$mode
mkdir -p "$run"
ledger=$CHECKDB_OUT/ledger.tsv
[ -s "$ledger" ] || printf 'when\tdb\tmode\tcheck\trc\tsecs\tverdict\tcodes\trev\tlabel\trun\n' > "$ledger"

# The logs a pass can write to, and how many bytes each had before it.
client_log=$CUBRID/log/${db}_checkdb.err
server_log () { readlink -f "$CUBRID/log/server/${db}_latest.err" 2>/dev/null; }
size_of () { [ -f "$1" ] && stat -c %s "$1" || echo 0; }

# Error codes of ERROR-level lines in a log excerpt, as "-544x3,-1120x1". Notifications and debug lines
# (connected, register client) are not errors.
codes_of () {
    grep -E -- '- (FATAL ERROR|ERROR|SYNTAX ERROR) \*\*\*' -A1 "$@" 2>/dev/null \
        | grep -o 'CODE = -[0-9]*' | awk '{ n[$3]++ } END { s=""; for (c in n) s = s (s ? "," : "") c "x" n[c]; print s }'
}

worst=0
for check in all prev-link; do
    args=(-$mode)
    [ $check = prev-link ] && args+=(--check-prev-link)
    slog=$(server_log)
    c0=$(size_of "$client_log"); s0=$( [ -n "$slog" ] && size_of "$slog" || echo 0)
    t0=$(date +%s.%N)
    ( cd "$run" && cubrid checkdb "${args[@]}" "$db" ) > "$run/$check.out" 2>&1
    rc=$?
    secs=$(echo "$(date +%s.%N) - $t0" | bc | awk '{ printf "%.2f", $1 }')
    [ -f "$client_log" ] && tail -c +$((c0 + 1)) "$client_log" > "$run/$check.client.err"
    if [ $mode = C ] && [ -n "$slog" ]; then tail -c +$((s0 + 1)) "$slog" > "$run/$check.server.err"; fi
    codes=$(codes_of "$run/$check.client.err" "$run/$check.server.err")
    if [ $rc -eq 0 ] && ! grep -qi 'inconsistencies were detected' "$run/$check.out"; then verdict=ok
    elif grep -qi 'inconsistencies were detected' "$run/$check.out"; then verdict=INCONSISTENT
    else verdict=ERROR; fi
    [ $verdict != ok ] && worst=1
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$(date '+%F %T')" "$db" "$mode" "$check" "$rc" "$secs" \
        "$verdict" "${codes:--}" "$rev" "${label:--}" "$run" >> "$ledger"
    printf 'checkdb %-12s -%s %-9s %-12s rc=%s %6ss %s\n' "$db" "$mode" "$check" "$verdict" "$rc" "$secs" "${codes}"
done
exit $worst
