#!/bin/sh
#
# Copyright (c) 2026 Michael Bacarella. All Rights Reserved.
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
# THIS SOFTWARE IS PROVIDED BY MICHAEL BACARELLA ``AS IS'' AND ANY
# EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
# PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL MICHAEL BACARELLA OR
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

# OCaml is one tree configured with native code, built with Fil-C: its
# bytecode ocamlopt runs on the Fil-C ocamlrun and emits LLVM IR (ocamlopt
# -llvm). `make world` builds no .opt tools, so `make install` installs the
# bytecode side only, and llvm/Makefile installs the native side: the runtime
# for native code, the stdlib and other libraries compiled with -llvm, and an
# ocamlopt script that passes -llvm. Its opt targets then compile the
# compiler itself with -llvm: the compiler libraries (compiler-libs/*.cmxa,
# which ppxlib and other packages link) and the .opt tools (which ocamlbuild
# and other build tools run when native code is available).

FILCBIN=$PWD/build/bin
PIZFIX=$PWD/pizfix

cd projects
rm -rf ocaml/extracted-source
../filc/projeny extract ocaml.projeny ocaml/extracted-source
cd ocaml/extracted-source
./configure CC=$FILCBIN/clang CXX=$FILCBIN/clang++ \
    CPPFLAGS=-DCAML_FILC COMPILER_BYTECODE_CPPFLAGS=-DCAML_FILC \
    COMPILER_BYTECODE_CFLAGS=-fexceptions COMPILER_NATIVE_CFLAGS=-fexceptions \
    --without-zstd --prefix=$PIZFIX
$MAKE -j $NCPU world
$MAKE -j $NCPU ocamlopt
$MAKE install NATIVE_COMPILER=false
# One llvm/Makefile target at a time: the other libraries are compiled
# against the stdlib's .cmx files.
for target in build stdlib otherlibs test install opt install-opt
do
    $MAKE -C llvm -j $NCPU FILC=$FILCBIN P2=$PWD HOST=$PWD $target
done
cd ..
rm -rf extracted-source
