#!/bin/bash
#
# Copyright (c) 2025 Epic Games, Inc. All Rights Reserved.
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
# THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
# EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
# CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
# PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
# OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 

set -e
set -x

#ulimit -c unlimited

test "x$FILCSRC" != "x"
test -d $FILCSRC
test -d $FILCSRC/libpas
test -d $FILCSRC/llvm
test -d $FILCSRC/clang
test -d $FILCSRC/filc
test -d $FILCSRC/optfil

FILCOWNER=`stat -c %U $FILCSRC || stat -f %Su $FILCSRC`
test `id -u` -eq `id -u $FILCOWNER`

# FIXME: It would be super cool to avoid building yolo glibc an extra time here. We do that only
# because I don't feel like fucking with the libpas build right now.

# FIXME: It would be super cool to build clang within the bootstrapping environment. But if we did
# that then the iteration time of this whole thing would be much worse. And it's totally unclear if
# that's even necessary.

# FIXME: This has a lot of copy pasta from the pizlix build.

# On the other hand, the cool thing about this approach is the we're testing the Fil-C runtime
# before proceeding to building the OS.
#
# But... there's the risk that the tests will poop themselves due to the use of (possibly
# incompatible) kernel's headers.

cd $FILCSRC

test -d filc
test -d llvm
test -d clang
test -d libpas

rm -rf pizfix
. ./setup_glibc.sh
./build_projeny_yolo.sh
./build_compiler_rt.sh
./build_yolounwind.sh
./configure_llvm.sh
./build_clang.sh

# Build the Fil-C compiler itself against the build host's kernel headers, using the
# same mechanism as build_os_include.sh (used by build_base.sh, i.e. by build_all.sh).
# We used to point os-include at the optfil/kernel-include-<arch> snapshots here, but
# those snapshots lag the build host and may not define the syscall numbers that
# filc_runtime.c needs (e.g. SYS_statmount and SYS_listmount, added in Linux 6.8).
# The snapshots are still shipped to /opt/fil/include; see build_opt.sh.
./build_os_include.sh

./build_yolo_glibc.sh
./build_runtime.sh
./build_user_glibc.sh
./build_cxx.sh
./build_minilute.sh
./build_sarcasm.sh
filc/run-tests

