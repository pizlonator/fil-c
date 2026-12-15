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

#

# Sandbox unit tests for the post-quantum (ML-DSA) host key helpers in

# optfil/setup.sh.

#

# WHAT THIS TESTS

#

# The helper block between the "# --- Post-quantum host key helpers" and

# "# --- End post-quantum host key helpers" marker comments in

# optfil/setup.sh is extracted and sourced AT RUNTIME, so these tests

# always exercise the real code and cannot drift from it. Covered:

#

#   - hka_value_enables: the plain/"+"/"-"/"^" HostKeyAlgorithms list

#     forms, read as OpenSSH pattern lists: '*'/'?' glob patterns match

#     and '!'-prefixed tokens veto; tokens like '*' are never pathname-

#     expanded (the old implementation let them expand against the

#     working directory, making "HostKeyAlgorithms *" report

#     "excluding"); '^' behaves like '+' for enablement purposes - it

#     places the listed patterns at the HEAD of the default list

#     (kex_assemble_names' head-of-default case), so the default is

#     preserved and both ML-DSA algorithms stay enabled (empirically,

#     "HostKeyAlgorithms ^ssh-mldsa87-p384" with all five keys loaded

#     leaves sshd offering ssh-mldsa87-p384 at the head AND

#     ssh-mldsa44-ed25519 from the default part). This pattern-list

#     reading is a deliberately lenient approximation of the real

#     grammar: for values real sshd rejects outright (mid-list '+'/'-'

#     tokens in a plain list, '!' inside plain/'+'/'^' lists) the

#     function still answers while real sshd fatals (exit 255) - see

#     the round-2 pins note below; the installer's final "sshd -t" gate

#     is the authority on whether a configuration loads.

#   - pq_scan_file/detect_sshd_config_pq: directive parsing (Keyword=value

#     spelling, whitespace, comments, one level of Include), managed-block

#     recognition, and Match/Include semantics matching real sshd's

#     load-time parse:

#       * a criteria-Match block containing HostKey or HostKeyAlgorithms

#         makes sshd REFUSE to load the configuration at startup (both

#         keywords are SSHCFG_GLOBAL: fatal "Directive 'HostKey' is not

#         allowed within a Match block", exit 255) - such lines are

#         excluded from every global detection AND flag the whole

#         configuration invalid via PQ_MATCH_GLOBAL_KEYWORDS, with the

#         first offender's file, line, and keyword recorded in

#         PQ_MGK_FILE/PQ_MGK_LINE/PQ_MGK_KEYWORD;

#       * "Match all" (the criterion "all", case-insensitive, alone)

#         closes conditional scope - it is the canonical idiom for

#         ending a Match section;

#       * includes are parsed with their own Match state, following

#         servconf.c's "Don't let included files clobber the containing

#         file's Match state" (oactive) save/restore: the included

#         contents inherit the enclosing scope at the Include point, any

#         Match-scope changes inside the include are local to it, and

#         after the include the outer file continues with exactly the

#         scope it had before it - Match state never leaks in or out; and

#       * a scan entered inside Match scope (an Include reached from a

#         Match block) never leaves it: servconf.c parses such an include

#         with SSHCFG_NEVERMATCH, so even "Match all" inside it cannot

#         restore global scope (empirically, "Match all" followed by

#         HostKey inside a Match-scoped include is fatal, not global);

#     plus the globbing discipline: directive arguments are never

#     pathname-expanded (globbing is disabled for the main line

#     tokenization and re-enabled only around the Include pattern

#     iteration, where Include globs are load-bearing).

#   - compute_pq_status: which ML-DSA keys are present, loaded by sshd,

#     and offered by default, derived from the detection state.

#   - Re-run idempotency: once a managed block names the ML-DSA keys, a

#     re-detection still sees them named, so the installer's Case 1

#     (explicit HostKey lines hiding the ML-DSA keys) does not re-prompt.

#   - Scenario R pins conventions that live outside the helper block by

#     inspecting the same setup.sh the helpers were loaded from: the

#     post-quantum sshd_config edit prompt requires typing YES in caps,

#     the Case 2 missing-key note precedes the Match/HostKeyAlgorithms

#     notes, and the dead-state cleanup (PQ_MANAGED_HK_PATHS removed,

#     PQ_MANAGED_BLOCK_PRESENT surfaced in the status report).

#   - Scenario V pins the round-2 review decisions: the Case 2 branch

#     order reports an unloaded (but present) ML-DSA-87 key before any

#     "something must be excluding it" Match/HostKeyAlgorithms note, and

#     the loaded-key branch suggests no no-op HostKeyAlgorithms edit; the

#     Case 1 accepted path hints at restarting sshd when no sshd unit is

#     active; and the final summary keeps the unknown caveat only for the

#     genuinely unknowable case (missing/unreadable sshd_config).

#

# HOW TO RUN

#

# From the repository root:    sh optfil/test-pq-helpers.sh

#                              bash optfil/test-pq-helpers.sh

# From the optfil directory:   sh test-pq-helpers.sh

# With an explicit setup.sh:   sh test-pq-helpers.sh /path/to/setup.sh

#

# Runs as any user (root is not needed). Nothing outside a mktemp -d

# temporary directory is touched: the key paths are overridden to sandbox

# files via the environment and the config to scan is passed as the

# optional argument of detect_sshd_config_pq, so /etc/ssh is never read

# or modified. The sandbox is removed on exit.

set -u

# Locate optfil/setup.sh: an explicit first argument wins; otherwise look

# relative to this script (which normally lives in the repo's optfil/

# directory).

if [ $# -ge 1 ]; then
    SETUP_SH=$1
else
    TEST_DIR=$(cd "$(dirname "$0")" && pwd)
    SETUP_SH=""
    for setup_candidate in \
        "$TEST_DIR/setup.sh" \
        "$TEST_DIR/../optfil/setup.sh" \
        "$TEST_DIR/../../optfil/setup.sh"; do
        if [ -f "$setup_candidate" ]; then
            SETUP_SH=$setup_candidate
            break
        fi
    done
    if [ -z "$SETUP_SH" ]; then
        echo "ERROR: could not locate optfil/setup.sh relative to $0." >&2
        echo "Pass the path to setup.sh as the first argument, e.g.:" >&2
        echo "  $0 /path/to/fil-c/optfil/setup.sh" >&2
        exit 1
    fi
fi

SB=$(mktemp -d "${TMPDIR:-/tmp}/pq-helpers-test.XXXXXX") || exit 1
trap 'rm -rf "$SB"' EXIT
trap 'rm -rf "$SB"' HUP INT TERM
mkdir -p "$SB/conf.d" "$SB/empty.d"

# Sandbox key paths (override the setup.sh defaults via the environment).

export PQ_MLDSA44_KEY="$SB/mldsa44_key"
export PQ_MLDSA44_PUB="$SB/mldsa44_key.pub"
export PQ_MLDSA87_KEY="$SB/mldsa87_key"
export PQ_MLDSA87_PUB="$SB/mldsa87_key.pub"
: > "$PQ_MLDSA44_KEY"; : > "$PQ_MLDSA44_PUB"
: > "$PQ_MLDSA87_KEY"; : > "$PQ_MLDSA87_PUB"

# Extract the helper block from setup.sh. The extraction is guarded below:

# if the block does not contain all of the helper functions, the tests

# abort instead of silently testing a truncated copy.

sed -n '/^# --- Post-quantum host key helpers/,/^# --- End post-quantum host key helpers/p' \
    "$SETUP_SH" > "$SB/helpers.sh" || exit 1

PASSES=0
FAILS=0

# The extraction is guarded: if the block does not contain all of the helper
# functions, the tests abort instead of silently testing a truncated copy.
for helper_fn in hka_value_enables hka_value_suspicious pq_print_hka_suggestion \
                 pq_scan_file detect_sshd_config_pq compute_pq_status \
                 append_filc_managed_block; do
    if grep -q "^$helper_fn()" "$SB/helpers.sh"; then
        PASSES=$((PASSES + 1))
    else
        FAILS=$((FAILS + 1))
        echo "FAIL: helper block extracted from $SETUP_SH is missing $helper_fn()"
    fi
done

expect() {
    desc=$1; expected=$2; actual=$3
    if [ "$expected" = "$actual" ]; then
        PASSES=$((PASSES + 1))
    else
        FAILS=$((FAILS + 1))
        echo "FAIL: $desc: expected [$expected] got [$actual]"
    fi
}

expect_contains() {
    desc=$1; haystack=$2; needle=$3
    case "$haystack" in
        *"$needle"*) PASSES=$((PASSES + 1)) ;;
        *) FAILS=$((FAILS + 1)); echo "FAIL: $desc: [$needle] not in [$haystack]" ;;
    esac
}

