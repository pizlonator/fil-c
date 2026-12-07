#!/bin/sh
#
# Copyright (c) 2023-2025 Epic Games, Inc. All Rights Reserved.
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

# Builds the OpenSSL 4.0.4 zunsafe port (projects/zunsafe-openssl4.projeny),
# runs its test suite, and INSTALLS it into pizfix: this build owns pizfix's
# libcrypto.so.4/libssl.so.4 and the include/openssl headers, and it is what
# optfil/pizlix package (see optfil/build_filc_packages.sh and
# pizlix/build_postlc_sub1_filc.sh). This is the primary OpenSSL track. The
# 3-series (build_zunsafe_openssl3.sh) is the retained previous track: it
# still builds and tests OpenSSL 3.5.10, but it no longer installs.

. libpas/common.sh

set -e
set -x

cd projects
# Extract the projeny source OUTSIDE the projeny workdir (projects/zunsafe-openssl4):
# the configured build tree stays behind after this script finishes, because
# build_perl.sh regenerates der_digests.h from it with pizfix perl, and
# keeping the projeny workdir pristine keeps `projeny rebase` usable.
rm -rf openssl-build/extracted-source
mkdir -p openssl-build
../filc/projeny extract zunsafe-openssl4.projeny openssl-build/extracted-source
cd openssl-build/extracted-source
OPENSSL_ARGS="zlib"
FILC_CC="$PWD/../../../build/bin/clang -g -O2 -yolo-assembler"
CC="$FILC_CC" ./Configure \
    $OPENSSL_ARGS --prefix=$PWD/../../../pizfix --libdir=lib
make -j $NCPU

# Only run the test suite in a glibc build. There are a bunch of failures in the test suite in a musl
# build.
#
# Retry the suite once if it fails: 70-test_quic_radix.t (check_pc_flood) has a flaky
# wall-clock timeout ("timed out while executing op 33" in test/radix/terp.c) when the
# whole suite runs with full parallelism; it passes reliably on a re-run.
#
# The test suite runs with the Fil-C compiler exported as CC. The
# 94-test_cmake_config.t recipe builds its consumer project with cmake, which
# picks its C compiler from the CC environment variable on first configure. A
# Fil-C-built libcrypto.so/libssl.so only export pizlonated_-prefixed symbols,
# so a host-compiler consumer link fails with undefined references. Building
# the consumer project with the Fil-C compiler keeps the test exercising the
# exported cmake config, which is how any Fil-C downstream would consume it.
if test -e ../../../pizfix/lib/libc.so.6666
then
    CC="$FILC_CC" HARNESS_JOBS=$NCPU make test || CC="$FILC_CC" HARNESS_JOBS=$NCPU make test
fi

make -j $NCPU install_sw
make -j $NCPU install_ssldirs
