#!/usr/bin/env bash
set -euo pipefail

# Private development harness for the Wayland+Skia backend.  This is meant
# to run from the local EWM/Wayland environment, not to be upstreamed.

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
emacs_tree="${1:-${EMACS_TREE:-$(cd "$script_dir/.." && pwd -P)}}"
default_build_dir="/tmp/ewm-wl-skia-asan-emacs"
build_dir="${2:-${EWM_WL_SKIA_SANITIZE_BUILD_DIR:-$default_build_dir}}"
jobs="${EWM_WL_SKIA_JOBS:-8}"
timeout_seconds="${EWM_WL_SKIA_SANITIZE_TIMEOUT:-90}"
min_expected="${EWM_WL_SKIA_SANITIZE_MIN_EXPECTED:-6}"
if [[ -n "${EWM_WL_SKIA_SANITIZE_FLAGS:-}" ]]; then
    sanitize_flags="$EWM_WL_SKIA_SANITIZE_FLAGS"
else
    sanitize_flags="-O1 -g -fsanitize=address,undefined"
    sanitize_flags="$sanitize_flags -fno-sanitize=nonnull-attribute"
    sanitize_flags="$sanitize_flags -fno-omit-frame-pointer"
fi
detect_leaks="${EWM_WL_SKIA_SANITIZE_LEAKS:-0}"
default_lsan_suppressions="$HOME/git/ewm/emacs/skia-lsan.supp"
if [[ -n "${EWM_WL_SKIA_LSAN_SUPPRESSIONS:-}" ]]; then
    lsan_suppressions="$EWM_WL_SKIA_LSAN_SUPPRESSIONS"
else
    lsan_suppressions="$default_lsan_suppressions"
fi

# Emacs' conservative stack scanner needs the real stack, not ASan's fake
# stack used for use-after-return detection.
asan_options_default="detect_leaks=$detect_leaks"
asan_options_default="$asan_options_default:abort_on_error=1"
asan_options_default="$asan_options_default:strict_string_checks=1"
asan_options_default="$asan_options_default:detect_stack_use_after_return=0"
ubsan_options_default="halt_on_error=1:print_stacktrace=1"
lsan_options_default="print_suppressions=0"
if [[ -f "$lsan_suppressions" ]]; then
    lsan_options_default="suppressions=$lsan_suppressions"
    lsan_options_default="$lsan_options_default:print_suppressions=0"
fi

asan_options="${ASAN_OPTIONS:-$asan_options_default}"
ubsan_options="${UBSAN_OPTIONS:-$ubsan_options_default}"
lsan_options="${LSAN_OPTIONS:-$lsan_options_default}"

configure_args=(
    --with-pwayl
    --with-skia
    --without-native-compilation
    --without-imagemagick
    --without-tree-sitter
    --with-xpm
    --with-png
    --with-rsvg
    --enable-pwayl-skia-test-hooks
)

