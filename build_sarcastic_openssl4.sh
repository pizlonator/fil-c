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
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
# PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
# OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

. libpas/common.sh

set -e
set -x

# A re-run on a dirty tree (a previous run's built workdir: ~13.4k generated
# files, including the ~60MB test binaries) must not feed those to `filc/projeny
# setup`: projeny diffs the workdir against its manifest and OOMs (exit 137,
# ~3.3GB peak) on the huge diff. Distclean the workdir FIRST, so setup sees a
# pristine checkout (distclean also frees the build artifacts, which the
# incremental build below rebuilds anyway).
if test -d projects/sarcastic-openssl4 && test -f projects/sarcastic-openssl4/Makefile
then
    (cd projects/sarcastic-openssl4 && make distclean) || true
fi

filc/projeny setup projects/sarcastic-openssl4.projeny

# Builds OpenSSL 4.0.4 (projeny checkout at projects/sarcastic-openssl4, so unlike
# build_zunsafe_openssl4.sh there is no extract_source step and the relative paths go
# up two levels, not three) with assembly enabled: the perlasm generators
# emit sarcasm annotations (gated on SARCASM=1) and Fil-C clang assembles the
# generated .s/.S files with sarcasm (no -yolo-assembler!).
#
# This is the sarcasm-asm 4-series track; the 3-series equivalent is
# build_sarcastic_openssl3.sh.
#
# Unlike the 3-series builds, there is no no-padlockeng: the padlock engine was
# removed in OpenSSL 4.0 along with the ENGINE subsystem (crypto/engine/, the
# engines/ directory, and ENGINESDIR are all gone; include/openssl/engine.h is
# just stubs), so there is nothing left to disable and Configure only knows
# no-padlockeng as a deprecated no-op option.  The 3-series build still passes
# no-padlockeng because its padlock engine's rep-movsq/xcrypt implicit-memory
# instructions are unmodelable in sarcasm (documented decision).
#
# This deliberately does NOT run make install: pizfix's OpenSSL is owned by
# the zunsafe 4-series build (build_zunsafe_openssl4.sh), and the sarcasm
# builds never install.
cd projects/sarcastic-openssl4

# If a previous configure (e.g. a no-asm one) left configdata.pm behind,
# distclean it away so that everything, including the perlasm-generated
# assembly, is rebuilt with the configuration below.
if test -f configdata.pm
then
    make distclean || true
    rm -f configdata.pm
fi

# The perlasm .pl files gate their sarcasm hunks (page-walk removals, frame
# restructures, avx2 delegations) on this; the same .pl files also emit the
# signature and `#! global ptr' annotations directly, always as gas-compatible
# `#!' comments that x86_64-xlate.pl just carries through.
export SARCASM=1

FILC_CC="$PWD/../../build/bin/clang -g -O2"
CC="$FILC_CC" ./Configure \
    zlib --prefix=$PWD/../../pizfix --libdir=lib
make -j $NCPU

# Only run the test suite in a glibc build: PIZFIX_LIB/libc.so.6666 is the glibc
# user-lib marker installed by the glibc build (musl builds lack it), and the test
# suite only passes on glibc (see sarcastic-openssl.txt).
#
# Retry the suite once if it fails: timing-sensitive QUIC tests are flaky
# under full parallelism (e.g. 70-test_quic_multistream.t failed with
# "shutdown time exceeded 5sec" at test/quic_multistream_test.c:1257 in
# script 88 op 17; 70-test_quic_radix.t has a similar wall-clock flake in
# test/radix/terp.c). They pass reliably on a re-run.
#
# The test suite runs with the Fil-C compiler exported as CC for the same
# reason as build_zunsafe_openssl4.sh: 94-test_cmake_config.t builds its
# consumer project with cmake, which picks its C compiler from the CC
# environment variable, and the Fil-C-built libcrypto.so/libssl.so only
# export pizlonated_-prefixed symbols, so a host-compiler consumer link
# fails with undefined references.
PIZFIX_LIB=../../pizfix/lib
if test -e "$PIZFIX_LIB/libc.so.6666"
then
    CC="$FILC_CC" HARNESS_JOBS=${HARNESS_JOBS:-$NCPU} make test || CC="$FILC_CC" HARNESS_JOBS=${HARNESS_JOBS:-$NCPU} make test

    # Algorithm-level evp gate over the two assembly-dispatched recipes, with
    # FORCED OPENSSL_armcap values. This makes the round-4 "0 errors under
    # forcing" result reproducible from the repo on every script run: the
    # round-4 re-gate keeps the SVE/SVE2 dispatchers off (crypto/armcap.c
    # never advertises ARMV8_SVE or ARMV9_SVE2_POLY1305 under SARCASM), so
    # every forced value must still come back with 0 errors. The runner goes
    # through util/shlib_wrap.sh - the harness wrapper (LD_LIBRARY_PATH) is
    # what makes the SARCASM build's libcrypto.so.4 win over any installed
    # libcrypto. The forced values:
    #   0x0     - no bits: the scalar dispatchers
    #   0x1     - ARMV7_NEON: the NEON dispatchers (chacha's delegation shim;
    #             poly1305 stays on the generic pointers per the re-gate)
    #   0x6000  - ARMV8_SVE|ARMV9_SVE2: the re-gated SVE/SVE2 bits, which the
    #             armcap advertisement never sets (the dispatchers must
    #             ignore them)
    #   0x20000 - ARMV9_SVE2_POLY1305: the re-gated poly1305 SVE2 bit (ditto)
    for ac in 0x0 0x1 0x6000 0x20000
    do
        for recipe in test/recipes/30-test_evp_data/evpciph_chacha.txt \
                      test/recipes/30-test_evp_data/evpmac_poly1305.txt
        do
            if ! OPENSSL_armcap=$ac util/shlib_wrap.sh test/evp_test \
                     -config test/default-and-legacy.cnf "$recipe" \
                     > evp_gate.log 2>&1 \
                 || ! grep -q "tests with 0 errors" evp_gate.log
            then
                echo "EVP GATE FAILED: OPENSSL_armcap=$ac $recipe" >&2
                cat evp_gate.log >&2
                exit 1
            fi
            echo "evp gate OK: OPENSSL_armcap=$ac $(basename "$recipe"): " \
                 "$(grep 'Completed' evp_gate.log)"
        done
    done
    rm -f evp_gate.log
fi
