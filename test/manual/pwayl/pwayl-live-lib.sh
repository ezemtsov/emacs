# pwayl-live-lib.sh --- shared mechanisms of the pwayl live runners.  -*- sh -*-
#
# Sourced (bash) by wl-skia-smoke.sh, leak-harness/ert-live.sh and
# leak-harness/mutter/run-pwayl.sh; defines functions only.  The functions
# work under `set -euo pipefail': they return 1 on failure after a message
# on stderr, and keep their pid variables accurate, so an EXIT trap may call
# the stop_* functions unconditionally.
#
# Variables they set: daemon_pid, daemon_socket, keyboard_pid,
# keyboard_status, sway_pid, mutter_bin, mutter_pid, mutter_session_pid,
# mutter_display, mutter_runtime_dir, mutter_layout, mutter_connector,
# mutter_mode.  Variables callers set: emacsclient (start_daemon and
# stop_daemon), swaymsg (seat_has_keyboard; default swaymsg on PATH),
# MUTTER (the mutter executable, else it is looked up).

# find_tool NAME [STORE_GLOB [PACKAGE]]: print NAME's path from PATH, else
# the last executable matching STORE_GLOB, else from `nix-shell -p PACKAGE'
# (default NAME); print nothing when none is found.
find_tool ()
{
    local name="$1" store_glob="${2:-}" package="${3:-$1}" found="" candidate
    found="$(command -v "$name" 2>/dev/null || true)"
    if [[ -z "$found" && -n "$store_glob" ]]; then
        for candidate in $store_glob; do
            if [[ -x "$candidate" ]]; then
                found="$candidate"
            fi
        done
    fi
    if [[ -z "$found" ]]; then
        found="$(nix-shell -p "$package" --run "command -v $name" 2>/dev/null || true)"
    fi
    if [[ -n "$found" && -x "$found" ]]; then
        echo "$found"
    fi
}

