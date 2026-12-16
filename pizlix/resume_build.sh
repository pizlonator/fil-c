#!/bin/bash

# Resumes a pizlix build from wherever it stopped.
#
# Every stage driver (build_prelc.sh, build_lc.sh, build_postlc*.sh) writes
# $LFS/sources/lfsbuildstate twice: "<stage>-part" when it starts the stage
# and "<stage>" once the stage is done and snapshotted to lfs-<stage>.tar.gz.
# This script reads that file, figures out which recovery entry point gets
# the build going again, sanity checks that the recovery makes sense, and
# runs it:
#
#   lfsbuildstate   what it means                 what gets run
#   -------------   ---------------------------   --------------------------------------
#   prelc-part      prelc is mid-flight; there    ./build.sh (equivalent; there is no
#                   is no earlier snapshot        earlier snapshot to recover)
#   prelc           prelc done and snapshotted    ./build_with_recovered_prelc.sh
#   lc-part         lc is mid-flight              ./build_with_recovered_prelc.sh
#   lc              lc done and snapshotted       ./build_with_recovered_lc.sh
#   postlc-part     postlc is mid-flight          ./build_with_recovered_lc.sh
#   postlc          postlc done and snapshotted   ./build_with_recovered_postlc.sh
#   postlc2-part    postlc2 is mid-flight         ./build_with_recovered_postlc.sh
#   postlc2         postlc2 done and snapshotted  ./build_with_recovered_postlc2.sh
#   postlc3-part    postlc3 is mid-flight         ./build_with_recovered_postlc2.sh
#   postlc3         postlc3 done and snapshotted  ./build_with_recovered_postlc3.sh
#   postlc4-part    postlc4 is mid-flight         ./build_with_recovered_postlc3.sh
#   postlc4         postlc4 done and snapshotted  ./build_with_recovered_postlc4.sh
#   postlc5-part    postlc5 is mid-flight         ./build_with_recovered_postlc4.sh
#   postlc5         the whole build is done       nothing; exit 0
#
# A "-part" state means the named stage is mid-flight, so its own snapshot
# does not exist yet (or is stale from some earlier build); the recovery
# restarts from the previous stage's snapshot and redoes that stage.  A state
# without "-part" means the named stage completed and snapshotted, so the
# recovery restarts from its own snapshot and continues with the next stage.
# Note that every recovery path other than the postlc5 no-op annihilates
# /mnt/lfs and re-extracts a snapshot; that's what the build_with_recovered_*
# wrappers do (see build_recover.sh).
#
# Sanity checks: before running anything, this script verifies that
#
#   - the state file exists and names a known state;
#
#   - for a "-part" state, the previous stage's snapshot exists and the
#     state file is strictly NEWER than it: the stage driver rewrote the
#     state file after that snapshot was taken, so an older snapshot means
#     the tree and the snapshots are not telling the same story (stale or
#     re-created snapshot, or a git checkout that refreshed the snapshot
#     mtimes);
#
#   - for a completed state, the stage's own snapshot exists and is not
#     OLDER than the state file: the snapshot is written right after the
#     state flip, so an older snapshot means the snapshot does not actually
#     contain this state;
#
#   - any snapshot it recovers from exists and looks like a gzip file (all
#     snapshots are made with tar -czpf).
#
# If a check fails, the script refuses to run anything and explains why.  If
# you know better than the check does (for example you know the snapshot is
# the right one even though its mtime is confusing), either fix the mtime
# (`touch` the file) or run the build_with_recovered_* script directly.
#
# Usage: sudo ./resume_build.sh [-n]
#
#   -n  dry run: perform the sanity checks and print what would be run, but
#       run nothing.

set -e
set -x

LFS=/mnt/lfs
STATEFILE=$LFS/sources/lfsbuildstate

# The drivers all want to be run from this directory (they use $PWD to find
# the snapshots and the Fil-C checkout), so make that happen regardless of
# where the script was invoked from.

cd `dirname "$0"`

DRYRUN=no

if test $# -gt 1
then
    echo "usage: $0 [-n]" >&2
    exit 2
fi

if test $# -eq 1
then
    if test "x$1" != "x-n"
    then
        echo "usage: $0 [-n]" >&2
        exit 2
    fi
    DRYRUN=yes
fi

if test $EUID -ne 0
then
    echo "resume_build.sh must be run as root; try: sudo ./resume_build.sh" >&2
    exit 1
fi

if test ! -f $STATEFILE
then
    echo "There is no $STATEFILE, so there is no build to resume." >&2
    echo "Is /mnt/lfs mounted?  Has ./build.sh ever been run?" >&2
    exit 1
fi

STATE=`cat $STATEFILE`

# Which recovery command to run, which snapshot it recovers from, and how to
# sanity check the state file against that snapshot: "part" requires the
# state file to be strictly newer than the snapshot; "complete" requires the
# snapshot to not be older than the state file.

CMD=
TARBALL=
MODE=

