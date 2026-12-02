#!/bin/sh
#
# Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in binary form must reproduce the above copyright
#    notice, this list of conditions and the following disclaimer in the
#    documentation and/or other materials provided with the distribution.
#
# THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS AND ANY
# EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
# CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, THE
# POSSIBILITY OF SUCH DAMAGE.

# The golden-master sweep over the whole sarcasm test corpus.
#
# Runs the sarcasm assembler built from HEAD (the golden master) and the
# CURRENTLY INSTALLED sarcasm (pizfix/bin/sarcasm) over EVERY
# `filc/tests/*/*.s` input, under BOTH --x86_64 and --arm64, in -S
# (--no-assemble) mode, and compares the results DIRECTLY, per input: exit
# code, stdout, stderr, and the emitted output bytes. Works on any host (it
# cross-compiles both backends; `as` is never invoked because of -S).
#
# WHY THIS EXISTS: the round-5 verification of the arm64 port compared diff
# SETS (the set of differing inputs measured against the round's baseline,
# checked for set identity between variants) instead of diffing outputs
# directly against HEAD. The round-5 hoist of ptrflow.luau's propagation list
# into a shared PTR_ALU table accidentally dropped `lea` from the list, and
# that regression shipped through the set-identity check: 32 pre-existing x86
# sarcasm tests emitted fail-closed traps instead of checked loads, with the
# diff set still "identical" because both variants were compared against the
# same shifted baseline. THE METHODOLOGY RULE: the golden-master sweep compares
# OUTPUTS DIRECTLY against HEAD over the full corpus — diff-set identity
# between variants is NOT a substitute.
#
# The hard invariant: ZERO x86_64 diffs against HEAD. This script exits
# nonzero if any input differs under --x86_64 (exit code, stdout, stderr, or
# output bytes). arm64 diffs are expected while the arm64 port is in flight
# (they are the disclosed per-round arm64 output changes); the script prints
# them for human review and does not fail on them alone.
#
# Usage (the repo root is derived from this script's location; run from
# anywhere):
#
#   projects/sarcasm/sarcasm-golden-sweep.sh [--arch x86_64|arm64|both]
#                                            [--scratch <dir>] [--jobs <n>]
#                                            [--quiet] [--keep]
#
#   --arch <a>      Limit the sweep to one target: x86_64 or arm64
#                   (default: both).
#   --scratch <dir> Where to put the golden build and the per-input scratch
#                   files (default: a fresh directory under /tmp). The golden
#                   sarcasm is built here from `git show HEAD:` sources; the
#                   directory is removed at exit unless --keep is given.
#   --jobs <n>      Parallel comparisons (default: the host's CPU count).
#   --quiet         Suppress progress chatter; only the summary and diffs.
#   --keep          Do not delete the scratch directory at exit.
#
# Exit codes: 0 = zero x86_64 diffs (arm64 diffs never fail the sweep — they
# are printed for human review); 1 = x86_64 diffs found (the summary lists
# every differing input with a reason); 2 = setup or usage error. With
# --arch arm64 the hard invariant is vacuous, so that mode always exits 0
# unless setup fails.

# Locate the repo root: this script lives in projects/sarcasm.
SELF=$(readlink -f "$0" 2>/dev/null || echo "$0")
SELF_DIR=$(cd "$(dirname "$SELF")" && pwd) || exit 2
ROOT=$(cd "$SELF_DIR/../.." && pwd) || exit 2
SRC_DIR="$SELF_DIR"

ARCH=both
QUIET=no
KEEP=no
JOBS=$( (getconf _NPROCESSORS_ONLN || echo 1) 2>/dev/null | head -n 1 )
SCRATCH=
DO_ONE=

