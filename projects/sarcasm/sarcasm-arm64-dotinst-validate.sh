#!/bin/sh
#
# Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in source code must retain the copyright notice above,
#    this list of conditions, and the disclaimer below.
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
#
# sarcasm-arm64-dotinst-validate.sh -- the arm64 `.inst` decoder's
# cross-validation battery and fuzz harness, as a committed tool.
#
# The arm64_dotinst.luau tables (the NEON `.inst` classes and the SVE groups)
# were derived mechanically from the Arm A64 ISA reference
# (armisa/ISA_A64_xml_A_profile-2026-06): the per-iclass fixed-bit patterns,
# ENUMERATED over the non-register variable fields and filtered to the words
# GNU as/objdump actually decode. This tool re-runs that cross-validation any
# time the tables change:
#
#   1. BATTERY: every accepted word, instantiated over several register-field
#      combinations, must assemble AND disassemble in BOTH binutils builds
#      (the system 2.42 and the pizfix 2.47) -- a table entry gas rejects is an
#      ISA-reference hole the enumeration failed to filter (hard error).
#   2. COVERAGE: every `.inst` word in the openssl arm64 assembly the sarcasm
#      build actually compiles (the crypto NEON/SVE files, when
#      projects/sarcastic-openssl4 is checked out) must be accepted by the
#      decoder (hard error otherwise).
#   3. FUZZ: N random words (default 200000) sampled from the SIMD/FP
#      data-processing space and the SVE encoding space. Soundness: every word
#      the decoder accepts must decode in both binutils (hard error). Holes:
#      a word that gas decodes (both versions, agreeing) to one of the SVE
#      groups' mnemonics with the group's operand shape but that the decoder
#      rejects is a TABLE HOLE -- reported (and, with -k, fatal).
#
# Usage: sarcasm-arm64-dotinst-validate.sh [-f fuzz-words] [-k] [workdir]
#   -f N   fuzz-word count (default 200000)
#   -k     treat reported holes as failures
#   The pizfix binutils 2.47 is used when pizfix/bin/as exists (relative to the
#   sarcasm checkout's parent); override with DOTINST_AS_247 / DOTINST_OD_247.

set -e

here=$(cd "$(dirname "$0")" && pwd)
workdir=${here%/projects/sarcasm}
workdir=${workdir:-../..}
[ -d "$workdir" ] || workdir=../..

FUZZ=200000
HOLES_FATAL=0
while getopts "f:k" opt; do
	case $opt in
		f) FUZZ=$OPTARG ;;
		k) HOLES_FATAL=1 ;;
		*) echo "usage: $0 [-f fuzz-words] [-k]" >&2; exit 2 ;;
	esac
done
shift $((OPTIND - 1))
[ $# -le 1 ] || { echo "usage: $0 [-f fuzz-words] [-k] [workdir]" >&2; exit 2; }
[ $# = 1 ] && workdir=$1

LUTE=""
for c in "$workdir/pizfix/bin/lute" "$(command -v lute || true)"; do
	[ -n "$c" ] && [ -x "$c" ] && LUTE=$c && break
done
[ -n "$LUTE" ] || { echo "sarcasm-arm64-dotinst-validate: no lute found" >&2; exit 1; }

AS247=${DOTINST_AS_247:-$workdir/pizfix/bin/as}
OD247=${DOTINST_OD_247:-$workdir/pizfix/bin/objdump}
if [ ! -x "$AS247" ]; then AS247=""; OD247=""; fi

TMP=$(mktemp -d /tmp/dotinstval.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

cd "$here"
"$LUTE" dumpdotinst.luau > "$TMP/tables.json"

python3 "$here/sarcasm-arm64-dotinst-validate.py" \
	--tables "$TMP/tables.json" \
	--workdir "$workdir" \
	--fuzz "$FUZZ" \
	--as247 "$AS247" --od247 "$OD247" \
	--tmp "$TMP" \
	${HOLES_FATAL:+--holes-fatal}
