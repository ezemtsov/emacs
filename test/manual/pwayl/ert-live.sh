#!/usr/bin/env bash
# Run the pwayl live integration ERT suite (test/src/pwaylterm-tests.el) of a
# worktree in a daemon + emacsclient frame on $WAYLAND_DISPLAY (default
# wayland-1), through run-ert.el.  With SWAYSOCK naming the sway that
# owns $WAYLAND_DISPLAY (checked through ss -xlp) and no keyboard on its seat,
# a wtype virtual keyboard is held for the run so the keyboard tests run;
# needs ss, swaymsg and wtype (PATH, the store, or nix-shell -p wtype).  Each
# gate that is not met prints a note; ERT_LIVE_REQUIRE_KEYBOARD=1 makes a
# missing keyboard fatal.
# Usage: ert-live.sh WORKTREE [RESULT_DIR]   (ERT_SELECTOR=regexp narrows the run)
# The result goes to RESULT_DIR/ert-NAME.txt, the *Messages* dump beside it
# in ert-NAME.txt.log, the daemon's output in ert-daemon.log.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
. "$here/pwayl-live-lib.sh"
wt=${1:?WORKTREE}; outdir=${2:-$(mktemp -d -t pwayl-ert.XXXXXX)}
mkdir -p "$outdir"
emacs=$wt/src/emacs; emacsclient=$wt/lib-src/emacsclient
sock=ert-live-$$; res=$outdir/ert-$(basename "$wt").txt; msgs=$res.log
export WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-wayland-1}; unset DISPLAY
cleanup () {
    set +e
    stop_daemon
    stop_virtual_keyboard
}
trap cleanup EXIT

session_sway_pid=""
no_keyboard_reason=""
if [[ -z "${SWAYSOCK:-}" ]]; then
    no_keyboard_reason="SWAYSOCK is not set"
elif [[ ! -S "$SWAYSOCK" || ! "$SWAYSOCK" =~ sway-ipc\.[0-9]+\.([0-9]+)\.sock$ ]]; then
    no_keyboard_reason="SWAYSOCK=$SWAYSOCK is not a live sway IPC socket"
elif ! command -v ss >/dev/null 2>&1; then
    no_keyboard_reason="ss is not on PATH, so the sway owning $WAYLAND_DISPLAY cannot be told"
else
    candidate_pid=${BASH_REMATCH[1]}
    display_path=$WAYLAND_DISPLAY
    [[ "$display_path" == /* ]] || display_path="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/$WAYLAND_DISPLAY"
    if ss -xlp 2>/dev/null | grep -F "$display_path " | grep -q "pid=$candidate_pid,"; then
        session_sway_pid=$candidate_pid
    else
        no_keyboard_reason="sway $candidate_pid (SWAYSOCK) does not listen on $display_path"
    fi
fi
if [[ -n "$session_sway_pid" ]]; then
    swaymsg=$(command -v swaymsg 2>/dev/null \
                  || echo "$(dirname "$(readlink -f "/proc/$session_sway_pid/exe")")/swaymsg")
    if hold_virtual_keyboard; then
        echo "$keyboard_status"
    else
        no_keyboard_reason=$keyboard_status
    fi
fi
if [[ -n "$no_keyboard_reason" ]]; then
    echo "note: no sway keyboard holder: $no_keyboard_reason; the keyboard tests skip"
    if [[ -n "${ERT_LIVE_REQUIRE_KEYBOARD:-}" ]]; then
        echo "error: ERT_LIVE_REQUIRE_KEYBOARD is set" >&2
        exit 1
    fi
fi
start_daemon "$emacs" "$sock" >"$outdir/ert-daemon.log" 2>&1
"$emacsclient" --socket-name="$sock" --no-wait --create-frame --display="$WAYLAND_DISPLAY" >/dev/null
sleep 2
timeout "${TIMEOUT:-900}" "$emacsclient" --socket-name="$sock" --eval \
    "(progn (setq pwayl-ert-selector \"${ERT_SELECTOR:-^pwayl-}\" pwayl-ert-out \"$res\") (load-file \"$here/run-ert.el\"))" \
    >/dev/null
cat "$res"
grep -E "^\s*(passed|failed|skipped)\s+[0-9]+/[0-9]+" "$msgs" | sed 's/^\s*//' | awk '{print $1}' | sort | uniq -c
echo "per-test lines: $msgs"