# require_exe NAME PATH: exit 1 unless PATH is an executable file (when it
# has a slash) or a command on PATH; NAME names it in the message.
require_exe ()
{
    local name="$1" path="$2"
    if [[ "$path" == */* ]]; then
        if [[ ! -x "$path" ]]; then
            echo "error: $name executable not found: $path" >&2
            exit 1
        fi
    elif ! command -v "$path" >/dev/null 2>&1; then
        echo "error: $name executable not found on PATH: $path" >&2
        exit 1
    fi
}

# lisp_bool VALUE: t when VALUE is non-empty, else nil.
lisp_bool ()
{
    if [[ -n "${1:-}" ]]; then echo t; else echo nil; fi
}

# stop_pid PID: TERM it, wait up to 5 s for it to go, then KILL it.
stop_pid ()
{
    local pid="${1:-}"
    [[ -n "$pid" ]] || return 0
    kill -TERM "$pid" 2>/dev/null || true
    for _ in $(seq 1 50); do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
    done
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}

# start_daemon EMACS SOCKET: start `EMACS -Q --daemon=SOCKET' (redirect the
# call for its logs) and set daemon_pid through $emacsclient.
start_daemon ()
{
    local emacs="$1" socket="$2"
    daemon_socket="$socket"
    daemon_pid=""
    "$emacs" -Q --daemon="$socket"
    daemon_pid="$(timeout 10 "$emacsclient" --socket-name="$socket" \
                      --eval '(emacs-pid)' 2>/dev/null || true)"
    [[ "$daemon_pid" =~ ^[0-9]+$ ]] || daemon_pid=""
}

# stop_daemon: ask the daemon of start_daemon to kill-emacs, then stop_pid it.
stop_daemon ()
{
    [[ -n "${daemon_socket:-}" ]] || return 0
    timeout 10 "$emacsclient" --socket-name="$daemon_socket" --eval '(kill-emacs)' \
        >/dev/null 2>&1 || true
    stop_pid "${daemon_pid:-}"
    daemon_pid=""
    daemon_socket=""
}

# seat_has_keyboard: whether the seat of the sway behind $swaymsg has a keyboard.
seat_has_keyboard ()
{
    "${swaymsg:-swaymsg}" -t get_inputs 2>/dev/null | grep -q '"type": "keyboard"'
}

# hold_virtual_keyboard [LOG]: give the sway seat on $WAYLAND_DISPLAY a
# keyboard until stop_virtual_keyboard, a `wtype -s' (PATH, the store or
# nix-shell -p wtype) whose output goes to LOG; sets keyboard_pid.  Return 0
# when the seat has a keyboard afterwards, with the outcome in
# keyboard_status for the caller to print.
hold_virtual_keyboard ()
{
    local log="${1:-/dev/null}" wtype
    keyboard_pid=""
    if seat_has_keyboard; then
        keyboard_status="seat already has a keyboard"
        return 0
    fi
    wtype="$(find_tool wtype "/nix/store/*-wtype-*/bin/wtype" wtype)"
    if [[ -z "$wtype" ]]; then
        keyboard_status="wtype not found on PATH, in the store or through nix-shell -p wtype"
        return 1
    fi
    env -u DISPLAY -u SWAYSOCK WAYLAND_DISPLAY="$WAYLAND_DISPLAY" \
        "$wtype" -s 3600000 >"$log" 2>&1 </dev/null &
    keyboard_pid=$!
    for _ in $(seq 1 50); do
        seat_has_keyboard && break
        kill -0 "$keyboard_pid" 2>/dev/null || break
        sleep 0.1
    done
    if seat_has_keyboard; then
        keyboard_status="virtual keyboard pid=$keyboard_pid ($wtype) on $WAYLAND_DISPLAY"
        return 0
    fi
    keyboard_status="wtype did not add a keyboard to the seat"
    if [[ -s "$log" ]]; then
        sed -n '1,20p' "$log" >&2
    fi
    return 1
}

stop_virtual_keyboard ()
{
    stop_pid "${keyboard_pid:-}"
    keyboard_pid=""
}

# start_headless_sway N DIR: start a private headless sway with N outputs,
# HEADLESS-1 1600x900 at scale 1.5 and, for N=2, HEADLESS-2 1600x900 at
# scale 1 to its right, from DIR/sway.conf with its log in DIR/sway.log.
# sway comes from PATH or `nix-shell -p sway'; its directory (swaymsg) goes
# first on PATH.  Exports WAYLAND_DISPLAY and SWAYSOCK, unsets DISPLAY,
# sets sway_pid.
start_headless_sway ()
{
    local n="$1" dir="$2" sway log="$2/sway.log"
    sway_pid=""
    sway="$(find_tool sway "" sway)"
    if [[ -z "$sway" ]]; then
        echo "error: sway not found on PATH or through nix-shell -p sway" >&2
        return 1
    fi
    export PATH="$(dirname "$sway"):$PATH"
    {
        echo "output HEADLESS-1 resolution 1600x900 position 0 0 scale 1.5"
        if [[ "$n" == 2 ]]; then
            echo "output HEADLESS-2 resolution 1600x900 position 1067 0 scale 1"
        fi
        echo "default_border none"
        echo "seat * hide_cursor 0"
    } >"$dir/sway.conf"
    env -u WAYLAND_DISPLAY -u DISPLAY -u SWAYSOCK \
        WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS="$n" WLR_LIBINPUT_NO_DEVICES=1 \
        "$sway" -c "$dir/sway.conf" -V >"$log" 2>&1 </dev/null &
    sway_pid=$!
    for _ in $(seq 1 100); do
        grep -q "Running compositor on wayland display" "$log" 2>/dev/null && break
        if ! kill -0 "$sway_pid" 2>/dev/null; then
            echo "error: sway exited during startup" >&2
            sed -n '1,80p' "$log" >&2
            sway_pid=""
            return 1
        fi
        sleep 0.2
    done
    WAYLAND_DISPLAY="$(sed -n "s/.*Running compositor on wayland display '\([^']*\)'.*/\1/p" \
                           "$log" | head -1)"
    if [[ -z "$WAYLAND_DISPLAY" ]]; then
        echo "error: sway did not announce a display" >&2
        sed -n '1,80p' "$log" >&2
        return 1
    fi
    export WAYLAND_DISPLAY
    export SWAYSOCK="${XDG_RUNTIME_DIR:-/tmp}/sway-ipc.$(id -u).$sway_pid.sock"
    unset DISPLAY
    for _ in $(seq 1 50); do
        [[ -S "$SWAYSOCK" ]] && break
        sleep 0.1
    done
    if [[ ! -S "$SWAYSOCK" ]]; then
        echo "error: sway IPC socket $SWAYSOCK did not appear" >&2
        return 1
    fi
    swaymsg -- focus output HEADLESS-1 >/dev/null 2>&1 || true
}

