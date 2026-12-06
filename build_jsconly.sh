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

# This builds the JSCOnly port of WebKit's JavaScriptCore with Fil-C, in the
# style of projects/webkitgtk-2.44.3/do_jsc_cmake_yolo.sh, and installs the jsc
# shell into pizfix/bin.

. libpas/common.sh

set -e
set -x

cd projects/webkitgtk-2.44.3
rm -rf build
mkdir -p build
cd build

# The Fil-C JIT gate (cmake reads LDFLAGS only at configure).
CC="$PWD/../../../build/bin/clang" CXX="$PWD/../../../build/bin/clang++" \
    ICU_ROOT="$PWD/../../../pizfix" \
    LDFLAGS="-enable-filc-jit" \
    cmake .. -DPORT=JSCOnly -DCMAKE_BUILD_TYPE=RelWithDebInfo -G Ninja \
    -DENABLE_JIT=OFF -DENABLE_C_LOOP=ON -DENABLE_SAMPLING_PROFILER=OFF \
    -DENABLE_WEBASSEMBLY=OFF -DUSE_SYSTEM_MALLOC=ON \
    -DENABLE_STATIC_JSC=ON

ninja -j $NCPU jsc

test -x bin/jsc
JSCOUT=`./bin/jsc -e 'print(1+1)'`
test "x$JSCOUT" = "x2"

cp bin/jsc ../../../pizfix/bin/jsc

set +x
echo "SUCCESS"
echo "Now try: pizfix/bin/jsc benchmarkData/richards.js"
