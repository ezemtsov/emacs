#!/usr/bin/env bash
# Run the pwayl live integration ERT suite of WORKTREE under a private
# headless mutter (one virtual monitor 1280x800 in mutter's default layout):
# `src/emacs -Q -l run-ert.el' with PWAYL_ERT=SELECTOR (an ERT selector
# regexp) and PWAYL_ERT_OUT=OUT (the result file; the *Messages* dump goes
# to OUT.log).  mutter comes from $MUTTER, PATH, the store or `nix-shell -p
# mutter'; its log and Emacs's are mutter.log and emacs-ert.log beside
# OUT.  T=SECONDS bounds the Emacs run (default 120).
#
# usage: run-ert-mutter.sh WORKTREE SELECTOR OUT
# Exit status: Emacs's (124 when it timed out), or 1 when OUT was not written.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
. "$here/pwayl-live-lib.sh"
wt=${1:?WORKTREE}; selector=${2:?SELECTOR}; out=${3:?OUT}
trap stop_headless_mutter EXIT
unset LD_LIBRARY_PATH
rm -f "$out" "$out.log"
if start_headless_mutter "$(dirname "$out")/mutter.log" 1280x800; then
    (cd "$wt" && PWAYL_ERT="$selector" PWAYL_ERT_OUT="$out" \
        timeout "${T:-120}" src/emacs -Q -l "${PWAYL_EL:-$here/run-ert.el}" \
        >"$(dirname "$out")/emacs-ert.log" 2>&1)
    st=$?
    echo "emacs exit $st"
else
    st=1
fi
if [[ ! -s "$out" ]]; then
    echo "no result in $out" >&2
    [[ $st -ne 0 ]] || st=1
fi
exit $st
