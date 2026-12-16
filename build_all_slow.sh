#!/bin/sh
#
# Copyright (c) 2024-2026 Epic Games, Inc. All Rights Reserved.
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

test ! -d projects/pizfix

./build_ffi.sh
./build_pkgconf.sh
./build_dash.sh
./build_wg14_signals.sh
./build_libuev.sh
./build_icu.sh
./build_zlib.sh
./build_bzip2.sh
./build_bzip3.sh
./build_xz.sh
./build_zstd.sh
./build_lz4.sh
./build_xxhash.sh
./build_blake3.sh
./build_brotli.sh
./build_expat.sh
./build_pcre.sh      # Hilariously, pcre + pcre2 would like to depend on libedit, but libedit depends
./build_pcre2.sh     # on ncurses, and ncurses depends on pcre2. Luckily, only pcretest wants libedit.
./build_jpeg-turbo.sh
./build_tiff.sh
./build_libpng.sh
./build_libwebp.sh
./build_tiff.sh      # Rebuild tiff due to circular dep with libwebp.
./build_openjpeg.sh
./build_ncurses.sh
./build_libedit.sh
./build_zunsafe_openssl4.sh

# The zunsafe openssl 4 build runs here because it installs pizfix's
# libcrypto.so.4/libssl.so.4 for the rest of the corpus. The sarcastic openssl
# builds are omitted from the default corpus because their test suites only
# pass on glibc, and are run by build_glibc_extras.sh instead (see
# build_sarcastic_openssl3.sh).
# ./build_sarcastic_openssl3.sh

./build_nghttp2.sh
./build_curl.sh
# projeny links -lcurl -lblake3, so it must come after build_blake3.sh and
# build_curl.sh (both of which are above).
./build_projeny.sh
./build_openssh.sh
./build_mg.sh
./build_tcl.sh
./build_sqlite.sh
./build_cpython.sh
./build_zsh.sh
./build_lua.sh
./build_ocaml.sh

./build_simdutf.sh
./build_quickjs.sh
./build_ffmpeg.sh

# Disable these because:
# - We only need them for test coverage.
# - They haven't ever caught a regression.
# - To run the tests these builds have to download things from the intertubes, and I've seen the
#   downloads fail flakily, causing the whole build to fail.
# - They take forever to build.
#./build_simdjson.sh
#./build_ada.sh

./build_toybox.sh
./build_libevent.sh
./build_tmux.sh
./build_libuv.sh
./build_lute.sh
./build_libarchive.sh
./build_cmake.sh
./build_coreutils.sh
./build_bash.sh
./build_binutils.sh
./build_libxml2.sh
./build_perl.sh
./build_git.sh
./build_m4.sh
./build_emacs.sh
./build_vim.sh
./build_yaml.sh
./build_ruby.sh
./build_bison.sh
./build_benchmarks.sh

# There are some silly issues regarding page size in JSC on ARM64 right now.
if test $ARCH = x86_64
then
    ./build_jsconly.sh
fi

test ! -d projects/pizfix
