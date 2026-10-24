#!/usr/bin/env bash
# Run the Wayland+Skia (pwayl) smoke checks of wl-skia-smoke.el on a live
# frame and print the report, one PASS/FAIL/SKIP line per check.  Exit
# status 0 iff no check failed.
#
# usage: wl-skia-smoke.sh [OPTIONS] [EMACS]
#
#   EMACS            an Emacs tree (src/emacs and lib-src/emacsclient are
#                    used) or an emacs binary; default $EMACS, else emacs.
#                    A fresh daemon of it gets an emacsclient frame on
#                    $WAYLAND_DISPLAY and runs the checks there.
#   --session=SOCKET run inside an already running daemon instead, the
#                    emacsclient socket name or path (a session daemon's is
#                    /run/user/UID/emacs/server); the checks run in a
#                    frame of their own, which they delete afterwards.
#                    EMACS then only locates emacsclient.
#   --headless[=N]   start a private headless sway with N outputs instead
#                    of using the current session: 1 (default) is
#                    HEADLESS-1 1600x900 at scale 1.5; 2 adds HEADLESS-2
#                    1600x900 at scale 1.0, so the scale group can move a
#                    frame between outputs of different scales.  Needs
#                    sway; it is taken from PATH, else from `nix-shell -p
#                    sway'.  A headless seat has no keyboard, so a wtype
#                    virtual keyboard (PATH, a known store path, else
#                    `nix-shell -p wtype') is held for the whole run.
#   --headless=mutter
#                    start a private headless mutter instead: one virtual
#                    monitor Meta-0 of 3200x1800, switched over its
#                    DisplayConfig D-Bus API to the physical layout mode at
#                    scale 2, where the logical size equals the mode and
#                    the integer wl_output scale applies (sway lays out in
#                    logical pixels; this is the other tier of pwayl's
#                    device-scale rule).  mutter, dbus-run-session and
#                    gdbus come from PATH, a known store path, else
#                    `nix-shell -p mutter', `-p dbus', `-p glib'; mutter
#                    gets a private XDG_RUNTIME_DIR, which the daemon and
#                    emacsclient share.  mutter offers no virtual keyboard,
#                    no screencopy and no xdg-decoration: the seat has no
#                    keyboard, hook-free pixel checks skip, and so do the
#                    decoration checks.  No compositor driver: the move and
#                    runtime scale-change checks skip.  The run fails
#                    unless mutter took the physical layout at scale 2,
#                    and the scale group checks that pwayl saw it.
#   --allow-default-layout
#                    with --headless=mutter, run on mutter's default
#                    logical layout at scale 1 when the switch fails (no
#                    gdbus, or mutter refused it); the scale group then
#                    expects scale 1 in the integer tier.
#   --no-hooks       run the hook-free checks even when a build's test
#                    hooks are available through wl-skia-smoke-hooks.el
#                    beside this script (pixels through grim, clipboard
#                    through wl-paste, see wl-skia-smoke.el)
#   --groups=LIST    comma-separated check groups (see wl-skia-smoke.el);
#                    default all
#   --keep-tmp       keep the daemon, client and sway logs
#
# Without --headless the smoke runs on $WAYLAND_DISPLAY.  With swaymsg in
# PATH and SWAYSOCK naming the sway that shows the frame, or inside an
# EWM host (--session), the scale group also drives the compositor: moves
# a frame to another output, changes an output scale and restores it, and
# holds the display scale against the outputs' scales.
#
# Environment: EMACS, EMACSCLIENT, WL_SKIA_SMOKE_HEADLESS (=N or mutter),
# WL_SKIA_SMOKE_ALLOW_DEFAULT_LAYOUT,
# WL_SKIA_SMOKE_GROUPS, WL_SKIA_SMOKE_NO_HOOKS,
# WL_SKIA_SMOKE_TIMEOUT (seconds, default 180),
# WL_SKIA_SMOKE_KEEP_TMP.  The shared mechanisms (daemon, headless
# compositors, virtual keyboard) are in pwayl-live-lib.sh beside this script.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
. "$script_dir/pwayl-live-lib.sh"
headless="${WL_SKIA_SMOKE_HEADLESS:-}"
allow_default_layout="${WL_SKIA_SMOKE_ALLOW_DEFAULT_LAYOUT:-}"
groups="${WL_SKIA_SMOKE_GROUPS:-}"
no_hooks="${WL_SKIA_SMOKE_NO_HOOKS:-}"
keep_tmp="${WL_SKIA_SMOKE_KEEP_TMP:-}"
timeout_seconds="${WL_SKIA_SMOKE_TIMEOUT:-180}"
session=""
emacs_path=""

