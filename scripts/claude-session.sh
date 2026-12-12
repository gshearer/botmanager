#!/bin/bash
# claude-session.sh -- run one /claude session where the daemon cannot hurt it.
#
# Started by plugins/extension/inference/claude/claude.c inside a transient
# systemd user unit (botman-claude-<context>.service), so it shares nothing
# with botman.service and outlives a daemon crash or restart. The daemon
# holds no pipe to it; everything it needs to know is left in files.
#
# Usage:
#   claude-session.sh <base> <timeout_sec> -- <cli> [cli args...]
#
#   <base>         absolute path prefix for the session's files
#   <timeout_sec>  wall-clock limit for the CLI; 0 = none
#
# Reads:
#   <base>.prompt  the whole prompt, passed to the CLI as -p "<text>"
# Writes:
#   <base>.lock    flock'd for as long as this script lives
#   <base>.out     the CLI's stdout and stderr
#   <base>.rc      the CLI's exit status, written last (124 = timed out,
#                  128+N = killed by signal N)
#
# A session that ends without a .rc was killed outright; the daemon tells
# that apart from one still running by whether the lock is held.

set -u

if [ $# -lt 4 ] || [ "$3" != "--" ]; then
    echo "usage: claude-session.sh <base> <timeout_sec> -- <cli> [args...]" >&2
    exit 2
fi

base="$1"
timeout_sec="$2"
shift 3

# Lock first, then rename into place: a lock file that exists is therefore
# either held or abandoned, never merely not locked yet.
exec 9>"$base.lock.tmp" || exit 2
flock -n 9 || exit 2
mv -f "$base.lock.tmp" "$base.lock" || exit 2

# `systemctl stop` signals every process in the unit. Outlive it long
# enough to record how the CLI ended. A handler, not an ignore: an ignored
# signal would be inherited by the CLI across exec.
trap : TERM INT HUP

prompt=$(cat "$base.prompt") || prompt=""

rc=0
if [ "$timeout_sec" -gt 0 ]; then
    timeout --signal=TERM --kill-after=15 "$timeout_sec" \
        "$@" -p "$prompt" >"$base.out" 2>&1 9>&- || rc=$?
else
    "$@" -p "$prompt" >"$base.out" 2>&1 9>&- || rc=$?
fi

printf '%s\n' "$rc" >"$base.rc.tmp" && mv -f "$base.rc.tmp" "$base.rc"
exit 0