case "$STATE" in
    prelc-part)   CMD=./build.sh;                        TARBALL=;                   MODE=none ;;
    prelc)        CMD=./build_with_recovered_prelc.sh;   TARBALL=lfs-prelc.tar.gz;   MODE=complete ;;
    lc-part)      CMD=./build_with_recovered_prelc.sh;   TARBALL=lfs-prelc.tar.gz;   MODE=part ;;
    lc)           CMD=./build_with_recovered_lc.sh;      TARBALL=lfs-lc.tar.gz;      MODE=complete ;;
    postlc-part)  CMD=./build_with_recovered_lc.sh;      TARBALL=lfs-lc.tar.gz;      MODE=part ;;
    postlc)       CMD=./build_with_recovered_postlc.sh;  TARBALL=lfs-postlc.tar.gz;  MODE=complete ;;
    postlc2-part) CMD=./build_with_recovered_postlc.sh;  TARBALL=lfs-postlc.tar.gz;  MODE=part ;;
    postlc2)      CMD=./build_with_recovered_postlc2.sh; TARBALL=lfs-postlc2.tar.gz; MODE=complete ;;
    postlc3-part) CMD=./build_with_recovered_postlc2.sh; TARBALL=lfs-postlc2.tar.gz; MODE=part ;;
    postlc3)      CMD=./build_with_recovered_postlc3.sh; TARBALL=lfs-postlc3.tar.gz; MODE=complete ;;
    postlc4-part) CMD=./build_with_recovered_postlc3.sh; TARBALL=lfs-postlc3.tar.gz; MODE=part ;;
    postlc4)      CMD=./build_with_recovered_postlc4.sh; TARBALL=lfs-postlc4.tar.gz; MODE=complete ;;
    postlc5-part) CMD=./build_with_recovered_postlc4.sh; TARBALL=lfs-postlc4.tar.gz; MODE=part ;;
    postlc5)      CMD=;                                  TARBALL=;                   MODE=none ;;
    *)
        echo "resume_build.sh: lfsbuildstate ($STATEFILE) contains '$STATE', which" >&2
        echo "is not a state any stage driver writes (expected one of: prelc-part prelc" >&2
        echo "lc-part lc postlc-part postlc postlc2-part postlc2 postlc3-part postlc3" >&2
        echo "postlc4-part postlc4 postlc5-part postlc5)." >&2
        exit 1
        ;;
esac

if test -z "$CMD"
then
    set +x
    echo "Pizlix build is complete (lfsbuildstate is 'postlc5'); nothing to do."
    exit 0
fi

if test -n "$TARBALL"
then
    if test ! -e "$TARBALL"
    then
        echo "resume_build.sh: state is '$STATE', which recovers from $TARBALL," >&2
        echo "but $TARBALL does not exist in $PWD." >&2
        exit 1
    fi

    MAGIC=`head -c 2 "$TARBALL" | od -An -tx1 | tr -d ' \n'`
    if test "x$MAGIC" != "x1f8b"
    then
        echo "resume_build.sh: $TARBALL exists but does not look like a gzip file" >&2
        echo "(all stage snapshots are made with tar -czpf)." >&2
        exit 1
    fi

    TARBALL_MTIME=`stat -c %Y "$TARBALL"`
    STATE_MTIME=`stat -c %Y "$STATEFILE"`

    if test "x$MODE" = "xpart"
    then
        if test "$STATE_MTIME" -le "$TARBALL_MTIME"
        then
            echo "resume_build.sh: state is '$STATE' (mtime $STATE_MTIME) but $TARBALL has" >&2
            echo "mtime $TARBALL_MTIME, which is not older.  A '-part' state is written after" >&2
            echo "the previous stage's snapshot, so the state file must be strictly newer than" >&2
            echo "the snapshot; these two disagree about the order of events.  Probably" >&2
            echo "$TARBALL is stale or was re-created (or its mtime was refreshed by a git" >&2
            echo "checkout) after this tree got into the '$STATE' state.  If you are sure" >&2
            echo "$TARBALL is the right recovery base, fix its mtime and retry, or run $CMD" >&2
            echo "directly." >&2
            exit 1
        fi
    else
        if test "$TARBALL_MTIME" -lt "$STATE_MTIME"
        then
            echo "resume_build.sh: state is '$STATE' (mtime $STATE_MTIME) but $TARBALL has" >&2
            echo "mtime $TARBALL_MTIME, which is older.  The snapshot for a completed state is" >&2
            echo "written right after the state flip, so the snapshot must not be older than" >&2
            echo "the state file; these two disagree about the order of events.  Probably" >&2
            echo "$TARBALL does not actually contain the '$STATE' state (the snapshot was" >&2
            echo "never taken or was overwritten by an older one)." >&2
            exit 1
        fi
    fi
fi

set +x

echo "lfsbuildstate is '$STATE'."

if test "x$DRYRUN" = "xyes"
then
    echo "Would run: $CMD"
    exit 0
fi

echo "Running: $CMD"

set -x
exec $CMD