for arg in "$@"; do
    case "$arg" in
        --headless) headless=1 ;;
        --headless=*) headless="${arg#--headless=}" ;;
        --session=*) session="${arg#--session=}" ;;
        --allow-default-layout) allow_default_layout=1 ;;
        --no-hooks) no_hooks=1 ;;
        --groups=*) groups="${arg#--groups=}" ;;
        --keep-tmp) keep_tmp=1 ;;
        -h|--help) sed -n '2,/^set -euo pipefail/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) echo "error: unknown option $arg" >&2; exit 2 ;;
        *)
            if [[ -n "$emacs_path" ]]; then
                echo "usage: $0 [--headless[=N|mutter]] [--allow-default-layout] [--session=SOCKET] [--no-hooks] [--groups=LIST] [--keep-tmp] [EMACS]" >&2
                exit 2
            fi
            emacs_path="$arg" ;;
    esac
done
emacs_path="${emacs_path:-${EMACS:-emacs}}"

if [[ -n "$headless" && ! "$headless" =~ ^([12]|mutter)$ ]]; then
    echo "error: --headless takes 1 or 2 outputs or mutter, not '$headless'" >&2
    exit 2
fi
if [[ -n "$headless" && -n "$session" ]]; then
    echo "error: --headless and --session exclude each other" >&2
    exit 2
fi

emacs_root=""
if [[ -d "$emacs_path" ]]; then
    emacs_root="$emacs_path"
    emacs_path="$emacs_path/src/emacs"
elif [[ "$emacs_path" == */src/emacs ]]; then
    emacs_root="${emacs_path%/src/emacs}"
fi

if [[ -z "$session" ]]; then
    require_exe Emacs "$emacs_path"
fi

emacsclient="${EMACSCLIENT:-}"
if [[ -z "$emacsclient" && -n "$emacs_root" \
      && -x "$emacs_root/lib-src/emacsclient" ]]; then
    emacsclient="$emacs_root/lib-src/emacsclient"
fi
emacsclient="${emacsclient:-emacsclient}"
require_exe emacsclient "$emacsclient"

socket="${session:-wl-skia-smoke-$$}"
tmp_dir="$(mktemp -d -t wl-skia-smoke.XXXXXX)"

daemon_stdout="$tmp_dir/daemon.stdout"
daemon_stderr="$tmp_dir/daemon.stderr"
client_stdout="$tmp_dir/client.stdout"
client_stderr="$tmp_dir/client.stderr"
frame_stdout="$tmp_dir/frame.stdout"
frame_stderr="$tmp_dir/frame.stderr"
mutter_log="$tmp_dir/mutter.log"
payload="$tmp_dir/run-smoke.el"
result="$tmp_dir/result.log"
expect_lisp=""

cleanup ()
{
    set +e
    stop_daemon
    stop_virtual_keyboard
    stop_pid "${sway_pid:-}"
    stop_headless_mutter
    if [[ -n "$keep_tmp" ]]; then
        echo "debug: keeping smoke artifacts in $tmp_dir" >&2
    else
        rm -rf "$tmp_dir" 2>/dev/null || true
    fi
}
trap cleanup EXIT