if [[ $# -gt 2 ]]; then
    echo "usage: $0 [EMACS_TREE] [BUILD_DIR]" >&2
    exit 2
fi

if [[ ! -e "$emacs_tree/.git" ]]; then
    echo "error: not an Emacs git tree: $emacs_tree" >&2
    exit 2
fi

if [[ -z "${WAYLAND_DISPLAY:-}" ]]; then
    echo "error: WAYLAND_DISPLAY is not set; run from a Wayland session" >&2
    exit 1
fi

if [[ -z "${EWM_WL_SKIA_SANITIZE_IN_NIX:-}" \
      && -z "${EWM_WL_SKIA_SANITIZE_NO_NIX:-}" ]]; then
    shell_nix="${EWM_WL_SKIA_NIX_SHELL:-$HOME/git/ewm/emacs/shell-wayland.nix}"
    if [[ -f "$shell_nix" ]] && command -v nix-shell >/dev/null 2>&1; then
        self="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
        self="$self/$(basename "${BASH_SOURCE[0]}")"
        quoted_cmd="$(printf '%q ' "$self" "$@")"
        exec env EWM_WL_SKIA_SANITIZE_IN_NIX=1 \
            nix-shell "$shell_nix" --run "$quoted_cmd"
    fi
fi

mkdir -p "$build_dir"

config_stamp="$build_dir/.ewm-wl-skia-sanitize-config"
config_signature="$(
    printf 'emacs_tree=%s\n' "$emacs_tree"
    printf 'CFLAGS=%s\n' "$sanitize_flags"
    printf 'CXXFLAGS=%s\n' "$sanitize_flags"
    printf 'LDFLAGS=%s\n' "-fsanitize=address,undefined"
    printf 'arg=%s\n' "${configure_args[@]}"
)"

old_config_signature="$(cat "$config_stamp" 2>/dev/null || true)"
if [[ ! -x "$build_dir/config.status" ]] \
    || [[ "$old_config_signature" != "$config_signature" ]]; then
    (
        cd "$build_dir"
        CFLAGS="$sanitize_flags" \
        CXXFLAGS="$sanitize_flags" \
        LDFLAGS="-fsanitize=address,undefined" \
        "$emacs_tree/configure" "${configure_args[@]}"
    )
    printf '%s\n' "$config_signature" > "$config_stamp"
else
    (cd "$build_dir" && ./config.status >/dev/null)
fi

if [[ -z "${EWM_WL_SKIA_SANITIZE_SKIP_BUILD:-}" ]]; then
    ASAN_OPTIONS="$asan_options" \
    LSAN_OPTIONS="$lsan_options" \
    UBSAN_OPTIONS="$ubsan_options" \
        make -C "$build_dir" -j"$jobs"
fi

emacs_bin="$build_dir/src/emacs"
if [[ ! -x "$emacs_bin" ]]; then
    echo "error: sanitized Emacs executable not found: $emacs_bin" >&2
    exit 1
fi

work_dir="$(mktemp -d -t ewm-wl-skia-sanitize.XXXXXX)"
cleanup()
{
    if [[ -z "${EWM_WL_SKIA_SANITIZE_KEEP_TMP:-}" ]]; then
        rm -rf "$work_dir"
    else
        echo "debug: keeping sanitizer artifacts in $work_dir" >&2
    fi
}
trap cleanup EXIT

payload="$work_dir/run-pwayl-ert.el"
cat > "$payload" <<EOF
;;; -*- lexical-binding: t; -*-
(setq inhibit-startup-screen t
      initial-scratch-message nil
      frame-resize-pixelwise t
      redisplay-dont-pause t)
(load-file "$emacs_tree/test/lisp/term/pwayl-tests.el")
(load-file "$emacs_tree/test/lisp/term/pwayl-integration-tests.el")
(require 'ert)
(let* ((stats (ert-run-tests-batch "^pwayl-tests/"))
       (total (ert-stats-total stats))
       (expected (ert-stats-completed-expected stats))
       (unexpected (ert-stats-completed-unexpected stats))
       (skipped (ert-stats-skipped stats)))
  (dotimes (i (length (ert--stats-tests stats)))
    (let ((test (aref (ert--stats-tests stats) i))
          (result (aref (ert--stats-test-results stats) i)))
      (when (ert-test-skipped-p result)
        (princ (format "WAYLAND_SANITIZE_SKIPPED %S %S\n"
                       (ert-test-name test)
                       (ert-test-result-with-condition-condition result))
               #'external-debugging-output))))
  (princ (format (concat "WAYLAND_SANITIZE total=%d expected=%d "
                         "unexpected=%d skipped=%d\n")
                 total expected unexpected skipped)
         #'external-debugging-output)
  (kill-emacs
   (if (and (zerop unexpected) (>= expected $min_expected)) 0 1)))
EOF

ASAN_OPTIONS="$asan_options" \
LSAN_OPTIONS="$lsan_options" \
UBSAN_OPTIONS="$ubsan_options" \
GDK_BACKEND=wayland \
NO_AT_BRIDGE=1 \
timeout "$timeout_seconds" "$emacs_bin" -Q -l "$payload"