# start_headless_mutter LOG MONITOR: start a private headless mutter with one
# virtual monitor of MONITOR (WxH) in a fresh runtime directory under
# ${XDG_RUNTIME_DIR:-/tmp}, logging to LOG.  mutter ($MUTTER, PATH, the
# store or nix-shell -p mutter) runs under dbus-run-session (PATH, the store
# or nix-shell -p dbus).  Exports XDG_RUNTIME_DIR and WAYLAND_DISPLAY, unsets
# DISPLAY and SWAYSOCK, sets mutter_bin, mutter_pid, mutter_session_pid,
# mutter_display and mutter_runtime_dir.
start_headless_mutter ()
{
    local log="$1" monitor="$2" dbus_run_session pid
    mutter_pid=""
    mutter_session_pid=""
    mutter_runtime_dir=""
    mutter_bin="${MUTTER:-$(find_tool mutter "/nix/store/*-mutter-[0-9]*/bin/mutter" mutter)}"
    if [[ -z "$mutter_bin" ]]; then
        echo "error: mutter not found on PATH, in the store or through nix-shell -p mutter" >&2
        return 1
    fi
    dbus_run_session="$(find_tool dbus-run-session "/nix/store/*-dbus-[0-9]*/bin/dbus-run-session" dbus)"
    if [[ -z "$dbus_run_session" ]]; then
        echo "error: dbus-run-session not found on PATH, in the store or through nix-shell -p dbus" >&2
        return 1
    fi
    mutter_runtime_dir="$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/pwayl-mutter.XXXXXX")"
    mutter_display="pwayl-mutter-$$"
    env -u WAYLAND_DISPLAY -u DISPLAY -u SWAYSOCK -u LD_LIBRARY_PATH \
        XDG_RUNTIME_DIR="$mutter_runtime_dir" \
        "$dbus_run_session" -- "$mutter_bin" --wayland --headless --no-x11 \
        --virtual-monitor "$monitor" --wayland-display "$mutter_display" \
        >"$log" 2>&1 </dev/null &
    mutter_session_pid=$!
    for _ in $(seq 1 100); do
        [[ -S "$mutter_runtime_dir/$mutter_display" ]] && break
        if ! kill -0 "$mutter_session_pid" 2>/dev/null; then
            echo "error: mutter exited during startup" >&2
            sed -n '1,80p' "$log" >&2
            mutter_session_pid=""
            return 1
        fi
        sleep 0.2
    done
    if [[ ! -S "$mutter_runtime_dir/$mutter_display" ]]; then
        echo "error: mutter did not create $mutter_runtime_dir/$mutter_display" >&2
        sed -n '1,80p' "$log" >&2
        return 1
    fi
    for pid in $(pgrep -P "$mutter_session_pid" 2>/dev/null); do
        if tr '\0' ' ' <"/proc/$pid/cmdline" 2>/dev/null \
           | grep -q -- "--wayland-display $mutter_display"; then
            mutter_pid="$pid"
        fi
    done
    if [[ -z "$mutter_pid" ]]; then
        echo "error: mutter process not found under dbus-run-session $mutter_session_pid" >&2
        return 1
    fi
    export XDG_RUNTIME_DIR="$mutter_runtime_dir"
    export WAYLAND_DISPLAY="$mutter_display"
    unset DISPLAY SWAYSOCK
}

# mutter_display_config METHOD [ARGS...]: call METHOD of the running
# mutter's org.gnome.Mutter.DisplayConfig over its session bus with gdbus.
mutter_display_config ()
{
    local method="$1"
    shift
    env -u DISPLAY DBUS_SESSION_BUS_ADDRESS="$mutter_bus" "$mutter_gdbus" call --session \
        --dest org.gnome.Mutter.DisplayConfig \
        --object-path /org/gnome/Mutter/DisplayConfig \
        --method "org.gnome.Mutter.DisplayConfig.$method" "$@"
}