if [[ "$headless" == mutter ]]; then
    start_headless_mutter "$mutter_log" 3200x1800
    mutter_apply_physical_layout
    if [[ "$mutter_layout" == "physical layout at scale 2" ]]; then
        expect_lisp="(setq wl-skia-smoke-expect-display-scale 2.0 wl-skia-smoke-expect-tier 'integer)"
    elif [[ -n "$allow_default_layout" ]]; then
        expect_lisp="(setq wl-skia-smoke-expect-display-scale 1.0 wl-skia-smoke-expect-tier 'integer)"
    else
        echo "error: mutter is not in the physical layout at scale 2, which --headless=mutter exists to test; pass --allow-default-layout to run on its $mutter_layout" >&2
        exit 1
    fi
    echo "headless mutter pid=$mutter_pid display=$WAYLAND_DISPLAY runtime=$mutter_runtime_dir monitor=${mutter_connector:-Meta-0} ${mutter_mode:-3200x1800} $mutter_layout ($mutter_bin)"
elif [[ -n "$headless" ]]; then
    start_headless_sway "$headless" "$tmp_dir"
    echo "headless sway pid=$sway_pid display=$WAYLAND_DISPLAY outputs=$headless"
    if hold_virtual_keyboard "$tmp_dir/wtype.log"; then
        echo "$keyboard_status"
    else
        echo "note: $keyboard_status; the headless seat stays without a keyboard"
    fi
elif [[ -z "$session" && -z "${WAYLAND_DISPLAY:-}" ]]; then
    echo "error: WAYLAND_DISPLAY is not set; run from a Wayland session or pass --headless" >&2
    exit 1
fi

groups_lisp="nil"
if [[ -n "$groups" ]]; then
    groups_lisp="'(\"${groups//,/\" \"}\")"
fi

cat > "$payload" <<EOF
;;; -*- lexical-binding: t; -*-
(load-file "$script_dir/wl-skia-smoke.el")
(let ((hooks (expand-file-name "wl-skia-smoke-hooks.el" "$script_dir")))
  (when (file-readable-p hooks)
    (load-file hooks)))
(setq wl-skia-smoke-groups $groups_lisp
      wl-skia-smoke-no-hooks $(lisp_bool "$no_hooks")
      wl-skia-smoke-own-frame $(lisp_bool "$session"))
$expect_lisp
(let ((report (wl-skia-smoke)))
  (with-temp-file "$result"
    (insert report "\n"))
  report)
EOF

if [[ -z "$session" ]]; then
    export NO_AT_BRIDGE=1
    start_daemon "$emacs_path" "$socket" >"$daemon_stdout" 2>"$daemon_stderr"
    "$emacsclient" --socket-name="$socket" --no-wait --create-frame \
        --display="$WAYLAND_DISPLAY" >"$frame_stdout" 2>"$frame_stderr"
    sleep 0.5
fi

set +e
timeout "$timeout_seconds" \
    "$emacsclient" --socket-name="$socket" --eval "(load-file \"$payload\")" \
    >"$client_stdout" 2>"$client_stderr"
status=$?
set -e

if [[ "$status" -eq 124 && -n "$session" ]]; then
    echo "error: the smoke timed out after ${timeout_seconds}s; asking the daemon to abort" >&2
    timeout 10 "$emacsclient" --socket-name="$socket" \
        --eval '(setq wl-skia-smoke--abort t)' >/dev/null 2>&1 || true
fi

if [[ -s "$result" ]]; then
    cat "$result"
else
    sed -n '1,220p' "$client_stdout"
fi

if [[ "$status" -ne 0 ]] \
   || [[ ! -s "$result" ]] \
   || grep -q '^FAIL ' "$result"; then
    if [[ "$status" -eq 0 ]]; then
        status=1
    fi
    echo "error: Wayland Skia smoke failed with status $status" >&2
    for log in "$daemon_stdout" "$daemon_stderr" "$frame_stdout" \
               "$frame_stderr" "$client_stdout" "$client_stderr"; do
        if [[ -s "$log" ]]; then
            echo "--- $(basename "$log") ---" >&2
            sed -n '1,160p' "$log" >&2
        fi
    done
    exit "${status:-1}"
fi

echo "Wayland Skia smoke passed"
