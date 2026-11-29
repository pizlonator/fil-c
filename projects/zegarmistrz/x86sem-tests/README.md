# x86sem-tests: the whole-state differential suite

This directory holds the zegarmistrz differential test suite built from
the kframework/X86-64-semantics single-instruction corpus: every corpus
program runs on the REAL CPU (instruction-by-instruction whole-state
trace) and under `../zegarmistrz --state-trace=FILE` (the same trace),
and a comparator checks the comparable architectural state after EVERY
executed instruction: the 16 GPRs, the six compared flag bits
(CF/PF/AF/ZF/SF/OF) and the 16 ymm registers. x87 stack registers,
MXCSR and DF are never compared (the corpus only observes them through
results that are compared elsewhere). A test passes iff all comparable
slots of all records match. This imports the kframework harness methodology 1:1 --
but with the hardware in the K slot and the emulator in the gdb slot --
so every divergence pinpoints an emulator bug: step number, register or
flag, expected (hardware) vs actual (emulator).

## Provenance and license

- Corpus: kframework/X86-64-semantics
  (https://github.com/kframework/X86-64-semantics), commit 592380ae,
  directory tests/single-instruction-tests/. Imported VERBATIM byte for
  byte, except for the appended harness epilogue below.
- Upstream license: University of Illinois/NCSA Open Source License
  (upstream LICENSE.md, (c) 2019 University of Illinois Urbana
  Champaign). Redistribution and use with the copyright notice and
  disclaimers retained; this README carries the required notice. The
  imported test.s files are unmodified upstream test programs (plus the
  clearly-marked epilogue), so the notice above satisfies the
  license for them.
- Upstream counts 123 `test.s` files in 120 directories; the three
  extras are byte-differently-headered duplicate copies of
  `shldq_m64_r64_cl/test.s` nested inside the
  `shldq_m64_r64_imm8/`, `shrdq_m64_r64_cl/` and
  `shrdq_m64_r64_imm8/` directories (upstream accident: each differs
  from the canonical file only in the first line, `.section .text` vs
  ` .text`). They are the same instruction, same form, same values --
  zero extra coverage -- so this suite imports the 120 canonical dirs
  once each. Every instruction the kframework suite tests is tested
  here. On top of the imported corpus there are hand-written dirs,
  `sbb/` (plain-GAS register-form SBB sweep with explicit CF-setup
  variants -- stc/clc/cmc and arithmetic carries -- since SBB consumes
  the borrow): the ADC/SBB OF fix had corpus coverage only on the ADC
  half, and auto-collection picks the dir up without a runner edit.
  And `vblendvpd/` (VBLENDVPS/VBLENDVPD VEX.128+VEX.256 with the mask in
  non-XMM0 registers plus memory-source forms, alongside the legacy
  implicit-XMM0 BLENDVPD/BLENDVPS/PBLENDVB forms): the emulator used to
  read the mask from the implicit XMM0 for the VEX forms too -- found
  through supercop crypto_onetimeauth/poly1305 avx, whose masks live in
  ymm6/7/8/9/15 (a mask that happens to sit in XMM0 looks correct, so a
  gcc intrinsic probe can mask the bug). Stack adjustments in this dir
  use `leaq` (not `addq $N,%rsp`) because flag-bearing rsp arithmetic
  diverges legitimately between the two oracles' different stacks.
  And the four pack dirs `vpackuswb/`, `vpacksswb/`, `vpackusdw/`,
  `vpackssdw/` (VEX.256 reg-reg including the dst==src1 store-loop shape,
  per-lane saturation edges, legacy 128-bit forms, memory sources): the
  emulator used to pack whole registers instead of restarting the
  concat(SRC1, SRC2)-then-pack at every 128-bit lane boundary -- found
  via djb's supercop crypto_encode/653x3 (avx _mm256_packus_epi16 and
  the ref builds auto-vectorized at -mavx2).
  And `vpermt2w/` (VPERMT2W EVEX.128/256 -- the native oracle traces only
  the low 256 bits, so no EVEX.512 -- with a table-2 index sweep,
  high-garbage-bit index probes pinning the ignored-bits rule, {k} merge
  and {k}{z}, and a memory source): the ternary permutes' operand roles
  (which register supplies the indexes vs table 1) are otherwise pinned
  only by /tmp differential guests.
  And the six EVEX float-arithmetic dirs `vaddps/`, `vaddpd/`, `vsubps/`,
  `vsubpd/`, `vmulps/`, `vmulpd/` (each: EVEX.128/256 reg-reg including a
  dest==src1 aliasing probe, {k2} merge and {k2}{z} with masks in a
  non-default k register, all-zero-mask merge-vs-{z} probes, memory
  sources, {1toN} embedded broadcasts masked and unmasked, and the
  VEX.256 3-operand counterparts so both encodings stay pinned; EVEX.512
  is not exercised there because the native oracle traces only the low
  256 bits of each ymm slot -- the {er} 512-bit rounding forms are pinned
  by `vaddps-er/` below): the EVEX packed float add/sub/mul
  family was previously unimplemented (every form exited 132), and these
  dirs were the first hardware-validated corpus for it on the first
  AVX-512 host.
  And `vaddps-er/` (the EVEX {er} embedded-rounding forms of the float
  add/sub/mul family: the packed EVEX.512 reg-reg encodings where the L'L
  bits are the RC -- vaddps in all four modes plus vsubps/vmulps pairs, a
  dest==src1 aliasing probe and a masked {k2}{z} ER form -- the scalar
  B=1 forms {rn-sae}/{rd-sae}/{ru-sae}/{rz-sae} on vaddss (all four
  modes), vsubss and vmulss, and the MXCSR.RC interaction: an
  ldmxcsr'd non-default RC must round a plain B=0 vaddps while an ER
  form overrides it; the rounding-sensitive tie/off-tie pairs sit in the
  LOW lanes 0..7 because the oracle traces only the low 256 bits of each
  ymm slot, and lanes 8..15 of both tables are zero so the untraceable
  zmm uppers compute to exact +0 and match the oracle's pinned zeros):
  the ER implementation (fesetround-bracketed host arithmetic, the
  scalar L'L->RC decode, and the MXCSR.RC override) was previously
  probed only by /tmp raw-byte stubs; this dir makes it a corpus pin.
  And `vpmovdw/` (the EVEX down-convert family at 128/256 bits --
  VPMOVDW/VPMOVDB/VPMOVWB/VPMOVQD truncating, VPMOVSQD signed-saturating,
  VPMOVUSWB unsigned-saturating -- with memory stores of every source
  size, {k2}-masked memory stores, register-dest forms including
  {k2} merge and {k2}{z}, plus the vector->mask VPMOVB2M/W2M/D2M/Q2M and
  the mask->vector directions; every memory store is followed by a
  WIDER load-back so the untouched prefill bytes pin the store extent in
  the register-only trace): the emulator used to store 2x the
  architectural bytes for every memory-form down-convert (the register
  image's zeros/garbage pasted past the correct bytes -- found by a gcc
  -march=native sweep of the supercop encode_* cores), clamp every
  VPMOVS* overflow toward +max (the int32 saturation low bound was the
  positive constant 0x80000000LL, so lo > hi), zero the VPMOVUS* lanes
  whose unsigned source has the sign bit set (hardware saturates them UP:
  vpmovuswb 0x8000 -> 0xff), and set a b2m/w2m/d2m/q2m bit for any
  nonzero element (hardware extracts each element's MSB: a sign test).
  And `vmovsd-evex/` (every EVEX form of VMOVSD/VMOVSS -- mem loads and
  2-op stores with low and high xmm16-31 registers, {k2} merge/{z}
  masked loads and {k2} gated stores, and the 3-op reg forms whose
  DEST[63:0] comes from SRC2 (the rm slot, i.e. the FIRST AT&T operand --
  hardware-verified with distinct sources) while DEST[127:64] = SRC1's
  upper half UNMASKED; the oracle only traces ymm0-15, so each high-
  register operation is followed by a vmovdqu64 copy into a low register):
  every EVEX form used to panic "unimplemented vmovsd" -- hit by a gcc
  -march=native poly1305 guest with scalar doubles in high xmm16-31.

## The harness epilogue

The corpus programs end with a trailing `nop` and then run off the end
into garbage bytes (the upstream harnesses stop when RIP leaves the K
code map or at the 10000-step cap). Our guests must terminate cleanly
on BOTH sides, so each imported test.s ends with:

```
/* --- zegarmistrz harness epilogue (not part of the original test) --- */
movq $60, %rax
xorq %rdi, %rdi
syscall
```

exit(0) from the main thread. Neither oracle traces the syscall itself
(the emulator's syscall handler exits the process before any record;
the native oracle detects the syscall before executing it and exits),
so both traces end after the same last completed instruction and align
record for record.

## Oracles

- `native-trace.c` (default): a hardware oracle with two stepping modes,
  selected with `ZEG_X86SEM_NATIVE` (`self`, the default, or `ptrace`).
  Both load the guest at its fixed vaddrs and build the same
  deterministic stack, and both write byte-identical traces (verified
  record-for-record across the whole corpus).
  - `self` (default): ptrace-free. The dumper loads the guest into its
    own address space, arms the x86 trap flag, and jumps to the guest
    entry; every guest instruction then raises #DB (SIGTRAP) and the
    handler dumps the state and re-arms TF. No ptrace is needed (this
    container forbids ptrace; a gdb-based oracle cannot run here at
    all). The state comes from the kernel's signal frame: GPRs and
    EFLAGS from `uc_mcontext.gregs`, the vector state from the frame's
    xsave image (`uc_mcontext.fpregs`): the low 128 bits of each ymm
    from the FXSAVE legacy `xmm_space`, the upper 128 bits from the AVX
    state component (present iff XSTATE_BV has the AVX bit). Live
    register reads inside the handler are WRONG on this kernel (the FPU
    is deactivated at delivery; the first FP instruction lazily restores
    a stale image) and glibc helpers clobber ymm0-15 -- the signal frame
    is the kernel's authoritative copy and is what a ptrace dumper would
    see. Initial guest state matches execve: zeroed GPRs, zeroed and
    init-configured FP state (the entry-trap handler force-fixes the
    signal frame to that state and hard-fails if the dumper itself
    misbehaves), a fresh deterministic stack (fixed address,
    ADDR_NO_RANDOMIZE) with a minimal argc/argv/envp/auxv image, EFLAGS
    IF|TF|1. Guest faults flush the trace and exit 3 (a truncated oracle
    trace: the test then fails with a record-count mismatch, which is
    meaningful triage data -- e.g. `div` hits a real #DE on hardware
    earlier than the emulator does).
    PKU-LESS-HOST NOTE: the entry-frame fixup rewrites the frame's xsave
    header XSTATE_BV. The rewritten value is masked to the features the
    host kernel actually supports (the frame's delivered
    `fpx_sw_bytes.xfeatures`, i.e. the kernel's sw_reserved mask;
    fallback XCR0 & the delivered XSTATE_BV) with the AVX bit cleared.
    An XSTATE_BV bit outside that mask makes sigreturn's XRSTOR fault
    and the kernel then force_sigsegv()s the process -- reported as
    `guest fault sig=11 rip=<entry> addr=0 after 0 steps` before any
    guest instruction runs. (The old hard-coded XSTATE_BV =
    x87|SSE|PKRU did exactly that on PKU-less hosts like djb's Zen 2
    box, since bit 9 is not in those CPUs' XCR0.) `NT_DEBUG_BV=1`
    prints the delivered/new XSTATE_BV at fixup time; the oracle prints
    a hint line when it sees that failure signature.
  - `ptrace`: the portable fallback for hosts where ptrace IS allowed
    (ordinary hosts like djb's box; blocked in hardened containers).
    fork + PTRACE_TRACEME; the child builds the same guest image,
    raises SIGSTOP to sync, and jumps to the guest entry WITHOUT the TF
    arming; the parent drives the guest with PTRACE_SINGLESTEP and
    dumps the state at every stop via PTRACE_GETREGSET (NT_PRSTATUS
    for the GPRs, NT_X86_XSTATE for the xsave image -- same layout as
    the signal frame: FXSAVE legacy area at 0, xsave header at 512, AVX
    component at the CPUID(0xD,2).EBX offset). No signal frame is ever
    rewritten, so this mode is immune to the sigreturn
    frame-rejection problem above. REP coalescing, the 10000-step cap,
    syscall-before-exit termination, and the fault/cap exit codes are
    identical to the self mode, and the traces are byte-identical (the
    only emitted difference, the TF bit in fl, is re-set in the ptrace
    records so even the bytes match).
- `gdb-state-trace.gdb`: the same line format produced by gdb
  single-stepping (adapted from upstream scripts/script_3.gdb, `si`
  first then dump). Requires ptrace, so it cannot run in this
  container; it exists as the portable oracle for machines where gdb
  works and for cross-checking the TF-stepper. Select with
  `ZEG_X86SEM_NATIVE=gdb ./run-x86sem-tests`.
- `../zegarmistrz --state-trace=FILE`: the emulator side, one
  whole-state line per executed guest instruction, written after every
  `exec_one` (rip post-advance; the exit syscall produces no record).

### Trace line format (identical on both sides)

```
S rip=<16hex> rax=<16hex> rbx=<16hex> rcx=<16hex> rdx=<16hex> rsi=<16hex> rdi=<16hex> rbp=<16hex> rsp=<16hex> r8=<16hex> ... r15=<16hex> fl=<8hex> ymm0=<128hex> ... ymm15=<128hex>
```

- rip and the GPRs are 16 lowercase hex digits, natural hex (MSB
  first), no 0x prefix. fl is the raw 32-bit EFLAGS, 8 hex digits.
- Each ymmN is the 512-bit register as its eight qwords q7..q0 (MSW
  first), each qword printed big-endian, so the register's LOW qword is
  the LAST 16 chars of the slot.
- The upper 256 bits of the slot (zmm bits 256..511) are always zero:
  the kernel zeroes zmm state at execve, no corpus instruction writes
  above 256 bits (no EVEX), and the emulator keeps them zero. Both
  oracles write zeros there by construction.

## Comparison semantics (compare-traces.py)

Records align 1:1 by index (record k = state after instruction k on
both sides). Compared and skipped slots:

- rip: never compared (the two runners may place the guest
  differently). Shown in every divergence report as context.
- rsp, rbp: never compared (different stacks, same as the kframework
  harness which skipped them by register index).
- rsi, rdi: skipped when stack-like -- a value within
  [min(rsp_seen)-65536, max(rsp_seen)+4096] of ITS OWN trace. The
  corpus only points rsi/rdi at the stack (string ops on pushed
  operands) and the two runners use different stacks. This replaces
  the kframework K-side "symloc" detection (pointer-valued register).
- flags: CF/PF/AF/ZF/SF/OF (bits 0,2,4,6,7,11) are extracted and
  compared under the per-BIT defined/undefined model below. DF/IF/TF/AC
  and fixed bit 1 are skipped, matching the kframework comparator
  (kutils.pm parses only the six symbolic flag names and drops DF).
- ymm0..15: the full 512-bit slot is compared, except that a slot whose
  hex contains a NaN pattern on BOTH sides counts as equal -- ported
  from kutils.pm compareInts/containsNaN (substring patterns 7fffffff,
  7fc00000, ffc00000, ffffffff, 7fffffffffffffff, 7ff8000000000000,
  ffffffffffffffff, fff8000000000000). DEVIATION FROM UPSTREAM: the
  last pattern is the CORRECT 16-char double-quiet-NaN spelling; the
  upstream file has a 15-char typo there that can mask payload
  differences. Float ops producing NaNs carry implementation-defined
  payloads on hardware.
- Architecturally undefined flags: the SDM marks some flag OUTPUTS
  undefined (all six after div/idiv; SF/ZF/AF/PF after mul/imul; AF
  after logical ops and shifts; OF after shifts/rotates only when the
  count is 1; ...). The kframework harness skipped these via K undef
  marks, which a hardware-vs-emulator oracle does not have.
  compare-traces.py instead keeps a PERSISTENT PER-BIT state for the
  six compared bits -- defined/undefined -- and classifies the
  instruction at each record (resolved by objdump of the test binary,
  keyed by the record's rip) against the FLAG_PROFILES table:
  - a bit the instruction writes with a defined value becomes DEFINED
    (compared from that record on);
  - a bit the instruction writes with an undefined value becomes
    UNDEFINED (mismatches tolerated and counted -- real silicon
    produces run-to-run garbage);
  - a bit the instruction does not write is PRESERVED: hardware leaves
    the bit (including its undefined garbage) untouched, so it keeps
    its previous state until some instruction redefines it. The
    update happens BEFORE the record's flags are compared, and there
    is no window: nothing is ever closed unconditionally, undefined
    bits persist exactly as long as hardware would keep them.
  The state is seeded all-DEFINED at trace start (hardware starts from
  a fixed EFLAGS image; the initial record's flags are kernel-defined).
  The shift/rotate/SHLD/SHRD profiles are count-dependent: the count
  is resolved per record from the encoding (C0/C1 immediate from the
  objdump text, D2/D3 from the PREVIOUS record's RCX -- the
  pre-instruction CL; the record's OWN RCX is the post-instruction
  value, which for a CL-form shift whose destination is RCX is the
  shifted result, not the count -- D0/D1 = 1 -- `shl $1,%reg`
  assembles to the D0/D1 opcode with NO immediate, so the count cannot
  be read from an immediate alone). Record 0 has no previous record to
  read the pre-instruction CL from, so a CL-form count there is
  treated as unknown and falls back to the OF-undefined profile. The
  count is masked by the operand size (5
  bits, or 6 for REX.W). count == 0 writes NO flag bits (all
  preserved); count == 1 defines OF for shifts and rotates; count > 1
  leaves OF undefined. A count GREATER than the operand size -- only
  the 16-bit SHLD/SHRD forms can encode it (masked count 17..31) --
  is SDM-undefined end to end (SHLD/SHRD Operation "(* Bad
  parameters *)": "DEST is undefined; CF, OF, SF, ZF, AF, PF are
  undefined"; Flags Affected: "If the count is greater than the
  operand size, the flags are undefined"), and the vendors really do
  diverge there: Intel computes the swapped-pair result with CF from
  the swapped source (what the emulator implements, calibrated on an
  i9-14900HX, and the same model QEMU's translate.c documents as the
  "A:B:A" behaviour), while AMD Zen 5 -- this host -- computes
  ROL16/ROR16(src, count-16) with CF=0 and ZF/SF/PF from that result
  (probed deterministically over counts 0..64 x nine (dst,src) shapes
  including operands with bits >= 16 set; 558/558 regime rows). The
  comparator therefore marks ALL SIX flag bits undefined in that
  regime, and tolerates the dest GPR slot persistently until an
  instruction redefines it (undef_dest_slot/clears_gpr in
  compare-traces.py); the tolerated ZF/SF/PF mismatches are derived
  from the same divergent dest, so nothing else is hidden. Do NOT fix
  the emulator to either vendor's rule -- the corpus runs on whichever
  host is available and would fail on the other one. Mnemonics the table does not know default to
  PRESERVED -- preserved bits still compare whenever they are defined,
  so a misclassification cannot hide a defined-flag bug -- and are
  listed once on stderr (in <dir>/cmp.err) so the table grows
  explicitly; cmp.err also carries a one-line per-bit summary (entries
  held defined/compared vs undefined/tolerated) that makes the model
  observable per dir. Ambiguous families were classified empirically
  against the hardware oracle (which flag bits CHANGE across the
  instruction in the native traces, plus bit-identical repeated
  native-trace runs to rule out run-varying garbage): PEXT/PDEP and
  BMI2 SHLX/SHRX/SARX write no flags; POPCNT's ZF stays compared (the
  SDM defines it) while its CF is SDM-UNDEFINED after POPCNT and is
  tolerated by the model -- it happens to clear on this host's
  silicon, matching the emulator, but that is an implementation
  detail of this CPU, not a guarantee; the method is documented in
  the table's block comment in compare-traces.py.

## Running

```
cd x86sem-tests && ./run-x86sem-tests          # JOBS=<n> to tune
ZEG_X86SEM_NATIVE=ptrace ./run-x86sem-tests    # ptrace single-step oracle
ZEG_X86SEM_NATIVE=gdb ./run-x86sem-tests       # gdb oracle instead
ZEG_HOST_SLOWDOWN=2 ./run-x86sem-tests         # scale every timeout for a slow host
```

Oracle choice: `self` (default) everywhere it works, which is every
host/kernel seen so far once the XSTATE_BV fix above landed; `ptrace`
when a host rejects the rewritten entry signal frame (the 0-step
`sig=11 ... addr=0` signature) and ptrace is permitted; `gdb` as the
slowest portable fallback when even ptrace is unavailable (or for
cross-checking).

Timeouts: the oracle legs are bounded (native self/ptrace 120s, gdb
300s, emu 120s) so a wedged leg fails fast; `ZEG_HOST_SLOWDOWN` (the
same knob `../run-tests` uses) scales all of them (positive number,
default 1; below 1 shrinks -- not recommended; a bad value warns and
uses 1), and the generated `testmakefile` records the scaled numbers.

One line per test: `PASS x86/<dir>` / `FAIL x86/<dir>: <first
divergence>` / `SKIP x86/<dir>: <assembler error>` / `SKIP x86/<dir>
(needs host AVX-512)`, then `x86sem: N passed, M failed, K skipped`.
Exit nonzero iff M > 0. `ZEG_X86SEM_QUIET=1` limits output to the
verdict lines and the tally (this is what run-tests uses).
Auto-collection: every `<dir>/test.s` is picked up automatically; new
corpus imports need no runner edit.

HOST-RELATIVE: the suite is calibrated to the LOCAL host, not bit-
portable across CPUs for the approximation instructions -- but the
calibration is now automatic. The emulator's RCPSS/RSQRTSS (and packed/
VEX rcp/rsqrt) mantissa tables are probed out of the LOCAL CPU lazily at
the first rcp/rcpps/rsqrt/rsqrtps execution (fixed-seed deterministic
probes; per-group invariance verified with 8 random low-mantissa
variants, auto-refining the index width if the silicon ever distinguishes
more low-mantissa bits; the assembled model is then verified against the
host over every exponent 1..254 (the last two exercise the RCP
underflow-to-zero branch) with random mantissas and both signs).
No committed table and no manual recalibration step: a binary moved to a
different machine re-probes that machine (this was the pain point that
the Intel i9-14900HX -> AMD Zen 5 migration hit -- the two vendors'
lookup tables genuinely differ in 31/140 of the corpus's rcp results and
20/306 of its rsqrt results). `ZEG_DUMP_FP_TABLES=<path>` (emulator env)
dumps the calibrated tables for cross-host comparison. Ops outside the
rcp/rsqrt tables whose hardware behavior is implementation-defined (e.g.
the undefined-bit garbage the model above tolerates) still follow THIS
machine's silicon and may legitimately diverge on a different CPU.

HOST-CAPABILITY GATING (EVEX/AVX-512): a corpus dir whose guest contains
an EVEX-encoded instruction is skipped with `SKIP x86/<dir> (needs host
AVX-512)` on a host without AVX-512 (detected the same way
`../run-tests` gates avx512-smoke: `grep avx512f /proc/cpuinfo`). The
need is auto-detected per dir from the ASSEMBLED guest, and the
detection is universal for EVEX encodings: every EVEX instruction begins
with the 0x62 EVEX-prefix byte, and in a 64-bit guest nothing else can
(0x62 is BOUND's opcode, invalid in 64-bit mode), so an `objdump -d`
line whose first opcode byte is 62 proves EVEX regardless of mnemonic or
operand text. That check anchors to instruction-START lines -- after the
hex byte field the line must carry disassembly text: objdump wraps
instructions longer than 7 bytes and the byte-continuation lines DO
carry an interior `addr:` prefix on binutils 2.38, and a wrapped tail
can legitimately begin with 62 (the imm8 of
`pcmpestri $0x62,-0x80(%rsp),%xmm1` lands at the wrap point, and
`movabs $0x62...` puts a 62 at byte 7), so the anchor is what keeps
immediates from false-matching. A mnemonic/operand token regex (zmm
registers, `{1to}` broadcast operands, k0-k7 opmask registers, the
EVEX-only vmovdqa32/64 / vmovdqu8/16/32/64 moves) runs alongside as a
second net against objdump format drift. Validated against the whole
corpus: the checks match exactly the EVEX dirs -- including guests whose
EVEX lines match none of the tokens (e.g. `vpmovdw %xmm0,(%rax)` /
`vpmovdb %xmm1,%xmm2`, EVEX.128 down-conversions) -- and none of the
VEX/legacy-only ones (including the vpackss*/vpackus* family); the
verdict is cached in `test-output/x86sem/<dir>/evex`, refreshed when
`test.s` changes. So EVEX dirs imported on an AVX-512 host are gated
with no runner edit, and the VEX/legacy-only dirs still run everywhere.
The skip is honest, not a coverage hole: the differential needs the
native oracle leg, and the guest's first EVEX instruction SIGILLs on an
AVX-512-less host (the emulator implements AVX-512 in software on any
host, so its leg alone proves nothing). `ZEG_X86SEM_ASSUME_AVX512=1`
forces the gating to treat the host as AVX-512-capable -- the
non-vacuity knob for proving the gate does real work on an AVX-512-less
host (the gated dirs then run and FAIL on their native-leg SIGILLs); it
must be set to exactly 1 to force it -- any other value (0, false,
empty) is a no-op and the host detection stands. On an AVX-512 host, EVEX
dirs run normally.

The suite is wired into `../run-tests` as the `x86sem-suite` case.
Everything lives under `test-output/x86sem/<dir>/`: `test` (the linked
guest), `native.strace`, `emu.strace`, `cmp` (verdict stamp), `cmp.out`
(comparator detail), `emu.stderr` (the emulator's fatal-error banner --
the missing-mnemonic triage source), `native.stderr` (native oracle
fault reports). Caching: native traces rebuild when the guest binary or
the oracle changes; emu traces when the guest binary or the emulator
changes; cmp when either trace or the comparator changes. A no-change
run costs ~0.2s.

## Divergence triage workflow

1. `./run-x86sem-tests` and read the FAIL lines (each names the first
   divergence record + rip).
2. For a failing dir, `cat test-output/x86sem/<dir>/cmp.out` for the
   full first-divergence report (slot, native vs emu values, rip,
   skipped slots).
3. Resolve the instruction: `objdump -d test-output/x86sem/<dir>/test`
   and find the entry at (record rip - instruction length), or grep the
   objdump for the rip shown (it is the NEXT instruction's address).
4. Classify: an emu.stderr banner naming `unimplemented <mnemonic>` is
   a missing mnemonic; a record-count mismatch with an emu.stderr
   fatal-error banner is the emulator dying mid-guest; a value or flag
   divergence with equal record counts is a silent wrong-value bug at
   that instruction.
5. Record findings in TRIAGE.md (the running triage report for this
   batch) and fix the emulator in a later batch.