expect_not_contains() {
    desc=$1; haystack=$2; needle=$3
    case "$haystack" in
        *"$needle"*) FAILS=$((FAILS + 1)); echo "FAIL: $desc: [$needle] unexpectedly in [$haystack]" ;;
        *) PASSES=$((PASSES + 1)) ;;
    esac
}

check_status() {
    desc=$1
    expect "$desc: CFG_FOUND" "$2" "$PQ_CFG_FOUND"
    expect "$desc: HAS_HKA" "$3" "$PQ_HAS_HKA"
    expect "$desc: HAS_MATCH" "$4" "$PQ_HAS_MATCH"
    expect "$desc: 44_LOADED" "$5" "$PQ44_LOADED"
    expect "$desc: 87_LOADED" "$6" "$PQ87_LOADED"
    expect "$desc: 44_OFFERED" "$7" "$PQ44_OFFERED"
    expect "$desc: 87_OFFERED" "$8" "$PQ87_OFFERED"
    # Optional ninth argument: the expected PQ_MATCH_GLOBAL_KEYWORDS
    # invalid-configuration flag (false unless a scenario asserts it).
    if [ $# -ge 9 ]; then
        expect "$desc: MATCH_GLOBAL_KEYWORDS" "$9" "$PQ_MATCH_GLOBAL_KEYWORDS"
    fi
}

. "$SB/helpers.sh"

# --- hka_value_enables unit checks -------------------------------------------

if hka_value_enables "ssh-ed25519" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: plain list without mldsa44 must not enable it"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "ssh-mldsa44-ed25519,ssh-ed25519" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: plain list with mldsa44 must enable it"; fi
if hka_value_enables "+ssh-mldsa87-p384" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: +ssh-mldsa87-p384 must enable mldsa87"; fi
if hka_value_enables "+ssh-mldsa87-p384" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: +ssh-mldsa87-p384 must keep default mldsa44"; fi
if hka_value_enables "ssh-mldsa44-ed25519" ssh-mldsa87-p384; then
    FAILS=$((FAILS + 1)); echo "FAIL: plain list without mldsa87 must not enable it"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "-ssh-mldsa44-ed25519" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: -ssh-mldsa44-ed25519 must disable mldsa44"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "-ssh-rsa" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: -ssh-rsa must keep default mldsa44"; fi
if hka_value_enables "-ssh-mldsa87-p384" ssh-mldsa87-p384; then
    FAILS=$((FAILS + 1)); echo "FAIL: -ssh-mldsa87-p384 must not enable mldsa87"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "ssh-mldsa44-ed25519-cert,ssh-ed25519" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: cert variant must not count as plain mldsa44"
else PASSES=$((PASSES + 1)); fi

# Round-2 pins: a HostKeyAlgorithms value is read as an OpenSSH pattern
# list, so '*' and '?' glob-match and '!'-prefixed tokens veto; the token
# split must not pathname-expand a token like '*' against the working
# directory (the old implementation did, making "HostKeyAlgorithms *"
# report "excluding").
#
# CAVEAT (round-4): the two scenario values below are pinned per the
# SCANNER's deliberately lenient reading, NOT per real-sshd behavior.
# Real sshd FATALS on both (exit 255, verified against
# /opt/fil/sbin/sshd): "*,-ssh-mldsa87-p384" is rejected outright with
# "Bad key types '*,-ssh-mldsa87-p384'" (a plain list is validated by
# sshkey_names_valid2 and a mid-list '-'/'+' token is not a key name),
# and "*,!ssh-mldsa87-p384" is rejected with
# "assemble_algorithms: hostkeyalgorithms: invalid argument" ('!' is
# only accepted inside a leading-'-' removal list). The assertions are
# kept because the leniency is deliberate - hka_value_enables never
# rejects configuration text - and any such value fails the installer's
# final "sshd -t" gate with the real error; see the hka_value_enables
# header comment in setup.sh for the full grammar.

if hka_value_enables "*" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '*' must enable mldsa44 (pattern match, no pathname expansion)"; fi
if hka_value_enables "*" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '*' must enable mldsa87"; fi
if hka_value_enables "*,-ssh-mldsa87-p384" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: plain list with '*' must enable mldsa87 (scanner leniency: mid-list '-' read as a dead pattern; real sshd fatals)"; fi
if hka_value_enables "*,-ssh-mldsa87-p384" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: plain list with '*' must enable mldsa44"; fi
if hka_value_enables "*,!ssh-mldsa87-p384" ssh-mldsa87-p384; then
    FAILS=$((FAILS + 1)); echo "FAIL: '!'-negated token must veto mldsa87"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "*,!ssh-mldsa87-p384" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '*,!mldsa87' must still enable mldsa44"; fi
if hka_value_enables "!*" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: '!*' must veto mldsa44 (all-negation list enables nothing)"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "!ssh-mldsa44*" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: '!ssh-mldsa44*' must veto mldsa44"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "ssh-mldsa87-p38?" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '?' pattern must match mldsa87"; fi
if hka_value_enables "+*" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '+*' must enable mldsa44"; fi
if hka_value_enables "-*" ssh-mldsa44-ed25519; then
    FAILS=$((FAILS + 1)); echo "FAIL: '-*' must remove mldsa44"
else PASSES=$((PASSES + 1)); fi
if hka_value_enables "-*,!ssh-mldsa87-p384" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: removal-list veto must keep default mldsa87"; fi
if hka_value_enables "-rsa-sha2-512" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: removal list must only remove what it matches (mldsa44 stays)"; fi

# Round-3 pins: the '^' list form. servconf.c accepts '^' for
# HostKeyAlgorithms and kex_assemble_names places the listed patterns at
# the HEAD of the DEFAULT list (kex_names_cat(list + 1, def)), so the
# default list is otherwise preserved: "^ssh-mldsa87-p384" enables BOTH
# ML-DSA algorithms (the listed one by pattern match, mldsa44 because the
# default survives). Enablement-wise '^' is treated exactly like '+'
# here, so the add verdict applies: enabled iff in-default OR
# pattern-matches, with '!'-vetoes still applying to the pattern part.
# (Note: real sshd validates the list with sshkey_names_valid2 first, so
# a '^' list whose patterns match no key type at all - "^ssh-foo" - is
# rejected outright with "Bad key types '^ssh-foo'" (exit 255, verified
# against /opt/fil/sbin/sshd); these pins exercise the enablement model
# for configurations that do load. The same real-sshd divergence applies
# to the '!' pins above and to the "^*,!ssh-mldsa87-p384" pins below: a
# '!' token inside a plain/'+'/'^' value passes servconf.c's parse-time
# wildcard check but is rejected by kex_assemble_names
# ("assemble_algorithms: hostkeyalgorithms: invalid argument", exit
# 255) - only the leading-'-' removal form accepts '!'. Both divergences
# are deliberate scanner leniency: hka_value_enables answers for values
# real sshd fatals on, and the installer's final "sshd -t" gate is the
# authority on whether a configuration actually loads.)

if hka_value_enables "^ssh-mldsa87-p384" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: ^ssh-mldsa87-p384 must enable mldsa87 (head of default)"; fi
if hka_value_enables "^ssh-mldsa87-p384" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: ^ssh-mldsa87-p384 must keep default mldsa44 (default preserved)"; fi
if hka_value_enables "^ssh-mldsa87-p38?" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '^' list patterns must glob-match"; fi
if hka_value_enables "^ssh-foo" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: ^ssh-foo must leave the default intact (mldsa44 stays)"; fi
if hka_value_enables "^ssh-foo" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: ^ssh-foo must leave the default intact (mldsa87 stays)"; fi
if hka_value_enables "^ssh-mldsa87-p384-cert" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '^' cert-variant pattern must not disable default mldsa87"; fi
if hka_value_enables "^*,!ssh-mldsa87-p384" ssh-mldsa87-p384; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '^' veto only affects the pattern part; default mldsa87 stays"; fi
if hka_value_enables "^*,!ssh-mldsa87-p384" ssh-mldsa44-ed25519; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '^' veto must not disable default mldsa44"; fi

# --- hka_value_suspicious unit checks (round-4): flags the values real
# sshd rejects (a '!' token outside the removal form; a non-initial
# '+'/'-' token) and clears the values real sshd accepts (the removal
# form, plain/'+'/'^' lists of key names and '!'-free patterns). This is
# the reporting-side counterpart of the deliberate leniency documented
# above: the verdicts do not change, but the Case-2 branch appends a
# caveat when the effective value is in a grammar sshd fatals on. ------

if hka_value_suspicious "*,-ssh-mldsa87-p384"; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: mid-list '-' token must be flagged suspicious"; fi
if hka_value_suspicious "*,!ssh-mldsa87-p384"; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '!' veto in a plain list must be flagged suspicious"; fi
if hka_value_suspicious "ssh-ed25519,+ssh-mldsa87-p384"; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: mid-list '+' token must be flagged suspicious"; fi
if hka_value_suspicious "^*,!ssh-mldsa87-p384"; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '!' veto in a '^' list must be flagged suspicious"; fi
if hka_value_suspicious "!*"; then
    PASSES=$((PASSES + 1))
else FAILS=$((FAILS + 1)); echo "FAIL: '!*' plain value must be flagged suspicious"; fi
if hka_value_suspicious "-*,!ssh-mldsa87-p384"; then
    FAILS=$((FAILS + 1)); echo "FAIL: removal list with '!' is real grammar, not suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "-ssh-mldsa44-ed25519"; then
    FAILS=$((FAILS + 1)); echo "FAIL: removal form must never be suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "ssh-ed25519"; then
    FAILS=$((FAILS + 1)); echo "FAIL: plain key-name list must not be suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "ssh-mldsa87-p38?"; then
    FAILS=$((FAILS + 1)); echo "FAIL: '!'-free plain wildcard pattern must not be suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "+ssh-mldsa87-p384"; then
    FAILS=$((FAILS + 1)); echo "FAIL: '+' form with plain names must not be suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "^ssh-mldsa87-p384"; then
    FAILS=$((FAILS + 1)); echo "FAIL: '^' form with plain names must not be suspicious"
else PASSES=$((PASSES + 1)); fi
if hka_value_suspicious "*"; then
    FAILS=$((FAILS + 1)); echo "FAIL: plain '*' must not be suspicious"
else PASSES=$((PASSES + 1)); fi

# Static text pins (round-4): the shipped comment must state the real
# grammar and mark the leniency verdicts as deliberate, and the Case-2
# report must carry the suspicious-value caveat. -----------------------

expect "R4: setup.sh hka comment cites the real grammar validator" "1" \
    "$(grep -cF 'parse_pubkey_algos validates with sshkey_names_valid2' "$SETUP_SH")"
expect "R4: setup.sh hka comment marks the leniency verdicts deliberate" "1" \
    "$(grep -cF 'DELIBERATE LENIENCY' "$SETUP_SH")"
expect "R4: setup.sh hka comment quotes the real '!' fatal" "2" \
    "$(grep -cF 'assemble_algorithms:' "$SETUP_SH")"
expect "R4: setup.sh documents the real mid-list fatal" "2" \
    "$(grep -cF 'Bad key types' "$SETUP_SH")"
expect "R4: setup.sh Case-2 branch carries the suspicious-value caveat" "1" \
    "$(grep -cF 'CAVEAT: that value is written in a grammar real sshd rejects' "$SETUP_SH")"

# --- Scenario A: stock-like config (commented directives, Include of an
# empty directory glob) --------------------------------------------------------

cat > "$SB/a.conf" <<'EOF'
# stock-like config
Include /NONEXISTENT-SANDBOX-PREFIX/*.conf

#Port 22
#HostKey /etc/ssh/ssh_host_rsa_key
#HostKeyAlgorithms ssh-ed25519
#Match User anoncvs
KbdInteractiveAuthentication no
EOF

detect_sshd_config_pq "$SB/a.conf"
compute_pq_status
check_status "A stock-like" true false false yes yes yes yes
expect "A: no user HostKey paths" "" "$(echo $PQ_USER_HK_PATHS)"
expect "A: managed block absent" false "$PQ_MANAGED_BLOCK_PRESENT"

# --- Scenario B: explicit HostKey lines omit the ML-DSA paths; an included
# file carries HostKeyAlgorithms ----------------------------------------------

cat > "$SB/b.conf" <<EOF
Include $SB/conf.d/*.conf

HostKey $SB/rsa_key
HostKey $SB/ed25519_key
EOF
cat > "$SB/conf.d/10-hka.conf" <<'EOF'
HostKeyAlgorithms +ssh-mldsa87-p384
EOF

detect_sshd_config_pq "$SB/b.conf"
compute_pq_status
check_status "B explicit HostKey + include HKA" true true false no no no no
expect_contains "B: rsa path in user paths" "$PQ_USER_HK_PATHS" "$SB/rsa_key"
expect_contains "B: ed25519 path in user paths" "$PQ_USER_HK_PATHS" "$SB/ed25519_key"
expect "B: HKA first file is the include" "$SB/conf.d/10-hka.conf" "$PQ_HKA_FIRST_FILE"
expect "B: HKA first line is 1" "1" "$PQ_HKA_FIRST_LINE"
expect "B: HKA first value" "+ssh-mldsa87-p384" "$PQ_HKA_FIRST_VALUE"
# Case-1 trigger condition: user HostKey lines exist but ML-DSA paths not named.
case "$PQ_ALL_HK_PATHS" in *" $PQ_MLDSA44_KEY"*) pq44_named=true ;; *) pq44_named=false ;; esac
expect "B: mldsa44 not named by HostKey lines" false "$pq44_named"

# --- Scenario C: explicit HostKey lines naming all keys (incl. ML-DSA) -------

cat > "$SB/c.conf" <<EOF
HostKey $SB/rsa_key
HostKey $SB/ed25519_key
HostKey $PQ_MLDSA44_KEY
HostKey $PQ_MLDSA87_KEY
EOF

detect_sshd_config_pq "$SB/c.conf"
compute_pq_status
check_status "C explicit HostKey incl mldsa" true false false yes yes yes yes

# --- Scenario D: plain HostKeyAlgorithms list lacking mldsa44 -----------------

cat > "$SB/d.conf" <<'EOF'
HostKeyAlgorithms ssh-ed25519,rsa-sha2-512
EOF

detect_sshd_config_pq "$SB/d.conf"
compute_pq_status
check_status "D plain HKA list" true true false yes yes no no
expect "D: HKA first value" "ssh-ed25519,rsa-sha2-512" "$PQ_HKA_FIRST_VALUE"

# --- Scenario E: removal list -------------------------------------------------

cat > "$SB/e.conf" <<'EOF'
HostKeyAlgorithms -ssh-mldsa44-ed25519
EOF

detect_sshd_config_pq "$SB/e.conf"
compute_pq_status
check_status "E removal list" true true false yes yes no yes

# --- Scenario F: Match block ---------------------------------------------------

cat > "$SB/f.conf" <<'EOF'
Match User anoncvs
    X11Forwarding no
EOF

detect_sshd_config_pq "$SB/f.conf"
compute_pq_status
check_status "F match block" true false true yes yes yes yes

# --- Scenario G: Keyword=value spelling ----------------------------------------

cat > "$SB/g.conf" <<EOF
HostKey=$SB/rsa_key
HostKeyAlgorithms=+ssh-mldsa87-p384
EOF

detect_sshd_config_pq "$SB/g.conf"
compute_pq_status
check_status "G Keyword=value" true true false no no no no
expect_contains "G: value path parsed" "$PQ_USER_HK_PATHS" "$SB/rsa_key"
expect "G: HKA first value" "+ssh-mldsa87-p384" "$PQ_HKA_FIRST_VALUE"

# --- Scenario H: pre-existing managed blocks. This is also the shape of the
# file after the installer's Case 1 accepted an append (user HostKey lines +
# a managed block naming the ML-DSA keys), so the named checks at the bottom
# prove re-run idempotency: a re-run sees the ML-DSA keys named, so Case 1
# does not fire again (no second managed block, no re-prompt). ---------------

cat > "$SB/h.conf" <<EOF
HostKey $SB/rsa_key

# BEGIN FIL-C OPTFIL MANAGED BLOCK - added by optfil setup.sh 2026-01-01 00:00:00
HostKey $PQ_MLDSA44_KEY
HostKey $PQ_MLDSA87_KEY
# END FIL-C OPTFIL MANAGED BLOCK

# BEGIN FIL-C OPTFIL MANAGED BLOCK - added by optfil setup.sh 2026-01-01 00:01:00
HostKeyAlgorithms +ssh-mldsa87-p384
# END FIL-C OPTFIL MANAGED BLOCK
EOF

detect_sshd_config_pq "$SB/h.conf"
compute_pq_status
check_status "H managed blocks present" true false false yes yes yes yes
expect "H: managed block seen" true "$PQ_MANAGED_BLOCK_PRESENT"
expect_contains "H: ALL HK paths have mldsa44 (managed)" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA44_KEY"
expect_contains "H: ALL HK paths have mldsa87 (managed)" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA87_KEY"
expect_contains "H: user HK paths have rsa" "$PQ_USER_HK_PATHS" "$SB/rsa_key"
expect_not_contains "H: user HK paths lack mldsa44" "$PQ_USER_HK_PATHS" "$PQ_MLDSA44_KEY"
expect "H: managed HKA value" "+ssh-mldsa87-p384" "$PQ_MANAGED_HKA_VALUE"
case "$PQ_ALL_HK_PATHS" in *" $PQ_MLDSA44_KEY"*) pq44_named=true ;; *) pq44_named=false ;; esac
expect "H: re-run sees mldsa44 named (no Case-1 re-prompt)" true "$pq44_named"
case "$PQ_ALL_HK_PATHS" in *" $PQ_MLDSA87_KEY"*) pq87_named=true ;; *) pq87_named=false ;; esac
expect "H: re-run sees mldsa87 named (no Case-1 re-prompt)" true "$pq87_named"
case "$PQ_USER_HK_PATHS" in ?*) pq_user_hk=true ;; *) pq_user_hk=false ;; esac
expect "H: user HostKey lines still present" true "$pq_user_hk"

# --- Scenario I: detection is idempotent (no accumulation) ---------------------

detect_sshd_config_pq "$SB/h.conf"
detect_sshd_config_pq "$SB/h.conf"
compute_pq_status
check_status "I re-detection idempotent" true false false yes yes yes yes
expect "I: mldsa44 appears once in ALL paths" \
    "1" "$(echo $PQ_ALL_HK_PATHS | tr ' ' '\n' | grep -c "$PQ_MLDSA44_KEY")"

# --- Scenario J: Include glob matches nothing ----------------------------------

cat > "$SB/j.conf" <<EOF
Include $SB/empty.d/*.conf
EOF

detect_sshd_config_pq "$SB/j.conf"
compute_pq_status
check_status "J empty include glob" true false false yes yes yes yes

# --- Scenario K: missing config file -------------------------------------------

detect_sshd_config_pq "$SB/does-not-exist.conf"
expect "K: missing config" false "$PQ_CFG_FOUND"

# --- Scenario L: whitespace and trailing comments ------------------------------

cat > "$SB/l.conf" <<EOF
   HostKey    $SB/rsa_key   # inline comment
	HostKey	$SB/ed25519_key
EOF

detect_sshd_config_pq "$SB/l.conf"
expect_contains "L: indented HostKey with trailing comment" "$PQ_USER_HK_PATHS" "$SB/rsa_key"
expect_contains "L: tab-indented HostKey" "$PQ_USER_HK_PATHS" "$SB/ed25519_key"
expect "L: exactly two user paths" "2" "$(echo $PQ_USER_HK_PATHS | wc -w)"

# --- Scenario M: second Include in main file is still followed -----------------

cat > "$SB/m.conf" <<EOF
Include $SB/conf.d/10-hka.conf
Include $SB/conf.d/20-more.conf
EOF
cat > "$SB/conf.d/20-more.conf" <<'EOF'
Match User backup
EOF

detect_sshd_config_pq "$SB/m.conf"
check_status "M two includes" true true true yes yes yes yes

# --- Scenario N: HostKey and HostKeyAlgorithms lines inside a criteria-
# Match block are NOT "conditional but effective" settings: real sshd
# REFUSES to load the configuration at startup (both keywords are
# SSHCFG_GLOBAL: fatal "Directive 'HostKey' is not allowed within a Match
# block", exit 255). The scanner therefore excludes them from every
# global detection AND flags the whole configuration invalid via
# PQ_MATCH_GLOBAL_KEYWORDS; the keyword is recorded as written. Before
# Match-scope tracking existed, the match-scoped HKA line here would have
# been taken as the effective global option and would have produced a
# false "sshd will not offer the post-quantum keys" report; the round-2
# model misclassified these lines as merely conditional (silently
# effective-nothing), which understated the breakage. --------------------

cat > "$SB/n.conf" <<EOF
Match User anoncvs
    HostKey $SB/n_match_key
    HostKey $PQ_MLDSA44_KEY
    HostKeyAlgorithms ssh-ed25519
EOF

detect_sshd_config_pq "$SB/n.conf"
compute_pq_status
check_status "N match-scoped directives skipped+invalid" true false true yes yes yes yes true
expect "N: match-scoped HostKey not in user paths" "" "$(echo $PQ_USER_HK_PATHS)"
expect "N: match-scoped HostKey not in ALL paths" "" "$(echo $PQ_ALL_HK_PATHS)"
expect "N: match-scoped HKA not collected" "" "$PQ_HKA_FIRST_VALUE"
expect "N: HAS_MATCH still true" true "$PQ_HAS_MATCH"
expect "N: invalid flag set" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "N: first offender file recorded" "$SB/n.conf" "$PQ_MGK_FILE"
expect "N: first offender line recorded" "2" "$PQ_MGK_LINE"
expect "N: first offender keyword as written" "HostKey" "$PQ_MGK_KEYWORD"

# --- Scenario O: global directives before the first Match still count; the
# match-scoped ones after it are excluded AND flag the configuration
# invalid (real sshd refuses to load this file at all). --------------------

cat > "$SB/o.conf" <<EOF
HostKey $SB/o_global_key
HostKeyAlgorithms ssh-ed25519,rsa-sha2-512
Match User anoncvs
    HostKey $SB/o_match_key
    HostKeyAlgorithms +ssh-mldsa87-p384
EOF

detect_sshd_config_pq "$SB/o.conf"
compute_pq_status
check_status "O global before Match wins" true true true no no no no true
expect_contains "O: global HostKey collected" "$PQ_USER_HK_PATHS" "$SB/o_global_key"
expect_not_contains "O: match-scoped HostKey excluded" "$PQ_USER_HK_PATHS" "$SB/o_match_key"
expect "O: HKA first is the global line" "ssh-ed25519,rsa-sha2-512" "$PQ_HKA_FIRST_VALUE"
expect "O: invalid flag set (match-scoped HostKey)" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "O: first offender line is the match-scoped HostKey" "4" "$PQ_MGK_LINE"

# --- Scenario P: an Include reached from inside Match scope: the nested
# scan INHERITS the enclosing scope at the Include point (its contents are
# Match-scoped), and any Match-scope changes inside the include stay local
# to it - the enclosing file continues with exactly the scope it had
# before the Include. Per the corrected (empirically verified) model, the
# match-scoped HostKey lines here - in the include and after it in the
# main file - are not merely dead: real sshd refuses to load this
# configuration at startup (fatal "Directive 'HostKey' is not allowed
# within a Match block", with the error attributed to the included file's
# line), so the whole configuration is flagged invalid. Only the
# managed-block state starts fresh per file, because managed markers are
# an installer convention that only ever appears appended at the end of
# the main file in Match-free configurations. ---------------------------------

cat > "$SB/conf.d/30-global.conf" <<EOF
Match User backup
HostKey $SB/p_inc_key
EOF
cat > "$SB/p.conf" <<EOF
Match User anoncvs
Include $SB/conf.d/30-global.conf
HostKey $SB/p_after_key
EOF

detect_sshd_config_pq "$SB/p.conf"
compute_pq_status
check_status "P include inside Match scope" true false true yes yes yes yes true
expect "P: included HostKey inherits Match scope" "" "$(echo $PQ_USER_HK_PATHS)"
expect "P: included HostKey not in ALL paths" "" "$(echo $PQ_ALL_HK_PATHS)"
expect_not_contains "P: post-include HostKey also match-scoped" "$PQ_USER_HK_PATHS" "$SB/p_after_key"
expect_not_contains "P: post-include HostKey not in ALL paths" "$PQ_ALL_HK_PATHS" "$SB/p_after_key"
expect "P: no Case-1 trigger (no user HostKey paths)" "" "$(echo $PQ_USER_HK_PATHS)"
expect "P: invalid flag set (match-scoped HostKey via include)" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "P: first offender is inside the include" "$SB/conf.d/30-global.conf" "$PQ_MGK_FILE"
expect "P: first offender line in the include" "2" "$PQ_MGK_LINE"

# --- Scenario Q: managed block markers inside Match scope are still
# recognized (provenance reporting), but the directives inside the block are
# Match-scoped: they are excluded from every global detection AND flag the
# configuration invalid, exactly like unmanaged match-scoped directives
# (real sshd rejects the file at startup either way). -------------------------

cat > "$SB/q.conf" <<EOF
Match User svc
# BEGIN FIL-C OPTFIL MANAGED BLOCK - added by optfil setup.sh 2026-01-01 00:00:00
HostKey $PQ_MLDSA44_KEY
HostKeyAlgorithms +ssh-mldsa87-p384
# END FIL-C OPTFIL MANAGED BLOCK
EOF

detect_sshd_config_pq "$SB/q.conf"
compute_pq_status
check_status "Q managed block inside Match" true false true yes yes yes yes true
expect "Q: managed markers still seen" true "$PQ_MANAGED_BLOCK_PRESENT"
expect "Q: match-scoped managed HostKey excluded" "" "$(echo $PQ_ALL_HK_PATHS)"
expect "Q: match-scoped managed HKA excluded" "" "$PQ_MANAGED_HKA_VALUE"
expect "Q: invalid flag set" true "$PQ_MATCH_GLOBAL_KEYWORDS"

# --- Scenario R: static contract checks on setup.sh itself. The prompt
# convention and the Case 2 branch order live in the phase-4 section, which
# is not part of the extracted helper block; these checks pin the review's
# decisions against the same file the helpers above were loaded from. -------

expect "R: helper block begin marker present" "1" \
    "$(grep -c '^# --- Post-quantum host key helpers' "$SETUP_SH")"
expect "R: helper block end marker present" "1" \
    "$(grep -c '^# --- End post-quantum host key helpers' "$SETUP_SH")"

# Issue 5: the post-quantum sshd_config edit prompt must demand YES in all
# caps (anything other than the literal word YES = skip), like the
# extraction and systemd prompts; no [Y/n] prompt may remain.
expect "R: no [Y/n] prompt left in setup.sh" "0" \
    "$(grep -c '\[Y/n\]' "$SETUP_SH")"
expect "R: Case-1 prompt demands YES in caps" "1" \
    "$(grep -c 'Type YES (in all caps) to append the post-quantum HostKey lines' "$SETUP_SH")"
expect "R: pq_response compared to literal YES" "1" \
    "$(grep -cF 'if [ "$pq_response" = "YES" ]' "$SETUP_SH")"

# Issue 3b: in Case 2, the missing-key note (PQ87_PRESENT=false) must be
# checked before the Match and HostKeyAlgorithms notes, so a missing ML-DSA-87
# key is never misreported as "something is excluding ssh-mldsa87-p384".
PQ_CASE2_TEXT=$(sed -n '/^    # Case 2:/,/^    # Case 3:/p' "$SETUP_SH")
expect "R: Case 2 checks PQ87_PRESENT" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -c '\$PQ87_PRESENT" = false')"
expect "R: Case 2 has Match branch" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -c '\$PQ_HAS_MATCH" = true')"
PQ87_CASE2_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n '\$PQ87_PRESENT" = false' | cut -d: -f1)
MATCH_CASE2_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n '\$PQ_HAS_MATCH" = true' | cut -d: -f1)
if [ -n "$PQ87_CASE2_LINE" ] && [ -n "$MATCH_CASE2_LINE" ] \
       && [ "$PQ87_CASE2_LINE" -lt "$MATCH_CASE2_LINE" ]; then
    PASSES=$((PASSES + 1))
else
    FAILS=$((FAILS + 1))
    echo "FAIL: R: Case 2 PQ87_PRESENT check must precede the Match branch"
fi

# Issue 4: PQ_MANAGED_HK_PATHS was written but never read - it must stay
# gone; PQ_MANAGED_BLOCK_PRESENT must be surfaced in the phase-4 report.
expect "R: PQ_MANAGED_HK_PATHS removed" "0" \
    "$(grep -c 'PQ_MANAGED_HK_PATHS' "$SETUP_SH")"
expect "R: PQ_MANAGED_BLOCK_PRESENT surfaced in the report" "1" \
    "$(grep -cF 'if [ "$PQ_MANAGED_BLOCK_PRESENT" = true ]' "$SETUP_SH")"

# Round 3, invalid-configuration reporting. When PQ_MATCH_GLOBAL_KEYWORDS is
# set, sshd will refuse to load the configuration at startup, so:
#   - the phase-4 status block must print the prominent fatal warning,
#   - the final summary must print it too, and
#   - Case 1 must be suppressed entirely (its edit offer and its "sshd will
#     never load the post-quantum host keys" claim are wrong for a config
#     sshd refuses to load; the fatal warning dominates).
expect "R: phase-4 status block prints the fatal warning" "1" \
    "$(grep -c 'FATAL: sshd will refuse to load this configuration at startup: a' "$SETUP_SH")"
expect "R: fatal warning quotes the real sshd message" "3" \
    "$(grep -c "Directive '\$PQ_MGK_KEYWORD' is not" "$SETUP_SH")"
expect "R: fatal warning names the first offender file/line" "2" \
    "$(grep -cF '(first at $PQ_MGK_FILE line' "$SETUP_SH")"
expect "R: summary prints the fatal warning" "1" \
    "$(grep -c 'FATAL: sshd will refuse to load sshd_config at startup: a HostKey' "$SETUP_SH")"
PQ_CASE1_TEXT=$(sed -n '/^    # Case 1: explicit HostKey lines/,/^    # Case 2:/p' "$SETUP_SH")
expect "R: Case 1 gated on the invalid-configuration flag" "1" \
    "$(printf '%s\n' "$PQ_CASE1_TEXT" | grep -cF '[ "$PQ_MATCH_GLOBAL_KEYWORDS" = false ]; then')"

# Round 3, minor 2: Case 1's wording is per-key - it reports which of
# ML-DSA-44 / ML-DSA-87 is named and which is missing, and acts on the
# missing one(s) only (the old "none of them name the post-quantum host
# keys" claim was false when exactly one of the two keys was named).
expect "R: Case 1 both-keys-missing wording kept" "1" \
    "$(grep -c 'none of them name the' "$SETUP_SH")"
expect "R: Case 1 per-key wording for missing mldsa44" "1" \
    "$(grep -c 'but not the ML-DSA-44 + Ed25519 one' "$SETUP_SH")"
expect "R: Case 1 per-key wording for missing mldsa87" "1" \
    "$(grep -c 'but not the ML-DSA-87 + P-384 one' "$SETUP_SH")"
expect "R: Case 1 append keeps the both-keys-missing edit" "1" \
    "$(grep -c 'post-quantum ML-DSA HostKey lines' "$SETUP_SH")"
expect "R: Case 1 append offers the mldsa44-only edit" "1" \
    "$(grep -c 'post-quantum ML-DSA-44 HostKey line' "$SETUP_SH")"
expect "R: Case 1 append offers the mldsa87-only edit" "1" \
    "$(grep -c 'post-quantum ML-DSA-87 HostKey line' "$SETUP_SH")"

# Round 3, Case 2 branch order: the invalid-configuration branch sits after
# the PQ87_PRESENT/PQ87_LOADED checks and before the Match branch (the
# Match case's "something must be excluding it" and the HostKeyAlgorithms
# case's "that line is excluding it" are both wrong for an invalid config),
# and the offered=yes branch is gated on the flag so an invalid
# configuration never gets a plain "no change needed".
PQ_CASE2_TEXT=$(sed -n '/^    # Case 2:/,/^    # Case 3:/p' "$SETUP_SH")
MGK_CASE2_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n 'elif \[ "\$PQ_MATCH_GLOBAL_KEYWORDS" = true \]' | head -1 | cut -d: -f1)
if [ -n "$PQ87_CASE2_LINE" ] && [ -n "$MGK_CASE2_LINE" ] \
       && [ -n "$MATCH_CASE2_LINE" ] \
       && [ "$PQ87_CASE2_LINE" -lt "$MGK_CASE2_LINE" ] \
       && [ "$MGK_CASE2_LINE" -lt "$MATCH_CASE2_LINE" ]; then
    PASSES=$((PASSES + 1))
else
    FAILS=$((FAILS + 1))
    echo "FAIL: R: Case 2 invalid-config branch must sit between the loaded check and the Match branch"
fi
expect "R: Case 2 offered=yes branch gated on the invalid flag" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -cF '[ "$PQ87_OFFERED" = yes ] && [ "$PQ_MATCH_GLOBAL_KEYWORDS" = false ]')"
expect "R: Case 2 invalid branch prints the fatal explanation" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -c 'sshd will refuse to load this configuration at startup: a')"
expect "R: Case 2 unloaded branch notes the fatal problem when flagged" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -c 'fixing the HostKey lines is not enough by itself')"

# Round 3, minor 1: Case 2's Match branch defers to the HostKeyAlgorithms
# branch when a global HostKeyAlgorithms line already exists - suggesting
# "add HostKeyAlgorithms ... BEFORE the first Match block" would be a no-op
# then, because first-match-wins excludes the algorithm regardless of where
# the Match block sits; only placing the line before the existing
# HostKeyAlgorithms line (or editing it) works, which is what the
# HostKeyAlgorithms branch says.
expect "R: Case 2 Match branch defers when PQ_HAS_HKA" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -cF '[ "$PQ_HAS_MATCH" = true ] && [ "$PQ_HAS_HKA" = false ]; then')"

# --- Scenario S: the shape behind the include-from-Match question - a
# config whose only HostKey lines live in an Include reached from inside
# Match scope. Empirically (verified with the vendored Fil-C OpenSSH 10.6p2
# binary via sandboxed `sshd -t`), real sshd REFUSES to load this
# configuration: the included file is parsed through the enclosing Match
# scope, and a HostKey line encountered with active == 0 at the startup
# parse hits the fatal "Directive 'HostKey' is not allowed within a Match
# block" with the error attributed to the included file's line (exit 255).
# The scanner therefore flags the configuration invalid (NOT "silently
# conditional") while still keeping the lines out of every global
# detection. -------------------------------------------------------------------

cat > "$SB/conf.d/40-hk.conf" <<EOF
HostKey $SB/s_rsa_key
HostKey $SB/s_ed25519_key
EOF
cat > "$SB/s.conf" <<EOF
Match User backup
Include $SB/conf.d/40-hk.conf
EOF

detect_sshd_config_pq "$SB/s.conf"
compute_pq_status
check_status "S include-only-HostKey from Match scope" true false true yes yes yes yes true
expect "S: Match-scoped included HostKey not collected" "" "$(echo $PQ_USER_HK_PATHS)"
expect "S: Match-scoped included HostKey not in ALL paths" "" "$(echo $PQ_ALL_HK_PATHS)"
expect "S: invalid flag set (aligns with sshd -t exit 255)" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "S: first offender is inside the include" "$SB/conf.d/40-hk.conf" "$PQ_MGK_FILE"
case "$PQ_USER_HK_PATHS" in ?*) s_case1=true ;; *) s_case1=false ;; esac
expect "S: Case-1 trigger condition clear (loads=yes is correct)" false "$s_case1"

# --- Scenario T: an Include reached from GLOBAL scope still inherits the
# global scope - its HostKey lines are global and are collected, until a
# Match line inside it opens (Match-scoped) scope for the rest of THAT
# file. Lines after the Match-opening Include in the main file are global
# again (the include's Match state is restored away - see U/UA), but the
# match-scoped HostKey lines here flag the configuration invalid, exactly
# like in-file Match-scoped HostKey lines do. ----------------------------------

cat > "$SB/conf.d/50-hk.conf" <<EOF
HostKey $SB/t_inc_key
EOF
cat > "$SB/t.conf" <<EOF
Include $SB/conf.d/50-hk.conf
HostKey $SB/t_main_key
Match User backup
Include $SB/conf.d/40-hk.conf
HostKey $SB/t_after_match_key
EOF

detect_sshd_config_pq "$SB/t.conf"
compute_pq_status
check_status "T global-scope include unchanged" true false true no no no no true
expect_contains "T: global include HostKey collected" "$PQ_USER_HK_PATHS" "$SB/t_inc_key"
expect_contains "T: main-file pre-Match HostKey collected" "$PQ_USER_HK_PATHS" "$SB/t_main_key"
expect_not_contains "T: match-scoped include HostKey excluded" "$PQ_USER_HK_PATHS" "$SB/s_rsa_key"
expect_not_contains "T: post-Match HostKey excluded" "$PQ_USER_HK_PATHS" "$SB/t_after_match_key"
expect_not_contains "T: match-scoped include HostKey not in ALL paths" "$PQ_ALL_HK_PATHS" "$SB/s_rsa_key"
expect_not_contains "T: post-Match HostKey not in ALL paths" "$PQ_ALL_HK_PATHS" "$SB/t_after_match_key"
expect "T: invalid flag set (match-scoped HostKey in include)" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "T: first offender is the match-scoped include" "$SB/conf.d/40-hk.conf" "$PQ_MGK_FILE"

# --- Scenario U: a Match line inside a (global-scope) include must NOT
# persist outward. servconf.c saves the containing file's Match state
# around each included file ("Don't let included files clobber the
# containing file's Match state": oactive = *activep ... *activep =
# oactive), so after the include the outer file continues with exactly the
# scope it had before it - the include's Match state is local to the
# include. (The round-2 model let it leak out, which produced a false
# Case-1 "sshd will never load the post-quantum host keys" alarm on
# sshd_config.d drop-ins containing Match blocks.) Empirically: a main
# config of HostKey-rsa, Include(drop-in with only "Match User bob"),
# HostKey-mldsa44, HostKey-mldsa87 passes `sshd -t` and `sshd -T` lists
# all three keys. ---------------------------------------------------------------

cat > "$SB/conf.d/60-match.conf" <<'EOF'
Match User svc
EOF
cat > "$SB/u.conf" <<EOF
Include $SB/conf.d/60-match.conf
HostKey $SB/u_after_key
EOF

detect_sshd_config_pq "$SB/u.conf"
compute_pq_status
check_status "U Match inside include does not persist" true false true no no no no false
expect_contains "U: HostKey after match-opening include is global" \
    "$PQ_USER_HK_PATHS" "$SB/u_after_key"
expect "U: HAS_MATCH true" true "$PQ_HAS_MATCH"
expect "U: invalid flag stays clear" false "$PQ_MATCH_GLOBAL_KEYWORDS"

# --- Scenario UA: the reviewer's shape (a), pinned as-is: a main config
# with a global HostKey line, an Include of a drop-in whose only content is
# "Match User bob", and global ML-DSA HostKey lines after the Include. All
# three keys are global, so they are all named and loaded (sshd -T
# confirms) and Case 1 must NOT fire: its trigger requires user HostKey
# paths that do not name the ML-DSA keys. --------------------------------------

cat > "$SB/conf.d/70-bob.conf" <<'EOF'
Match User bob
EOF
cat > "$SB/ua.conf" <<EOF
HostKey $SB/ua_rsa_key
Include $SB/conf.d/70-bob.conf
HostKey $PQ_MLDSA44_KEY
HostKey $PQ_MLDSA87_KEY
EOF

detect_sshd_config_pq "$SB/ua.conf"
compute_pq_status
check_status "UA drop-in Match does not leak out" true false true yes yes yes yes false
expect_contains "UA: rsa collected" "$PQ_USER_HK_PATHS" "$SB/ua_rsa_key"
expect_contains "UA: mldsa44 named after the include" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA44_KEY"
expect_contains "UA: mldsa87 named after the include" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA87_KEY"
case "$PQ_ALL_HK_PATHS" in *" $PQ_MLDSA44_KEY"*) ua44=true ;; *) ua44=false ;; esac
case "$PQ_ALL_HK_PATHS" in *" $PQ_MLDSA87_KEY"*) ua87=true ;; *) ua87=false ;; esac
expect "UA: mldsa44 named (no Case-1)" true "$ua44"
expect "UA: mldsa87 named (no Case-1)" true "$ua87"
case "$PQ_USER_HK_PATHS" in ?*) ua_user_hk=true ;; *) ua_user_hk=false ;; esac
expect "UA: user HostKey lines present (Case-1 precondition met)" true "$ua_user_hk"
expect "UA: invalid flag stays clear" false "$PQ_MATCH_GLOBAL_KEYWORDS"

# --- Scenario MB: "Match all" closes conditional scope. match_cfg_line
# returns 1 for the single criterion "all" and the startup parse starts
# active=1, so the canonical idiom for ENDING a conditional section keeps
# the following HostKey lines global (empirically: HostKey rsa, Match all,
# HostKey mldsa44, HostKey mldsa87 is valid and `sshd -T` lists all three
# keys). ------------------------------------------------------------------------

cat > "$SB/mb.conf" <<EOF
Match User anoncvs
    X11Forwarding no
Match all
HostKey $SB/mb_rsa_key
HostKey $PQ_MLDSA44_KEY
HostKey $PQ_MLDSA87_KEY
EOF

detect_sshd_config_pq "$SB/mb.conf"
compute_pq_status
check_status "MB Match all closes scope" true false true yes yes yes yes false
expect_contains "MB: post-Match-all HostKey is global" "$PQ_USER_HK_PATHS" "$SB/mb_rsa_key"
expect_contains "MB: mldsa44 named after Match all" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA44_KEY"
expect_contains "MB: mldsa87 named after Match all" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA87_KEY"
expect "MB: invalid flag stays clear" false "$PQ_MATCH_GLOBAL_KEYWORDS"
expect_contains "MB: Match ALL is case-insensitive too" "$PQ_ALL_HK_PATHS" "$PQ_MLDSA44_KEY"
cat > "$SB/mb2.conf" <<EOF
Match ALL
HostKey $SB/mb2_rsa_key
EOF
detect_sshd_config_pq "$SB/mb2.conf"
expect_contains "MB2: 'Match ALL' opens no conditional scope" "$PQ_USER_HK_PATHS" "$SB/mb2_rsa_key"

# --- Scenario MC: the reviewer's shape (c) - a criteria-Match block with a
# HostKey line. Real sshd refuses to load this configuration (exit 255,
# fatal "Directive 'HostKey' is not allowed within a Match block"), so the
# scanner flags it invalid; the match-scoped HostKey line is excluded from
# every global set, which leaves the compiled-in default host key list in
# place (loads=yes) - but no Case-1 edit offer may fire for an invalid
# configuration (statically pinned below). --------------------------------------

cat > "$SB/mc.conf" <<EOF
Match User bob
HostKey $PQ_MLDSA44_KEY
EOF

detect_sshd_config_pq "$SB/mc.conf"
compute_pq_status
check_status "MC criteria-Match + HostKey is invalid" true false true yes yes yes yes true
expect "MC: match-scoped HostKey excluded from user paths" "" "$(echo $PQ_USER_HK_PATHS)"
expect "MC: match-scoped HostKey excluded from ALL paths" "" "$(echo $PQ_ALL_HK_PATHS)"
expect "MC: invalid flag set" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "MC: first offender line" "2" "$PQ_MGK_LINE"
expect "MC: first offender keyword" "HostKey" "$PQ_MGK_KEYWORD"

# --- Scenario MC2: HostKeyAlgorithms inside a criteria-Match block - same
# fatal (both keywords are SSHCFG_GLOBAL); the keyword is recorded as
# written and the match-scoped HKA value is not taken as the effective
# global option. -----------------------------------------------------------------

cat > "$SB/mc2.conf" <<EOF
Match User bob
hostkeyalgorithms +ssh-mldsa87-p384
EOF

detect_sshd_config_pq "$SB/mc2.conf"
compute_pq_status
check_status "MC2 criteria-Match + HKA is invalid" true false true yes yes yes yes true
expect "MC2: match-scoped HKA not collected" "" "$PQ_HKA_FIRST_VALUE"
expect "MC2: keyword recorded as written" "hostkeyalgorithms" "$PQ_MGK_KEYWORD"
expect "MC2: invalid flag set" true "$PQ_MATCH_GLOBAL_KEYWORDS"

# --- Scenario MNM: the nevermatch corner - a scan entered inside Match
# scope (an Include reached from a criteria-Match block) never leaves it:
# servconf.c parses such an include with SSHCFG_NEVERMATCH, so even
# "Match all" inside it cannot restore global scope. Empirically,
# "Match all" followed by HostKey inside a Match-scoped include is fatal
# ("Directive 'HostKey' is not allowed within a Match block" at the
# included file's line), so the scanner keeps pq_in_match true through the
# include's "Match all" and flags the configuration invalid. --------------------

cat > "$SB/conf.d/80-ma.conf" <<EOF
Match all
HostKey $SB/mnm_key
EOF
cat > "$SB/mnm.conf" <<EOF
Match User bob
Include $SB/conf.d/80-ma.conf
EOF

detect_sshd_config_pq "$SB/mnm.conf"
compute_pq_status
check_status "MNM nevermatch include: Match all cannot close scope" \
    true false true yes yes yes yes true
expect "MNM: match-scoped (nevermatch) HostKey excluded" "" "$(echo $PQ_USER_HK_PATHS)"
expect "MNM: invalid flag set" true "$PQ_MATCH_GLOBAL_KEYWORDS"
expect "MNM: first offender is inside the include" "$SB/conf.d/80-ma.conf" "$PQ_MGK_FILE"
expect "MNM: first offender line is the HostKey after Match all" "2" "$PQ_MGK_LINE"

# --- Scenario M3: globbing discipline. The main per-line tokenization must
# not pathname-expand directive arguments: a HostKey value containing '*'
# stays a literal path (sshd does not glob HostKey paths either), even when
# wildcard-matching files exist in the working directory. Globbing is
# re-enabled ONLY around the Include pattern iteration, so Include globs
# still work, and the caller's glob state is preserved across the scan. ---

: > "$SB/wild-a"
: > "$SB/wild-b"
cat > "$SB/m3.conf" <<'EOF'
HostKey *
EOF
m3_paths=$(cd "$SB" && detect_sshd_config_pq "$SB/m3.conf" && echo "$PQ_USER_HK_PATHS")
expect "M3: HostKey * not pathname-expanded (wildcard files in CWD)" " *" "$m3_paths"
# The caller's glob state survives the scan in both directions.
m3_glob=$(set -f; detect_sshd_config_pq "$SB/a.conf"; case $- in *f*) echo off ;; *) echo on ;; esac)
expect "M3: caller glob-off state preserved" "off" "$m3_glob"
m3_glob=$(detect_sshd_config_pq "$SB/a.conf"; case $- in *f*) echo off ;; *) echo on ;; esac)
expect "M3: caller glob-on state preserved" "on" "$m3_glob"
# And Include globs remain load-bearing even when the caller globbing is off.
cat > "$SB/m3inc.conf" <<EOF
Include $SB/conf.d/10-*.conf
EOF
m3_hka=$(set -f; detect_sshd_config_pq "$SB/m3inc.conf"; echo "$PQ_HKA_FIRST_VALUE")
expect "M3: Include glob still expands with caller globbing off" \
    "+ssh-mldsa87-p384" "$m3_hka"

# --- Scenario V: round-2 static contract checks on setup.sh itself. The

# Case 2 branch order and the Case 1 restart hint live in the phase-4

# section, which is not part of the extracted helper block; these checks

# pin the round-2 review decisions against the same file the helpers

# above were loaded from. -----------------------------------------------------

# BUG 1: the Case 2 branch for a present-but-unloaded ML-DSA-87 key must

# sit between the missing-key branch and the Match branch, so an unloaded

# key is never misreported as "something must be excluding it" and never

# gets the no-op HostKeyAlgorithms suggestion (HostKeyAlgorithms cannot

# make sshd load a key file).

PQ_CASE2_TEXT=$(sed -n '/^    # Case 2:/,/^    # Case 3:/p' "$SETUP_SH")
expect "V: Case 2 has loaded=no branch" "1" \
    "$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -c '\$PQ87_LOADED" = no')"
PQ87_PRESENT_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n '\$PQ87_PRESENT" = false' | cut -d: -f1)
PQ87_LOADED_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n '\$PQ87_LOADED" = no' | cut -d: -f1)
PQ_MATCH_LINE=$(printf '%s\n' "$PQ_CASE2_TEXT" | grep -n '\$PQ_HAS_MATCH" = true' | cut -d: -f1)
if [ -n "$PQ87_PRESENT_LINE" ] && [ -n "$PQ87_LOADED_LINE" ] \
       && [ -n "$PQ_MATCH_LINE" ] \
       && [ "$PQ87_PRESENT_LINE" -lt "$PQ87_LOADED_LINE" ] \
       && [ "$PQ87_LOADED_LINE" -lt "$PQ_MATCH_LINE" ]; then
    PASSES=$((PASSES + 1))
else
    FAILS=$((FAILS + 1))
    echo "FAIL: V: Case 2 must check missing key, then unloaded key, then Match block"
fi
PQ_LOADED_SLICE=$(printf '%s\n' "$PQ_CASE2_TEXT" | sed -n "${PQ87_LOADED_LINE},${PQ_MATCH_LINE}p")
expect_contains "V: loaded branch names the ML-DSA-87 HostKey fix" "$PQ_LOADED_SLICE" 'HostKey $PQ_MLDSA87_KEY'
expect_contains "V: loaded branch names classical keys for hand edits" "$PQ_LOADED_SLICE" "HostKey /etc/ssh/ssh_host_ed25519_key"
expect_contains "V: loaded branch explains HostKeyAlgorithms cannot load keys" "$PQ_LOADED_SLICE" "HostKeyAlgorithms cannot make sshd load a key file"
expect_contains "V: loaded branch points at the managed-block path (YES prompt)" "$PQ_LOADED_SLICE" "HostKey-append prompt"
expect_contains "V: loaded branch warns HostKey replaces the default list" "$PQ_LOADED_SLICE" "REPLACES the compiled-in default host"
expect_not_contains "V: loaded branch suggests no no-op HostKeyAlgorithms edit" "$PQ_LOADED_SLICE" "HostKeyAlgorithms +ssh-mldsa87-p384"
expect_not_contains "V: loaded branch suggests no HKA list edit" "$PQ_LOADED_SLICE" "pq_print_hka_suggestion"

# M-a: the Case 1 accepted path hints at restarting sshd when no sshd

# systemd unit is active (the common path restarts it later in the run).

expect "V: Case-1 accepted path hints at restart when no unit is active" "1" \
    "$(grep -cF 'this change to take effect' "$SETUP_SH")"
expect "V: restart hint checks the sshd/ssh systemd units" "1" \
    "$(grep -cF 'for pq_unit in sshd.service ssh.service; do' "$SETUP_SH")"

# M-b: the final summary keeps the unknown caveat for the genuinely

# unknowable case, and OFFERED is computed as loaded AND HKA-enabled.

expect "V: summary keeps unknown caveat for missing/unreadable config" "1" \
    "$(grep -cF 'could not be determined' "$SETUP_SH")"
expect "V: PQ44_OFFERED gated on PQ44_LOADED" "1" \
    "$(grep -c '\$PQ44_LOADED" = yes' "$SETUP_SH")"
expect "V: PQ87_OFFERED gated on PQ87_LOADED" "1" \
    "$(grep -c '\$PQ87_LOADED" = yes' "$SETUP_SH")"

# BUG 2 (round 3): the include recursion implements servconf.c's oactive

# save/restore - the nested scan is passed the CURRENT pq_in_match (its

# contents inherit the enclosing scope at the Include point) and the saved

# value is restored afterwards, so a Match line inside an included file

# never leaks out into the containing file's scan and the enclosing scope

# does not leak in after the include's own Match handling. (The round-2

# model propagated the nested scan's final state outward, which produced

# the false Case-1 alarm on sshd_config.d drop-ins containing Match

# blocks.)

expect "V: include recursion passes the current Match scope in" "1" \
    "$(grep -cF 'pq_scan_file "$pq_inc_file" false \' "$SETUP_SH")"
expect "V: include recursion passes Match scope (continuation)" "1" \
    "$(grep -cF '        "$pq_in_match"' "$SETUP_SH")"
expect "V: include recursion saves the enclosing Match scope" "1" \
    "$(grep -cF 'pq_saved_match=$pq_in_match' "$SETUP_SH")"
expect "V: include recursion restores the enclosing Match scope" "1" \
    "$(grep -cF 'pq_in_match=$pq_saved_match' "$SETUP_SH")"
expect "V: include recursion saves/restores the glob state too" "2" \
    "$(grep -c 'pq_saved_glob' "$SETUP_SH")"
expect "V: nevermatch mode derived from the entry scope" "3" \
    "$(grep -cF 'if [ "$pq_in_match" = true ]; then' "$SETUP_SH")"
expect "V: Match all closes scope outside nevermatch" "1" \
    "$(grep -cF 'elif [ "$pq_match_all" = true ]; then' "$SETUP_SH")"

echo

echo "test-pq-helpers.sh: $PASSES passed, $FAILS failed"

if [ "$FAILS" -ne 0 ]; then
    exit 1
fi

echo "ALL PASS"