# mutter_apply_physical_layout: switch the mutter of start_headless_mutter
# to the physical layout mode at scale 2, where the logical size equals the
# mode and the integer wl_output scale applies, through gdbus (PATH, the
# store or nix-shell -p glib).  Sets mutter_layout to "physical layout at
# scale 2", or to "default layout at scale 1" with a note on stderr on why,
# and mutter_connector and mutter_mode when the monitor state was read.
mutter_apply_physical_layout ()
{
    local state="" serial connector mode apply
    mutter_layout="default layout at scale 1"
    mutter_connector=""
    mutter_mode=""
    mutter_gdbus="$(find_tool gdbus "/nix/store/*-glib-[0-9]*-bin/bin/gdbus" glib)"
    if [[ -z "$mutter_gdbus" ]]; then
        echo "note: gdbus not found; mutter keeps its $mutter_layout" >&2
        return 0
    fi
    mutter_bus="$(tr '\0' '\n' <"/proc/$mutter_pid/environ" \
                  | sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p' || true)"
    for _ in $(seq 1 50); do
        state="$(mutter_display_config GetCurrentState 2>&1 || true)"
        grep -q "layout-mode" <<<"$state" && break
        sleep 0.2
    done
    serial="$(sed -n 's/^(uint32 \([0-9]*\),.*/\1/p' <<<"$state" || true)"
    connector="$(grep -oE "\(\('[^']*', '[^']*', '[^']*', '[^']*'\), \[\('[0-9]+x[0-9]+@" <<<"$state" \
                 | head -1 | sed "s/^(('\([^']*\)'.*/\1/" || true)"
    mode="$(grep -oE "'[0-9]+x[0-9]+@[0-9.]+'" <<<"$state" | head -1 | tr -d "'" || true)"
    if [[ -z "$serial" || -z "$connector" || -z "$mode" ]]; then
        echo "note: could not read mutter's monitor state; it keeps its $mutter_layout" >&2
        head -c 600 <<<"$state" >&2; echo >&2
        return 0
    fi
    mutter_connector="$connector"
    mutter_mode="$mode"
    if ! apply="$(mutter_display_config ApplyMonitorsConfig "$serial" 1 \
                  "[(0, 0, 2.0, 0, true, [('$connector', '$mode', @a{sv} {})])]" \
                  "{'layout-mode': <uint32 2>}" 2>&1)"; then
        echo "note: mutter refused the physical layout at scale 2; it keeps its $mutter_layout: $apply" >&2
        return 0
    fi
    state="$(mutter_display_config GetCurrentState 2>&1 || true)"
    if grep -q "'layout-mode': <uint32 2>" <<<"$state" \
       && grep -q "(0, 0, 2.0, uint32 0, true" <<<"$state"; then
        mutter_layout="physical layout at scale 2"
    else
        echo "note: mutter did not report the physical layout at scale 2" >&2
        head -c 600 <<<"$state" >&2; echo >&2
    fi
}

# stop_headless_mutter: stop mutter and its dbus-run-session, unmount the
# gvfs the session may have mounted in the runtime directory, remove it.
stop_headless_mutter ()
{
    local p
    if [[ -n "${mutter_session_pid:-}" ]]; then
        for p in "${mutter_pid:-}" $(pgrep -P "$mutter_session_pid" 2>/dev/null); do
            if [[ -n "$p" ]]; then
                kill -TERM "$p" 2>/dev/null || true
            fi
        done
        stop_pid "$mutter_session_pid"
    fi
    mutter_pid=""
    mutter_session_pid=""
    if [[ -n "${mutter_runtime_dir:-}" ]]; then
        for _ in $(seq 1 20); do
            mountpoint -q "$mutter_runtime_dir/gvfs" 2>/dev/null || break
            fusermount3 -u "$mutter_runtime_dir/gvfs" 2>/dev/null \
                || fusermount -u "$mutter_runtime_dir/gvfs" 2>/dev/null || true
            sleep 0.1
        done
        if mountpoint -q "$mutter_runtime_dir/gvfs" 2>/dev/null; then
            echo "warning: $mutter_runtime_dir/gvfs is still mounted; unmount and remove $mutter_runtime_dir by hand" >&2
        fi
        rm -rf "$mutter_runtime_dir" 2>/dev/null || true
    fi
    mutter_runtime_dir=""
}
