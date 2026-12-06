#!/bin/sh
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
# THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS AND ANY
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

. libpas/common.sh

set -e
set -x

# This is the set of programs that I've confirmed build fine with glibc, but haven't confirmed that
# they build fine with musl. If we confirm that they build with musl we should move the build command
# to build_all.sh.

./build_gmp.sh
./build_attr.sh
./build_shadow.sh
./build_sed.sh
./build_gettext.sh
./build_grep.sh
./build_xml_parser.sh
./build_elfutils.sh
./build_check.sh
./build_diffutils.sh
./build_libpipeline.sh
./build_texinfo.sh
./build_libcap.sh
./build_util_linux.sh
./build_procps.sh
./build_make.sh

# PHP fibers use ucontext, which Fil-C implements in user glibc only.
./build_php.sh

# The rustc build itself succeeds in the musl flavor, but Rust programs fail to link there: the
# stage1 libstd rlibs are flavor-independent and import glibc's LFS64 symbol names (fstat64,
# stat64, lseek64, mmap64, open64), which the musl user libc does not export.  See
# build_rustc-notes.md.
./build_rustc.sh

./build_zunsafe_openssl3.sh

# The sarcastic OpenSSL 3 build stays x86_64-only: its padlock engine's
# rep-movsq/xcrypt implicit-memory instructions are unmodelable in sarcasm and
# the x86_64 file set has no arm64 counterpart.  The sarcastic OpenSSL 4 build
# runs on both architectures: the arm64 perlasm generators carry their own
# SARCASM=1 hunks (see the aarch64 section of projects/sarcasm/DESIGN.md), and
# the aarch64 build/tests are validated by build_sarcastic_openssl4.sh itself.
if test $ARCH = x86_64
then
    ./build_sarcastic_openssl3.sh
fi
./build_sarcastic_openssl4.sh