usage() {
    cat <<'EOF'
usage: projects/sarcasm/sarcasm-golden-sweep.sh [options]

options:
  --arch x86_64|arm64|both   limit the sweep to one target (default: both)
  --scratch <dir>            scratch directory override (default: /tmp)
  --jobs <n>                 parallel comparisons (default: CPU count)
  --quiet                    only the summary and diffs
  --keep                     keep the scratch directory at exit
  -h, --help                 this help

The sweep compares HEAD's sarcasm against the installed one over EVERY
filc/tests/*/*.s input, under both --x86_64 and --arm64, in -S mode, diffing
exit code + stdout + stderr + emitted output bytes DIRECTLY per input.
Exits nonzero if any x86_64 diff exists; arm64 diffs are reported for human
review.
EOF
}

die() {
    echo "sarcasm-golden-sweep.sh: $*" >&2
    exit 2
}

# One comparison: (arch, input) -> a result line in $RESULTS. Both variants
# get the SAME -o path (staged via mv) so any path echo in output or
# diagnostics cannot fabricate a difference; everything else is compared
# byte-for-byte. Per-input scratch files are deleted before returning
# (disk-friendly: peak scratch is jobs x one input's artifacts).
do_one() {
    _arch="$1"
    _input="$2"
    _key=$(printf '%s' "$_input" | md5sum | cut -c1-12)
    _pfx="$WORK/$_key.$_arch"
    _emit="$WORK/$_key.$_arch.emit.s"
    _g="$WORK/$_key.$_arch.g.s"
    _c="$WORK/$_key.$_arch.c.s"
    rm -f "$_g" "$_c" "$_emit" "$_pfx.g.out" "$_pfx.g.err" \
        "$_pfx.c.out" "$_pfx.c.err"
    "$GOLDEN" -S "--$_arch" -o "$_emit" "$_input" \
        >"$_pfx.g.out" 2>"$_pfx.g.err"
    _grc=$?
    [ -f "$_emit" ] && mv "$_emit" "$_g"
    "$CURRENT" -S "--$_arch" -o "$_emit" "$_input" \
        >"$_pfx.c.out" 2>"$_pfx.c.err"
    _crc=$?
    [ -f "$_emit" ] && mv "$_emit" "$_c"

    _reason=
    [ "$_grc" -ne "$_crc" ] &&
        _reason="$_reason exit-code(golden=$_grc,current=$_crc)"
    cmp -s "$_pfx.g.out" "$_pfx.c.out" ||
        _reason="$_reason stdout"
    cmp -s "$_pfx.g.err" "$_pfx.c.err" ||
        _reason="$_reason stderr"
    if [ -f "$_g" ] || [ -f "$_c" ]
    then
        if [ -f "$_g" ] && [ -f "$_c" ]
        then
            cmp -s "$_g" "$_c" || _reason="$_reason output-bytes"
        else
            [ -f "$_g" ] || _reason="$_reason output-missing-in-golden"
            [ -f "$_c" ] || _reason="$_reason output-missing-in-current"
        fi
    fi
    _reason=${_reason# }

    if [ -n "$_reason" ]
    then
        printf 'DIFF\t%s\t%s\t%s\n' "$_arch" "$_input" "$_reason" \
            > "$RESULTS/$_key.$_arch"
    else
        printf 'OK\t%s\t%s\n' "$_arch" "$_input" > "$RESULTS/$_key.$_arch"
    fi
    rm -f "$_g" "$_c" "$_emit" "$_pfx.g.out" "$_pfx.g.err" \
        "$_pfx.c.out" "$_pfx.c.err"
}

while [ $# -gt 0 ]
do
    case "$1" in
    --arch)
        [ $# -ge 2 ] || die "--arch needs an argument"
        ARCH="$2"; shift 2 ;;
    --scratch)
        [ $# -ge 2 ] || die "--scratch needs an argument"
        SCRATCH="$2"; shift 2 ;;
    --jobs)
        [ $# -ge 2 ] || die "--jobs needs an argument"
        JOBS="$2"; shift 2 ;;
    --quiet)
        QUIET=yes; shift ;;
    --keep)
        KEEP=yes; shift ;;
    -h|--help)
        usage; exit 0 ;;
    --do-one)   # internal: one (arch, input) comparison, run via xargs
        DO_ONE=yes; shift; break ;;  # shift the flag; the work item is NOT an option
    *)
        die "unknown option '$1' (try --help)" ;;
    esac
done

# Internal worker mode: the parent sweep self-invokes this script through
# xargs, one "arch<TAB>input" work item per process, with the sweep layout
# passed in the environment. Short-circuit BEFORE any setup.
if [ "$DO_ONE" = yes ]
then
    : "${SWEEP_GOLDEN:?worker mode needs \$SWEEP_GOLDEN}" ||
        exit 2
    : "${SWEEP_CURRENT:?}" || exit 2
    : "${SWEEP_WORK:?}" || exit 2
    : "${SWEEP_RESULTS:?}" || exit 2
    [ $# -ge 1 ] || die "worker mode needs an 'arch<TAB>input' argument"
    _TAB=$(printf '\t')
    _warch=${1%%"$_TAB"*}
    _winput=${1#*"$_TAB"}
    GOLDEN="$SWEEP_GOLDEN"
    CURRENT="$SWEEP_CURRENT"
    WORK="$SWEEP_WORK"
    RESULTS="$SWEEP_RESULTS"
    do_one "$_warch" "$_winput"
    exit 0
fi

case "$ARCH" in
x86_64|arm64|both) ;;
*) die "--arch must be x86_64, arm64, or both" ;;
esac

case "$JOBS" in
''|*[!0-9]*) die "--jobs must be a number" ;;
esac
[ "$JOBS" -ge 1 ] || die "--jobs must be >= 1"

if git -C "$ROOT" rev-parse --verify HEAD >/dev/null 2>&1
then
    HEAD_SHA=$(git -C "$ROOT" rev-parse HEAD)
else
    die "$ROOT is not a git checkout (the golden master needs \`git show HEAD:\`)"
fi

if [ -z "$SCRATCH" ]
then
    SCRATCH=${TMPDIR:-/tmp}/sarcasm-golden-sweep.$$
fi
mkdir -p "$SCRATCH" || die "cannot create scratch directory '$SCRATCH'"
SCRATCH=$(cd "$SCRATCH" && pwd) || die "cannot resolve scratch directory '$SCRATCH'"

if [ "$KEEP" != yes ]
then
    trap 'rm -rf "$SCRATCH"' EXIT INT TERM HUP
fi

GOLDEN_PREFIX="$SCRATCH/golden"
GOLDEN_SRC="$SCRATCH/golden-src/projects/sarcasm"
CURRENT="$ROOT/pizfix/bin/sarcasm"
WORK="$SCRATCH/work"
RESULTS="$SCRATCH/results"

mkdir -p "$GOLDEN_SRC/sarcasm" "$GOLDEN_PREFIX/bin" "$GOLDEN_PREFIX/lib" \
    "$WORK" "$RESULTS" || die "cannot lay out scratch directories"

# Build the GOLDEN sarcasm from HEAD's sources: extract every Luau module with
# `git show HEAD:`, put install.sh beside them, and install into a scratch
# prefix. install.sh copies the sarcasm/ directory that sits next to itself,
# so the extracted HEAD sources are what get installed (never the worktree).
for f in $(git -C "$ROOT" ls-tree --name-only HEAD projects/sarcasm/sarcasm/)
do
    git -C "$ROOT" show "HEAD:$f" > "$GOLDEN_SRC/sarcasm/$(basename "$f")" ||
        die "cannot extract HEAD:$f"
done
cp "$SRC_DIR/install.sh" "$GOLDEN_SRC/install.sh" ||
    die "cannot stage install.sh for the golden build"
if [ ! -x "$ROOT/pizfix/bin/minilute" ]
then
    die "$ROOT/pizfix/bin/minilute does not exist; run build_minilute.sh first"
fi
# install.sh's launcher shebang points at $PREFIX/bin/minilute; satisfy it with
# a symlink to the real (already-built) minilute.
ln -sf "$ROOT/pizfix/bin/minilute" "$GOLDEN_PREFIX/bin/minilute" ||
    die "cannot symlink minilute into the golden prefix"
sh "$GOLDEN_SRC/install.sh" "$GOLDEN_PREFIX" ||
    die "golden install failed"
GOLDEN="$GOLDEN_PREFIX/bin/sarcasm"
"$GOLDEN" --version >/dev/null 2>&1 ||
    die "the golden sarcasm does not run"

if [ ! -x "$CURRENT" ]
then
    die "$CURRENT does not exist; build sarcasm first (./build_sarcasm.sh)"
fi

if [ "$QUIET" != yes ]
then
    echo "sarcasm golden-master sweep"
    echo "  HEAD (golden master): $HEAD_SHA  -> $GOLDEN ($("$GOLDEN" --version))"
    echo "  current (worktree):   $CURRENT ($("$CURRENT" --version))"
    echo "  scratch: $SCRATCH  jobs: $JOBS"
fi

# The corpus: EVERY .s input two levels under filc/tests — all of filc/tests,
# not just the sarcasm-*/ directories.
INPUTS="$SCRATCH/inputs.txt"
(cd "$ROOT" && find filc/tests -mindepth 2 -maxdepth 2 -name '*.s') |
    LC_ALL=C sort > "$INPUTS" || die "cannot enumerate filc/tests/*/*.s"
N_INPUTS=$(wc -l < "$INPUTS" | tr -d ' ')
if [ "$N_INPUTS" -eq 0 ]
then
    die "no filc/tests/*/*.s inputs found under $ROOT"
fi

# Sweep. Work items are "arch<TAB>input" lines; each comparison runs both
# variants, so an all-arch sweep is 2 x N_INPUTS comparisons (2 sarcasm
# invocations each).
WORKLIST="$SCRATCH/worklist.txt"
: > "$WORKLIST"
_archlist="x86_64"
[ "$ARCH" = both ] && _archlist="x86_64 arm64"
[ "$ARCH" = arm64 ] && _archlist="arm64"
while IFS= read -r _in
do
    for _a in $_archlist
    do
        printf '%s\t%s\n' "$_a" "$_in" >> "$WORKLIST"
    done
done < "$INPUTS"
N_CMP=$(wc -l < "$WORKLIST" | tr -d ' ')

if [ "$QUIET" != yes ]
then
    echo "  inputs: $N_INPUTS  comparisons: $N_CMP (each = golden + current)"
    echo "  sweeping..."
fi

_progress() {
    [ "$QUIET" = yes ] && return 0
    _done=$(ls "$RESULTS" 2>/dev/null | wc -l | tr -d ' ')
    echo "  ... $_done / $N_CMP comparisons done"
}
_progress

export SWEEP_GOLDEN="$GOLDEN" SWEEP_CURRENT="$CURRENT" \
    SWEEP_WORK="$WORK" SWEEP_RESULTS="$RESULTS"
xargs -a "$WORKLIST" -d '\n' -P "$JOBS" -n 1 "$SELF" \
    --do-one || die "sweep workers failed"
_progress

# Aggregate and report: totals, identical count, and EVERY differing input
# with its one-line reason. awk -F'\t' keeps the parsing POSIX-clean.
AGG="$SCRATCH/results.txt"
cat "$RESULTS"/* > "$AGG" 2>/dev/null || : > "$AGG"
TOTAL=$(wc -l < "$AGG" | tr -d ' ')
IDENT=$(awk -F'\t' '$1 == "OK"' "$AGG" | wc -l | tr -d ' ')
X_NDIFF=$(awk -F'\t' '$1 == "DIFF" && $2 == "x86_64"' "$AGG" | wc -l | tr -d ' ')
A_NDIFF=$(awk -F'\t' '$1 == "DIFF" && $2 == "arm64"' "$AGG" | wc -l | tr -d ' ')

echo
echo "=== golden-master sweep summary ==="
echo "inputs: $N_INPUTS   comparisons: $TOTAL   identical: $IDENT   differing: $((TOTAL - IDENT))"
echo "x86_64 diffs (HARD INVARIANT — must be zero): $X_NDIFF"
if [ "$X_NDIFF" -gt 0 ]
then
    awk -F'\t' '$1 == "DIFF" && $2 == "x86_64" \
        { printf "DIFF  %-7s %s : %s\n", $2, $3, $4 }' "$AGG"
fi
echo "arm64 diffs (for human review — the arm64 port's disclosed per-round set): $A_NDIFF"
if [ "$A_NDIFF" -gt 0 ]
then
    awk -F'\t' '$1 == "DIFF" && $2 == "arm64" \
        { printf "DIFF  %-7s %s : %s\n", $2, $3, $4 }' "$AGG"
fi

if [ "$X_NDIFF" -gt 0 ]
then
    echo "RESULT: FAIL — $X_NDIFF x86_64 diff(s) vs HEAD (see above)"
    exit 1
fi
echo "RESULT: PASS — zero x86_64 diffs vs HEAD over the full corpus"
exit 0
