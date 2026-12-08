# sarcasm design

SAfe Runtime Capability-enforced Assembler: an ARM64 and X86_64 assembler (in Luau, run via
`lute`) that rewrites Yolo-C assembly into memory-safe, Fil-C-linkable assembly, then invokes
`as`. The target architecture — and, for X86_64, the AT&T vs Intel input syntax — is
auto-detected from the input text, or forced with the --x86_64/--arm64/--intel/--at&t
options (see "Command-line target selection" under the driver section).

## Pipeline
```
detect arch/syntax (detect.luau)  ->  parse (arm64_parse.luau / x86_64_parse.luau)
   ->  split into functions (driver)  ->  frame preprocessing (frame.luau + per-arch frame policy)
   ->  lift to IR (register webs; lift.luau)  ->  pointer-flow (ptrflow.luau)
   ->  GIMSO transform (intval/lower, ptr ld/st, calls, pollchecks, SOV; transform.luau
       + per-arch codegen)  ->  IRC regalloc (regalloc.luau)  ->  spill-slot packing (driver)
   ->  emit body + prologue/epilogue (emit.luau + per-arch render)  ->  glue (per-arch glue)
   ->  write .yolo.s  ->  as -o .o
```

The safety-critical logic lives ONCE in the shared modules; each architecture supplies a
backend bundle (`arm64_*` / `x86_64_*`: parse, isa, frame, codegen, render, glue) behind a
common interface, so both ISAs share the lift/pointer-flow/transform/regalloc/emit pipeline.

## Modules

Shared (architecture-independent):
- `detect.luau`     — auto-detects arm64 vs x86_64 (and att vs intel).
- `sig.luau`        — signature encoding (verified against clang: 1066/2529/12769).
- `frame.luau`      — frame preprocessing skeleton; per-arch policy plugs in.
- `lift.luau`       — lifts asm to IR over register webs (see Core stages).
- `ptrflow.luau`    — pointer-flow analysis over the lifted IR.
- `transform.luau`  — the GIMSO transform (see below).
- `regalloc.luau`   — IRC: CFG, liveness, interference, coalesce, spill.
  `regalloc.color()` runs a soundness verifier that rejects any mis-colored
  assignment with a clean compile error (a detection backstop, not a repair).
  Spilling is driven by the driver's `allocateWithSpilling` (re-run IRC after
  rewriting each spilled temp's defs/uses through a fresh reload temp): the
  rewrite covers EVERY node kind that feeds temps to the allocator — insns AND
  the non-insn nodes (the epilogue's myth-temp use, a rootstore's lower-temp
  use — each gets a spill reload inserted in front of it, and the epilogue
  renders its myth register from the node's own use temp). Covering only insns
  would leave a spilled non-insn use in place forever: the next round re-spills
  the same temp and the loop never converges (seen on ecp_nistz256's sqr_mont,
  whose register-saturated localcall clone squeezes the function-wide myth web
  out of the color pool).
- Fail-stub noreturn modeling (driver): for functions where the exact
  historical regalloc model is unaffordable, the driver models fail-stub
  noreturn calls as not falling through (the faithful model — the trap path
  never resumes). The exact model chains liveness backward through the whole
  end-of-function stub run (O(stubs^2) interference clique, O(nodes x stubs)
  live-set memory), so the scalable model triggers when the node count
  exceeds BIG_RA_INSNS (32768) or when failStubs x nodes exceeds 2M — node
  count alone misjudges stub-heavy unrolled functions (issue #367: 21K nodes
  with 1200 checks needed 8 GB; noreturn-modeled, well under 1 GB).
  SARCASM_BIG_RA=1 forces the scalable model for every function;
  SARCASM_BIG_RA=0 forces the exact historical model everywhere.
- `emit.luau`       — shared emission: reload elimination, spill bookkeeping, self-move
  dropping; per-arch render module supplies instruction text + prologue/epilogue.
- `build.luau`      — constructors for synthesized IR nodes.
- `numlabel.luau`   — GNU-as numeric local labels (`1:` / `1f` / `2b`): resolves
  f/b references and renames definitions to unique private symbols at parse time.
- `sarcasm.luau`    — driver: function splitting, orchestration, spill-slot packing,
  `as` invocation, CLI.
- `ABI-NOTES.md` / `ABI-NOTES-x86.md` — complete ABI references.

Per-architecture backends (`arm64_*` / `x86_64_*` pairs):
- `*_parse.luau`   — operand parser + `;!`/`#!` (x86_64) / `//!` (arm64) annotations
  (see "Annotation markers" in README.md: the recommended spelling is `#!` on x86_64
  and `//!` on arm64, with `;!` supported on both for backwards compatibility).
  x86_64 parses BOTH AT&T and Intel
  syntax into the common dest-first operand model. Both parsers accept GNU-as numeric
  local labels (`1:` may be defined repeatedly; `1f`/`1b` reference the next/previous
  definition, including as a memory displacement like `1f(%rip)`): numlabel.luau renames
  each definition to a unique private symbol and rewrites the references at parse time,
  so numeric labels work in branches and loops like any named label. A reference with no
  definition in the requested direction is rejected (`unresolved numeric label
  reference`). In Intel-syntax mode an AT&T-style parens operand field
  (disp(base,index,scale)) is rejected outright — "AT&T-style operand in
  Intel-syntax input (use [bracket] memory operands)": such a field would
  otherwise fall through to parseSym and RE-RENDER verbatim as
  valid AT&T memory syntax with Intel dest-first operand order applied and NO
  capability/bounds check (`movq (%rdi), %rsi` in
  Intel mode would emit an unchecked 8-byte store). Any field containing parens
  is rejected (covering the parseSym fallthrough, the numeric-prefix immediate
  path, and whitespace-dodged forms); the only legitimate parens in an Intel
  operand are the x87 stack-register name st(N).

  Constant expressions (x86_64): gas folds integer constant expressions at
  assembly time and real-world inputs rely on it (OpenSSL perlasm emits `subq
  $64+32,%rsp`, `movl 512-128(%rcx), %eax`, `movq $1<<4, %rax`,
  `K256+512(%rip)`), so the parser folds them itself (parseDispExpr — a
  tokenizer plus recursive-descent evaluator; no loadstring). Supported:
  decimal/0x-hex literals, + - * / % << >> (integer semantics; / truncates
  toward zero, >> is arithmetic), unary -/+, and parentheses. An immediate
  (`$`-prefixed in AT&T, bare digit-led in Intel) folds to (text, value) with
  the text canonicalized to the folded decimal, so every downstream consumer
  sees the constant; a memory displacement folds into the bare dispSym plus a
  constant dispVal (the renderer re-joins them, so `K256+512(%rip)` round-trips
  and `.Lx+100-52(%rip)` renders as `.Lx+48(%rip)`). A symbol may only stand
  alone or be added to/subtracted from constants — sym*2, sym-sym, -sym are not
  representable as one displacement — and anything malformed (`$64+`, `$foo(2)`)
  is a clean compile error, never the silent 0 that tonumber's nil used to
  produce (which the frame analysis read as a 0-byte stack adjustment).
  Numeric local label references (`1f`/`2b`) pass through as symbols for
  numlabel.luau, and @PLT/@GOTPCREL decorations are split before evaluation.
  Unary bitwise NOT is supported too (`andl $~15, %r10d` — gas's `~x = -x - 1`,
  exact in integer range; aes-gcm-avx512 uses it).

  Encoding-hint pseudo-prefixes (x86_64): a leading `{vex}`/`{vex2}`/`{vex3}`/
  `{evex}`/`{np}` group (OpenSSL perlasm's `{vex} vpmadd52luq ...`, which
  forces a VEX rather than EVEX encoding of an instruction that has both) is
  STRIPPED at parse time — the hint changes only the encoding, never the
  semantics, so the renderer emits the plain spelling and gas picks an
  equivalent encoding. An unrecognized `{...}` prefix stays a parse error.

  Data-directive decoding in function bodies (decodeByteInsns): OpenSSL's
  perlasm emits many instructions as raw data directives (legacy-gas
  workarounds) — every function ends with `.byte 0xf3,0xc3` (rep ret), CET
  entry points are `.byte 243,15,30,250` (endbr64), locked RMWs are a `.byte
  0xf0` line joined to the spelled instruction, the SHA-NI/AES-NI/movbe/mulx/
  vmovdqu/sha512-ni bodies are raw encodings, the aesni-xts EVEX forms
  likewise, and `.long 0x9066A4F3` is a rep movsb plus its 2-byte nop pad.
  decodeByteInsns rewrites RUNS of adjacent data directives — `.byte`,
  `.word`/`.short`/`.2byte`, `.long`/`.int`/`.4byte`, `.quad`/`.8byte` — into
  the instructions those bytes encode: each directive contributes its values
  in LITTLE-ENDIAN byte order (`.long 0x9066A4F3` → f3 a4 66 90). Only plain
  integer literals are accepted (decimal / 0x-hex / 0b-binary, optionally
  negative, in range and exactly representable — hex values are parsed as
  TEXT so an 8-byte constant such as a movabsq immediate is byte-exact; a
  symbolic expression, relocation or out-of-range value keeps its data
  spelling). At parse time every decoded byte sequence is re-parsed through
  the canonical AT&T spelling via parseInsnText, so a decoded instruction is
  indistinguishable from a spelled one downstream. Two matchers compete
  greedily (longest match wins; ties go to the table): a fixed table of whole
  instructions (plus the 0xf0 lock join and the no-op filler prefixes
  0x66/0x67/0x3e/0x2e/0x90 — 0x64/0x65 fs/gs are never dropped, they change
  addressing; a 0x67 decodes only as the standalone padding nop, never in
  front of a real instruction), and a comprehensive pattern decoder
  (matchInsn) that walks ModRM/SIB/displacement/immediate shapes across the
  whole legacy one-byte map (the ALU groups, mov variants, inc/dec/push/pop,
  test/xchg, lea, shifts/rotates, imul/mul/div/idiv, the flag ops
  clc/stc/cmc/cld/std/sahf/lahf, string ops incl. rep forms, int3, setcc,
  loop/jrcxz, short/near jcc and jmp), the 0F two-byte map (jcc near, setcc,
  cmovcc, movzx/movsx, imul r,r/m, bt/bts/btr/btc (reg and imm forms),
  bsf/bsr, popcnt/tzcnt-class F3 forms, shld/shrd, cmpxchg/xadd, bswap,
  cmpxchg8b/16b, rdrand/rdseed, rdtsc/cpuid/xgetbv/monitor/mwait/pkru and
  the sgdt/sidt/sldt/str family), the 0F 38 map (movbe, crc32, ptest,
  movntdqa, the SSSE3/SSE4.1 packed-integer families), the 0F 3A map
  (palignr, pextr*/pinsr*, extractps/insertps, blend*/dpps/dppd/mpsadbw,
  pclmulqdq, aeskeygenassist, sha1rnds4), the legacy SSE/SSE2/SSE3/SSE4.1
  FP-and-packed maps with their 66/F2/F3 prefix selectors, the same VEX
  3-byte shapes as before (vsha512rnds2/msg1/msg2, mulx, vmovdqu) and the
  narrow EVEX form (vpshrd*-imm). Soundness rules: every byte of a run must
  be consumed by exactly one decoded instruction whose text re-parses
  cleanly (a partially decodable run keeps its ORIGINAL directives — a
  partial decode is never emitted); prefixes are never dropped where they
  change semantics (fs/gs and a mid-run 0x67 make the run undecodable);
  branches decode only when the target is an instruction boundary INSIDE the
  same run (a synthetic `.Lsarcasm_byte<N>` label is planted there — a branch
  out of the run or into the middle of an instruction leaves it data); call
  and far-control transfers, RIP-relative and baseless absolute forms are
  not decoded (a data run has no symbol to name a target); a lock byte
  joins the next instruction (in-run bytes get the spelled `lock` prefix, a
  lone `.byte 0xf0` run joins the spelled instruction following the run).
  An annotation on the run TRANSFERS to the first decoded instruction
  (`.long 0x9066A4F3 #! stack buffer (...)` decodes to an annotated rep);
  two or more annotations on one run are ambiguous and keep it data.
  Anything unmatched — genuine data, literal pools, jump tables — stays
  data, and the downstream "data in a function body" rejection fires exactly
  as before. Decoded instructions that sarcasm's classifier rejects (e.g. a
  decoded `syscall`) fail with the classifier's precise per-instruction
  message rather than the data-in-body one — the asm author wrote real code,
  and that is the error they get.

  Annotation markers and comments (both parsers — see README.md's "Annotation
  markers" for the user-facing contract): a line is split into code + annotation
  body at the EARLIEST annotation marker outside a string literal — `;!` on both
  architectures, plus `#!` on x86_64 and `//!` on arm64 (the recommended
  spellings). Every string-aware scan honors `\"` escapes: inside a string
  literal the character after a `\` is skipped, so `"a \" ;! b"` is one
  ordinary string whose `;!` is inert (and, on arm64, a `//` inside such a
  string is not a comment); outside strings `\` is an ordinary character with
  no quoting power. The interplay with comments is per-architecture, and in
  both directions the invariant is that comment and string-literal text can
  never fabricate an annotation:
  - x86_64: a single string-aware scan (splitAnnotation) walks the line; a `#`
    NOT immediately followed by `!` starts a comment that ends the line with NO
    annotation (so `# use ;! load ptr here` stays inert), `#!` or `;!` splits the
    line, and the body is then run through the ordinary comment stripper
    (stripComment), so a trailing `#` comment inside the body is removed.
    `//!` is NOT a marker here: it stays in the code part
    and fails to parse ("cannot parse line: //! ...").
  - arm64: comments are removed from the WHOLE text before line splitting
    (stripComments: `//` to EOL, inline and multi-line `/* ... */`, both
    string-literal aware, each replaced by a single space so token separation is
    preserved, with newlines kept so line numbers still line up). `//!` is
    emitted VERBATIM by that pass — it is a marker, not a comment — so the
    subsequent marker split finds it, while a later `//` on the same line is
    still stripped (arm64 bodies are verbatim: no further comment stripping
    happens inside a body). Block comments win: `/* //! load ptr */` is a
    comment, not an annotation. `#` is NOT a comment character here (it
    introduces immediates), and `#!` is NOT a marker, so `#!` text stays in
    the code part and produces an ordinary parse error.
- `*_isa.luau`     — instruction semantics: register defs/uses, control flow. On
  x86_64 this is also where the implicit-register GPR instructions are MODELED:
  div/idiv (implicit rdx:rax dividend use, quotient/remainder def), mul and
  1-operand imul (rax use, rdx:rax product def), mulx (implicit rdx source,
  not written), cmpxchg (implicit accumulator RMW alongside the explicit
  destination RMW), cmpxchg8b/cmpxchg16b (the implicit expected-value RMW
  pair edx:eax resp. rdx:rax and the implicit new-value source ecx:ebx resp.
  rcx:rbx — all four pinned), the cqo/cdq/cwd sign-extends (rax use, rdx def),
  and the zero-explicit-operand implicit-only family (cpuid, rdtsc/rdtscp,
  xgetbv, rdpkru, wrpkru, monitor, mwait) — all name their implicit rax/rdx
  effects with implicit def/use operand tables the web
  analysis connects to the surrounding code; codegen's emitPinned then pins
  them to the physical registers with synthesized moves AROUND the instruction
  (the reaching webs of the implicit-use registers are copied into physical
  rax/rdx before it, the result webs copied back out into fresh webs after it
  — regalloc coalescing makes the copies free when the user already wrote
  rax/rdx), and the emitted instruction shows only its explicit operands (the
  implicit-only family renders as the bare mnemonic). monitor's implicit rax
  address is deliberately NOT modeled as a memory operand: MONITOR does not
  access memory, so there is nothing to bounds-check — a wild address can
  only fault, an uncatchable-signal safe halt the safety model accepts. An
  explicit operand naming a pinned register renders as the fixed physical
  register, keeping it in sync with the pin. cbw/cwde/cltq need no pinning:
  codegen rewrites them to a renameable movsxx on the rax web. xchg is modeled
  with the same pin machinery: BOTH register operands are read and written (each
  receives the other's value), so classify creates a fresh def-site table per
  register (the def of rax's web must receive rcx's value — a crossing the
  plain web/RMW model cannot express), emitPinned
  copies both webs into their physical registers, the passthrough xchg swaps the
  physical registers, and each physical register is copied back out into its
  register's fresh web; xchg with a MEMORY operand is an implicitly LOCKED
  read-modify-write in hardware and is rejected ("implicitly locked
  read-modify-write"), as is any non-GPR operand pair (rsp/xmm exchanges). bswap
  is a use+def RMW of its ONE register web passed through raw — and only in
  its r32/r64 forms:
  the 16/8-bit spellings are not encodable (an 8-bit byte swap would be a
  no-op; gas: "invalid instruction suffix for `bswap'"), so `bswapw %ax` and
  `bswapb %al` are rejected at classify ("bswap requires a 32-bit or 64-bit
  register operand (bswapw/bswapb are not encodable)") instead of dying in the
  temp .yolo.s; movbe is MODELED like an ordinary mov load/store — the
  byte-swapping load (`movbeq (%rsi), %rax`: def of the destination, the
  memory operand on the normal bounds-checked path) and store (`movbeq %rax,
  (%rsi)`: use of the source) pass through verbatim; the swap is a
  register-value transformation the web model need not see (like bswap). The
  register-to-register spelling (not a baseline x86-64 encoding) and movbeb
  (an 8-bit byte swap is a plain move; not encodable) are rejected cleanly.
  shld/shrd (double-precision shifts) are modeled exactly: the destination is
  a true RMW (the unknown-mnemonic fallback used to model it as a pure def,
  silently dropping the destination's contribution to the result), the source
  is a plain use, and the count is an immediate or %cl. A register-count
  shift/rotate (`shlq %cl, %rdx` & co, incl. shld/shrd with a %cl count and
  rcl/rcr, now in ALU2) pins the count web to physical rcx via emitPinned —
  %cl is the only register-count encoding in the ISA, and left renameable the
  allocator colored it anywhere (the emitted `shlq %sil, %rdx` failed to
  assemble — the aes-cfb-avx512 miscompile). A spelled non-%cl count register
  is rejected at classify. Multi-byte padding NOPs (nop/endbr64/nopw/nopl)
  are a zero-effect
  class: baseMnemonic maps them all to "nop" (no def/use effects), the frame
  rewrite passes them through verbatim (their operand — `nopw 0x0(%rax,%rax,1)`
  — is a dummy encoding hint, NOT a memory access, so it must not be
  bounds-checked or virtualized), codegen's lowerSpecial skips the access check
  for them, and the renderer normalizes the bare forms (which gas rejects with
  "invalid instruction suffix") to plain `nop`. The cache-line management
  family clflush/clflushopt/clwb is memory-neutral like prefetch (the fp
  table's noCheck): they move no data to or from the processor — they
  invalidate/write-back the addressed line in the cache hierarchy, which
  changes nothing the checker models — so a wild address can only fault, an
  uncatchable-signal safe halt the safety model accepts (the same reasoning as
  monitor; unlike clzero, which WRITES zeros to memory at rax and stays
  rejected). On arm64 this
  is where the NEON/FP semantics live: per-mnemonic def/use classification
  (the VEC_PURE_WRITE / VEC_DST_READ / lane-insert families, fmov's
  GPR<->vector roles, the safe unknown-mnemonic default — read all NEON
  operands, provide nothing), vecEffects for the width-liveness vector
  saves, the NZCV flag-use/flag-def tables (adcs/sbcs are load-bearing
  read+write), the SVE/SVE2 handling (checkSve as the fail-closed backstop
  behind arm64_dotinst's SVE decode/bind — see the arm64_isa bullet below),
  and the LSE_KIND table classifying
  the LSE RMW / cas / casp / load-store-exclusive families — including the
  cas/casp pin modeling (the compare register — and casp's data pair — are
  architectural read-modify-writes pinned to their written physical
  registers, the arm64 counterpart of x86_64's cmpxchg accumulator; the
  hardware encodes a pair as one even register number).
- `x86_64_fp.luau` — the x86_64 FP/SIMD knowledge module, consulted by the isa
  classifier (def/use modeling + rejections), the codegen (checked-access
  width/alignment), and the frame policy (stack-slot widths). Its substance is
  a set of width RULES over the SSE/AVX/AVX2/AVX512 surface, not a flat
  per-mnemonic table:
  * Per-family memory access widths/alignments cover the scalar and packed FP
    forms, vector moves, MMX, x87, AES/SHA/PCLMUL/GFNI crypto, opmask k moves,
    and fxsave/fxrstor (=512), plus the exact-width GPR classes (sgdt/sidt=10,
    sldt/str/smsw=2, lss/lfs/lgs = destination size + 2-byte selector;
    movnti = the source register's width, never a guessed default;
    lzcnt/tzcnt/popcnt and BMI/bsf/bsr memory sources = the destination GPR's
    byte width; xadd RMWs BOTH explicit operands; adcx/adox = the destination
    width; crc32 = the crc SOURCE width from the b/w/l/q suffix, source
    register, or PTR annotation, with an illegal destination/source width
    combination rejected cleanly).
  * Derived widths wherever a rule exists instead of entries: an embedded
    broadcast `{1toN}` reads one element; vpbroadcast memory sources read the
    exact element width 1/2/4/8; truncating/saturating vpmov stores read the
    source vector bytes / element ratio; vcvtps2ph/vcvtph2ps read half width
    on the ph side; widening converts read half or quarter the destination
    width. The full-width classes (vpermi2*/vpermt2*, unmasked
    expand/compress, VNNI dot products, vdbpsadbw, IFMA multiply-adds,
    vcvtpd2uqq) ARE exact entries, because a suffix rule would mis-pin them.
  * The ss/sd/ps/pd scalar-width suffix rule EXCLUDES p-stem mnemonics: after
    the optional 'v', a stem starting with 'p' is the packed-INTEGER family,
    where a trailing "sd"/"ss"/"ps"/"pd" is part of the NAME — so the whole
    "sd"-ending packed class falls through to the p-family pattern at FULL
    vector width instead of being under-checked at 4/8 bytes, closing that
    under-check class generically (scalar FMA keeps its width:
    vfmadd231sd's stem is "fmadd231" -> 8).
  * The packed AVX512-FP16 suffix ph resolves to full vector width (like
    ps/pd); the SCALAR sh forms are deliberately NOT matched — a rule-derived
    width would be wrong for the GPR-mixing scalar-half converts
    (vcvtusi2sh's integer source is m32/m64) and would leave vcvtsh2si's GPR
    destination unmodeled — so every sh form stays unknown and a
    memory-operand one rejects cleanly.
  * NARROWING converts (vcvtpd2ps & siblings) are SIZE-DRIVEN, because the
    destination register class does not determine the memory source width:
    the width comes from the Intel PTR annotation or the AT&T x/y(/z) source
    suffix; a bare unsized memory form is accepted only when the destination
    class is unambiguous (vcvtpd2ps (%rdi), %ymm0 ⇒ m512) and is otherwise
    rejected cleanly ("unsized memory operand is ambiguous; use a size suffix
    or PTR annotation") before anything gas would fail on is rendered; an
    illegal PTR size or suffix/destination combination rejects cleanly too;
    the renderer synthesizes the source-width suffix for a bare mnemonic with
    a sized memory operand.
  * GPR def/use roles of mixed GPR/vector instructions: the vpbroadcast
    GPR-source forms READ the source GPR; the vcvtusi2ss/sd GPR source and
    reverse vcvtt*/vcvt*2usi GPR destination are modeled.
  * The authoritative-width rule: the resolved ISA-fixed width never defers
    to an Intel PTR size annotation — a contradicting annotation REJECTS, on
    the heap and stack paths alike; only the size-driven widths (x87 PTR
    fallback, cvtsi2ss/sd integer source, narrowing converts) take their
    width from the annotation.
  * Masked-access metadata (fp.maskedAccessInfo): the supported {k}-masked
    vector moves, truncating stores, expand/compress forms, {k}-masked ALU
    memory SOURCES (AVX-512 fault suppression reads the memory operand only
    for lanes whose writemask bit is set, at the operation's natural element
    granularity — an EVEX integer p-family or packed-FP mnemonic with a
    trailing element letter b/w/d/q/ps/pd, e.g. rsaz-avx512's
    `vpsubq .Lmask52x4(%rip),%ymm3,%ymm3{%k1}`) and the AVX2
    vmaskmov/vpmaskmov forms get (element, lanes, vecsize, contiguous)
    metadata for the transform's mask-aware check; masked forms of anything
    else (incl. masked ALU shapes whose element is undeterminable), {%k0},
    and {k}-masked stack accesses stay rejected.
  * The unsafe-instruction reject list (each entry's reasoning lives under
    Limitations): privileged/system instructions, string ops and non-lock
    prefixes, gather/scatter, maskmovdqu, xsave/x87-state saves, implicit-GPR
    families (pcmpestri/pcmpistri, umwait/tpause), umonitor, AMX tiles, far
    control transfers, FSGSBASE/swapgs, TSX, CET notrack/setssbsy, SGX
    encls/enclu/enclv, skinit.

  Segment-register WRITES are rejected (the parser classifies
  %es/%cs/%ss/%ds/%fs/%gs as their own operand class, rc="seg", so the
  destination is visible; a bad selector raises an unconverted hardware
  fault). PUSH/POP of a segment register is rejected with its OWN message
  ("push/pop of a segment register is not supported (it transfers the segment
  selector, which the checker does not model)") — a push only READS the
  selector and a pop's selector load rides the stack push/pop machinery,
  while genuine selector writes keep the write-specific message. Plain
  selector READS (`movl %fs, %eax`) pass through: the destination web is
  defined with the selector's value, which is sound (the emitted instruction
  writes the web's allocated register); segment-QUALIFIED memory operands
  (`%fs:0x28`, Intel `fs:[0x28]`) still parse as symbolic displacements and
  keep their rejections.
- `*_frame.luau`   — frame policy: drop the input's frame setup/teardown, virtualize
  stack-pointer/frame-pointer-relative slots, reject stack-address escapes (on
  x86_64 an escaping FIXED frame is instead promoted to a GC region — see the
  frame section's escape-promotion subsection). (arm64
  also virtualizes NEON/FP stack slots into the raw-byte GPR slot webs — including
  the AAPCS callee-saved d8-d15 writeback save/restore forms — and keys
  x29-relative frame-slot accesses at `fpAnchorCoord + off`, where the fp anchor
  coordinate `fpAnchorCoord = frameSize - establishmentDepth + delta` is the frame
  coordinate of the byte x29 names, derived per-statement from the body's own
  frame-pointer establishment (the CFG fixpoint tracks it alongside the net sp
  adjustment); the establishment must be stable and dominating, and unprovable
  anchors (conflicts, path divergence, synthesized-only, unreachable
  establishment, register-delta establishment) reject fail-closed — see the x29
  anchor rule in the arm64 stack-words subsection; see also the arm64 NEON
  subsection of the frame section.)
- `*_codegen.luau` — per-arch instruction emitters (neutral micro-ops) for the transform.
  (arm64 includes the checked-access width/alignment model: NEON
  single-/multi-structure sizing with arrangement validation, pair forms,
  element-size alignment for arranged vector accesses (issue #390: the
  arrangement's ELEMENT size, 1 for the whole-register and
  single-structure replicate/lane forms, 8 kept for 16+-byte GPR pairs,
  natural alignment for the LSE/LLSC/exclusive atomics), and the
  liveness/width-aware vector save/restore expansion around injected
  runtime calls.)
- `*_render.luau`  — render IR back to assembly with colors; synthesize the Fil-C
  prologue/epilogue/frame layout. (x86_64 always emits AT&T output.)
  x86_64_render additionally emits instructions the SYSTEM ASSEMBLER may not
  know as `.byte` directives (BYTE_EMIT): baselines as old as binutils 2.38
  (Ubuntu 22.04) do not know SHA512-NI (vsha512rnds2/vsha512msg1/vsha512msg2)
  or SM3/SM4 (vsm3rnds2/vsm3msg1/vsm3msg2/vsm4key4/vsm4rnds4), both of which
  OpenSSL perlasm uses. Their VEX 3-byte encodings are emitted byte-for-byte
  (deterministic — vector registers are never reallocated, and a memory
  source's base/index resolve through opTemp like any rendered operand;
  verified against the binutils 2.42 opcode table and disassembler), with the
  spelled instruction riding along as a comment. vsha512msg1/msg2 are the
  two-operand forms (vvvv encoded as ~0; msg2's source is ymm/m256, msg1's
  xmm/m128); vsm3msg1 is the NP form, vsm3msg2 66, vsm4key4 F3, vsm4rnds4 F2,
  all at 0F38 DA. The operand-shape validation rejects the vector classes the
  encoding cannot name (zmm / 16-31 registers) with a clean sarcasm error.
- `*_glue.luau`    — getter/FO/2ET/origins/access-origin/alias link & run, plus the weak
  callsite resolver thunk for called externals. (x86_64: the 2ET generic-entrypoint
  thunk skips the actual-vs-expected argument-size check for zero-argument signatures —
  `actual <= argBytes - 1` would be `actual <= -1`, i.e. unsigned-always — matching
  clang's thunk, which has no check there; the thunk is a weak symbol that must remain
  link-compatible with clang's.)

NOTE (x86_64 vs arm64 CC packing): BOTH fast-CC packings are DENSE — a scalar arg
consumes one register slot, a pointer arg two consecutive slots. x86_64 packs from rdx
across rdx,rcx,r8,r9 and passes further words on the stack as densely packed 8-byte
slots in declaration word order (word w >= 4 at `8*(w-4)(%rsp)` in the caller's
outgoing-args area), which sarcasm marshals in BOTH directions (see the entry-unpack
and callsite-marshalling notes); arm64 packs from x2 across x2..x7 and passes further
words on the stack the same way (word w >= 6 at `[sp, #8*(w-6)]` in the caller's
outgoing window), which sarcasm marshals in BOTH directions too (see the arm64
stack-words subsection below) — GPR argument-word marshalling is unbounded, but
every signature is ultimately bounded by the signature-number encoding (the
entry symbol embeds `1 + Ret + 133*Arg`, sig.luau, computed in double precision:
past 2^53 it stops round-tripping, and from 1e21 up it renders in scientific
notation and the file fails at `as` time — see the arm64 stack-words
subsection's encoding-ceiling bullet); the FP caps (xmm0..xmm7 / v0..v7) still
apply.

NOTE (historical alloca regions): the `;! alloca`-driven GC-allocation regions
(fixed-size `alloca result size=N` regions and dynamic `alloca size/result` regions,
with the `regionRedirect` address-math redirection and the arm64/x86_64
alloca-base normalization) were removed with the annotations. The only region
source left is the fixed-frame escape promotion (D9), which rides the same
`regionOf`/`regionRedirect` machinery — the promoted region covers the fixed
frame ABOVE the body's outgoing stack-argument band (that band is calling
notation, not GC state), and region keying for an sp-based operand at a static
depth is depth-normalized (`disp + D0 - d`); see the frame section's
"fixed-frame escape promotion" subsection. Stack allocation is spelled with the
`.alloca` directive, which never touches sp and needs no regions.
An indexed region lea (`lea D(%rsp,%idx,s),%r` with the static displacement
in the region) redirects exactly like its non-indexed form: the value rides
the region pointer with the index preserved, and the result shares the
region's capability — the single-step spelling of the sanctioned two-step
idiom (`lea D(%rsp),%t` seeding the pointer, then `lea (%t,%idx,s),%r`),
with identical behavior. The dynamic index is covered by the runtime bounds
checks at every use (fail-closed: an out-of-region index traps there).

## Core stages

### lift.luau — asm -> IR over register "webs"
Faithful reallocation of the whole GPR file requires turning physical-register live
ranges into virtual temps. Approach (no full SSA needed):
1. Build CFG (reuse regalloc.buildCFG shape).
2. Reaching-definitions dataflow per physical GPR.
3. Union-find "webs": union each use with every def of the same reg that reaches it.
   Entry pseudo-defs for CC input regs (ARM64 example: x0=myth, x2/x3=arg0 iv/lower,
   x4/x5=arg1, ...). Each web = one temp id.
4. Emit copies at CC boundaries so precolored physical webs stay tiny:
   - entry: `vMyth = x0`, `vArg0iv = x2`, `vArg0lo = x3`, ...
   - call:  move args into the arg registers (precolored), call, move results out to
     virtuals.
   - return: move the ret virtual into the result register (+ lower if ptr), flags in
     the flags result.
5. Each IR insn keeps its mnemonic + operands, with reg operands replaced by
   `{temp=id, width=..}` refs so the emitter can substitute the assigned color.
   Spill-slot ld/st (within the input frame) become copies to/from a spill-slot temp
   ("spill slots as locals").

### frame.luau — prologue/epilogue recognition
Matches the canonical prologue (ARM64: `stp x29,x30,[sp,#-N]!` or `sub sp,sp,#N` + `stp`
saves + `mov x29,sp`; X86_64: `push %rbp`/`mov %rsp,%rbp`/`sub %rsp` + callee-saved
pushes, `leave`, `endbr64`) and the symmetric epilogue. Records N, the callee-saved set,
and the spill-slot region. On X86_64, rbp-relative displacements are normalized to
rsp-relative frame offsets via frameSize when rbp is the frame pointer (rbp = rsp +
frameSize), and slots are KEYED by that normalized offset — so `-8(%rbp)` and `8(%rsp)`
(addressing the same byte with a 16-byte frame) share one slot web, while `-8(%rbp)`
and `-8(%rsp)` (different bytes) stay distinct. Distinct-width slot accesses whose
real-memory bytes overlap (a 4-byte store at rbp-52 over an 8-byte value at rbp-56)
are modeled as independent webs — the aliasing is not modeled (compilers do not
emit overlapping slot traffic). Any remaining stack access outside the analyzed
frame [0, frameSize) is rejected (on X86_64 the range is extended down by the
128-byte SysV red zone for rsp-relative and normalized rbp-relative offsets alike —
with rbp = rsp + frameSize, an rbp-relative d in [-frameSize-128, -frameSize), e.g. a
leaf function's `-8(%rbp)` with no `subq` at all, IS the red zone), as is taking the
address of the stack frame at all
(e.g. `add xD, sp, #k` / `leaq 8(%rsp), %rax` / `movq %rsp, %rax` — safety cannot be
proven; x86_64's one exception is a lea INTO the fixed frame, which promotes the
frame to a GC region instead of rejecting — see the escape-promotion subsection
below).
sarcasm SYNTHESIZES its own frame regardless (for the SOV check + filc_frame push +
callee-saved for the new allocation), discarding the input's frame ops.

#### x86_64: fast-CC stack argument words and SysV stack arguments

The x86_64 fast CC packs the first FOUR GPR argument words into rdx,rcx,r8,r9 (a
pointer arg is two words: intval + lower, and one can straddle the r9/stack
boundary); argument words beyond the fourth travel on the stack as densely packed
8-byte slots in declaration word order — word w (0-based, w >= 4) at `8*(w-4)(%rsp)`
in the caller's outgoing-args area (verified against pizlonated clang callers,
callees and 2ET thunks for 5..14-word signatures; the outgoing area is 16-byte
aligned at the call, and clang reads incoming word pairs with movaps). sarcasm
marshals those words in BOTH directions, so there is no marshalling-side GPR
arity limit (FP args stay bounded at 8: xmm0..xmm7); signatures are still
bounded by the shared signature-number encoding — the ceiling is
arch-independent (see the encoding-ceiling bullet in the arm64 stack-words
subsection below):

- **Entry unpack (transform).** Arg k's dense word index s (FP args consume no
  dense words) selects the source: s < 4 — the dense CC register, copied into the
  arg's yolo SysV register web exactly as before; s >= 4 — an INCOMING stack word
  at `[entry_rsp + 8 + 8*(s-4)]` (above the return address, read-only), loaded by
  `cg.loadInArg`. Because the load renders after the prologue, its displacement is
  computed at RENDER time from the final layout (`layout.total + 8*#calleeSaved +
  8 + 8*(s-4)`; the node carries `inArgWord`, emit.luau hands renderInsn the rc).
  This is the double mapping the yolo ABI needs: e.g. `void(ptr,ptr,size_t)`
  delivers p1.iv=rdx, p1.lo=rcx, p2.iv=r8, p2.lo=r9, size=`[rsp+8]`, while the
  body's SysV placement wants p1=%rdi, p2=%rsi, size=%rdx — so %rdx is loaded
  from `[rsp+8]`.

- **SysV stack arguments at entry (x86_64_frame).** The 7th and later
  integer-class yolo arguments arrive at `8+8i(%rsp)` at entry — ABOVE the
  caller's frame, which the bounds check rejects. Their entry-time READS are
  redirected: a direct `%rsp`-based read at a provable rsp depth d (address
  `entry_rsp - d + disp == entry_rsp + 8 + 8i` — the prologue shapes
  `movq 8(%rsp),%reg` / `movd 8(%rsp),%xmm5`, and compiler-style reads above an
  established frame), or a read THROUGH a register that parked the entry rsp
  (`movq %rsp,%reg` / `leaq 0(%rsp),%reg` — the aesni_ocb/bn_mul_mont_gather5
  shape), which the prologue rsp-save map (smap) now records for ANY register
  when the signature has stack arguments (a caller-saved save still cannot
  recover %rsp, and any non-argument use of the aliased register stays
  rejected). GPR-class reads are rewritten to a VIRTUAL argument-slot web (a
  dedicated pseudo-register band), which the entry unpack seeds from the same
  incoming fast-CC word — including the capability lower for a pointer argument,
  so pointer flow propagates exactly like a register argument. FP/vector reads
  (they cannot name a GPR pseudo-register) instead MATERIALIZE the incoming
  words into a reserved frame area (yoloBytes in computeLayout, filled by the
  entry unpack, 16-aligned so movaps-class pair reads keep their alignment);
  analyzeFrame reserves it exactly when an FP read exists. Stores to the
  incoming argument area stay rejected, as are reads of the return-address word
  or beyond the declared arguments.

- **Callsite marshalling (transform).** Mirror image: dense words 0..3 move
  into the CC registers; words 4+ are stored into the outgoing-args area at
  `8*j(%rsp)` before the call — exactly clang's placement. The stores execute
  inside an outgoing stack-arg window (`cg.beginStackArgs(N)`/`endStackArgs(N)`,
  N a multiple of 16): rsp is dropped over the area BEFORE the stores and
  restored right after the call, BEFORE the exception-flag test (the flag rides
  %al, which add/sub do not touch), so both the normal and the exception path
  see a balanced stack, and the GC sees the same filc_frame throughout (the
  frame pointer at myth+16 never moves). Any spill reloads regalloc inserts for
  the stores' sources land INSIDE the window, so rewriteSpills stamps them with
  the shift (node.spillShift, kept unshifted in spillOff for slot packing and
  reload elimination) and renderInsn re-bases them. A 7th+ integer argument's
  VALUE comes from the body's own outgoing-args area — an ordinary frame slot
  (the compiler-style placement: outgoing argument o at `8*o(%rsp)`), connected
  to the call by reaching-definitions. The slot key is DEPTH-AWARE
  (`callArgSource`): a call at a static rsp depth d keys its k-th outgoing stack
  word at `SLOT_BASE + 8*(n-6) + (D0 - d)` (n the integer-class word index, D0
  the frame base depth — the store of outgoing word o keys the frame slot
  model's coordinate `disp + D0 - d`, so the call's use must key the same
  normalized coordinate or reaching definitions never connects them; the
  pre-fix behavior, a fixed `SLOT_BASE + 8*(n-6)`, was valid only at D0-depth
  calls, and a call at any other static depth marshalled the slot's
  never-defined entry temp — a null capability lower, so the callee panics
  "cannot write pointer with null object" on a stack-passed pointer). Clone
  callsites apply the clone compensations (the localcall +8 rule's -8, the B2
  band), keying exactly what their cloned stores key, and prologue statements
  stay keyed at the plain band. The same keying serves direct calls, indirect
  calls, and the generic buffer-CC path (one `callArgSource`). An outgoing word
  whose slot coincides with an outstanding push's save slot is keyed at the
  PUSHED register instead — see the frame section's escape-promotion subsection
  for the alias model and the redefined-save rejection. A stack-resident pointer
  LOWER word is
  re-read from the argument's GC root slot (a fixed frame offset, 16 + 8*index,
  always current — every lower is rooted where its web is defined) instead of
  from the lower web: lower webs are no-spill, so keeping one live per pointer
  argument up to the call would run the allocator out of registers at roughly
  ten pointer arguments.

- **Glue (x86_64_glue).** The 2ET generic-entry thunk loads words 4+ from the
  buffer into the outgoing area through the same sub/add window (hand-written,
  so no spill concerns). The callsite resolver thunk stashes only the
  register-resident words in its hold pool (at most 4 — the pool's size):
  on the fast path the incoming stack words flow through to the callee IN PLACE
  (same signature, same placement, and the getter call touches no stack above
  its return address); on the generic buffer-CC path they are read back from
  the incoming stack area above the thunk's pushed saves.

#### arm64: fast-CC stack argument words and AAPCS stack arguments

The arm64 fast CC packs the first SIX GPR argument words into x2..x7 (a pointer arg is
two words: intval + lower, and one can straddle the x7/stack boundary); argument words
beyond the sixth travel on the stack as densely packed 8-byte slots in declaration
word order — word w (0-based, w >= 6) at `[sp, #8*(w-6)]` in the caller's outgoing
window. The geometry is simpler than x86_64's: `bl` pushes NO return-address word (it
rides x30) and there is no dynamic frame alignment, so an incoming word sits at
`[entry_sp + 8*w]` — after the synthesized prologue (`sub sp, sp, #layout.total`, the
callee-saved pairs stored INSIDE the frame), at `[body_sp + layout.total + 8*w]`,
static and always (the `ldr`'s scaled-imm12 encoding caps the displacement at 32760;
deeper frames are a loud error). sarcasm marshals those words in BOTH directions, so
arm64 signatures have no marshalling-side GPR arity limit either (FP args stay
bounded at 8: v0..v7):

- **Signature-number encoding ceiling (both architectures, pre-existing).**
  Marshalling is unbounded, but every signature is ultimately bounded by the
  signature-number encoding in sig.luau — `signature = 1 + Ret + 133 * Arg`,
  with `Arg = enc(t1..tn) = sum_i 11^(i-1) * (1 + t_i)` over the argument TYPE
  classes (int=1, float=2, double=3, ..., ptr=8), one base-11 digit per
  ARGUMENT (a two-word pointer still contributes one digit) — which emit.luau
  embeds in the entry symbol (`pizlonatedFIP<signature>_<name>`). The number is
  a double: it stays an exact integer through 2^53 = 9007199254740992 — 14
  all-`long` / 13 all-`ptr` argument words; past that it stops round-tripping
  (two signatures can collide onto the same entry symbol) but the file still
  assembles. `tostring` prints integral doubles as full decimal integers below
  1e21, so files still assemble through 19 all-`long` / 18 all-`ptr` / 18
  alternating `long`,`ptr` argument words and fail at ONE more word: `tostring`
  switches to scientific notation (e.g. `pizlonatedFIP8.947574932603048e+21_f`)
  and `as` rejects the symbol ("Error: junk at end of line, first unrecognized
  character is `+'") while `sarcasm -S` itself still exits 0 (the default
  driver mode, which runs `as`, fails). FP arguments DO count toward the number
  (digit 3 per double), but only signatures with MORE THAN 8 FP arguments die at
  the FP cap before the encoding ceiling matters — a `long(double*8, long*14)`
  signature exits `sarcasm -S` 0 and only fails at `as` time on the ceiling. Together
  with that FP cap, this encoding ceiling is the only signature limit on both
  architectures — and it is arch-independent (verified identical on x86_64 with
  a cross assembler) and pre-existing.

- **Entry unpack (transform).** The SHARED machinery — s < 6 copies the dense CC
  register into the arg's yolo AAPCS register web (x0..x7); s >= 6 loads the incoming
  word at `[entry_sp + 8*(s-6)]` with `cg.loadInArg` (displacement
  `layout.total + 8*(s-6)`, patched at render time via node.inArgWord). A pointer
  straddling the boundary unpacks in both halves (register move + loadInArg) and
  roots like any pointer argument.

- **AAPCS stack arguments at entry (arm64_frame).** The 9th and later integer-class
  yolo arguments arrive at `[entry_sp + 8*i]` (arm64 AAPCS places the first stack
  argument AT sp — no return-address word) — ABOVE the caller's frame, which the
  bounds check rejects. Their entry-time reads are redirected: a load-like
  instruction reading `[sp, #frameSize + 8*i]` at the function's DEEPEST sp (or the
  same argument word at ANY depth — see below) with i < the declared AAPCS
  stack-argument count is rewritten to a VIRTUAL argument-slot web (the frame-shared
  yolo band), which the entry unpack seeds from the same incoming fast-CC word —
  capability lower included, so pointer flow propagates exactly like a register
  argument. Full-width, word-aligned sub-width (extending — `ldrb [sp, #96]`
  redirects when 96 is an argument word base, while `ldrb [sp, #97]` falls to the
  bounds check and rejects) and whole-word pair loads redirect; stores, RMW and
  NEON forms of the incoming area stay rejected, as do reads beyond the declared
  arguments, and the shared pointer-flow annotations (`;! load ptr` and family) are
  rejected on such a read (it is a virtual slot, not real memory). The redirect is
  DEPTH-AWARE: every sp-based access carries a frame coordinate
  `coord = off - cumAdj + frameSize` (off the statement's own sp-relative
  displacement, cumAdj the net sp adjustment tracked up to the statement — `sub sp`
  lowers, `add sp` raises, pre/post-index writeback pushes/pops count at their
  architectural value), and an access whose coord is at or above the frame size is
  an incoming/outgoing-band word at `entry + coord - frameSize` — recognized at
  ANY depth. So the spelling is NOT tied to one provable frame base: a read before
  the prologue works (`ldr x10, [sp]` first thing in a 9-argument function with
  frameSize 16 — coord 16 = band word 0 = argument 9), and a read at a
  mid-body depth keys by the byte it actually addresses (`ldr x10, [sp, #128]`
  after `stp x29, x30, [sp, #-96]!` + `sub sp, sp, #32` + `add sp, sp, #24`
  executes at net -104, so coord = 128 - 104 + 128 = 152 = band word 3 =
  argument 12 — while the pre-depth-aware pass keyed the same instruction off the
  plain displacement and read argument 9). At the deepest sp (cumAdj = frameSize)
  coord is the raw displacement, so every deepest-sp spelling keys exactly as
  before. A store into a DECLARED SCALAR band word redefines that argument's slot
  web (the caller's outgoing-window word the argument rode in on — bounded memory
  the function may lawfully reuse, e.g. as its own outgoing area for a call at a
  shallower depth); a store into a pointer-class band word rejects fail-closed
  (a raw store would leave the seeded capability lower stale), and band words past
  the declared arguments reject (the caller's frame proper). This redirect is still
  NARROW: it fires only for accesses spelled DIRECTLY against sp. Reads through
  x29 — the common frame-pointer idiom
  (`stp x29, x30, [sp, -16]!`; `mov x29, sp`; `ldr x0, [x29, #frameSize + 8*i]`,
  as real wolfSSL/OpenSSL arm64 asm spells it) — are NOT redirected: x29 is
  deliberately not a frame base for the incoming-argument probe (only sp is
  unambiguously the frame; see the sarcasm-rbpgpr-arm shape), so such a read
  fails the ordinary bounds check ("stack access outside the frame (sp offset
  ..., frame size ...): ldr x0, [x29, #...]" — verified with a 10-argument
  signature reading its 9th argument through x29). Reads through any other
  sp-alias register have no supported spelling either: the alias itself is
  rejected as a frame escape ("taking address of stack frame is not supported
  (cannot prove safety): mov x20, sp" — verified). This is strictly narrower
  than x86_64, which accepts reads through ANY register that parked the entry
  rsp (the prologue rsp-save map; `movq %rsp,%rbx` + `movq 8(%rbx),%rdi`
  redirects — verified). Read the 9th+ arguments sp-relative. There is no
  materialized FP area on arm64:
  FP/vector instructions can never read a yolo argument (all FP args ride v0..v7),
  so analyzeFrame returns no yolo base and the transform's FP-fill loop no-ops.

  **The x29 frame-slot keying rule (the fp anchor coordinate).** x29-based
  frame-slot accesses INSIDE the frame (loads, stores, pairs, sub-width forms,
  `.alloca` operands — every arm that used to key with the fpOffset assumption)
  key at `fpAnchorCoord + off`, where the fp anchor coordinate
  `fpAnchorCoord = frameSize - establishmentDepth + delta` is the frame
  coordinate (relative to the deepest sp, `entry_sp - frameSize`) of the byte
  x29 names: an establishment `mov x29, sp` executing at depth D sets
  `x29 = entry_sp - D` (anchor `frameSize - D`), and `add x29, sp, #imm` at
  depth D sets `x29 = entry_sp - D + imm` (anchor `frameSize - D + imm`). The
  anchor is tracked PER-STATEMENT by the same CFG fixpoint that tracks each
  statement's net sp adjustment (entry state: the synthesized prologue's fp;
  an establishment redefines it; everything else inherits; a CFG merge keeps
  equal anchors and POISONS differing ones or a synthesized-vs-body mix; poison
  stays poison), and `mov sp, x29` leaves it untouched — the reset's own
  post-reset depth is `frameSize - fpAnchorCoord`, the same value the reset
  machinery derived as `establishmentDepth - delta`, now expressed through the
  one anchor both consumers share. Guard rails, all fail-closed clean
  rejections: an anchor POISONED by conflicting establishments or path
  divergence ("x29's frame-pointer value is not provably consistent on all
  paths reaching this instruction (the body's frame-pointer establishments
  conflict across paths, or a path reaches here without establishing x29), so
  the frame slot this access names cannot be keyed"); a SYNTHESIZED-ONLY
  access (the body never establishes x29, so x29 still holds the synthesized
  prologue's fp — which is derivable, `add x29, sp, layout.fpOff` with
  `fpOff = layout.total - 16` puts it at `entry_sp - 16`, body coordinate
  `frameSize - 16`, but no corpus shape relied on that, so the access rejects
  instead of guessing) ("x29-relative frame-slot accesses require the function
  to establish its own frame pointer (`mov x29, sp` or
  `add x29, sp, #imm`), so the frame slot this access names cannot be keyed");
  plus the
  pre-existing establishment rejections (conflicting establishments, an
  unreachable establishment, an unstable feedback loop, and the
  register-valued `add x29, sp, <reg>` establishment whose delta is not
  provable). The gcc/clang idioms are corpus-neutral BY CONSTRUCTION: an
  establishment at the DEEPEST sp gives `fpAnchorCoord = 0` (`mov x29, sp`) or
  `= imm` (`add x29, sp, #imm`) — exactly the fpOffset the pre-anchor pass
  keyed with — so every currently-compiling establishment-at-deepest shape
  keys byte-identically (the sarcasm-fpoff-arm `add`-idiom and
  sarcasm-subword-frame-arm `fpgcc` shapes pin it). Only a body that
  establishes x29 and THEN lowers sp further keys differently — and there the
  fpOffset assumption was silently WRONG: it split the x29 and sp spellings of
  one physical byte across two slot webs, so the round-4 repro printed stack
  garbage with no diagnostic; keying at the anchor makes them ONE web
  (sarcasm-x29-depth-arm-att pins the repro, the consistent-arithmetic
  variant, and the gcc-idiom mixed-spelling shape; sarcasm-reject-x29-anchor-arm
  pins the synthesized-only and divergent-establishment rejections). Band
  reads via x29 STILL reject: the incoming-argument redirect stays sp-direct
  (x29 is deliberately not a frame base for the incoming-argument probe — the
  documented round-1/2 limitation, unchanged), so an x29-based access whose
  coordinate reaches the band fails the bounds check computed on that
  coordinate.

- **Callsite marshalling (transform).** Mirror image, with the SAME shared
  machinery: dense words 0..5 move into the CC registers; words 6+ are stored into
  the outgoing window at `[sp, #8*j]` before the call (`cg.beginStackArgs(N)` /
  `cg.endStackArgs(N)`, N a multiple of 16 so sp stays 16-aligned at the bl; the
  window restores right after the call, BEFORE the exception-flag test — the flag
  rides the w0 result register, which add/sub do not touch). Spill reloads/stores
  regalloc inserts inside the window are stamped with the shift (node.spillShift)
  and arm64_render.renderInsn re-bases them, exactly like x86_64. The 9th+
  integer-class argument's VALUE comes from the body's own outgoing area — keyed
  `SLOT_BASE + 8*(n-8) + (frameSize - cumAdj(call))` (the compiler-style placement:
  outgoing argument o at `[sp, #8*o]` relative to the sp the CALL executes at, so
  the outgoing word's frame coordinate is `8*o + frameSize - cumAdj` — arm64 has no
  push/pop model or clone bands, but it DOES track each statement's net sp
  adjustment (the same depth term the frame-coordinate keying uses), so the source
  resolves against the call's own depth: stores and calls at different depths key
  different slots, and a call at the function's entry depth sources its outgoing
  words from the incoming argument band above its frame — a declared argument
  sources its yolo slot web (the entry unpack seeded it and any body store into the
  band redefined it, so e.g. a 9-argument asm function that stores 99 at
  `[sp]` below a `sub sp, sp, #16`, calls, releases the sub, and calls again with
  42 stored at `[sp]`, forwards 99 then 42 — not 99 twice). A band word PAST the
  declared arguments is NOT rejected on this callsite-source path: only body-side
  STORES past the declared arguments reject (the frame rewrite's bounds check —
  "store into the caller's argument area / outside the frame"; band LOADS of
  undeclared words reject the same way), while a callsite whose signature needs
  band words the body never stored keeps the plain above-frame slot key and
  marshals the undefined web — pre-existing shared behavior, identical to x86_64
  and unchanged (sarcasm-call-big-arm/mismatch.s compiles on it). At the
  deepest sp (cumAdj = frameSize) the depth term is 0, so deepest-sp callsites key
  exactly as before. A stack-resident pointer LOWER word is re-read from the
  argument's GC root slot via `cg.loadFrameSlot` (fixed frame offset 16 + 8*index),
  exactly like x86_64.

- **Glue (arm64_glue).** The 2ET generic-entry thunk loads words 6+ from the CC
  buffer into the same outgoing window (buffer reads are x0-relative, unaffected by
  the window's `sub sp`; x8 is the dead scratch; the window closes before the
  exception-flag test). The callsite resolver thunk stashes only the
  REGISTER-resident words in its hold pool (at most 6 — the whole dense file
  x2..x7, well within the x20..x25 holds): on the fast path the incoming stack
  words flow through to the callee IN PLACE (the tail call restores sp to the
  thunk's entry sp — `bl` pushes no return address, so the incoming words sit
  exactly where the canonical fast entrypoint expects them, and the getter call
  touches no stack above its own frame); on the generic buffer-CC path they are
  read back from `[sp, #total + 8*j]` (total = the thunk's saved-register frame).
  A pointer straddling the boundary holds the intval and reads the lower from the
  stack.

#### x86_64: no mid-function stack-pointer movement
Frame geometry is sound ONLY if every stack access executes with rsp at one known
value, so on x86_64 the frame size is derived from the PROLOGUE PREFIX ONLY: the
leading run of frame-setup instructions (callee-saved pushes/pops, `movq %rsp,%rbp`,
constant `subq $imm,%rsp` allocations and net-balanced `addq $imm,%rsp` undos),
interleaved with instructions that cannot observe or modify the stack state; the
prefix ends at the first stack access, control-flow instruction, jump-target label,
or rsp/rbp-frame clobber. frameSize is the NET rsp depth at the end of the prefix —
relative to the frame pointer when one is established (so rbp = rsp + frameSize holds
for the post-prologue rsp) — hence a transient `subq $8,%rsp; addq $8,%rsp` pad or
`pushq %rbx; ...; popq %rbx` pair inside the prefix nets out and cannot inflate
frameSize (counting such pairs once, as a whole-body scan does, desyncs the rbp<->rsp
normalization AND the out-of-frame bounds check — a silent miscompile).

After the prologue, rsp must not move in ways sarcasm cannot prove safe — there is NO
mid-function stack-pointer movement: a control-flow rsp-depth analysis proves the
abstract depth (bytes below the entry rsp, or "unknown") at which every instruction
executes, and the frame rewrite rejects, with a clean `sarcasm: <file>: <msg>` error:
- constant (`subq`/`addq $imm`) or non-constant rsp adjustments that are not epilogue
  teardown — teardown being an `addq $imm,%rsp` / `movq %rbp,%rsp` leading to `ret`
  through callee-saved pops and ordinary, non-stack computation only. A teardown-verified
  `addq $imm,%rsp` (and the `ret` terminating its span) is accepted even at an UNKNOWN
  depth: the constant cannot be PROVEN to undo a dynamic alloca, but every statement in
  the span is dropped and the synthesized epilogue owns the real %rsp, so the output is
  correct either way. Also accepted (dropped): a constant mid-function rsp DECREASE
  (`addq $imm,%rsp`) at a statically known, non-negative resulting depth whose clobbered
  flags are provably dead (nothing reads them before a full flag write on any path) —
  the ecp_nistz256_point_add `addq $416,%rsp` frame reshape ahead of a shared-tail
  join. A `leave` is
  legal ONLY as epilogue teardown (the teardown proof must reach the `ret`): a
  mid-function `leave` is always a compile error ("mid-function `leave` cannot be
  proven safe (a leave that does not lead directly to a ret may observe the caller's
  frame)" — hardware `leave` also restores the CALLER's frame pointer into %rbp), and
  a `leave` with no frame pointer established is rejected with its own error. Dynamic
  allocation must use the `.alloca` directive, not raw `subq %rax, %rsp`;
- stack accesses executed while rsp is of UNKNOWN depth, and returns (or indirect
  tail jumps) with an unbalanced or unknown stack pointer. An access at a
  STATICALLY KNOWN perturbed depth keys exactly in normalized coordinates
  (disp + D0 - d) and virtualizes like any other slot — the same-address key is
  depth-invariant, the bounds check gates the frame extent, save-slot aliases
  ride the save-slot model (the early-ret-then-frame shape — an early return
  before the pushes leaves the framed path's pushes POST-prologue, as in rc4's
  epilogue mov-reloads — the slot sits at displacement (depth - save.depth)
  exactly like the transient prologue pad);
- mid-function pushes/pops of non-callee-saved operands, and pops of the frame pointer
  that are neither inside verified teardown nor provably paired with the outstanding
  save of rbp (a paired `popq %rbp` — e.g. the leaf `popq %rbp; ret` needing no frame
  cleanup — is a sound epilogue restore; the depth analysis rejects any stack access
  or unbalanced return after it);
- establishing the frame pointer (`movq %rsp,%rbp`) outside the prologue;
- `enter`/`enterq` — packed push-rbp/`mov %rsp,%rbp`/`sub $imm,%rsp` frame setup that
  sarcasm does not model; passed through it would shift rsp and clobber rbp inside the
  synthesized Fil-C frame (frame setup must use the canonical three-instruction form);
- any other `and` on the stack pointer (only `and $-N, %rsp` for a power of two
  N >= 16 is accepted, in the prologue or — with provably dead flags — mid-function:
  a vector-alignment rounding, dropped with the alignment recorded for the
  aligned-access model above). A direct rsp-relative slot access positioned BEFORE
  a mid-function `and` keys pre-and numbering and is rejected (carrier/rbp values
  are absolute and stay legal);
- vector-INDEXED memory operands (gather/scatter: an xmm-class register as the
  memory base or index) — they touch multiple discrete addresses that cannot be
  bounds-checked. FP/SIMD registers as VALUES are in scope: instructions naming
  them pass through the frame policy, and their stack-frame accesses are
  materialized rather than virtualized (see the FP/SIMD subsection below);
- the `;! ... ptr` annotation family on a frame-slot access: `store ptr` /
  `load ptr` on a plain 8-byte GPR register<->slot move are ACCEPTED — a
  virtualized slot is an ordinary GPR web, so the capability rides the same
  pointer flow a register move uses (the store hands the source web's
  capability to the slot web, the load hands the slot web's capability to the
  destination web, two origins in one slot widen it to a dynamic lower, and
  every lower stays rooted at its seed). The annotation is DROPPED by the
  rewrite: the plain move is the whole story, no invisicap sequence is
  involved. A narrower scalar store to the same offset is a full
  zero-extending def of the slot web (it kills the pointer-ness on its path),
  so a later `load ptr` carries a null capability and traps at the deref —
  sound. A `store ptr`/`load ptr` whose slot access MATERIALIZES into an
  FP-tainted cluster (real frame memory) is rejected, as is the whole family
  on non-move shapes, narrow (sub-8-byte) accesses, immediate partners,
  `lock`-prefixed accesses, and the atomic/`load store ptr` members: a frame
  slot is not REAL memory, so the invisicap sidecar-byte protocol has nothing
  to point at.

Balanced callee-saved push/pop save/restore pairs ARE permitted anywhere the depth
analysis stays consistent (e.g. gcc's shrink-wrapped saves behind a conditional
branch): they are dropped — sarcasm's synthesized frame preserves the callee-saved
registers it actually uses — sound exactly because the depth analysis rejects every
registers it actually uses — sound exactly because the depth analysis rejects every
stack access and return that could observe the shifted rsp. (Historically, the
`alloca`-annotated dynamic `subq %rax, %rsp` made the depth "unknown" with the
same save-stack survival; the annotations are gone — dynamic stack allocation is
spelled with the `.alloca` directive, which never perturbs the depth at all.) A
constant `addq $imm,%rsp` in an unknown-depth scope keeps the save stack too (it
pops nothing);
whether it is a legal teardown is decided by the straight-to-`ret` proof above.

Dropping a callee-saved pop is sound ONLY when the pop provably restores a matching
dropped push: alongside the depth, the analysis tracks an abstract save stack (the
outstanding pushes — register + slot depth — in push order; merges require agreement
on every path), and a pop is rejected when no outstanding push of the SAME register at
the SAME slot depth is on top (mid-function or inside a teardown region alike). At an
UNKNOWN depth the slot depth cannot be checked; there a pop pairs off the outstanding
save stack by register alone, and ONLY inside a verified teardown — everything in such
a span is dropped and the synthesized epilogue owns the real %rsp, so only the
register identity matters; a redefined save still rejects an observable lost reload.
An
unpaired pop's load would otherwise be silently lost, and the slot it actually reads
is not that register's save — an unpaired `popq %rbx` after `pushq %rbp` reads the
saved frame pointer (a live stack address) into rbx. The same pairing rule nets out
transient save pairs inside the prologue prefix, so such a pop cannot masquerade
as balancing the frame-pointer save. Epilogue restores of prologue saves, balanced
shrink-wrapped pairs, and verified-teardown pops all pair exactly and keep being
dropped.

While a prologue-pad push is OUTSTANDING (e.g. `pushq %rbx` before the first frame
touch, popped only after), the bytes it saved are NOT an ordinary frame slot: their
content is mirrored by the pushed register's web, because the matching pop — proven to
restore exactly this register — is dropped. The rewrite therefore maps every stack
access at displacement (depth - save.depth) — 0 = the most recent push, 8 = the one
before it (the FIRST push sits at the HIGHEST address) — onto that register's web
instead of a slot web: a full 8-byte GPR store defines the register's web (the dropped
pop then naturally yields the stored value, matching real x86), a read-modify-write
operates on that web, and a load of any width at the slot base reads it (before any
store that is the pushed value). Anything else that overlaps a save slot is rejected:
a partial-width store (the web model has no subregister view, while the remaining slot
bytes keep the value the dropped pop restores), a vector/x87 access (it cannot name a
GPR web), an instruction whose register form is not exactly modeled (the rewritten
instruction is re-classified; the conservative first-reg-def fallback would desync
slot and register), any CLAIMED-GPR instruction — a pure-GPR mnemonic (xadd in all of
its b/w/l/q sizes, crc32, adcx/adox, bsf/bsr, the BMI2 register forms,
lzcnt/tzcnt/popcnt, movnti, ...) that the FP knowledge table claims for its exact
register semantics, so `isFpInsn` is true for it purely by the claim and BOTH the
alias-model scan above and the poisoned-window pass skip it as FP-class traffic
while it is really GPR code the save-slot model cannot rewrite onto the pushed
register's web (xadd's old-value writeback claims BOTH operands) — fail-closed
rejected by the same overlap scan the alias model uses, and any access while the
save state is unprovable ("dyn" — the
paths disagree on what is pushed, so no provable mapping exists). Virtualizing such an
access into an unrelated slot web would silently miscompile instead: the store would
never reach the register and the dropped pop would resurrect the stale pre-push
value, diverging from real x86, where the pop overwrites the register with the
stored value.
The saved FRAME POINTER (a `pushq %rbp` establishing the frame) is not a value slot
and never aliases here — it sits above the frame, where the bounds check already
rejects accesses.

ACCEPTANCE GAP (conservative, deliberate — soundness first): when a pad-pop's reload
is unmodeled (a `redefined` save whose pop is dropped but whose lost reload is judged
observable — see the checkLostReload walk in x86_64_frame), the analysis rejects
instead of stopping the walk at a re-push of the same save. Stopping there would be
UNSOUND: at the next iteration's re-push, the register's web does not hold the
hardware-faithful value (hardware restored the caller's value via the pop, while the
model's web still holds the body's last value), so the re-push would write that wrong
value into the new save slot — and a later slot access, or a use before the register
is redefined after the re-push, would silently observe the stale web value instead of
the hardware value. A standard save/restore around a loop-body load
(`pushq %rbx; movq (%rdi),%rbx; ...; popq %rbx; loop`) is therefore conservatively
rejected because the lost-reload walk crosses the back edge; restructure by not
saving/restoring the same register inside the loop — let sarcasm's own callee-saved
handling preserve it across the loop.

A `movq %rsp, %reg` SAVE (prologue or post-prologue, wherever the rsp depth is
provable) is transparent frame setup: the save is
DROPPED — sarcasm synthesizes its own frame, so the parked value has no meaning in
the output (it is PHANTOM) — and a RECOVERY from it is dropped with it, reviving
the saved depth (the save rides the depth analysis unchanged through a dynamic
alloca). The saved value flows through CARRIERS: a register (`movq %rsp, %reg`,
or the recovery-address lea `leaq d(%rsp), %reg` at depth d — the ghash/aesni-gcm
shape) copied reg→reg (`movq %carrier, %reg2`), or parked in a frame slot
(`movq %carrier, off(%rsp)` / `off(%rbp)` — a save-store, keyed by slot offset in
the access's own coordinates), and re-materialized by a full-width slot load.
EXCEPTION (the prologue-prefix scan's interior lea): a PLAIN sp-based
`leaq K(%rsp), %reg` whose displacement parks an address INSIDE the frame
interior (0 < K < depth) is body data flow, not frame setup — it materializes a
mid-frame address (the frame-escape cluster's window base, whose pointer the
body stores into the frame and passes to calls as a stack argument), so the
prologue prefix ENDS there. Letting the prefix swallow it misfiled everything up
to the next rsp-touching instruction as prologue: the lea became a phantom
carrier (dropped with its copy chain, so the D9 escape promotion never fired),
and a following mid-function push became a prologue pad push at the D0 boundary,
putting its save slot on the outgoing-argument band (the pinned push-alias
shapes). Entry-rsp materializations (`K == depth`, the rsaz-avx2 shape),
below-rsp anchors (K < 0), above-rsp argument-window spellings (K > depth), and
the rbp/indexed forms stay transparent.
A `leaq K(%carrier), %reg` DERIVES a new carrier (the sha1-avx2 X[]+K[]
rolling-cursor shape: `leaq 128(%rsp), %r13` then `leaq 256(%r13), %r13` per
schedule phase): the base's parked value is absolute, so adding K parks
entry_rsp - (depth - K) — a new register carrier at that depth (K that would
park above the entry rsp stays unproven and falls through to the ordinary
carrier-use rejection). The derived carrier rides the same discipline (the
deriving lea is dropped; its saveIdx names the deriving lea, so the clone-band
shift applies to its accesses exactly as to the base's).
KNOWN LIMITATION (accepted-shape wrong code — do not rely on this shape; documented
rather than fixed because a general fix would rework the carrier path that OpenSSL
asm exercises heavily): with a mid-body push OUTSTANDING (the transient prologue pad,
rsp at a shifted depth d ~= D0), `leaq K(%rsp), %reg` leas AT THE SHIFTED DEPTH whose
destination registers feed a call's REGISTER arguments produce wrong addresses: each
such lea parks a dropped phantom carrier (the d ~= D0 lea-save path, keyed at depth
d - K), so no definition of the argument register's web reaches the output and the
call marshal binds every such argument to the SAME stale value — native passes the
distinct consecutive addresses rsp+24/32/40, sarcasm passes one value for all three
(verified with an unpromoted frame; the leas also keep the body out of the D9 escape
detector, so no promotion masks it). The same leas at the frame-base depth (d == D0,
no push outstanding) take the interior-lea/escape paths and materialize correctly, and
memory-only uses of shifted-depth leas are the carrier discipline's own sound shapes.
WORKAROUNDS (both verified to restore native behavior): compute the addresses BEFORE
the push at the frame-base depth, adding the push's 8 bytes to each displacement
(`leaq (K+8)(%rsp), %reg` before `pushq` == `leaq K(%rsp), %reg` after it), or park
ONE anchor carrier before the push and derive each argument address from it with its
own displacement (`leaq K(%carrier), %reg` — derived carriers key their own
depth - K, so distinct displacements stay distinct).
A recovery — `movq %reg, %rsp` OR `leaq K(%reg), %rsp` (the perlasm
`leaq (%rsi), %rsp`) — may read any carrier that provably holds the save value
and revives the parked depth (minus K). Register class is unrestricted: the
carrier discipline makes every use either dropped or rejected, so a caller-saved
register (or a caller-saved save riding through a region slot — the
sha256/sha512/wp idiom) is exactly as sound as a callee-saved one — no call
clobber can ever be observed. Any OTHER read of a register carrier, or a
redefinition of one, poisons it (the rejection names the register); a store
overlapping a slot carrier poisons the slot; a non-carrier-form LOAD from a live
slot carrier is rejected outright (it would observe the phantom value); and a
`ret` with a live carrier in the integer return register is rejected (the stack
address would escape as the return value). Epilogue restore loads THROUGH a
carrier (`movq -48(%rsi), %r15` — the perlasm movq-restore riding the recovered
pointer) are recognized like the epilogue movq-restore loads and dropped.
A stack access THROUGH a carrier register (`mov %rsp, %reg` / `lea K(%rsp),
%reg`, then `disp(%reg)` — the rsaz-avx2 gather shape) keys the normalized
frame offset disp + D0 - parked-depth (- 8 inside a clone, the +8 rule) and
virtualizes/materializes exactly like an rsp-relative access: the parked value
is absolute (entry_rsp - depth on every path), so the slot is static. Control
flow that leaves the register holding stack+offset on one path and a
heap/alloca/argument pointer (or nothing) on another is a static error at the
access (an explicit conflict mark — ordinary runtime-checked uses stay legal:
a heap-form access carrying an explicit pointer capability (`;! load/store
ptr` and the atomic variants) through a conflicted base passes through and is
bounds-checked at runtime against that capability, fail-closed — a
stack+offset value on some path has no valid lower, so that path traps rather
than accessing out of bounds; every other memory form through a conflicted
base, including plain unannotated heap loads/stores/RMWs (which would need a
static stack-or-heap decision the frame pass cannot make) and lea
address-taking, stays a static error);
returning or storing the register is an error like any other carrier read.
Exceptions: (a) a caller-saved save with the static frame-escape region covering
rsp+0 is NOT a carrier — the region redirect keeps it alive as a REAL value
(the region covers rsp+0 only when no outgoing-band carve fired: the promoted
region's base sits above the body's outgoing stack-argument band, so with a
carve the save is an ordinary carrier again — see the escape-promotion
subsection below);
(b) when the entry signature has SysV stack arguments (see "fast-CC stack
argument words" above), the save — and its `leaq 0(%rsp), %reg` form — may go
into ANY register as an entry-rsp ALIAS for reading the incoming stack
arguments; every read of the register while the alias is live is either
redirected to the argument's slot or rejected, and the self-xor/self-sub
zeroing idiom counts as a redefinition, not a read.

A related epilogue shape is the perlasm movq-RESTORE: `movq (%rsp), %r15; movq
8(%rsp), %r14; ...; addq $K, %rsp; ret` restores the saved registers with loads
instead of pops. When a saved register was redefined inside the body (perlasm uses
it as scratch), the save-slot model cannot express the reload (the slot holds the
pre-push value, the web the redefined one) — but the loaded value is dead weight
whenever the register is never read afterwards, so the analysis proves
unobservability with the same forward walk the dropped pops use (checkLostReload,
rejecting a restore into the integer return register outright) and the rewrite
DROPS the load like the pops it already drops. The detection's save-slot alias
computation only fires at a PROVABLE rsp depth: at an unknown ("dyn") rsp depth
(the aftermath of an alloca) the raw displacement is not the slot's frame
coordinate, so a buffer load like point_double's `movq 0(%rsp), %rax` is never
mistaken for a restore load of an outstanding save slot.

While rbp is the frame pointer it is a stack register (rbp = rsp + frameSize), so
reading it as a VALUE — `movq %rbp, %rax`, arithmetic on it, or using it as a memory
INDEX register (`movq (%rdi,%rbp,1), %rax`) — is the same stack-address escape class
as reading rsp and is rejected (the frame setup/teardown paths that legitimately name
rbp — `movq %rsp,%rbp`, `movq %rbp,%rsp`, `leave`, teardown `popq %rbp` — are
unaffected). An rsp memory index (`movq (%rdi,%rsp,1), %rax`, which the encoding
forbids but the parser accepts) is rejected on the same path instead of crashing the
assembler.

#### x86_64: the fixed-frame escape promotion (D9)

A plain frame slot's address cannot escape, but a body may take the address of
its FIXED frame (`leaq 32(%rbp), %rsi` handed to a helper — the bsaes "lea
cluster" shape, once the pointer is copied/offset and the traffic flows through
the derived registers). When the escape detector proves that, sarcasm promotes
the fixed frame to a GC region: its slots stop virtualizing and every
fixed-frame access redirects into the region (checked accesses; the region's
capability flows to helpers with the lea, and copies of the region pointer share
the capability). The detection must run with the annotated regions present (a
lea into one of THOSE is no escape), so the analysis runs again at transform
time — it is pure and simply re-marks the body. No escape -> no region ->
byte-identical output. x86_64-only.

- **The region covers `[outgoingBytes, frameSize)`, not `[0, frameSize)`.** The
  body's OUTGOING stack-argument area is pure calling NOTATION: the asm stores
  each call's 7th+ integer-class arguments at `8*o(%rsp)` right before the call,
  and the callsite marshalling intercepts those stores, re-marshalling the
  values into a synthesized outgoing window dropped over %rsp at the call itself
  (see "fast-CC stack argument words" above). That interception works through
  the SLOT webs; if the promoted region swallowed the band, the stores would pass
  through verbatim as region traffic — no slot web — and every stack-passed
  argument would marshal from a never-defined entry temp (a null capability
  lower; the callee panics). So the region's base sits ABOVE the band and the
  band stays slot traffic: the membership sites (the frame rewrite's slot-block
  region lookup, the codegen's region redirect, the transform's region-lea
  seeding) all key the band's accesses outside the region in lockstep, and
  stack-passed pointer arguments OUT of a promoted frame work (they marshal
  value and lower from the slot web as usual). `outgoingBytes` covers the band
  of every qualifying callsite — a real `call` (`jmp`-mnemonic tail calls are
  excluded: they source stack arguments from the incoming band) carrying a
  parseable signature annotation, NOT a tail-call conversion (same incoming-band
  accounting) and NOT a localcall/B2 clone (their stores key into the
  clone-compensated/banded coordinates), at a provable NUMBER depth. A call at
  static depth `d` with `i` integer-class argument words spans
  `[D0 - d, D0 - d + 8*(i - 6))` in frame coordinates (the SysV spelling: one
  8-byte slot per integer-class argument beyond the six yolo registers), so the
  carve is the largest `8*(i - 6) + (D0 - d)` over all qualifying callsites —
  a DEEPER call (a mid-body push in front) contributes its positive part,
  clamped at 0 (a deep call with a small band reaches only red-zone offsets,
  outside the region) — rounded up to 16, so the band's top stays 16-aligned and
  aligned FP accesses in the region keep their alignment. This is >= the true
  area of every callsite: each callsite's own top is covered by the max. A frame
  that is entirely outgoing-argument notation has no GC state to promote: the
  band swallows the whole frame, no region is created, and the escaping leas
  reject.

- **Depth-normalized region keying.** The region membership/redirect keying for
  an sp-based operand at a static depth `d` is `disp + D0 - d` (`D0` = the
  post-prologue frame base depth): the raw displacement is the region coordinate
  only AT the frame base depth, and keying the raw `disp` misdirected any
  promoted-frame access executed at a non-D0 depth (a mid-body push/pop) to the
  wrong region offset. Clone statements key `disp + D0 - d - 8` (the +8 rule —
  the return-address compensation); "dyn" string depths and the
  {anchored}/{dynreg} table scopes keep their self-consistent raw keying, and
  prologue statements stay keyed raw. The three keying sites — the frame
  rewrite's slot-block region lookup, x86_64_codegen.luau's region redirect
  (`normStackOff`), and the transform's region-lea seeding — are guarded
  identically, and `regionLeaOf` plus the lea-save rkey computations apply the
  same term, so the carrier-vs-region-pointer decision can never disagree with
  the membership decision.

- **An outgoing word sharing its slot with an outstanding push.** A callee
  reading outgoing stack word `o` whose slot coincides with the save slot of an
  outstanding, non-spill push (a callee-saved push under the dropped-save model:
  the rewrite drops BOTH the push and its matching pop) reads the PUSHED
  REGISTER's web — exact for the word's own traffic, since a store to the same
  address would clobber the push. This holds for BOTH spellings of the shared
  word: storing the pushed register itself, and storing a DIFFERENT source (the
  common compiler shape `pushq %r12` parking the seed, then
  `movq %rbx, (%rsp)` storing the region pointer as outgoing word 0). The
  rewrite's save-slot alias model defines the register's web with EACH aliased
  full-width access whose memory operand is the DESTINATION — from the
  access's own source web (a store, whatever register it names) or from the
  value its rewritten register form computes (an ALU RMW, a unary form) — and
  with the pushed value while nothing overwrote the slot, so the stored
  value, capability lower included, rides the normal marshalFastArgs
  pointer paths, and the dropped pop yields the STORED value (the outgoing
  store clobbered the parked one) exactly like real x86.
  The web redefinition is the one place this model is NOT hardware-exact, and
  its exact guarantee is this: in hardware neither the push nor any store to
  the slot ever modifies the register, so from the FIRST aliased access that
  defines the web with a value the hardware register does not take — a
  different-source full-width store, a mem-dest ALU RMW
  (`addq %rbx, (%rsp)`), or a unary form (`notq (%rsp)`); a same-register mov
  store rewrites to a web self-move and is the one no-op, while loads and
  compares never define the web — until the save's matching pop the model's
  register (the slot's stored value) and the hardware register (the pushed
  value) diverge — and the model is exact in that window only while the pushed
  register is not touched. analyzeFrame enforces this fail-closed: it rejects,
  at the opening access, any body where a statement between a web-defining
  aliased full-width access and the save's matching pop directly names
  the pushed register (a read would serve the stored value where hardware
  returns the pushed one; a write — or any other operand use of the register,
  a memory base included — diverges at the latest at the dropped pop, whose
  hardware reload brings back the slot's stored value; a same-register aliased
  store inside the window writes the register's constant pushed value into the
  slot where the model defines the web with itself). Pure slot loads and
  further web-defining accesses inside the window are exact (both model and
  hardware hold the slot's value), as is everything naming the register AT or
  AFTER the pop (the model's web, the stored value, and the pop's hardware
  reload are one value — the working push-alias shapes read the register only
  there). Spill pushes
  (caller-saved registers, pushfq words) are skipped — their slots ARE ordinary
  slot webs the call's use reaches — and so is %rbp when it is the frame
  pointer, and clone callsites stay on the slot key (their stores key into
  clone-compensated coordinates whose aliasing this check does not model). A
  REDEFINED save — the register was redefined after the push, so the slot still
  holds the pre-push value, which the web model cannot name at the call — is
  REJECTED with a precise message (re-spell the arguments, e.g. `subq` below
  the push) instead of silently marshalling garbage.
  The callsite marshal keys the call's use at the pushed register's reg number
  when the word's normalized frame offset (`key - SLOT_BASE`, the same keying
  its stores use, clone compensations included) equals an outstanding save's
  slot offset (`D0 - e.depth`).
  The keying is only sound while the aliased store actually REACHES the
  alias model, which is where the prologue-prefix scan's interior-lea
  exception (see the carrier rules above) comes in: without it, the
  escaping-frame-address lea that seeds the escape cluster got swallowed into
  the prefix together with the push, the lea classified as a phantom rsp-save
  carrier (dropped, so the D9 promotion never fired), and the outgoing store
  dropped as a phantom carrier save-store before the alias model could see it
  — the marshal then bound the pushed web's PRE-push definition (the seed,
  null lower) or the spill slot's pre-store web, i.e. the pushed/parked value
  instead of the stored one.

- **Allocation and rooting discipline.** The region is allocated ONCE, up top,
  before any body statement (every fixed-frame access and lea redirects into it,
  so it must exist from the first instruction), with the runtime
  `filc_allocate(my_thread, size)`: the runtime rounds the size to 16 and returns
  a >=16-aligned payload at allocation+16, zeroes the payload, initializes the
  object header, and executes the publish store-store fence
  (`pas_store_store_fence`) internally before returning — so sarcasm owes NO
  additional fence. The fence law ("a store-store fence after the allocation is
  initialized but before the pointer becomes visible") is discharged inside the
  runtime on every architecture; the compiler's inline-allocation path
  (FilPizlonator) needs its own fence only because it writes the header itself
  after the TLC bump-allocate, while sarcasm's two allocation sites — the D9
  region and `.alloca` — both go through the runtime and inherit its fence. The
  region's capability (the payload lower) is rooted ONCE, up top, into the
  function's `filc_frame` lowers array (a rootstore to `[rsp+16+8*i]`)
  immediately after the `filc_allocate` call — before any GC point (no pollcheck
  is emitted between the call and the root store, and all root slots are
  zero-initialized in the prologue). Copies of the region pointer alias the same
  lower (or carry a move of it); FUGC is non-moving, so unrooted copies are
  sound. The lower temp is pinned against spilling (spillCost), and the spill
  rewrite covers rootstore nodes like every other non-insn node. A `.alloca` in
  a promoted-region frame composes cleanly: two independent `filc_allocate`
  calls.

#### x86_64: FP/SIMD registers, materialization, and injected-call saves
FP/SIMD registers (xmm/ymm/zmm, MMX mmN, x87 st/st(N), opmask k0-k7) are IN SCOPE.
sarcasm never register-allocates them — it needs no vector registers for the Fil-C
checks, so their register numbers would only collide with GPR numbers in the web
analysis — and the calling convention makes none of them callee-save, so no usage
validation is needed: instructions naming them pass through with their vector
operands verbatim. Only the GPR operands are modeled in defs/uses — the memory
base/index, and the GPR halves of mixed GPR/vector instructions (cvtsi2sd,
movd, cvttsd2si, movmskps, kmov, fnstsw %ax, ...) with their correct def/use
roles. A memory operand of an FP/SIMD instruction is bounds-checked by the
transform at the width the x86_64_fp.luau knowledge module assigns the
mnemonic (see the module entry for the width rules, and the Limitations
classes for the rejection side); aligned forms (movaps/movdqa-class) also
check alignment, clamped to 8 like FilPizlonator's buildCheck (the runtime's
access-check origin cannot express larger alignments — a word-aligned but not
vector-aligned address passes the check and then faults in hardware, same as
compiled code). The resolved width is AUTHORITATIVE over any Intel PTR size
annotation — a contradicting annotation is rejected on the heap and stack
paths alike, including GPR accesses materialized into an FP-tainted frame
cluster, because a lying annotation would under-check the access or under-size
a materialized stack slot (a stack-overflow-into-the-caller hole); the
genuinely size-driven widths take the annotation and also RENDER at it, with
the emitted AT&T mnemonic carrying the encoding suffix (`fld QWORD PTR` ->
`fldl`) — a bare rendering would assemble at gas's default width and silently
change the checked access width.
Full-width two-source permutes (vpermi2*/vpermt2*) and the
UNMASKED expand/compress forms (vexpand*/vcompress*/vpexpand*/vpcompress*) are
SUPPORTED at full vector width — with no {k} writemask they touch all lanes,
a contiguous full-width access; the {k}-masked forms are supported too, via
the mask-aware check (see the transform section).

A stack-frame access by an FP/SIMD instruction cannot ride the GPR slot
virtualization (a slot pseudo-register renders as a GPR, not a vector register),
so analyzeFrame runs an FP TAINT SCAN over the body's stack accesses: intervals
are sweep-merged into clusters, and every cluster an FP/vector access touches —
dragging in any GPR access overlapping it (aliasing: the overlapped bytes must
have exactly one home) — is MATERIALIZED: the instruction is kept and its memory
operand rewritten to a real disp(%rsp) into a reserved region of sarcasm's
synthesized frame. Synthesized offsets are chosen so every input-guaranteed
alignment up to 16 bytes is preserved (entry rsp ≡ 8 mod 16 fixes the residue,
uniformly for rsp-relative and normalized rbp-relative offsets), so movaps/movdqa
stack slots work. Materialization preserves AVX512 decorators on the rewritten
operand: an embedded-broadcast stack access keeps its `{1toN}` (the cluster is
sized at the broadcast element width, so broadcasts off stack slots read exactly
one element), and a `{k}`-masked stack access is rejected (masked-off lanes may
not touch memory — a virtualized slot is a pseudo-register the masked vector
instruction cannot take; heap masked accesses get the mask-aware check instead).
GC root slots keep their ABI-mandated position at the base of
the frame (the Fil-C GC reads them as frame->lowers[i]); the FP regions — the
vector-save area and the materialized clusters — sit past the root area, starting
on a 16-byte boundary (8 bytes of padding when the root count is odd) so the
clusters' mod-16 alignment residues survive the shift past the roots. FP/SIMD
stack accesses needing more than 16-byte alignment (vmovdqa32/vmovaps with
ymm/zmm to the stack) are accepted only with a proven alignment: the frame must
carry an `and $-N, %rsp` note (prologue or mid-function, N a power of two >= 16,
dropped like any other frame setup) with N >= the access width, and the input
offset must itself be aligned to the note's base — otherwise a static error
suggesting the unaligned form (vmovdqu/vmovups). The taint scan enforces this per
access; the cluster residue math then places such clusters at offsets aligned
exactly when the output frame is, and the layout dynamically aligns the output
frame (sub total+A, and $-A, pre-alignment rsp saved for the epilogue — static
sizing cannot align since the entry rsp's mod-A residue is dynamic, only mod-16
being fixed by the ABI). The residue is computed against the coordinate base the
access actually keys off: an rsp-relative access under an `and $-N,%rsp` note
runs at the N-aligned POST-AND rsp (so its residue is the access's displacement
mod areq — the note's base), while rsp-relative accesses without a note,
normalized rbp-relative accesses, and pre-and-saved stack-alias carriers run at
the unrounded rsp (the SysV entry_rsp = 8 mod 16 base). Each interval records
its base; a cluster whose members disagree cannot be placed correctly for both
and is a static error (the historical code silently used the SysV base for
16-aligned clusters under an and note, emitting misaligned movdqa/vmovdqa-class
accesses that fault at runtime). A carrier PARKED AFTER the prologue `and` note
holds the ROUNDED rsp (the prefix is straight-line from entry, so the park
executed the note), so its accesses are and-keyed even when OTHER paths of the
merged body carry mid-function ands — the sha1-mb shared-body shape, where the
scalar body parks its carrier after the prologue note while the cloned bodies
re-run their own mid-function ands; with both and kinds present the mid-function
reachability walk stays authoritative for parks it reaches, and the prologue rule
covers exactly the parks after the note that no mid-and reaches.

The runtime calls sarcasm injects invisibly and that RETURN — the pollcheck slow
path, filc_allocate for `.alloca` and the frame-escape region, the ptr-store
aux-ensure/barrier slow paths, the atomic pointer load/store/compare-exchange calls —
would clobber the program's live xmm state (SysV makes every FP/SIMD register
caller-saved, and the Fil-C runtime is compiled SSE2-only), so the transform
wraps them in a vector save/restore into a reserved frame area above the GC
roots. The save/restore is LIVENESS- AND WIDTH-AWARE: `cg.fpSave`/`fpRestore`
emit placeholder nodes (`kind="fpsave"`/`"fprestore"`), and after the whole
function body is emitted (before the frameSlot numRoots shift)
`x86_64_codegen.expandFpSaves` runs a BACKWARD PER-REGISTER WIDTH LIVENESS over
the emitted node stream and replaces each placeholder with exactly the movs the
analysis proves live at that point: a register live only in its low 32 bits is
saved with `movss`, 64 bits with `movsd`, 128 with `movdqu`, 256 with `vmovdqu`,
512 with `vmovdqu64`; a register dead across the call emits nothing. A call
node additionally carries `fpVecUses` — the FP arguments an annotated call
consumes (the source program placed them in xmm registers per the fast CC) —
as uses at the movss=4/movsd=8-byte live width, so an FP argument web stays
live from its definition up to the call and the save/restore brackets any
injected runtime call in between.

The width semantics come from `fp.vecEffects` (x86_64_fp.luau): each instruction
reports, per vector register NUMBER (xmm/ymm/zmm alias by number), a use width
and a "provided width" — the width up to which the instruction PROVIDES values
(written, or architecturally zeroed), with bits above flowing through from
before. Backward transfer for a register: a def with providedWidth p kills
liveness at or below p; a use at width u adds it (`live = max(u, live > p and
live or 0)`, so an RMW like addsd counts its own 8-byte merge read). For
example, a movss LOAD provides 16 bytes (writes 4, zeroes [4,16)), so a later
128-bit read sees the movss's zeros — liveness records 16 bytes live and the
save/restore preserves the zeros; an addsd provides 8 while its upper bytes
flow through. VEX/EVEX destinations provide 64 bytes (upper state zeroed to
MAXVL), VEX scalar forms merge from src1 at 16 bytes, EVEX merge-masked
destinations are also uses, accumulate-style forms (FMA, VNNI vpdp*,
vpternlog*, vpermi2*/vpermt2*, ...) read their destinations, and anything
unrecognized defaults to the safe direction (no def — everything flows
through — and all vector operands used at full class width). User calls (the
pizlonatedFI* thunks and passthrough calls) KILL all vector state (SysV:
values live across a call were already broken in the source program); the
injected filc_* runtime calls are TRANSPARENT (the placeholder pair around
them preserves the state). Only xmm0-15 are ever saved: the SSE2-only runtime
cannot touch ymm/zmm bits above 128, zmm16-31, or k0-7.

The frame reservation is UNCHANGED at 16*vecBytes (vecBytes = the function's
widest vector operand, 16/32/64; slot i stays at 16+i*vecBytes pre-shift) —
the optimization only elides/narrows the movs, never the reservation, so no
layout/computeLayout changes. The reservation is also FORCED at
16*16 = 256 bytes (`x86_64_frame.VEC_SAVE_BYTES`) when any signature in play —
the entry signature's FP args/return, or a callsite annotation's — carries a
float/double class, even if the body has no vector operand at all
(x86_64_frame.analyzeFrame forces it from the entry signature, transform.luau
from callsite signatures): an FP value riding in an xmm register needs the
save area in a GPR-only body just as much. The expanded movs carry no temps (named fixed
operands), so the register allocator
never sees them.

x87/MMX state is NOT saved: the injected runtime-call paths sarcasm wraps never
execute x87 code paths (compiler-generated code never keeps x87 values live
across such points anyway — even though libpizlo.a does contain x87
instructions, the fldt/fstpt in the zmath long-double wrappers), so the
program's x87 state survives across the wrapped calls. k-opmask state is
genuinely EVEX-only, so an SSE2-only runtime build cannot clobber it (an
AVX512 runtime build would require extending this to zmm16-31 and k0-7). The
whole mechanism still emits NOTHING for GPR-only functions with GPR-only
signatures — zero cost (fpSave/fpRestore emit no placeholders at all, and
expandFpSaves is a no-op scan); the one exception is an FP signature, which
forces the 256-byte reservation above even with no SSE instruction in the
body (the saves themselves stay liveness-driven, so a dead xmm still saves
nothing).

#### arm64: NEON/FP registers, slot virtualization, and injected-call saves
NEON/FP registers are IN SCOPE on arm64. As on x86_64 they pass
through verbatim — sarcasm never register-allocates them (regalloc never
models NEON), so instructions naming them keep their vector operands
unchanged and only their GPR operands (memory base/index, the GPR halves of
fmov/scvtf/ucvtf/dup & co) are modeled in defs/uses. The differences from
x86_64 are in the frame policy and the save discipline:

- **Frame slots VIRTUALIZE instead of materializing.** x86_64 materializes an
  FP-touched stack range into a real frame region because its vector ISA
  needs aligned memory operands; arm64's NEON scalar/pair loads and stores
  are just byte movers, so a NEON stack slot virtualizes into the same
  raw-byte GPR slot webs the GPR mechanism uses, via explicit GPR<->vector
  moves: `str q0, [sp, #16]` -> `fmov xslot16, d0 ; fmov xslot24, v0.d[1]`
  (the FMOV vector-element encoding only exists for the top half, so the low
  64 bits move as the d register), `str s0` -> `fmov wslot, s0`, a narrow
  `str b0`/`str h0` -> `umov` + `bfi` (preserving the neighboring bytes,
  like memory); a scalar load zeroes the register's upper bits exactly like
  the ldr it replaces, and pairs (stp/ldp/stnp/ldnp of s/d/q) virtualize per
  element. The AAPCS callee-saved NEON prologue/epilogue writeback forms
  (`str d8, [sp, #-32]!` / `ldr d8, [sp], #32`, `stp d8, d9, ...`) — which
  CANNOT be dropped like the GPR stp/ldp boilerplate, since the caller's
  d8-d15 values must round-trip — virtualize at their final-sp-relative
  offset (tracked via a cumulative sp adjustment, since the writeback's own
  sp update is frame setup we drop). The forms that cannot be virtualized on
  a frame base — multi-structure ld2-4/st2-4, the replicate loads ld1r-4r,
  and lane-indexed single-element forms — are rejected cleanly; on a heap
  base they are modeled memory accesses at their exact width (N structures x
  register width, or N x element for lane/replicate forms; arrangement
  qualifiers validated so a malformed register list never under-checks).
- **Width-liveness vector saves.** AAPCS64 makes v0-v7 and v16-v31 fully
  caller-saved and only the low 64 bits of v8-v15 callee-saved, and the
  Fil-C runtime is built with a full NEON toolchain — so sarcasm's injected
  RETURNING runtime calls are bracketed by saves, and user calls kill
  caller-saved vector state (v8-v15 degrade to their callee-saved low 8
  bytes). Mirroring the x86_64 design, fpSave/fpRestore emit placeholder
  nodes and expandFpSaves runs a backward per-vector-register WIDTH
  liveness (semantics from arm64_isa.vecEffects: NEON loads supply their
  full registers, lane loads merge, stores read only the stored bytes, the
  lane-insert ins/element-fmov destinations read the untouched lanes, and
  an unknown mnemonic — e.g. the crypto families — reads every NEON operand
  at its width and provides nothing, a safe default that never under-saves):
  a v-reg live only in its low 4 bytes saves as sN, 8 as dN, 16 as qN, a dead
  one saves nothing, and v8-v15 save only when live at MORE than 8 bytes.
  The save area is 16 bytes per v0..v31 slot past the GC root area, reserved
  regardless of elision; a GPR-only function emits NOTHING (vecSaveBytes == 0).
  A z8-z15 write clobbers the overlaid v8-v15 from the C caller's perspective
  unless the hand-written asm saves the low 64 bits itself — the AAPCS
  callee-save obligation for v8-v15 is the asm author's, exactly as for
  spelled `eor v8.16b` writes, and sarcasm's compiler-owned-state saves around
  injected calls neither create nor discharge it (openssl's SVE perlasm saves
  d8-d15 in its own prologues, which is what makes its SVE bodies round-trip
  the caller's v8-v15: a d8 value across an SVE body was observed clobbered
  without that save and preserved with it).
- **SVE/SVE2 decode + modeling** (arm64_dotinst.luau's SVE table, with
  arm64_isa.checkSve as the fail-closed backstop): the `.inst` decoder accepts
  the SVE families OpenSSL's arm64 SVE perlasm actually emits
  (chacha-armv8-sve.pl, poly1305-armv9-sve2.pl and arm64cpuid.pl's probes —
  the z/p/vs/GPR-field kinds are modeled per the arm64_dotinst header), and
  spelled SVE mnemonics bind to the same groups. Unmodeled SVE
  (gathers/scatters, ld1r replicates, ...) and SVE mnemonics that bind to
  nothing still reject ("SVE is not yet supported (NEON/AdvSIMD only)" or the
  per-group rejection). **The assembled SVE paths are NOT routed at runtime,
  though**: the sarcasm build re-gated the SVE/SVE2 advertisement and the SVE
  dispatchers after runtime verification found that the assembled full bodies
  MISCOMPUTE (wrong ChaCha20 ciphertext, wrong Poly1305 MACs) and hit
  fail-closed panics on this machine — see "Re-gated (SVE/SVE2 and
  Poly1305-NEON)" below and the verification bullet at the end of this
  section. The SVE KAT tests
  (`sarcasm-inst-sve-arm`, `sarcasm-inst-sve2-poly-arm`) verify the DECODE
  AND MODEL PRIMITIVES (small hand-assembled sequences) — they do NOT verify
  the full perlasm bodies.

### ptrflow.luau — pointer-flow analysis
Seeds pointer-ness: function ptr args (from the signature), results of `;! load ptr`
(likewise `;! atomic load ptr` and the `;! atomic ptr` cmpxchg's accumulator def),
call results whose return type is ptr. Forward-propagates through `mov`/copies and
address arithmetic (`add`/`sub`/`and`/`or`/`shl`/`shr`/`sar`/`lea` and the arm64
forms: GEP keeps lower, changes intval). In particular `and` never drops a
capability: the integer value is masked but the capability pointer stays the
same (fail-closed — a result masked out of bounds traps at the access).
`lower` temp. `ptrtoint` (ptr used as int) reads only intval; `inttoptr` w/o known
origin -> null lower. A memory operand's base/index registers are consumed as
addresses, never as value sources (on x86, `addq (%rsi), %rax` adds the loaded SCALAR;
`lea` is the exception — its memory-shaped operand is the computed value). A
register-register `xchg` is modeled as the crossed pair: the first operand's def
web receives the second operand's pointer-ness and lower, and vice versa.
The fixpoint is guarded against non-convergence: one web can have several def
nodes (x86 2-operand RMW instructions, branch joins), and a web whose defs draw
on genuinely different pointer origins would flip-flop its lower forever, so a
repeated global (isPtr, lowerTemp) state proves the deterministic sharing
iteration would loop. On arm64 (and historically on x86_64) that is rejected as
a conflicting-pointer-sources error. On x86_64 the repeated state instead WIDENS
the oscillating webs to DYNAMIC lowers: a swap (keccak1600's loop-carried
`xchgq %rsi,%rdi` bounce buffer, or the equivalent three-move rotation) or a
conflicting join (`if (c) p = a; else p = b;`) has no single STATIC lower that is
correct, but a dynamic one is exact — the web gets its own fresh lower temp and
every pointer def of the iv web is mirrored by a lower def from the same source
(a lockstep copy the transform emits from ptrflow's dynCopy map; an xchg's
crossed pair is emitted atomically through a scratch). The lower temp then has
one def per iv def (a phi, exactly like the iv web), the lowerTemp assignment is
fixed at creation (the fixpoint cannot oscillate on it), and widening is monotone
(a web widens at most once), so the analysis always converges. Copies OUT of a
dynamic web widen the destination too (a snapshot: sharing would observe the
source's later swaps). Widening is sound: every capability a dynamic lower can
hold entered through a seed and every seed roots its lower at definition, so the
GC still sees every live capability; and a stale lower on a scalar-holding def
can only trap or pass for an in-bounds address, never access out of bounds.

### transform.luau — the GIMSO transform (templates in ABI-NOTES.md / ABI-NOTES-x86.md)
The walk and every invisicap sequence live here ONCE; the actual instructions come from
the per-arch codegen module (arm64_codegen / x86_64_codegen).
Every injected sequence that writes the condition flags (access checks,
pollchecks, allocations, invisicap loads/stores) is bracketed by a
save/restore of the program's flags through a regalloc-owned temp
exactly when a backward
per-flag liveness fixpoint over the lifted CFG says a flag is live at the
insertion point (liveIn = use | (liveOut & ~def) as bitmasks: EFLAGS bits on
x86_64 via x86_64_isa's flagUseMask/flagDefMask, all-or-nothing NZCV on
arm64). On x86_64, arithmetic flags use `lahf`/`sahf` through a physical RAX
scratch visible to regalloc. If OF is live, `seto %al` saves it and
`addb $127,%al` restores it before `sahf`; neither instruction is emitted
when OF is dead. DF-live and unknown masks still use full `pushfq`/`popfq`
round-trips, as do the string-operation DF probe and explicit flag-stack
instructions. Dead masks emit no save. ARM64 still uses `mrs`/`msr nzcv`.
This experimental branch requires LAHF/SAHF support in 64-bit mode
(CPUID.80000001H:ECX[0]), without runtime feature dispatch.
A real call defines all flags (the ABI clobbers them); a local call
is transparent (hardware `call` preserves flags, so the edge runs into the
clone entry) while a local ret defines them all (the dispatch compares); a
`ret` needs nothing past it. Partial writes (inc/dec, shifts, bt, stc, ...)
are in neither mask and propagate soundly, and jcc/setcc/cmov read only
their condition's flags — so a bounds check before an `inc` feeding a `jz`
brackets nothing, while one between a `cmp` and its branch still saves:
- Represent each in-flight ptr temp as (intval temp, lower temp).
- `;! load ptr`  -> access-check(8, align 8) + non-atomic invisicap load sequence
  (offset = iv-lower; aux=[lower-8]&mask; auxentry=[aux+off]; box bit handling).
- `;! store ptr` -> access-check + aux-ensure (filc_object_ensure_aux_ptr_outline) +
  store barrier (filc_current_marking_state / filc_store_barrier_for_lower_slow) + stores.
  The barrier slow call is skipped for a null stored lower (a NULL store has no
  object to barrier — the runtime's filc_store_barrier_for_lower guards
  `marking && lower`, and its _slow entrypoint asserts non-null).
- `;! atomic load ptr` / `;! atomic store ptr` (x86_64, plain movq forms) ->
  access-check(8, align 8, CanWrite for the store) + the runtime calls
  filc_load_ptr_atomic_with_manual_tracking_outline(slot) resp.
  filc_store_ptr_atomic_outline(myth, slot, value) — exactly what filcc emits
  for C11 _Atomic pointer accesses. SysV marshalling: a filc_ptr is two
  consecutive words (intval, lower); the load returns rax=iv/rdx=lower. The
  loaded lower is rooted immediately; pointer arguments need no caller rooting
  (the runtime protects them). The callees are nounwind — NO exception-flag
  check after them (failures are fatal filc panics).
- `;! atomic ptr` on cmpxchgq (lock or not — both forms make the same call) ->
  access-check(8, align 8, CanWrite) +
  filc_strong_cas_ptr_with_manual_tracking(myth, slot, 0, expected, new), where
  expected = the implicit accumulator's (iv, lower) webs and new = the source
  operand's; new_value travels on the stack ([rsp]=iv, [rsp+8]=lower at the
  call, marshalled via the red zone + a balanced sub/add of rsp around the
  call — see pushStackPtr in x86_64_codegen.luau). The pinned-accumulator
  machinery (emitPinned) is BYPASSED: expected goes in argument registers, and
  the old value arrives rax=iv/rdx=lower to define the accumulator's def web
  (seeded as a pointer in ptrflow, lower rooted). Success <=> old.iv ==
  expected.iv (the runtime compares raw intvals only — a null-lower expected
  is a legitimate "integer guess"); flags are recomputed as (expected - old)
  so a following je/sete behaves natively.
- `;! load store ptr` on a supported 8-byte mem-RMW (add/adc/and/or/sbb/sub/
  xor, inc/dec/neg/not) -> the NON-atomic box-aware pointer load into a fresh
  (iv, lower) pair, the ALU op re-emitted as a register operation on the iv,
  then the NON-atomic pointer store of (new iv, SAME lower) — the capability
  rides through unchanged: Fil-C pointer arithmetic through memory. adc/sbb
  caveat: the op executes immediately after the injected load/check sequence,
  whose last flag-affecting instruction is a `test` (the aux/box logic), so
  the carry-in is NOT the program's — it is clobbered (deterministically CF=0
  in the current emission) — and the value STORED BACK reflects that. adc/sbb
  are supported for execution-without-trapping (and capability preservation),
  not for carry semantics; see the EFLAGS bullet below.
- `;! atomic load store ptr` on the same forms -> WITHOUT lock: an atomic
  load (runtime call), the op, an atomic store (each access atomic; the RMW
  as a whole is not). WITH lock: a compare-exchange loop — inline checks once
  before the loop; per iteration a pollcheck, an atomic load, the op on the
  iv, and filc_strong_cas_ptr_with_manual_tracking(expected=current old,
  new=old.iv OP src with the SAME lower); a mismatch retries from the atomic
  load. The per-iteration returned lower is re-rooted before each safepoint
  call. adc/sbb caveat: here the op executes right after a runtime call (the
  atomic load), so the carry-in is whatever the call left in EFLAGS —
  indeterminate — and the value stored back (or CAS'd in) reflects it, exactly
  like the non-atomic form's clobbered carry-in above but without even a
  deterministic value.
- EFLAGS for the RMW/CAS sequences: these injected sequences clobber EFLAGS
  and are deliberately NOT bracketed by the flag save/restore (their
  native-flag contract depends on it — see below), so the operation is
  re-executed on a scratch copy of the kept-alive pre-op value (and source)
  as the LAST flag-affecting step — a jcc/setcc immediately after the
  annotated instruction sees the native flags (for the CAS, the comparison
  uses a private pre-call copy of the expected intval, since expected and
  result webs can coincide in a retry loop). `not` sets no flags to recompute
  — the documented EFLAGS caveat. adc/sbb are the other caveat, and it is
  wider than the flags: they read a carry-in the injected sequences already
  clobbered, so BOTH the recomputed flags AND the stored result carry it —
  the op itself runs on the clobbered carry (CF=0 after the non-atomic
  `;! load store ptr` load sequence's closing `test`; indeterminate —
  whatever the runtime call left — for the atomic forms), and the flag
  recompute runs on whatever the store/CAS sequence left. So a flag consumer
  that does not immediately follow one of these RMW/CAS sequences still sees
  clobbered flags — but every OTHER injected sequence site (plain access
  checks, pollchecks, allocas, ptr loads/stores, masked accesses) preserves
  the program's flags via saveFlags/restoreFlags whenever the flag-liveness
  scan says they are live (the same withFlagSave machinery arm64 uses; see
  the "Flags" bullet under the arm64 atomics below).
- xadd with `;! load store ptr` / `;! atomic load store ptr` is rejected: its
  source register is also a destination and would receive the old pointer
  value (needing a pointer def + rooted lower — and its use/def web union
  would mis-seed the delta value as a pointer); cmpxchg with them is rejected
  (use `;! atomic ptr`); shifts/rotates/imul are rejected (not
  capability-preserving); all five ptr-family annotations are rejected on
  cmpxchg8b/cmpxchg16b (x86_64) and casb/cash/casp (arm64).
- rep movs*/stos* and bare movs*/stos* (x86_64): a checked block copy / fill
  over the implicit registers. Element widths b/w/l/d/q (the dword is
  `movsl`/`stosl` in AT&T, `movsd`/`stosd` in Intel — each assembler rejects
  the other's spelling, and the renderer normalizes Intel input to AT&T
  output); bare `movs`/`stos` are rejected as width-ambiguous, as are
  explicit operands, repne/repnz on movs/stos, and any annotation (none is
  needed). classify models the implicit rsi/rdi/rcx(/rax) effects with RMW-
  shared occurrences for the advanced pointers (so their capabilities flow
  through with no ptrflow rule) and a fresh scalar-0 rcx-def web; the
  transform emits a DF trap (ud2 — a set direction flag would copy/fill
  backwards, which is not modeled), a read check over [%rsi, %rsi+%rcx*elem)
  for movs and a write check over [%rdi, ...) for both (null, CanWrite for
  writes, lower, upper, then the overflow-free N > upper-ptr length test —
  all skipped when %rcx == 0, exactly like hardware, and one element for the
  bare form), then pins the webs through the physical registers around the
  verbatim instruction. Range failures panic through
  filc_check_aligned_access_fail with the dynamic byte count (a fixed-size
  optimized origin could not attribute them). `rep ret`/`rep retq` /
  `rep nop` are accepted (nop keeps its hint; the returns re-emit
  prefix-less, dropping it); every other rep-prefixed instruction is rejected.
- ARM64 atomics. Non-pointer atomics are modeled directly as single
  checked memory accesses, needing no annotation (like x86_64's lock-prefixed
  RMWs on non-pointers): the LSE family (swp/ldadd/ldclr/ldeor/ldset/ldsmax/
  ldsmin/ldumax/ldumin + the st<op> no-result aliases, all widths and a/l/al
  ordering variants), cas/casp (+variants), and the exclusive family (ldxr/
  stxr/ldaxr/stlxr +b/h, ldxp/stxp/ldaxp/stlxp). Checks: full bounds + CanWrite
  on every write + NATURAL alignment (the ARM ARM requires it for these — the
  ldxp/stxp/casp pair forms fault on anything less in practice, and single-word
  forms do on some cores — so an unaligned atomic gets the deterministic filc
  alignment trap, never a hardware-dependent fault). Register modeling:
  swp/ld<op>'s old-value destination is a def, the source a use; stxr/stxp's
  status register is a def; cas's compare register is an architectural
  read-modify-write modeled with the pin mechanism (implicit use+def operand
  tables, like x86_64's cmpxchg accumulator) so regalloc keeps both sides in
  the written physical register; casp's compare AND data pairs are both
  pinned (the hardware encodes a pair as one even register number, so all
  four explicit registers must render at their written numbers). The
  annotated pointer forms mirror the x86_64 contracts with arm64 shapes and
  AAPCS64 marshalling (a filc_ptr is two consecutive argument words;
  filc_strong_cas_ptr_with_manual_tracking's eight argument words and
  filc_xchg_ptr_with_manual_tracking's six all fit in x0..x7 — no stack
  marshalling; results arrive x0=intval, x1=lower):
  - `;! atomic load ptr` on ldr/ldur/ldar/ldapr xN -> access-check(8, align 8)
    + filc_load_ptr_atomic_with_manual_tracking_outline(slot). `;! atomic
    store ptr` on str/stur/stlr xN -> access-check(8, align 8, CanWrite) +
    filc_store_ptr_atomic_outline(myth, slot, value). (No writeback forms —
    no atomic encoding has one.)
  - `;! atomic ptr` on cas/casa/casl/casal xA, xB, [xM] (64-bit only;
    casb/cash/casp rejected like cmpxchg8b/16b) -> access-check(8, align 8,
    CanWrite) + filc_strong_cas_ptr_with_manual_tracking(myth, slot, 0,
    expected, new). The pin tables let the transform find the compare
    register's use (expected) and def (old result, pointer-seeded, lower
    rooted) webs without emitPinned. NZCV is recomputed as (expected − old)
    against a private pre-call copy of the expected intval, so a following
    b.eq/cset behaves like x86_64's cmpxchg flags.
  - `;! atomic load store ptr` on a 64-bit LSE RMW (ldadd/ldset/ldeor/ldclr/
    swp + variants, and the st<op> aliases): the instruction is already a
    single atomic RMW. For ldadd/ldset/ldeor/ldclr (and the st<op> aliases)
    the lowering is the runtime compare-exchange loop (the x86_64 `lock`
    form's analog): inline checks once before the loop; per iteration a
    pollcheck, an atomic load, the op re-executed as a register ALU
    operation on the intval (ldadd->add, ldset->orr, ldeor->eor,
    ldclr->bic), and the CAS call with new = (old.iv OP src, SAME lower) —
    the capability rides through: Fil-C pointer arithmetic through memory.
    swp is the exception (its plan ALU is "mov"): the new value IS the
    source operand, not a function of the old value, so stamping it with
    the old value's lower would store a SOURCE pointer into a DIFFERENT
    object with the OLD object's capability (the next dereference traps
    "cannot read pointer with ptr >= upper"). swp therefore lowers to a
    single filc_xchg_ptr_with_manual_tracking(myth, slot, 0, new) call —
    the exact primitive filcc emits for C11 atomic_exchange (a direct call,
    no pollcheck; the runtime retries a weak CAS internally) — with new =
    (src.iv, src's OWN lower); a non-pointer source has no lower temp and
    is marshalled with a null capability (mirroring `;! atomic store ptr`:
    storing an integer into a pointer slot is legal, it just can't be
    dereferenced afterwards). The old-value destination register (ldadd's
    Wt / swp's Wt) is pointer-seeded and receives (old.iv, old.lo) rooted —
    exactly like an `;! atomic load ptr` result (the st<op> forms have
    none). NZCV is PRESERVED across the whole sequence (withFlagSave): the
    native LSE forms write no flags, so there is nothing to recompute. The
    min/max forms are rejected (no single capability-preserving ALU op);
    sub-word forms are rejected (pointer slots are 8 bytes).
  - `;! load store ptr` (the non-atomic form) is rejected on arm64: no
    non-atomic memory-destination RMW instruction exists — write the ldr/op/
    str sequence with separate `;! load ptr` / `;! store ptr` annotations.
  - Flags: the annotated ldar/stlr/ldapr and LSE RMW forms write no NZCV, so
    their injected check+call sequences are bracketed by withFlagSave when
    the program's flags are live — the flag-liveness scan + save/restore
    machinery runs on BOTH backends (x86_64's saveFlags/restoreFlags
    round-trip EFLAGS through pushfq and a regalloc-owned virtual temp); only
    the annotated cas has a flag contract (the recompute above).
- ARM64 non-atomic access width/alignment (issue #390). Sizes follow the
  data register class (q-reg accesses are 16 bytes, q-reg pairs 32,
  ldnp/stnp/ldxp/ldaxp are 16, sub-word scalar forms 1/2/4; NEON
  single-/multi-structure accesses are sized from the arrangement with
  validation — full structures are N_structs x lanes x elem bytes, the
  replicate and lane forms are N_structs x elem bytes, and anything
  unmodelable is a clean reject). The alignment requirement is DERIVED from
  the two authorities that constrain it:
  - The architecture (AArch64_UnalignedAccessFaults in the ISA XML): the
    plain data-transfer family — every scalar form AND every SIMD/FP form
    (ldr/str/ldur/stur b/h/s/d/q, ld1-4/st1-4, ld1r-4r, the lane forms,
    ldnp/stnp, ldp/stp) — is unaligned-tolerant: it faults only when
    SCTLR_EL1.A is set, which Fil-C kernels leave clear. Only the
    exclusive/atomic family (above) and the acquire/release forms fault on
    unaligned addresses (on cores without FEAT_LSE2; the acquire/release
    forms instead demand that the access fit in one aligned 16-byte
    granule).
  - The compiler (FilPizlonator): alignment checks are emitted only for
    accesses whose IR type is a vector or pointer (needToCheckAlignment —
    integers and float/double are checked with alignment 1, so no scalar
    GPR access and no untyped 16/32-byte copy (memcpy / a struct of
    scalars) demands any alignment; verified: a pizlonated 16-byte struct
    copy compiles to ldr/str q0 and passes at offset 1). VECTOR accesses
    demand the ELEMENT size: vld1q_* lowers to a plain `load <N x iM>,
    align M` (M = the element width), the aarch64_neon_ld1xN/ldN/stN/
    ld2r-4r/ld2-4lane intrinsics get IAD.Alignment = the vector element
    size ("we use the element size as the required alignment ... it
    matches how we check an equivalent plain load/store of one element"),
    and the sub-word vectors (vld1_s64/vld1_u32/vld1_s16 — .1d/.2s/.4h)
    demand 8/4/2 the same way. Verified empirically under filcc:
    ld1 {v0.16b} passes at offset 1, {v0.8h} fails below 2, {v0.4s} below
    4, {v0.2d}/{v0.1d} below 8, and the 32-byte {v0.16b,v1.16b} pair
    passes at 1. The two SINGLE-STRUCTURE outlier forms — the replicate
    ld1r and the single-structure lane forms (ld1/st1 {v.x}[n]) — are
    checked at alignment 1, because clang's IRgen lowers their intrinsics
    to plain integer loads/stores (which the compiler never
    alignment-checks); the sibling MULTI-structure forms (ld2r-4r, ld2-4
    lane) stay intrinsics and get the element size. Sarcasm follows that
    split exactly.
  So (arm64_codegen.accessSizeAlign): arranged NEON structure accesses
  demand their arrangement's element size, EXCEPT the single-structure
  replicate/lane forms (ld1r, ld1/st1 {v.x}[n]), which demand nothing; the
  whole-register SIMD/FP transfer forms (ldr/str/ldur/stur and ldp/stp/
  ldnp/stnp with a NEON data register) and every scalar access of 8 bytes
  or fewer demand nothing (align 1); GPR register-pair accesses of 16+
  bytes keep the historical fail-closed 8-byte alignment (stricter than
  both authorities demand for scalar data — a deliberate leftover, not
  part of the vector rule); and the atomics demand NATURAL alignment
  (above). The align 1 on the whole-register SIMD/FP transfers is the
  MINIMUM demand any compiled lowering of the same instruction can have —
  never stricter than the compiler, whatever IR type sits behind it:
  `ldr q0` is exactly filcc's lowering of a vector-typed load (vld1q_u32
  compiles to an element-size alignment check (an `and` with mask #3)
  followed by `ldr q0`), and the demand the compiler puts on that machine
  instruction varies with the IR type: alignment 1 for <16 x i8> and for
  the untyped memcpy/struct-of-scalars copies (the common shape behind
  hand-written asm's bulk copies — see the verified 16-byte struct copy
  above), but
  2/4/8 for wider-element vectors. It is also always tolerated by the
  hardware (SCTLR.A clear — the SIMD/FP transfer family is
  unaligned-tolerant, per the architecture authority above). The cost is
  a residual asymmetry: hand-written asm can now perform unaligned
  16/32-byte accesses that compiled vector loads with >= 2-byte-element
  IR types still trap on — the compiler checks per its IR type, sarcasm
  per its minimum. Memory safety is unaffected: the access check still
  covers the full 16/32-byte footprint (bounds), and the store forms
  still get the CanWrite test, exactly like every other heap write.
  This replaced the old flat rule (align 1 below 16 bytes, align 8 at 16+),
  which trapped ordinary 4-byte-aligned buffers through ld1 {v0.16b} and
  ldr q0 — shapes the compiler itself accepts (issue #390; wolfSSL's
  arm64 SHA-1 reads its input buffer at offset 20 of the hash state
  through ldr q0 and could not run at all). The fail origins record the
  true (element) alignment; it is always <= 8, so the dedicated
  wider-than-word aligned-access stub never fires on arm64 plain accesses
  (only the exclusive pair forms' 16-byte natural alignment uses it).
- non-ptr load/store through a ptr temp -> access-check(size, align) then the raw ld/st.
  Whether an access is a write is decided by `x86_64_codegen.isStoreInsn` — a
  memory FIRST operand is a store, EXCEPT the read-only forms: cmp/test (they
  write only flags) and the one-operand multiply/divide family (`mulq`/`imulq`/
  `divq`/`idivq` — the memory operand is the multiplicand/divisor, the result
  goes to the implicit accumulator registers; ecp_nistz256's `mulq 0(%rsi)`
  reads a read-only table operand). Every heap WRITE (plain stores,
  memory-destination RMWs incl. locked forms,
  xadd/cmpxchg/cmpxchg8b/16b, FP/SIMD stores, movnti) additionally gets the
  not-readonly CanWrite test (aux word [lower-8] &
  ObjectFlagReadonly|ObjectFlagFree at bits 49-50), exactly like compiled
  Fil-C — the trap reports "cannot write to read-only object." via the write
  bit in the fail origin. Check order mirrors the compiler (null capability,
  alignment, CanWrite, lower, upper — the CheckKind declaration order
  FilPizlonator's canonicalizeAccessChecks stable-sorts by, verified against
  emitted IR); the origin's recorded alignment is clamped to the word size
  (the runtime asserts on wider), while the check itself tests the full
  alignment (cmpxchg16b tests 16). A full-alignment failure (word-aligned but
  not 16-aligned) could not be attributed by the optimized fail path against
  the clamped origin — every recorded test would pass and the runtime would
  hit its "Should not be reached" assert — so it goes to a dedicated stub
  calling filc_check_aligned_access_fail with the TRUE alignment (a clean
  "alignment requirement of 16 bytes not met" trap; the other failure kinds
  keep the optimized stub). The upper-bound test for a size>1 access uses the
  compiler's OVERFLOW-FREE form (FilPizlonator's buildCheck comment: "Ptr <=
  Upper - Size" is an "overflow-free way of saying Ptr + Size <= Upper"):
  the naive `hi = eff + size; hi ugt upper` WRAPS for eff in
  [2^64 - size, 2^64) (reachable: pointer base + a huge index via lea) and
  would pass a wild address through to a CPU fault instead of a clean filc
  trap; real
  uppers are < 2^48, so `upper - size` never wraps and any eff that large
  fails the compare. (The ptr-store sequence's inline upper-bound check uses
  the same form; the size==1 arm needs no form change — a direct `eff uge
  upper` cannot wrap.)
- AVX512 {k}-masked and AVX2 vmaskmov/vpmaskmov memory operands through a ptr
  temp get the MASK-AWARE access check (x86_64 only), exactly the algorithm
  the Fil-C compiler emits for the masked intrinsics (FilPizlonator's
  lowerIntrinsicAccess, verified against clang output): for a fixed-position
  access of N lanes x E bytes (V = N*E the full footprint), flight ptr
  (eff, lower), upper at [lower-16]: (1) ValidObject — lower == 0 fails EVEN
  when the mask is zero (a size=0 origin makes the runtime report "cannot
  access pointer with null object."); (2) stores get the usual CanWrite
  aux-flags test; (3) fast path: eff < lower -> below-slow, eff > upper - V
  -> above-slow (overflow-free), else execute with no mask work; (4)
  below-slow: mask == 0 -> execute (masked-off lanes touch nothing), else
  i = cttz of the N-bit-truncated mask and fail iff eff < lower - i*E —
  contiguous expand/compress forms always fail there (the access starts at
  eff); (5) above-slow: mask == 0 -> execute, else fixed-position fails iff
  eff > upper - (h+1)*E (h = the highest set mask bit), contiguous fails iff
  eff > upper - popcount(mask)*E; (6) failures call the runtime's dedicated
  masked fail functions (filc_masked_read/write_check_fail, resp.
  filc_expand_read / filc_compress_write_check_fail — new fail-stub kinds
  marshalling (iv, lower, mask, V, origin) resp. (iv, lower, mask, E, V,
  origin) with a plain 16-byte filc_origin), producing "masked read not in
  bounds (even accounting for the mask)." & co. The mask is extracted into a
  GPR with kmovw/kmovd/kmovq ({%kN}) resp. vmovmskps/vmovmskpd (the AVX2
  mask vector's per-lane sign bits) and truncated to exactly the lane count.
  Supported: {k}-masked vector moves (vmovdqu8/16/32/64, vmovups/upd, the
  aligned vmovdqa32/64 and vmovaps/pd, keeping their clamped-to-8 alignment
  check), the truncating/saturating vpmov stores (E = the memory element
  size, N = the memory lane count), vexpand*/vpexpand* loads and
  vcompress*/vpcompress* stores (contiguous), and the AVX2 vmaskmov/vpmaskmov
  forms. {%k0} is rejected (not
  a valid writemask — gas rejects it too); masked forms of anything else
  (masked ALU memory sources, gathers/scatters as ever, AMX) stay rejected;
  {k}-masked STACK accesses stay rejected (the frame rewrite virtualizes/
  materializes slots and cannot model masked-off lanes); and a {k} on a
  BROADCAST memory operand ({1toN} or vpbroadcast*/vbroadcast*) rides the
  plain element-width check — the read is unconditional, the mask only gates
  the register destination (verified against the SDM and filcc).
- annotations are validated, never silently ignored: `;! load ptr` / `;! store
  ptr` require a plain 8-byte GPR load/store of the matching direction (a
  mismatch would silently replace the instruction with an invisicap access of
  the wrong shape) — on a frame-slot access the frame rewrite instead accepts
  exactly the plain 8-byte register<->slot move form and drops the annotation
  (the capability rides pointer flow; see the frame section), and a
  memory-destination RMW carrying one is rejected
  (pointer RMWs need `;! load store ptr`); the five ptr-family annotations
  (`;! atomic load ptr`, `;! atomic store ptr`, `;! atomic ptr`,
  `;! load store ptr`, `;! atomic load store ptr`) are shape-validated by the
  per-arch backend (`ptrAtomicShape`): the atomic load/store forms are at
  least as strict as the plain ones, `;! atomic ptr` requires an 8-byte
  memory-destination cmpxchg, the RMW forms require a supported 8-byte
  mem-RMW, everything else is rejected with a precise error (on
  cmpxchg8b/cmpxchg16b EVERY ptr-family annotation is rejected — a
  double-width CAS cannot operate on invisicaps); any other
  unrecognized annotation string on an instruction is a compile-time error.
  (Marker spelling, once, since these bullets all use the universal form: every
  `;!`-spelled annotation can equivalently be written
  `#!` on x86_64 or `//!` on arm64 — the RECOMMENDED spellings, see README's
  "Annotation markers". The annotation NAME is what the bullets document; the
  marker only introduces it, whichever of the three is used.)
- calls (`;! sig` on the call insn — REQUIRED on every direct call: an unannotated
  direct `call foo`/`bl foo` is rejected by body validation on BOTH architectures,
  see Limitations) -> marshal args into the Fil-C CC registers, call the
  callsite thunk `pizlonatedFI<sig>_foo`, test the exception flag (propagate on
  throw), read results. If `foo` is defined and annotated in the same module,
  `pizlonatedFI<sig>_foo` is a strong `.set` alias of its fast entrypoint (no
  resolver involved); otherwise sarcasm emits one weak/hidden callsite resolver
  thunk per distinct called external — it resolves the callee through
  `pizlonated_foo`, validates non-null capability, FUNCTION special type,
  canonical intval and signature (a DATA symbol panics at the special-type
  check), takes the fast entrypoint on an exact signature match, and marshals
  through the generic buffer CC on a mismatch.
- indirect calls (`call *%reg ;! sig(...)` on x86_64, `blr xN ;! sig(...)` on
  arm64 — both architectures support REGISTER-operand annotated indirect
  calls through the same arch-neutral transform code; on arm64 validateBody
  delegates to the shared annotation walk, which accepts exactly the annotated
  register-indirect shape) -> filcc's exact indirect-call sequence for the
  flight pointer (P = target intval temp, L = its lower temp): L==0 -> fail;
  aux = [L-8] must satisfy (aux & 0x780000000000000) == 0x80000000000000
  (special type FUNCTION); P must equal aux & 0xFFFFFFFFFFFF (the canonical
  entrypoint); then the signature word at [L+16] dispatches: a match calls
  the fast entrypoint at [L+0] with the direct call's fast-CC marshalling
  (rdi=myth, rsi=L, dense args; pointer args as iv,lower pairs), a mismatch
  runs an INLINED generic (buffer-CC) call through [L+8] — the arguments are
  stored into my_thread's CC buffer (data words at 128(myth), aux/lower words
  at 384(myth), zeroed aux for scalars), rdx = argument byte size, and after
  the call the returned ret_size in rdx is checked (else
  filc_cc_rets_check_failure) and the result unmarshalled from the buffer —
  exactly the callsite thunk's L_generic mismatch path, so (unlike filcc,
  which calls the weak pizlonated1ET<sig> thunk there) sarcasm has no link
  dependency on pizlonated1ET<sig>, which exists only when some C compilation
  unit contains an indirect callsite with that signature. Both paths rejoin at
  the direct call's exception-flag test
  and result unpacking (a pointer result's lower comes from rcx and is rooted
  immediately). All failure edges share one stub:
  filc_check_function_call_fail(rdi=P, rsi=L). The target register's web must
  be a known pointer value (ptrflow must know its lower) — a pointer
  argument, a `;! load ptr` result, or a ptr-returning call's result;
  anything else is a compile-time error, as are an UNANNOTATED indirect call
  (which would otherwise reach memory unchecked, with no caller-saved clobber
  modeling) and ANY memory-operand indirect call (`call
  *mem` — the loaded value has no capability; load the function pointer into
  a register first, e.g. via `;! load ptr`). The lift models the yolo
  argument registers as uses and the result register as a def for an
  annotated indirect call exactly like a direct one, and the renderer emits
  the AT&T `*` for indirect call/jmp operands (clang's integrated assembler
  rejects the star-less form). On arm64 the same sequence is emitted for
  `blr xN ;! sig(...)` through the same shared code with the arm64 CC
  registers (x0=myth, x1=L, dense args from x2, w2=argument byte size,
  x1 doubles as the ret-size register, fail stubs use plain `bl` — no @PLT
  relocations); the signature immediate uses the same movz/sub-cmp/movk
  widening as the callsite resolver. Memory-operand indirect calls do not
  exist on arm64 (`blr` is register-only), so the x86 `call *mem` rejection
  has no arm64 analog.
- loops (back-edges from the CFG) -> insert a pollcheck at the loop header.
- X86_64 implicit-counter support (`loop`/`loopq`/`loopl`, `jrcxz`, `jecxz`):
  the counter is an IMPLICIT register operand the emitted instruction always
  operates on physical rcx, so the counter's (unified use+def+RMW) web is
  PRECOLORED to physical rcx (fixedReg from classify -> temps[t].precolor in
  the transform) — the modeled decrement/branch must land in the register the
  hardware actually decrements/tests. Two invariants make the precolor SOUND:
  - The counter's fixed color is EXCLUSIVE for the whole function (transform
    collects the fixedReg webs and hands the color set to regalloc's
    `reserved` option): rcx is removed from the allocator's color pool and
    coalescing into any precolored temp OF a reserved color is blocked, so no
    other web can ever be ASSIGNED rcx or INHERIT it by aliasing an entry-unpack
    or argument-marshal move. This de-precolors the entry/dense-arg webs the
    fast CC seeds from rcx (a pointer argument's capability lower at dense
    slot 2, an int argument's intval at dense slot 2): their entry unpack move
    (rcx -> allocated web) becomes a real copy and regalloc spills/reloads them
    like any web. Without this, a counter web defined while a pointer
    argument's capability LOWER web was still live silently destroyed the
    lower (the IRC's George criterion coalesced the lower into the pinned
    physical rcx) and every later bounds check read the COUNTER as the
    capability lower. Nested loops with two counters are hardware-faithful:
    each counter def is a modeled rcx web def and all counter webs alias the
    same physical register exactly as the hardware register does.
  - Annotated CALLS in a counter function split into three classes, each with
    its own handling of physical rcx:
    * POINTER-returning annotated calls (direct and indirect, `retIsPtr`): the
      counter is NOT preserved — the call DEFINES the counter web from the
      result's LOWER web right after the call's result unpacking. Under the FIP
      CC the callee delivers a pointer result's lower in retLo = rcx, so
      hardware rcx after the call IS the returned lower; the pre-call counter
      value is gone (the callee's return destroyed it), and restoring it would
      stomp the returned lower. The wire is a plain copy (rcx already holds this
      value, so it changes no hardware behavior); it makes the MODELED web
      match the register. The lower web is the callee's modeled capability
      lower (a real object base, or zero for an unmodeled result) — sarcasm
      never delivers an arbitrary asm-written rcx value as a returned lower,
      because the caller roots every call-result lower into a GC root slot and
      the GC marks filc_object_for_lower(lower) blindly (a fabricated lower
      would crash the next safepoint).
    * INJECTED runtime calls (pollcheck slow path, filc_allocate, the aux/barrier
      slow paths, the atomic pointer operations): the counter IS preserved
      (save/restore of the counter web through a fresh scratch web, which, being
      live ACROSS the call, the allocator keeps out of every caller-saved
      register — callee-saved or spilled). Hardware has no such call at all, so
      preserving the counter around it is definitionally exact.
    * NON-pointer-returning annotated calls (direct and indirect): the counter
      IS preserved the same way. This matches plain hardware only when the
      callee leaves rcx alone — sarcasm cannot see the callee's internal rcx
      usage, and the arg marshal writes dense rcx (a call's 4th GPR argument
      word, or a pointer argument's lower at dense slot 2) BEFORE the call,
      which plain hardware does not do. This residue is documented and
      deterministic, and preserving is the closest-to-hardware choice: plain
      hardware leaves the pre-call counter alone, while not preserving would
      let the marshal's dense-rcx write reset the counter every iteration (a
      `loop` countdown whose body calls never terminates).
    Every pollcheck in a counter function preserves rcx — the counter's OWN back
    edge passes its web explicitly (loopHeaderRcx), any other header (a GC-churn
    loop whose back edge is a plain `jmp`, a CAS retry loop) falls back to the
    representative counter web; a pollcheck at a non-counter back edge otherwise
    lost rcx to filc_pollcheck_slow. The noreturn fail stubs need no save.
    Functions WITHOUT counters reserve nothing and emit nothing — their output
    is unchanged.
- X86_64 rel8-counter branches (`loop`/`loopq`/`loopl`, `jrcxz`, `jecxz`) are
  rewritten at RENDER time, unconditionally, through a rel8-reachable
  TRAMPOLINE (x86_64_render): these instructions re-emit verbatim and have NO
  encoding other than rel8, while the instrumentation (the pollcheck at a
  back-edge label, the per-access bounds checks) routinely pushes their target
  beyond +-127 bytes — gas would reject the whole file with an opaque "value
  of ... too large for field of 1 byte" from the temp .yolo.s. Sarcasm cannot
  predict the post-instrumentation displacement, so every such branch is
  emitted as `loop .Lsarctramp_<fn>_<n>t` / `jmp .Lsarctramp_<fn>_<n>s` /
  `.Lsarctramp_<fn>_<n>t:` / `jmp <original target>` / `.Lsarctramp_<fn>_<n>s:`
  — the trampoline label is 2 bytes ahead (always in rel8 reach), the skip jmp
  lands past the stub, and the stub's `jmp` can be rel32. NO flag-affecting
  instruction is added (jmp preserves all flags; loop/jcxz do not read them —
  a dec/jne rewrite is REJECTED: it would change the flags the fall-through
  path observes), fall-through semantics are unchanged, and the IR-level
  instruction plus its original target stay untouched (validateBody,
  reachability, liveness, the counter precolor and the pollcheck-at-back-edge
  machinery all still see the original branch — the trampoline sits at the
  jump site, the pollcheck at the label site). `<n>` is a per-function
  statement-order counter, bumped past any user label name anywhere in the
  FILE (the .Lsarctramp_* symbols are file-global: a user label named like
  another function's generated trampoline name otherwise collides in the
  object; generated names of different functions cannot collide, since each
  embeds its own function name), so synthesized labels are unique and
  deterministic.
- `.alloca size, alignment, result` -> a GC allocation via filc_allocate (payload
  = allocation + 16, the capability lower rooted), not real stack memory — and
  without touching %rsp/sp, so the input keeps its stack semantics. size/alignment:
  immediates, GPRs (including pseudos), or spill slots; result: a register, a
  pseudo, or a spill slot. Wider-than-16 alignments over-allocate and align the
  payload up (the lower stays the payload base, so bounds checks cover the whole
  object); a dynamic alignment is validated at runtime (nonzero power of two)
  with a pure trap otherwise. The historical `;! alloca` annotations (which
  rewrote the input %rsp math) were removed and are compile-time errors.
- pseudoregisters (`%fil_<ident>` / `fil_<ident>`): extra 64-bit GPRs with no fixed
  physical register, numbered in a dedicated band at parse time and colored by the
  register allocator like any other virtual web (def/use/kill, calls, spills,
  pointer flow). GPR-only: combined FP/vector use and malformed names are
  compile-time errors.
- dead-code elimination then deletes instructions whose modeled defs nothing
  forward-reachable reads.
- fabricate prologue: SOV check + filc_frame push (prev,origin,roots) + callee-saved.
- roots: store each live-across-safepoint pointer's lower into a frame root slot;
  origin count field = number of root slots.
- injected RETURNING runtime calls (the pollcheck slow path, filc_allocate, the
  atomic pointer load/store/compare-exchange calls, the ptr-store
  aux-ensure/barrier slow paths) -> wrap in a vector save/restore; the
  source program never saw these calls and the runtime clobbers the vector
  registers. A no-op for GPR-only functions unless a signature in play carries
  a float/double class — the full mechanism (width-aware saves, reservations,
  the x87/k-opmask exceptions) is described in the frame section's FP/SIMD
  subsection and the arm64 NEON subsection.

- Determinism invariant: transform output is deterministic across processes —
  every site whose iteration order could reach the output (or the temp/slot
  numbering) iterates a sorted key array instead of a table. Re-verify by
  running the transform on the same input several times and diffing the
  outputs: all runs must be byte-identical.

### emit.luau + sarcasm.luau (driver)
- emit: renders the IR with colors via the per-arch render module; materializes spill
  slots; emits the prologue/epilogue with the exact callee-saved set actually colored;
  appends glue via the per-arch glue module. IRC actual spills are handled by rewriting
  (reload before use / store after def into a fresh slot) and re-coloring; the shared
  emission walk also eliminates redundant reloads and no-op self-moves.
- driver: `as`-like args. `-o x.o` default -> write `x.yolo.s` (temp, same dir) then run
  `as` (configurable via `--as`, default `as`) to make `x.o`. `--no-assemble`/`-S` ->
  emit assembly; if no `-o`, write `<input>.yolo.s`. Also splits the input into
  functions, auto-detects the target (detect.luau), and packs spill slots after each
  allocation round (slots with non-overlapping live ranges share an offset).

#### Command-line target selection (--x86_64 / --arm64 / --intel / --at&t)

The target is auto-detected as above; four options force it explicitly, bypassing
detect.luau:
- `--x86_64` — select the X86_64 backend; the input syntax (AT&T vs Intel) is still
  auto-detected, so a `.intel_syntax`/`.att_syntax` directive still applies. When
  the input carries no syntax directive and no x86 syntax marker at all, the
  syntaxless forced case defaults to AT&T (GAS's x86 default): an unadorned
  x86_64 parse would silently be INTEL parsing (x86_64_parse only special-cases
  "att"), so bare `--x86_64` is pinned to AT&T. An explicit `--intel`/`--at&t`
  still wins.
- `--arm64` — select the ARM64 backend.
- `--intel` — select the X86_64 backend with Intel input syntax.
- `--at&t` — select the X86_64 backend with AT&T input syntax.

The options conflict with each other: `--x86_64` with `--arm64` (both select an
architecture), `--intel` with `--at&t` (both pin a syntax), and any architecture
selector with a syntax-pinning selector (`--x86_64` with `--intel`/`--at&t`,
because a pinned syntax already implies X86_64; `--arm64` with all three).
Conflicts are usage errors (exit code 2) naming the flag seen earlier on the
command line; repeating the same option is harmless.

## Limitations (compile-time rejections)
Assembly that cannot be proven safe is rejected with a clean `sarcasm: <file>: <msg>`
error (exit code 1). Current limitations, enforced on both architectures unless noted:- Every function declared `.type NAME, %function` and defined in the file MUST carry a
  signature annotation on its label; an unparseable signature is likewise rejected.
- GPR argument-word MARSHALLING is unbounded on EITHER architecture (FP arguments
  are bounded at 8: xmm0..xmm7 / v0..v7), but every signature is ultimately
  bounded by the signature-number encoding that names its entry symbol (see the
  arm64 stack-words subsection's encoding-ceiling bullet): the number
  (`1 + Ret + 133*Arg`, sig.luau, one base-11 digit per argument) is a double —
  exact through 2^53 (14 all-scalar / 13 pointer argument words), still
  assembling through 19 all-scalar / 18 pointer argument words, and rendered in
  scientific notation — so the file fails at `as` time — at 1e21 and up;
  identical on both architectures and pre-existing. The fast CC packs the first argument words
  densely — x86_64: four into rdx,rcx,r8,r9; arm64: six into x2..x7 (a pointer arg
  occupies two words — one can straddle the last register's stack boundary) — and
  passes the rest on the stack as densely packed 8-byte slots, which sarcasm marshals
  in both directions. At ENTRY, the unpack loads words 4+/6+ read-only from the
  caller's outgoing-args area (`[rsp + frame + 8 + 8*w]` on x86_64, above the return
  address; `[sp + frame + 8*w]` on arm64 — no return-address word — remapping them
  onto the yolo register sequence — e.g. `void(ptr,ptr,size_t)` loads the size_t
  from `[rsp+8]` into %rdx on x86_64); the SysV 7th+ / AAPCS 9th+ integer arguments
  (read at `8+8i(%rsp)` on x86_64 — directly or through a register that parked the
  entry `%rsp` — and at `[sp, #frameSize + 8*i]` on arm64, against the body's
  frame base at its DEEPEST sp, or the same argument word at any other depth via
  the tracked net sp adjustment — see the arm64 stack-words subsection;
  sp-DIRECT reads only on arm64 — x29/alias spellings are neither
  redirected nor accepted, see the arm64 stack-words subsection) are redirected to argument-slot webs (GPR reads) or a materialized frame
  area (FP/vector reads; x86_64 only — arm64 FP args always ride v0..v7) fed from
  the same incoming words. At a CALLSITE, dense words 0..3/0..5 marshal into the CC
  registers and words 4+/6+ are stored into the outgoing-args area at `8*j(%rsp)` /
  `[sp, #8*j]` before the call (the stack pointer dropped over them and restored
  right after), exactly like pizlonated clang; the callsite resolver thunk flows its
  incoming stack words through to the callee in place on the fast path and reads
  them back into the CC buffer on the generic path (arm64's hold pool covers at most
  the six register-resident words — stack words need no hold).
- arm64 passes unknown/unmodeled mnemonics through to the assembler verbatim
  (pre-existing leniency; the >3-argument gate removed for #369 used to pre-empt
  some malformed files earlier, rejecting a wide signature before the body was
  validated — such files now fail at `as` time instead, or pass through and let
  the assembler speak).
- The outgoing stack-argument window and the incoming-word loads are bounded by
  the add/sub `imm12` encodings (at most 4095, or 4096-multiples via the `lsl
  #12` form) and `ldr`'s scaled imm12 (displacement at most 32760; deeper frames
  are a loud error) — fail-closed clean rejections, reachable only with absurd
  signatures. The immediate-encoding constraint is pre-existing on both
  architectures (it already bounded x86_64's window); on arm64 the outgoing
  window itself is NEW (it arrived with #369's stack-argument marshalling — before
  that, arm64 signatures were rejected above three register arguments and the
  window could never be reached), so only the encoding bound, not the window,
  is pre-existing there.
- Indirect calls: on BOTH architectures a register-indirect call is supported
  when it carries a `;!` callsite signature and its target register's web is a
  known pointer value (`blr xN ;! sig(...)` on arm64 — validateBody delegates
  to the shared annotation walk; `call *%reg ;! sig(...)` on x86_64; see the
  transform section's indirect-call bullet for the emitted check and dispatch
  sequence). Rejected on both: an unannotated register-indirect call
  ("indirect call has no signature annotation (annotate the callsite with the
  callee's signature, e.g. `int(ptr)`)"), and an annotated call
  whose target web is not pointer-typed ("indirect call target must be a
  function pointer value..."). On x86_64 additionally ANY memory-indirect call
  `call *mem`, annotated or not ("indirect call through a memory operand
  cannot be made memory-safe (load the function pointer into a register
  first...)") — memory-operand indirect calls do not exist on arm64
  (`blr` is register-only).
- Unannotated DIRECT calls (`call foo` with no signature annotation) are
  rejected on BOTH architectures (validateBody, gated on each backend's
  `strictBodyValidation` — enabled on both: a passthrough would land the call
  in the callee's FIP body without myth marshalling and could never link
  against C callees, which filcc names `pizlonated_*`, never bare `foo`). The
  rejection message matches arm64's ("call to 'foo' has no signature
  annotation (annotate the callsite, e.g. `call foo ;! int(ptr)`)").
- Indirect BRANCHES are rejected on BOTH architectures in all raw forms: arm64
  `br xN` and `b xN`/`cbz xN, xM` with a register operand (any non-label branch
  target classifies as an indirect branch), and x86_64 `jmp *%reg` / `jmpq *%reg`
  and `jmp *mem` (both classify as indirect branches — the renderer would
  otherwise pass `jmp *%rax` through verbatim as an uncontrolled branch; memory
  targets are also caught by the moffs rejection when the operand names a symbol
  or absolute address, e.g. `jmp *myglobal`). A branch whose target operand is
  not a label at all (`jcc *%reg`, which is not even encodable, or a raw
  absolute `jmp $imm`) is rejected by the shared no-label-target check; a branch
  to a non-local LABEL is a tail call and is rejected on both (even annotated).
  Label-target branches inside the function (loop back-edges, `jmp
  .Llabel`/`1b`) keep working — all of this closes the same unvalidatable
  control-flow hole.
- (x86_64) explicit high-byte operands (%ah/%ch/%dh/%bh) are MODELED EXACTLY
  with the pin machinery (classifyHighByte in x86_64_isa.luau): the parser maps
  a high-byte name to its register's web (nums 0-3, width 8 — the SAME web as
  the low-byte al/cl/dl/bl; the web model has no subregister view), so every
  GPR operand of an instruction carrying a high-byte operand is pinned to its
  SPELLED physical register (emitPinned copies the reaching webs in, emits the
  spelled instruction, copies the results back out). A high-byte source reads
  bits 8-15 of the enclosing register's pinned physical register; a high-byte
  destination merges into bits 8-15 and preserves the rest (an RMW of the
  enclosing web); a low-byte partner destination (movb %ah, %cl) is likewise an
  RMW (its bits 8-63 flow through the pin), while a movzx/movsx destination is
  a PURE def (the instruction zero-extends). The renderer keeps the high-byte
  name for pinned operands (emitPinned tags them; build.rp alone would render
  the LOW byte). Supported forms: movb (reg-reg and imm), movzbl/movzbw/
  movsbl/movsbw reads, the byte ALU/cmp/test/inc/dec/neg/not forms, setcc, and
  xchgb. Rejected cleanly (gas also rejects them): a high-byte operand with a
  MEMORY operand (the bounds-check rewrite addresses memory through an
  allocated register that could leave the REX-free registers), any partner
  that requires a REX prefix (byte partners other than %al/%cl/%dl/%bl,
  partners numbered 8+, any 64-bit operand — so movzbq/movsbq with a high-byte
  source are out), a high-byte shift count (only %cl encodes one), and a
  high-byte movzx/movsx destination (not an encoding). lahf/sahf are unaffected
  — they stay modeled as implicit full-web RMW/use of the 64-bit rax web
  pinned to physical rax.
- A branch to the function's OWN ENTRY NAME (`jmp f` from inside `f`) is
  rejected on BOTH architectures (shared validateBody branch-target check): the
  entry label is in the body's local-label set, but the entry symbol itself is
  renamed away, so the branch would only die at link time ("undefined
  reference") — and if it did link, re-entering the prologue would re-run the
  SOV check against a perturbed rsp and grow the frame unboundedly.
- A body that can FALL OFF ITS END is rejected on BOTH architectures: a shared
  reachability worklist over the raw body's statement indices (unconditional
  label branches go only to their target; conditional branches also fall
  through; `ret` stops a path; trapping instructions — `ud2`/`int3`/`int`/`hlt`,
  which classify reports as `control == "none"`, `fallsThrough == false` — stop
  a path too, since a trap never falls through and never returns; every other
  statement — calls and indirect forms included — falls through) proves whether
  the index one past the last
  statement is reachable, i.e. whether some control-flow path runs past the end
  of the body without executing `ret`; the emitted FIP body would then fall
  through into sarcasm's own next emission (the generic-entry thunk or a fail
  stub) and execute through caller-garbage registers. Error: `sarcasm: function
  'f' can fall off the end of its body; every control-flow path must end with a
  ret instruction: ...`. A body ending in an infinite loop has NO reachable
  fall-off and stays accepted. This runs before the frame pass, whose
  control-flow walk only understands validated bodies. One conservative
  consequence: a call to a noreturn function is still just a call — it falls
  through — so a body whose ONLY exit is such a call is rejected; restructure
  it with a `ret` after the call (unreachable but present) or an explicit
  infinite loop. The one non-`ret` way to end a body is a trap: `ud2` (either
  the mnemonic or the `.byte 0x0f,0x0b` encoding, which the byte decoder turns
  into `ud2`) raises #UD unconditionally, so a body ending in `ud2` has no
  reachable fall-off and is accepted with no trailing `ret`. classify marks the
  trap set `{ud2, int3, int, hlt}` terminal (mirroring x86_64_frame's
  successors(), which has always treated exactly these as non-fall-through), so
  the lift's reaching-definitions, regalloc, DCE, the tailcall region walk, and
  the localcall clone-range walk all see the same no-successors semantics. `int
  $N` for `N != 3` never reaches an accepted body (fp.unsafeReject rejects it),
  which is what makes treating `int` as terminal sound: the only surviving
  spelling, `int $3`, raises SIGTRAP, and Fil-C does not allow SIGTRAP handlers
  (or SIG_IGN), so execution cannot resume past it — the Linux `int 0x80`
  return path is unreachable by construction.
- Top-level (inter-function) content is scanned on BOTH architectures.
  On X86_64, contiguous top-level data under `.section .rodata*`/`.data`/`.bss`
  (plus `.comm`/`.lcomm`) is COLLECTED into Fil-C data objects (DOs) — the
  global-variables feature, see the "Global variables (x86_64 and arm64
  readonly data)" section below. On arm64, readonly `.rodata*`/`.data.rel.ro*`
  blocks are likewise collected (LOCAL labels only — see the arm64 subsection);
  on arm64 for writable sections, and on x86_64 for content outside those
  sections, the historical
  uniform semantics apply: data under a global or referenced label,
  symbol/macro definitions (`.equ`/`.set`/`.macro`; on arm64 also
  `.comm`/...), instructions outside any function, and labels outside any
  function are rejected; provably dead content (an unreferenced, non-global
  local label and its data bytes) is dropped, and structural directives
  (`.text`, `.section .note.GNU-stack,"",@progbits`, `.p2align`, `.cfi_*`,
  `.type`, `.size`, ...) stay accepted+ignored. On x86_64 `.equ`/`.set`/`.macro`
  stay rejected everywhere and `.quad label`-style pointer initializers are a
  clean compile-time rejection.
- On X86_64, instructions that manipulate processor state sarcasm cannot model, or
  that touch memory the checker cannot see, are rejected with clean `sarcasm:`
  errors — the full class list with per-instruction reasoning is in the
  enter/enterq bullet below.
- Exception propagation through sarcasm x86_64 frames: NOT SUPPORTED (intentional,
  for now). The x86_64 glue emits every function origin with personality_getter = 0
  (`.quad 0`) and can_throw = can_catch = has_setjmps = 0 (`.byte 0/0/0`), so Fil-C
  unwinding (filc_native__Unwind_RaiseException, libpas/src/libpas/filc_runtime.c)
  fatals at any sarcasm x86_64 frame whose origin is !can_catch: a C++ exception
  thrown in code CALLED from sarcasm x86_64 assembly terminates the process instead
  of reaching a handler in an outer frame — it can neither be caught inside nor
  propagate through the sarcasm x86_64 frame. The arm64 glue emits can_throw =
  can_catch = 1 (personality still NULL — no landing pads, so a throw still cannot
  be CAUGHT inside sarcasm code, but it DOES propagate through sarcasm arm64
  frames). Detailed in ABI-NOTES-x86.md's "Exceptions / unwinding" section.
- Floating-point signatures: float/double are FULLY SUPPORTED in `;!`
  signatures on BOTH architectures, entry and callsite alike (see the
  "Floating-point signatures" section below). Still rejected on both:
  `long double` (no fast CC on arm64; stack-passed on x86_64) and the vector
  classes (a vec4 signature would need q-register/xmm-vector CC machinery,
  and filcc's encoding only matches sarcasm's formula for vec4 anyway).

- Taking the address of the stack frame is rejected (cannot prove safety): by
  address arithmetic off the stack register (`add xD, sp, #k` / `leaq
  8(%rsp), %rax`), by copying it (`movq %rsp, %rax`), or by storing it into a
  frame slot (`movq %rsp, (%rsp)` — the slot virtualization rewrites only the
  memory operand, so the live sp/fp value would leak into a virtual temp). The
  exceptions: address arithmetic landing INSIDE the promoted frame-escape region
  (redirected to a real pointer into the GC region — the region covers the fixed
  frame above the outgoing stack-argument band, see the frame section's
  escape-promotion subsection) and the phantom saved-rsp carrier flow
  (every use of the parked value is dropped or rejected, so nothing observable
  escapes — see the frame section). The
  full mid-function stack-pointer-movement policy is in the frame section.
- Stack accesses outside the input frame — below it (on X86_64, below the
  128-byte SysV red zone under rsp, via rsp- or normalized rbp-relative
  offsets alike), above it, or stores into the caller's argument area — are
  rejected, as are indexed stack-relative access and a stack-relative memory
  operand with a SYMBOLIC displacement (`movq foo(%rsp), %rax`) — its target
  is unknown at compile time, so it cannot be bounds-checked or virtualized.
- `.alloca` requires exactly 3 operands (size, alignment, result) of the
  documented shapes; anything else (symbols, FP/vector registers, heap memory,
  bad immediates) is rejected. A `.alloca` in a promoted-region frame COMPOSES
  with the promotion — two independent `filc_allocate` calls, the frame region
  and the `.alloca` object (see the frame section's escape-promotion
  subsection). At an unknown depth with spill-slot operands it is rejected
  rather than silently mis-virtualizing the slot.
- Dropping the alloca's %rsp-mutating instruction also discards its flag effects: a
  body whose control flow consumes the flags of that instruction (branching on the
  allocation's `sub`/`mov` flags) observes different flags than hardware. An
  alloca-using body must not branch on the flags of its dropped stack math.
- On ARM64, memory operands on non-load/store instructions are rejected; X86_64 accepts
  them (e.g. `addq (%rsi), %rax`) — on X86_64 any memory operand is modeled as a real,
  bounds-checked access.
- On ARM64, NEON/FP (AdvSIMD) is IN SCOPE (see the arm64 NEON subsection of
  the frame section): b/h/s/d/q/v registers and structure lists pass through,
  heap accesses are checked at exact widths, frame slots virtualize into the
  GPR slot webs. Rejected: SVE/SVE2 ("SVE is not yet supported (NEON/AdvSIMD
  only)"), the NEON forms that cannot be virtualized on a FRAME base (on a
  heap base they are supported at exact widths), NEON structure pre-index
  writeback (no such encoding in the modeled subset), a memory operand on any
  non-load/store mnemonic (prfm & co), and `long double`/vector signature
  types.
- On X86_64, `enter`/`enterq` is rejected (packed frame setup sarcasm does not model —
  see the frame section). FP/SIMD code is IN SCOPE (see the FP/SIMD subsection of the
  frame section); the only rejected instructions are ones whose memory-safety effects
  cannot be checked, each with a clean `sarcasm:` error. They fall into classes:
  * PRIVILEGED / SYSTEM STATE, whose effect on memory safety is unknowable:
    syscall/sysenter/sysexit/sysret, port I/O (the in/out family), hlt,
    wrmsr/rdmsr, mov to/from cr/dr, lgdt/lidt/lldt/ltr/lmsw, skinit. The
    unprivileged counterparts ARE supported at exact widths (sgdt/sidt=10,
    sldt/str/smsw=2, lss/lfs/lgs = destination size + 2-byte selector).
  * STATE THE FIL-C RUNTIME OWNS, which a silent write corrupts without a
    fault: FSGSBASE rdfsbase/rdgsbase/wrfsbase/wrgsbase (the fs/gs
    thread-pointer bases — a canonical wrfsbase replaces fs.base with no fault
    and TLS breaks, the rd forms leak the thread pointer), swapgs, WRITES INTO
    a segment register (a bad selector raises an unconverted hardware fault;
    the parser classifies %es/%cs/%ss/%ds/%fs/%gs as their own operand class,
    rc="seg", so the destination is visible), and PUSH/POP of a segment
    register (a push only READS the selector and a pop's selector load rides
    the stack push/pop machinery — the selector transfer is what the checker
    does not model). Plain selector READS pass through soundly, and
    segment-QUALIFIED memory operands (`%fs:0x28`) keep the symbolic-address
    rejection.
  * UNMODELABLE IMPLICIT MEMORY OR CONTROL FLOW: string instructions
    (lods/scas/cmps in every size — movs/stos ARE modeled, see below) and the
    repne/repnz prefixes, rep*/repe/repz on anything but movs*/stos*, and the
    xacquire/xrelease prefixes (implicit rsi/rdi memory the checker cannot
    see),
    gather/scatter, maskmovdqu/maskmovq (implicit DS:rdi destination),
    umonitor (arms monitoring on a range whose extent cannot be
    bounds-checked), clzero/xlatb (implicit rax / rbx+al memory), lcall/ljmp
    (an invisible far-return-frame stack push), TSX xbegin/xend/xabort
    (transactional control flow and memory; on TSX-less hardware the
    encodings are #UD), the CET `notrack` prefix (changes indirect-branch
    tracking for the instruction that follows) and `setssbsy` (a shadow-stack
    write through the implicit SSP), SGX encls/enclu/enclv (implicit
    eax/rbx/rcx plus enclave-controlled memory).
  * IMPLICIT OPERANDS THE DEF/USE MODEL CANNOT EXPRESS, which regalloc could
    silently rename: the pcmpestri/pcmpistri family (the estri forms read
    rax/rdx as string lengths, the stri forms clobber rcx) and
    umwait/tpause (the implicit edx:eax TSC-deadline pair). The
    cpuid/rdtsc/rdtscp/xgetbv/rdpkru/wrpkru/monitor/mwait family IS modeled
    exactly and pinned (see the x86_64 backend notes).
  * STATE IMAGES OF UNTRACKED SIZE: the xsave/xrstor family (CPU-dependent
    image size — fxsave/fxrstor ARE supported, a fixed 512-byte image) and
    fsave/frstor/fstenv/fldenv (x87 environment/state saves).
  * FOOTPRINTS THAT ARE NOT ONE CHECKABLE ACCESS: AMX tile instructions (a
    strided, palette-configuration-dependent footprint, up to 16 rows x 64
    bytes) and the {k}-masked forms of anything outside the supported set
    (masked ALU memory sources, {%k0}, {k}-masked stack-frame accesses). The
    SUPPORTED masked forms — vector moves, truncating stores, expand/compress,
    the AVX2 vmaskmov/vpmaskmov forms — get the mask-aware check (see the
    transform section), and UNMASKED expand/compress stays supported at full
    vector width (no writemask = all lanes, a contiguous full-width access).
  * ENCODINGS WITH NO MODELED MEMORY FORM: `lock` outside the exactly-modeled
    memory-destination RMWs — classify allows it exactly on
    add/adc/and/or/sbb/sub/xor, inc/dec/neg/not, xadd, cmpxchg,
    cmpxchg8b/cmpxchg16b (the hardware locked set intersected with the modeled
    set); the locked instruction rides the normal write-classified checked
    path (including the not-readonly CanWrite test) and the renderer re-emits
    the prefix, while `lock` on a stack-frame access is rejected by the frame
    rewrite (which runs BEFORE classify) — the slot virtualizes/materializes,
    so accepting the prefix would silently elide it, a locked RMW degenerating
    into an unlocked register operation. Also xchg with a MEMORY operand (an
    implicitly LOCKED RMW that is not one of the exactly-modeled memory RMWs;
    register-to-register xchg IS modeled), the register-to-register movbe
    spelling (its only baseline encodings are byte-swapping MEMORY moves —
    the load/store forms ARE modeled, see below), and `int N` for N≠3
    (int3/`int $3` stay legal — like ud2 they only raise SIGTRAP/SIGILL,
    which Fil-C forbids installing handlers for, so a merely-trapping
    instruction is fine).
  * MEMORY FORMS WHOSE WIDTH OR ADDRESS CANNOT BE MODELED: unknown mnemonics
    with memory operands (the width is undeterminable and a guess could
    under-cover the access — enqcmd's m512 source, an unknown vector load — so
    unknown+mem REJECTS rather than guessing; unknown REGISTER-only forms pass
    through with the conservative first-register-def/rest-use model, which
    covers only genuinely-unknown register-only mnemonics, since the common
    compiler-output families have exact width/def-use entries in
    x86_64_fp.luau and the implicit-register class is pinned); and symbolic
    (RIP-relative/global) / absolute-address (moffs) operands — a bare
    (non-$-prefixed) AT&T symbol operand LOADS from the global and a bare AT&T
    numeric literal loads from that address (NOT an immediate move), while
    gas's Intel syntax gives a bare symbol the same absolute-moffs reading
    (proven against gas/objdump: `mov rsi, myglobal` emits an R_X86_64_32S
    absolute relocation — only a bare NUMBER is an immediate there) — so both
    reject as un-checkable memory accesses ("memory access with a symbolic
    address cannot be bounds-checked (if '<sym>' is a Fil-C global defined in
    another module, annotate the instruction with `#! global ptr`)" /
    "...with an absolute address..."). RIP-RELATIVE operands are the global-
    variable path, exempt when the symbol resolves to a same-file data object
    (see "Global variables (x86_64 and arm64 readonly data)"): a same-file
    rip-relative lea seeds a
    pointer, and a same-file rip-relative access materializes its capability
    from the data object and rides the ordinary checked path. The rejection
    fires for
    every operand position (load, store, ALU source, push/pop), FP/vector
    forms included, and covers indirect-branch memory operands uniformly:
    `jmp *myglobal` / `call *myglobal` / `jmp *0x600000` branch THROUGH an
    absolute memory operand (an un-checkable read of the branch target, not a
    direct branch to it), and `je *myglobal` has no indirect encoding at all
    (rendering would silently emit the DIRECT branch), so the `*` marker
    overrides the code-target exemption and rejects with the same messages.
    Exempt: direct branches (call/jmp/jcc to symbols and numeric local
    labels), register-indirect branches (`jmp *%rdi`), register-based
    memory-indirect branches (`jmp *(%rax,%rcx,8)` — checked like any memory
    operand; memory-indirect CALLS are instead rejected), lea (address
    arithmetic, no dereference), $imm, and plain segment-register moves.
  * WIDTH LIES: an Intel PTR size annotation that CONTRADICTS the
    ISA-determined memory access width — rejected on the heap and stack paths
    alike (`PTR size annotation (N bytes) contradicts the memory access width
    (W bytes) of '<mnem>'`), since a lying annotation would under-size the
    bounds check or the materialized stack slot; the rule also fires on the
    GPR heap path (`mov WORD PTR [rdi], rax` stores 8 bytes, not 2) and on GPR
    accesses materialized into an FP-tainted frame cluster. The exceptions are
    the narrowing exemptions (movzx/movsx/movsxd; no-GPR-operand forms like
    push/pop/call/jmp and mem-only inc/dec/neg/not) and the size-driven widths
    (x87 memory forms, cvtsi2ss/sd integer source, narrowing converts,
    source-register-determined movnti) — see the x86_64_fp.luau module entry.
    An x87 PTR form the ISA does not have (`fst TBYTE PTR`) rejects with
    `<mnem> has no <N>-byte memory form` rather than rendering a nonexistent
    instruction;
  * FP/SIMD stack accesses needing more than 16-byte alignment (see the frame
    section).
  `long double`/vector signature types are rejected on both architectures;
  float/double signature types ARE supported on both (see above).

- On X86_64, an AT&T-style parens operand field in Intel-syntax input is
  rejected ("AT&T-style operand in Intel-syntax input (use [bracket] memory
  operands)") — see the `*_parse.luau` module entry for the rationale (such a
  field would otherwise re-render verbatim as AT&T memory syntax with Intel
  dest-first operand order and NO capability/bounds check).
- Intel-syntax lowercase `ptr` (e.g. `qword ptr [rbp-8]`) mis-parses as a
  symbolic displacement and rejects — uppercase `PTR` is required (a known
  parser gap; gcc emits uppercase, so real compiler output is unaffected).
- X86_64 output is always AT&T syntax, even when the input is Intel syntax.
- Stack buffers (x86_64, see the Stack buffers section): long forms inside
  local subroutine bodies are rejected (the file-wide declaration scan sees
  only function bodies; the per-function resolution fail-closes rather than
  diverging). Annotations on cloned statements (localcall/B2 clones), in the
  prologue prefix at a perturbed depth, or at unprovable depths are rejected.
  A body whose frame traffic is ONLY through alias registers and string ops
  is fine (string ops end the prologue scan), but an alias-declared buffer
  must still land within the declaring statement's provably-allocated stack
  (`K + lo >= D0 - dDecl`): at an ordinary frame depth that is the frame
  itself, and at a mid-function inner-frame depth it additionally covers the
  inner frame's own allocated bytes below the frame base (see the Stack
  buffers section). Aligned accesses wider than 16 bytes are rejected in buffer ranges
  (the synthesized frame guarantees only 16-byte alignment for the region);
  `cmpxchg8b/16b` and the `lock` prefix stay rejected on stack accesses,
  buffer ranges included.
## Global variables (x86_64 and arm64 readonly data)

x86_64 sarcasm turns same-file data and annotated extern references into real
Fil-C globals, mirroring what FilPizlonator emits for a C global (the emission
was verified byte-for-byte against `clang -O2 -S` output). arm64 gets the
readonly LOCAL subset of the same machinery (see the arm64 subsection below)
and keeps the historical rejections everywhere else (writable sections, the
top-level data scan, and most of the forged-address checks).

- **Data objects (DOs).** The driver collects contiguous top-level data under
  `.section .rodata*`/`.data`/`.bss` (plus, on x86_64, `.comm`/`.lcomm`) into
  DOs: one DO per maximal contiguous block of LOCAL data (labels map to payload
  offsets, so "lea a base label and read past a sub-label" keeps working —
  including any UNLABELED data ahead of the block's first label, e.g. keccak1600's
  `.align 256` + eight zero quads before `iotas`, whose leading bytes position
  the label at the exact input offset), one DO per EXPORTED (`.globl`/`.comm`)
  label with extent to the next label (C-side bounds are exact; an exported
  segment starts at its label, so leading unlabeled data drops there like
  before). Only scalar initializers: `.byte/.short/.word/.value/
  .long/.quad` (numeric), `.float/.double`, `.ascii/.asciz` (decoded and
  re-emitted as `.byte` lists so the computed payload size is exact by
  construction), `.zero/.space/.fill`, and `.p2align`/`.align` padding.
  `.quad label`-style pointer initializers (constant relocations) are a clean
  compile-time rejection; `.equ`/`.set`/`.macro` stay rejected everywhere;
  in-body data stays rejected. Truly unreferenced, non-global blocks drop (the
  dead-content rule). Data widths and `.align` semantics are arch-parameterized
  (on arm64 `.word` is 4 bytes and `.xword` 8, and `.align N` is the exponent
  form 2^N — verified against aarch64 gas — while on x86_64 ELF `.align N` is a
  byte count).
- **Emission** per DO (in `.data.rel.ro` when readonly, `.data` when writable):
  `.quad <DO>+total` (upper), `.quad 0+flags` (ObjectFlagGlobal at bit 48,
  plus ObjectFlagReadonly at bit 49 for const), payload at DO+16 — the payload
  base IS the capability lower, and the statically laid-out header makes the
  access checks work with no runtime registration. An alignment wider than 16
  is handled with FilPizlonator's leading-pad trick (`.zero A-16` before the
  header; the payload keeps its alignment). A synthesized `.Lglobalbase_<sym>:`
  label marks the payload base. Writable DOs additionally get a
  `.LpizlonatedGP_<sym>` flight-pointer cache cell (`.comm …,16,16`) and a
  `.LpizlonatedGS_<sym>` slow-init function (verbatim clang shape:
  `filc_global_initialization_start(myth, origin, &GP, &DO)` registers the
  object into the GC's global root set, `filc_global_initialization_end` fills
  the cell). Exported labels additionally get the `.globl pizlonated_<sym>`
  getter (verbatim clang shape; `(rdi=myth, rsi=origin or NULL)` ->
  `rax=intval, rdx=lower`) and the unsafe-export alias `.globl <sym>` +
  `.set <sym>, pizlonatedDO_<sym>+16` (`.hidden` propagates to getter and
  alias). Readonly LOCAL data emits only the DO (a readonly object can never
  receive a pointer store, so it never needs registration). `.comm
  name,size,align` becomes its own writable DO of `size` zero bytes, exported
  (a documented semantic change: commons become strong definitions and lose
  cross-module merging).
- **Access lowering, same-file symbols** (fully automatic — inferred from the
  collected data, no annotation):
  * `leaq sym(%rip), %r` (also `sym+K`) is a pointer SEED: iv = the lea
    (rendered verbatim) and lo = a synthesized `leaq .Lglobalbase_<sym>(%rip)`
    for readonly data, or the inline-GP materialization for writable data
    (mirroring filcc's same-module fast path: load the GP cell's two words,
    test both for zero, on zero call the GS slow-init — which registers the
    object — and `leaq pizlonatedDO_<sym>+16(%rip)` into both words). Indexed
    accesses through the seeded register are ordinary checked accesses (x86 has
    no rip+index addressing, so table traffic is always lea-then-index).
  * A DIRECT rip-relative access (`movl g+4(%rip), %r`,
    `movdqa K256+512(%rip), %xmm7`, an ALU-source/RMW form, ...) keeps the
    instruction verbatim and gets a synthesized effective-address lea, a
    synthesized payload-base lea, and the ordinary access check at the
    instruction's width/alignment; a store to a readonly table traps in the
    check's CanWrite test ("cannot write to read-only object."), exactly like
    a store to a const C global.
  * `#! load ptr` on a same-file global lowers as the scalar form (an
    unregistered object's aux is 0 -> null lower, which is correct: nothing
    was ever stored into it with a capability). `#! store ptr` and the atomic
    pointer family on a WRITABLE global force REGISTRATION first (the inline-GP
    materialization), then run the standard invisicap sequences; on a readonly
    global they trap in the sequences' CanWrite check.
- **Extern symbols: `#! global ptr`.** On a rip-relative lea or any
  rip-relative memory access to a symbol NOT defined in the file, the
  annotation materializes the flight pointer by calling
  `pizlonated_<sym>@PLT` (`rdi=myth, rsi=0` -> `rax=iv, rdx=lo`) — an injected
  nounwind runtime call (caller-saved clobbers, fpSave/fpRestore, counterGuard;
  NO exception branch, NO root store: a global's lower is a link-time constant
  into static ELF memory and FUGC never moves it). The lea form seeds (iv, lo)
  as a pointer; the direct form then runs the checked access through
  (iv+disp, lo), with the memory operand REWRITTEN to the materialized
  effective address (register-indirect — the verbatim rip-relative form would
  need the defining module's unsafe-export alias at link time, while the
  getter always returns the true payload address). `#! load ptr` /
  `#! store ptr` / the atomic pointer family keep their spellings on extern
  globals; the rip-relative operand shape implies the getter materialization
  (`#! store ptr` & co. run the invisicap sequences against the registered
  object). An unannotated rip-relative reference that resolves to nothing
  rejects with a message pointing at `#! global ptr`, and so does an
  unannotated rip-relative lea to anything but a body-local code label.
- **Validation.** `#! global ptr` is shape-checked (a lea or memory operand of
  the form `sym(%rip)`, no `@reloc` decoration) and arch-gated to x86_64; on
  arm64 it is an unrecognized annotation like before. The driver's collector
  and the transform's globals table are threaded through
  `transformFunction(..., { globals = ... })` into `computeAddr`, which
  resolves same-file dispSyms to their data object's payload base; ptrflow
  needs no change (the lea seeds ride `loadPtrDefs`).

### arm64: readonly local data (the crypto-table scope)

arm64 reuses the same collector and the same DO emission for a deliberately
narrow scope: READONLY data in `.rodata*`/`.data.rel.ro*` sections, LOCAL
labels only. That covers the arm64 crypto-assembly shape (constant tables —
round constants, S-boxes, twiddle factors — addressed with `adrp` +
`add :lo12:` and only read) without any of the machinery that is x86_64
machine code today:

- **Collection.** Same collector, arch-parameterized: arm64 writable sections
  (`.data`/`.bss`) are NOT collected — a `.section .data` switch closes any
  open readonly block and the content falls through to the top-level scan's
  identical dead-drop/live-reject behavior — and `.comm`/`.lcomm` stay on the
  scan's always-reject arm. An EXPORTED (`.globl`) label inside a live
  collected block is a clean compile-time rejection at the label's statement:
  "label 'X' is exported (.globl), and exported data objects are not supported
  on arm64 (same-file data object emission is x86_64 machine code; the arm64
  'global ptr' getter access only reads other modules' globals)" — exported
  data needs the GP/GS/getter EMISSION machinery (x86_64 machine code — the
  round-D extern-getter access only CALLS another module's
  `pizlonated_<sym>`; the arm64 glue emits no DO/GP/GS/getter for this
  module's own data), so a getter for this module's own exported object
  would be unusable; rejection is honest.
  Every arm64 desc is readonly and unexported, so the glue emits only the DO
  itself (dataobject.luau, the shared emission both backends use): a
  statically laid-out header makes the access checks work with no runtime
  registration.
- **The `adrp`/`add :lo12:` pair.** `adrp xA, sym` immediately followed by
  `add xD, xA, :lo12:sym` is the arm64 counterpart of a rip-relative
  `leaq sym(%rip)`: the SHARED matcher (arm64_codegen's `matchAdrpGlobalPair`,
  called from validateBody's forged-address admission AND the transform's
  classification walk, so admission and lowering can never diverge) resolves
  `sym` (optionally `sym+K` — arm64 keeps the offset in the parsed text and
  the matcher/reference-recording both strip it to the base name) to a
  collected data object. The pair then seeds the ADD's destination web like an
  x86_64 global lea: the ADD renders VERBATIM (its `:lo12:` symbol is the user
  label at its payload offset) and a synthesized
  `adrp dstLo, .Lglobalbase_<sym>` + `add dstLo, dstLo, :lo12:.Lglobalbase_<sym>`
  (`cg.leaAdrpLo12`) defines the capability lower. No flag save is needed
  (adrp/add write no NZCV flags). The ADRP itself needs no special handling —
  it flows through the plain arm and renders verbatim. Every later access
  through the seeded register — `ldr x0, [xD]`, `ldr x0, [xD, #imm]`,
  `ldr w0, [xD]`, a register-indexed `ldr x0, [xD, xN, lsl #3]`, or plain
  address arithmetic (`add x2, xD, #imm`) — runs the ordinary shared access
  check (null lower, alignment, CanWrite for stores, lower and upper bounds),
  exactly like compiled Fil-C: a load past the table's end traps with "cannot
  read pointer with ptr >= upper", and a store through the table traps with
  "cannot write to read-only object".
- **What stays rejected on arm64.** Writable sections (`.data`/`.bss`) and
  `.comm`/`.lcomm` (the scan's historical rejections); exported data (the
  exported-label rejection above); `adr xN, sym` (ALWAYS — even to a collected
  object: ADR's PC-relative span cannot reach the data-object symbol sarcasm
  emits for the payload base); a lone `adrp` with no immediately-following
  matching `add :lo12:` (and no `#! global ptr` annotation on an extern
  target — round D admits the annotated extern-getter adrp, seeding the
  destination web as a pointer via the cross-module getter contract);
  `ldr xN, sym` literal pools; a `:got:` relocation; and a `:lo12:` symbol
  folded into a memory operand (`ldr x0, [x1, :lo12:sym]`) EXCEPT the
  matching `[xD, #:lo12:sym]` access whose base carries a `#! global ptr`
  getter web (the getter returns the object's exact payload address —
  page(sym) + lo12(sym) — so the matching index strips to a plain `[base]`
  access that checks correctly; any OTHER symbolic index, a nonzero numeric
  offset, or writeback on a getter web rejects, since the getter provides
  the object's exact address, not its page). `.quad sym` pointer initializers
  reject through the collector's symbolic-initializer rule on both arches.
- **Reference recording.** The driver's `referenced` set records both the full
  symbolic text and its base name, so a table referenced only through
  `:lo12:sym+K` stays live (previously the `+K` suffix made the reference
  unresolvable and the block would have been dropped as dead). This is
  harmless for x86_64, whose references are already bare.

## Function references and constructor sections (x86_64)

- **`#! funcref`.** On a rip-relative lea to a FUNCTION symbol, materialize
  the function's flight pointer (the poly1305_init function-table shape). A
  raw lea of a code address is not a Fil-C flight pointer — storing it would
  fail the indirect call's FUNCTION-type check — so the lea becomes a
  capability seed in ptrflow (a `loadPtrDefs`-style seed, no GC root store:
  the lower is a link-time constant into static ELF memory). A same-file
  function (or alias entry — the driver's `fnNames` map resolves alias
  entries to their owners) retargets the lea to the function object:
  `leaq pizlonatedFO_<owner>+16(%rip)` into both the intval and the lower,
  exactly the getter's output (intval == lower == FO payload, the canonical
  entrypoint of the in-object header). An extern function goes through its
  cross-module getter (`pizlonated_<sym>`, an injected nounwind runtime call
  like the `#! global ptr` path). Shape validation (validateBody: a lea of
  the form `sym(%rip)`, no reloc/index/displacement) and target resolution
  (a data object, body-local code label or local subroutine is a clean
  rejection) happen in the transform; arm64 rejects the annotation with a
  clean "not yet supported". cmov selection chains over the seeded pointers
  are handled by ptrflow's cmov support: a cmov merging two pointer webs
  with different lowers widens the destination web to a dynamic (lockstep)
  lower and the transform emits a CONDITIONAL lower copy — a cmov on the
  lower temps with the node's own condition — immediately after the iv cmov
  (nothing between the two writes the flags).
- **`.section .init` / `.section .fini`.** Driver-level (outside functions):
  the top-level scan tracks the current section; inside `.init`/`.fini` a
  straight-line sequence of annotated DIRECT calls is collected (labels,
  data directives, non-call instructions, unannotated calls and data-object
  or local-subroutine targets are clean rejections; on arm64 the whole thing
  is "not yet supported"). Each call must annotate `void()`: the .init
  context runs from `_init` as plain SysV code with no Fil-C argument state,
  so only void() calls marshal soundly. Emission (x86_64 glue) writes the
  calls back into the same section in input order, marshalled as
  `filc_defer_or_run_global_ctor(<callee flight pointer>)` — exactly what
  filcc emits for a C constructor's `.Lfilc_ctor_forwarder`, which handles a
  .init chunk that runs before the runtime is initialized by deferring to
  before-main. A same-file function's flight pointer is
  `leaq pizlonatedFO_<owner>+16(%rip), %rdi; movq %rdi, %rsi`; an extern
  function resolves through `pizlonated_<sym>@PLT` (rax/rdx) first. The
  fragments make their calls with rsp exactly as found (`_init`'s crti
  prologue leaves rsp 16-aligned at fragment entry).

## Local subroutines (x86_64 and arm64)

OpenSSL's perlasm calls file-local subroutines with custom caller/callee
register conventions (`call _aesni_encrypt2` on a non-`.globl`, non-signature
`.type` label that ends in `ret` — ~70 subroutines corpus-wide). A local call
is an unconditional jump to a per-caller CLONE of the subroutine; a local
`ret` is a multi-way branch to the continuations (the instructions after each
call). `localcall.luau` holds the shared discovery + clone augmentation; the
per-arch hooks are in x86_64_isa (classify), x86_64_frame (successors, the
ret exemptions), and the transform (retaddr temps, emission, flag treatment).

- **Discovery.** Regions are maximal spans of unconsumed top-level statements
  headed by a non-`.globl`, non-signature label, bounded like splitFunctions'
  body termination (`.size`, section switch, `.type OTHER,@function`,
  consumed content); `.byte` sequences in a region are decoded first (the
  rep-ret at the end of every OpenSSL sub is then a real `ret`). A label in a
  region that is referenced by an unannotated or `#! local` call from a
  function body — transitively, from an already-claimed subroutine — is a
  local subroutine. A call target may be a MID-LABEL inside a region
  (`.Lenc_loop6` inside `_aesni_encrypt6`): the clone range is then
  [mid-label .. the region's ret(s)]. Claimed regions are marked consumed (an
  uncalled prefix ahead of a claimed mid-label is dead content, never
  cloned); everything else keeps today's behavior — the no-signature error
  for an uncalled `.type` function (`.globl` no-signature always errors), the
  unannotated-call rejection for anything else, and the top-level scan for
  uncalled regions. `#! local` on a call that does not resolve to a local
  subroutine is a compile error. BOTH architectures claim regions, alias
  entries (the entry-adjacent whole-body shape — aesv8-armx's
  `bl .Lenc_key` naming the second label at `aes_v8_set_encrypt_key:`) and
  mid-body labels of signatured functions; the claims are arch-agnostic
  except for the region walk's branch shapes (arm64 `b`/`b.cond`/`cbz`/`tbz`
  vs the x86 jmp/jcc/loop families — the reachable-clone-range walk runs on
  raw source statements, before classify) and the mid-body-clone
  frame-touching test (arm64: any sp/x29 operand; x86: push/pop/enter/leave
  or an rsp/rbp operand).
- **Validation at discovery.** Recursion (direct or mutual) is rejected — the
  local-call graph must be acyclic (each clone's continuations are fixed at
  compile time, so a re-entrant activation could never find its inner
  continuation). Every branch in a clone range must stay inside it (a branch
  out is a cross-function jump — a separate feature), and no control-flow
  path may fall off the range's end (the clone would fall into the next
  appended clone with a garbage retaddr; the driver-level fall-off check
  treats a fall-through INTO a clone entry as a fall-off too).
- **Augmentation (per caller, in sorted-sub-name order — determinism).** Each
  clone's labels are renamed (`.Llocalsub_<fn>_<sub>_<orig>`, bumped past
  user label names); each callsite is marked `st.localCall` (with its
  continuation label inserted after it) and each clone `ret` `st.localRet`
  (with the clone's full continuation list, in augmented-body order). Clones
  are appended to the caller's body, so lift/ptrflow/DCE/regalloc color
  caller+clones as ONE function: reaching-definitions unions the sub's
  register effects with the caller's webs across the call boundary — the
  "one function for regalloc" property (the caller's callee-saved webs flow
  through; a caller-saved register the sub clobbers reads back with the sub's
  value, exactly the hardware clobber semantics).
- **The +8 rule.** The stack pointer is never moved (no hardware push).
  Hardware `call` pushes an 8-byte return address, so a subroutine written
  against the real ABI sees the caller's `0(%rsp)` as its own `8(%rsp)` — the
  return-address-compensated convention eight OpenSSL subs use (rsaz
  `__rsaz_512_mul/mulx/reduce/reducex`, mont5
  `mul4x_internal/mulx4x_internal`, aesni-gcm `_aesni_ctr32_ghash_6x`). Clone
  statements are marked (`st.localClone`), and the frame pass keys their
  rsp-relative accesses at model depth `d` to frame offset
  `disp + D0 - d - 8` (hardware: the return-address word sits between the
  clone's rsp and the caller's frame — at the callsite depth, every
  regs-only sub, this is exactly `disp - 8`). The same bias applies in the
  frame rewrite's static-region lookup and slot keying, in the transform's
  region-lea seed scan, and in the codegen's region redirect (all riding
  `fctx.callerDepth` = D0; the same sites key plain sp-based statements
  depth-normally, `disp + D0 - d` — see the escape-promotion subsection), so
  the sub's `8(%rsp)` keys to the caller's slot 0 and `leaq 8(%rsp),%rdi`
  (rsaz's frame-address idiom) keys to region offset 0 — the region's base,
  the promoted frame above its outgoing stack-argument band — which the
  redirect resolves to the region pointer when the caller's buffer sits in the
  promoted frame-escape region. rbp-relative
  operands are never biased (the call does not move rbp);
  the entry-rsp-parking lea forms shift by the same 8 (a clone's
  `leaq d+8(%rsp)` parks the entry rsp). A clone may set up its own frame
  with a constant `sub` (the gf2m `_mul_1x1` tab frame): a mid-function
  constant adjustment at a statically known depth keys perturbed slots
  exactly (disp + D0 - d, biased by the same -8), drops like a top-level
  frame, and spills into the caller's synthesized frame — the local-ret
  state override below resumes the continuation at the callsite depth.
- **Emission.** At each callsite: `leaq retaddrTemp, cont(%rip)` + `jmp
  entry` (the lea is elided for a single-continuation clone, whose dispatch
  is a plain `jmp`). One shared "retaddr" temp per (caller, clone) — an
  ordinary regalloc web, never a pointer, so the return-address storage lives
  in a register or a sarcasm-owned spill slot the program cannot address
  (off-limits by construction). Each clone `ret` emits a compare-chain
  dispatch over the clone's continuations (`leaq scratch, contK(%rip); cmpq
  scratch, T; je contK` … final `jmp contLast`). Being live from the callsite
  through the whole clone, the temp survives annotated calls inside the clone
  through ordinary IRC interference.
- **classify (x86_64_isa).** A marked localCall classifies as `branch` to the
  clone entry (no fall-through); a marked localRet as `branch` to the clone's
  continuations — so validateBody's reachability (a fall-through into a clone
  entry is a fall-off), the lift's CFG/reaching-definitions, DCE, and
  regalloc's buildCFG all see the true control flow with zero changes.
- **Frame pass (x86_64_frame).** `successors` reaches through the marks
  (clone code executes at the caller's depth, so its stack traffic keys to
  the same slot webs — with the -8 bias applied by the offset math); a marked
  localRet is exempt from the depth-0-at-ret check and from the %rax-carrier
  escape check (it is not a return — the continuation resumes at the caller's
  depth, and a phantom carrier flowing to it is the caller's recovery working
  as intended); a clone's own teardown span may terminate at a localRet (the
  clone's own epilogue leads to it exactly like a top-level ret); a localCall
  inside a teardown span makes it unverifiable. **Local-ret state override:**
  a local ret resumes its continuation with the CLONE ENTRY's
  depth/saves/frame-pointer state — the clone's own frame machinery (its
  pushes, its frame sub/add) is dropped exactly like a top-level frame, so
  the real rsp never moved inside the clone, and the continuation executes at
  the callsite's depth (the smap keeps the clone's flow, so carrier
  redefinitions inside the clone still poison the caller's carriers). The
  depth fixpoint re-enqueues a clone's local rets whenever the clone entry's
  state changes, so the override always evaluates against the converged entry
  state.
- **Flags.** Hardware `call` does not write the flags, so the program's flags
  flow INTO the clone (a local call is transparent to flag liveness) and the
  clone may read them before defining them (the rsaz/mont5 carry chains do);
  a local RET clobbers them (the ret dispatch's compare chain), so consumers
  past the return do not keep incoming flags alive. The shared
  per-flag·liveness fixpoint models this: a local call's successors are the
  clone entry and the fall-through, a local ret defines all flags with the
  clone's continuations as successors.
- **Pollchecks.** A clone's ret edge to an earlier continuation is a back
  edge, so the continuation gets a pollcheck — sound (that IS the loop back
  edge for a call inside a loop) at a minor cost on non-loop callsites.
- **The arm64 half.** `bl` pushes no return-address word (it rides x30, which
  the callee's prologue saves like any callee-saved register), so the clone
  model needs NO +8 bias: clone sp-relative accesses key depth-normally into
  the caller's coordinate space, and the clone's OWN prologue (`stp
  x29,x30,[sp,#-N]!` / `sub sp`) is mid-body sp movement the round-3 CFG
  depth fixpoint models exactly. Per-arch pieces:
  - **classify (arm64_isa).** The same mark arms as x86_64: a marked
    localCall classifies as `branch` to the clone entry, a marked localRet as
    `branch` to the continuations — so validateBody, the lift's
    reaching-definitions, DCE and regalloc's buildCFG all see the true flow.
  - **Depth/anchor integration (arm64_frame.computeDepths).** A marked local
    ret resumes its continuations with the CLONE ENTRY's depth AND
    frame-pointer anchor — the arm64 analog of the x86 local-ret state
    override (the clone's own frame machinery — its stp/ldr pair, its sub/add,
    its own x29 establishment — is dropped exactly like a top-level frame, so
    the real sp never moved inside the clone and the continuation executes at
    the callsite's depth with the caller's anchor). The clone entry's state
    always exists by the time the ret is processed (the ret is reachable only
    through the clone-internal flow), and the fixpoint re-enqueues a clone's
    rets whenever the entry's anchor state is joined/poisoned.
  - **In-clone fp-pop provenance (arm64_frame.analyzeFrame).** A clone's
    mirrored epilogue pop (`ldr x29,[sp],#imm`) cannot satisfy the
    top-level "sp returns to entry sp" condition — inside a clone the pop
    returns sp to the CALLSITE's depth. The provenance pass accepts the
    clone-shaped variant (the pop's immediate equals its depth minus the
    clone entry's depth) with the matching push REQUIRED to live in the same
    clone; the aesv8 shape (each caller's whole-body clone of
    set_encrypt_key, whose own epilogue pop rides the caller's clone) keys on
    it.
  - **Emission.** Callsite: materialize the continuation address into the
    clone's shared retaddr temp with adrp+add :lo12: (`cg.leaSymAddr`, the
    arm64 `leaSymAddr` hook — x86_64's is the rip-relative lea) only when the
    clone has MORE THAN ONE continuation (a single-continuation clone
    dispatches with a plain `b` and never reads the temp), then `b entry`.
    Clone ret: the compare-chain dispatch (`leaAdrpLo12` of each continuation
    into a fresh scratch, `cmp` + `b.eq`, final `jmp` on the last) — the same
    structure as x86's lea/cmpq/je chain, over the same never-a-pointer
    retaddr web.
  - **Frame-touching mid-body clones.** The arm64 rejection mirrors x86's:
    a mid-body clone whose range touches the frame at all (any sp/x29
    register or memory operand — the dropped prologue/epilogue writeback
    forms carry an sp base) may only be called directly from its owner.
  - **Tail joins.** Still x86_64-only (arm64 cross-function jumps —
    annotated or not — keep their rejections), so an arm64 branch out of a
    clone range keeps the clean "leaves the subroutine" error.
  - The `KeccakF1600_int` shape (the sub stores into the CALLER's frame
    above its sp — `stp x28,x30,[sp,#16]`, "32 bytes on top are mine")
    needs nothing special: the clone executes at the callsite's depth, so the
    sub's stores and the caller's reads key to the SAME slot webs.

## Cross-function jumps (x86_64 and arm64 B1)

OpenSSL's perlasm tail-branches between functions: dispatcher functions
capability-check and then `jnz variant` / `jmp variant` (arm64: `b.ne
variant` / `cbnz variant` / `b.hs variant`) to same-file ISA-variant bodies
or exported functions (56 entry-adjacent dispatch jumps corpus-wide), and a
handful of functions jump into the MIDDLE of a sibling's tail, sharing
register state (x25519 `.Lreduce51`/`.Lreduce64`, ecp
`.Lpoint_double_shortcut[qx]`, chacha `.Ldo_sse3_after_all`, mont5
`.Lsqr4x_sub_entry`). `tailcall.luau` implements both mechanisms plus alias
entry labels; the localcall hooks carry the subroutine-internal case. The
B1 shapes (branches to signatured function entries, entry-adjacent aliases,
and inline-annotated externs) run on BOTH architectures — on arm64 they let
the openssl arm64 perlasm files run their UPSTREAM dispatcher tail-branches
instead of modeled-shim CALLs. The restored upstream shapes (each verified by
regenerating the `.S` under `SARCASM=1`, compiling it through the installed
sarcasm, and checking the emitted `.Ltailcall_*_viaK` → marshal `bl` →
`.Ltailret_*` shapes, plus the runtime vectors below):
vpaes-armv8's `b.eq vpaes_cbc_decrypt`; sha1-armv8's `b.ne .Lv8_entry`;
sha512-armv8's sha512 `b.ne .Lv8_entry` and sha256's `b.ne .Lv8_entry` +
`b.ne .Lneon_entry` (the NEON body itself still delegates wholesale to the
SHA-extension body — that delegation is a body-level shim, not a dispatcher
branch); ghashv8-armx's `b.hs .Lgcm_ghash_v8_4x`; poly1305-armv8's
`cbz ..., .Lpoly1305_blocks` + `cbz ...,poly1305_emit` (the conditional
conversions keep the NEON fall-through exactly where upstream has it); and
armv8-mont's four dispatch branches (`cbnz w17,bn_mul8x_mont_neon`,
`b.eq __bn_sqr8x_mont`, `b.eq __bn_mul4x_mont`, and __bn_sqr8x_mont's
`b.ne __bn_mul4x_mont`) — whose callees take 11 argument words (5 pointers
+ count), exercising the stack-argument marshalling from the jumper's own
incoming argument slots. The openssl arm64 shims that REMAIN (modeled CALL
treatments, with the precise reason): chacha's ChaCha20_ctr32 entry
delegation (its branches target the sibling's MID-BODY labels
`.Lcheck_neon`/`.Lshort` — B2 territory, still arm64-unmodelable) and
chacha's ChaCha20_ctr32_dflt→ChaCha20_neon dispatch (the branch shape itself
converts, but this dispatcher shim also owns the misaligned-buffer routing
the NEON record path needs, so the delegation stays in the same shim block);
bsaes-armv8's `b AES_cbc_encrypt` keeps the upstream branch with an inline
`#!` prototype annotation (the inline-annotated-extern B1 shape). The B2
mid-body shared-tail joins (and the subroutine-internal
tailjoin discovery) stay x86_64-only: an arm64 branch to another function's
mid-body label keeps the cross-function-branch rejection (the region cloning
and its frame-coordinate bands are x86 machinery; the arm64 corpus shapes
that need B2 — chacha's ChaCha20_ctr32 sibling joins and ecp_nistz256's
`.Ldouble_shortcut` — keep their modeled-shim treatments).

- **B1 — tail branch to a signatured function entry → call + epilogue jump.**
  A direct `jmp target` / `jcc target` whose target resolves to a function
  WITH a signature — a same-file sig-annotated function label (directly or
  through an alias, below) or an EXTERN symbol carrying an inline callsite
  annotation (`jne asm_AES_cbc_encrypt #! void(ptr,ptr,size_t,ptr,ptr,int)`)
  — is rewritten before validateBody into an ordinary annotated CALL to that
  function (the full Fil-C CC marshalling of the current SysV arg-register
  webs, exactly like any annotated call — the webs trace to the jumper's own
  entry unpacking, correct by construction for the corpus dispatch shapes,
  which jump before the argument registers are repurposed), immediately
  followed by a jump to the function's shared synthetic epilogue block
  (`.Ltailret_<fn>: ret`). A conditional jump synthesizes a via block:
  `jcc .Lvia_K; <fallthrough>; .Lvia_K: call …; jmp .Ltailret_K`. The
  callee's return value becomes the jumper's return value: the call's result
  web reaches the epilogue's `ret`, whose ordinary return path moves it into
  the fast-CC return registers (pointer-returning jumpers may only tail-call
  pointer-returning callees — a clean error otherwise; every other
  return-shape combination is hardware-faithful). The jump site may sit at
  any virtual frame depth: the body's stack is virtual, so the synthesized
  epilogue (which owns the real rsp) tears down correctly regardless — the
  synthetic `ret` carries the `st.tailRet` mark, exempting the frame pass's
  depth-0-at-ret and %rax-carrier proof gates (sound, since the return value
  is the callee's result, defined by the call). Dense argument words beyond
  the four fast-CC registers travel on the stack at the call; for a tail
  call those words must be the jumper's OWN incoming SysV stack arguments (a
  hardware `jmp` passes them in place), so the synthetic call is marked
  `st.tailCall` and the marshalling sources its 7th+-argument webs from the
  yolo incoming-argument slots instead of the outgoing-argument frame slots
  (transform's `callArgSource`). validateBody's annotation walk validates the
  form (a sig-annotated jump must be a direct jump to a bare symbol) and
  reports unresolved targets clearly ("does not resolve to a function with a
  matching signature"); an unannotated jump to a non-local label keeps the
  plain tail-call rejection.
- **B1 on arm64 — the same call+epilogue conversion with arm64 spellings.**
  The direct-call mnemonic is `bl` (the arm64 fast-CC marshal — x0 = myth,
  dense argument words in x2..x7, words beyond the sixth in the callsite's
  outgoing stack-argument window — marshals the brancher's yolo argument webs
  exactly like the x86 marshal marshals the SysV ones; for a tail call the
  words past the six dense GPRs source from the yolo incoming stack-argument
  slot webs, which the arm64 entry unpack seeds from the incoming fast-CC
  stack words), the unconditional tail hop is `b`, the synthetic epilogue is
  an ordinary `ret`, and a conditional dispatch keeps its OWN mnemonic and
  register operands with only the target symbol retargeted to the via block
  (`b.eq`/`cbz w17, …`/`tbz` — the x86 `jcc` has no register operands to
  preserve). The arm64 frame pass has no depth-0-at-ret gate (its synthesized
  epilogue owns the real sp at every ret), so the `st.tailRet` mark is
  documentation only there.
  The x30/return-address derivation that makes the conversion
  hardware-faithful on arm64: a literal hardware tail branch does not touch
  x30, so the callee's authored `stp x29,x30,[sp,#-N]!` would save WHATEVER
  x30 held at the branch point and its epilogue would return THERE — the
  upstream shape is only sound when x30 still holds the dispatcher's caller's
  return address (a `bl` before the dispatch would leave a literal tail
  branch returning into the helper's aftermath). The call+epilogue conversion
  never consumes the branch-point x30: the `bl` writes its own return address
  into x30, the callee's epilogue returns to the call site, and the synthetic
  epilogue's `ret` reads x30 as restored by the function's own synthesized
  frame (the sarcasm prologue saved the entry x30 into its frame slot; the
  epilogue reloads it). The model is therefore sound for ANY branch-point
  x30 state — including shapes upstream cannot spell soundly
  (sarcasm-tailcall-x30-arm pins this) — and caller-visible behavior matches
  the literal tail branch for every shape upstream spells: the same argument
  webs marshalled, the same return value passed through, the return to the
  dispatcher's caller. Dispatch sites at non-entry virtual depths work the
  same way (the body's stack is virtual; the outgoing window rides the real
  sp — sarcasm-tailcall-depth-arm).
- **B2 — mid-body shared-tail join → region cloning.** A jump (conditional
  or unconditional) to a label INSIDE another same-file function's body (or
  inside a local subroutine's region) clones the region [target label .. the
  region's ret(s)] into the JUMPER, reusing the localcall cloning style:
  renamed labels appended to the jumper's body (`.Ltailjoin_<fn>_<owner>_<orig>`,
  deterministic), the jump retargeted to the clone entry, and the clone's
  rets left as PLAIN rets — a shared-tail join returns from the jumper
  (hardware: the ret pops the jumper's own return address, a `jmp` having
  pushed nothing). The region is the statements REACHABLE from the target
  label, in source order — which may include labels BEFORE the entry
  (mont5's `.Lsqr4x_sub` loop head). There is NO -8 clone bias for B2 (the
  localcall +8 return-address compensation applies to CALL-clones only): the
  clone's stack accesses key into the jumper's frame at the jumper's depth,
  so the corpus's by-construction depth matches (x25519's identical
  prologues, ecp's `addq $416,%rsp` reshape, chacha's pre-frame-setup join)
  hold, and the frame pass's ordinary checks reject genuine mismatches.
  Local calls inside the region are cloned transitively (recorded into the
  localcall discovery's callsite list). Register state is shared by
  construction — that is the point of a mid-body join. Frame-INTERIOR leas
  (`leaq K(%rsp),%reg` with 0 < K < depth) in clone statements at the
  jumper's prologue depth (dd == D0 — the sha1-mb shared 4x/8x bodies, whose
  cloned prologues end at the jumper's own D0) take the D0-interior
  memory-only carrier relaxation exactly like the jumper's own leas: the
  carrier's parked value is entry-relative (absolute), an access through it
  keys `disp + D0 - depth` — the same slot the clone's rsp-relative spelling
  keys — so the band shift is a no-op there, and the same conservative
  memory-only-use scan legalizes both. A branch out of the
  region is a nested cross-function jump and is rejected; so is a fall-off
  or a re-entry of the owner's entry label.
- **B2 from inside a local subroutine (mont5).** localcall.discover records
  a branch out of a subroutine's clone range to a label in ANOTHER
  subroutine's region as a "tailjoin" edge (any other escaping branch keeps
  the cross-function-jump rejection), computing and validating the tail
  region; localcall.augment clones the tail into each caller of the jumping
  subroutine with the jumping subroutine's clone id — the +8 context (the
  tail executes inside the subroutine's activation, whose caller DID push a
  return address) and the ret dispatch (the tail's rets resume the jumping
  subroutine's continuations — hardware pops its return address) both ride
  the jumping subroutine's. Tail regions whose statements are never CALLED
  are claimed consumed the same way; the tails' local calls join the
  cycle-detection graph and the per-caller closure.
- **Alias entry labels.** A label immediately adjacent to a sig-annotated
  function label — nothing between them but blanks, non-data directives, and
  CET/nop markers (endbr64/nop) — names the same entry
  (asm_AES_encrypt:/AES_encrypt:, .Lenc_rounds:/Camellia_EncryptBlock_Rounds:,
  sha1_block_data_order_shaext:/_shaext_shortcut:,
  gcm_init_clmul:/.L_init_clmul:). A PRECEDING alias is consumed at
  splitFunctions (never body content); a FOLLOWING local alias stays an
  ordinary body label (branches to it from within keep working) and is
  additionally recorded for cross-function resolution; a following `.globl`
  alias is consumed like a preceding one. Jumps to the alias resolve to the
  owning function (B1). A `.globl` alias additionally gets its own getter
  and direct-call (FI) symbol as plain `.set` aliases (`pizlonated_<alias>`,
  `pizlonatedFI<sig>_<alias>`, with `.hidden` propagated) so C callers of
  the alias link — its function object IS the function's.
- **Clone-source freshness.** B2 regions are extracted from PRISTINE copies
  of the owner bodies taken at context-build time: the transform rewrites
  some memory operands in place (the frame-escape-region redirect substitutes the
  region-pointer temp for the stack base register), so a body whose owner
  was already compiled is no longer a valid clone source for a later
  jumper.

## Floating-point signatures (arm64 and x86_64)
- Capability marker: BOTH codegen modules set `cgm.fpSignatures = true`, and
  the signature class check is arch-aware only in its error spelling:
  `sig.checkSupportedClasses(sd, where, { arch = target.arch })` accepts the
  float/double classes on both architectures and rejects `long double` and the
  vector classes (the error names the offending type class and the arch), at
  entry signatures (sarcasm.luau) and callsite annotations (the backends'
  `checkCallsiteSig`) alike.
- Fast paths (entry unpack, direct calls, indirect-call fast arm, returns): FP
  arguments and results PASS THROUGH the vector registers untouched — the transform
  simply skips FP-class args in the dense GPR marshalling (the yolo→dense
  mapping counts only GPR args, so GPR args are not shifted by FP args) and
  skips the integer retval move for FP returns. On arm64 the source program
  places FP args in v0..v7 per AAPCS and reads the FP result from v0 (s0/d0).
  On x86_64 they go in xmm0..xmm7 in declaration order among the FP args —
  INDEPENDENT of the dense GPR packing rdx,rcx,r8,r9 (a GPR arg's ordinal
  counts only the non-FP args before it; the entry unpack copies the internal
  dense fast-CC registers into the author-visible yolo sequence
  %rdi,%rsi,...), and an FP return rides in xmm0 with the `ret` path still
  clearing the %al exception flag (`movl $0, %eax`) even though %rax is not
  the result register (verified signatures mirror arm64's:
  `long(double,int,float,long)` reads the double in %xmm0, the int in %rdi,
  the float in %xmm1 and the long in %rsi).
- Generic/buffer paths (indirect-call generic arm, the weak callsite resolver
  thunk, the 2ET generic thunks): FP args are stored into the CC buffer at
  their declaration index — arm64's `cg.storeFpArg` emits `str sN/dN, [myth,
  #128+8i]` (a float writes the low 4 bytes of the 8-byte slot), x86_64's
  emits `movss/movsd %xmmN, 128+8i(%myth)` — each with a zero aux word at
  384+8i; the argument byte size counts every argument word. An FP return is
  loaded back from `myth+128` after the ret-size check (expected size stays 8):
  arm64 `cg.loadFpRet` (`ldr s0/d0`), x86_64 `movss/movsd 128(%myth), %xmm0`
  (the 2ET thunk additionally zeroes the aux word at `384(%rbx)` on the way
  out). The callsite thunk keeps FP args live in the vector file
  across its getter call (nothing in the thunk touches the v/xmm registers)
  and stores them into the buffer straight from there on the mismatch path.
- Frame interaction: FP values ride in vector registers even when the body
  never names one, so the vector-save reservation is FORCED whenever any
  signature in play (entry or callsite) has a float/double class — otherwise
  an injected runtime call's liveness-driven vector saves would not bracket
  the clobbered vector registers (gated on `cgm.fpSignatures`; both backends
  force it — see the frame section's reservation discussion).
- x86_64 specifics: call nodes carry `fpVecUses` so the width-aware backward
  liveness keeps an FP argument web live from its definition up to the call
  (see the frame section); and FP signatures push signature numbers past a
  32-bit immediate (eight doubles encode to 8552919316), so both
  signature-compare sites widen — the shared codegen hook
  (`cmpImmBranchWidened`) materializes the constant with `movq $imm64, %reg`
  (the movabs encoding) into a freshly allocated temp and compares registers,
  and the hand-written resolver glue does the same into the dead scratch
  `%r10` (arm64 needs none of this: its `cmp` immediate uses the existing
  chunked movz/sub-cmp/movk widening).

## Stack buffers (x86_64)

The `#! stack buffer (...)` annotation carves a declared byte range out of the
input frame and lowers every access inside it into a dedicated region of the
synthesized output frame — real memory, no capability webs, runtime-checked
when the access is indexed. Design:

- **Grammar and placement.** `transform.parseStackBufAnno` parses
  `stack buffer (name)` and `stack buffer (name, %reg + lo, %reg + hi)` (same
  base register in both bounds; decimal/hex literals; a bare `%reg` = 0;
  `+`/`-` both accepted). `validateBody` records the parsed form on the
  statement (`st.stackBufAnno`), strips it from `st.annotation` (it is not a
  pointer-flow or signature annotation, so the lift's string-op
  classification and the transform's annotation walk must not see it), and
  enforces the cheap placement rule: the statement must be a rep string op,
  or carry a memory operand whose base is `%rsp`/`%rbp` when the annotation's
  base is `%rsp`/`%rbp` (an alias-base annotation may name any register —
  whether that register is a live alias is proven later, with the carrier
  map).
- **File-wide table.** Long forms are collected across ALL functions by a
  driver pre-pass (sarcasm.luau) BEFORE any function is transformed. Each
  declaring function's frame analysis runs once in resolution-only mode
  (`beginStackBufResolution` / `endStackBufResolution` on x86_64_frame), and
  `resolveStackBufDeclAt` resolves the declaration to a normalized frame
  range: base `%rsp` at depth d → `K = D0 - d`; `%rbp` with an established
  frame pointer → `K = rbpNorm`; any other register must be an UNREDEFINED,
  non-slot, non-region-pointer saved-rsp carrier in the statement's smap
  (`K = D0 - carrierDepth`). All long forms of one name must resolve to the
  same normalized range (the driver records `id -> {lo, hi, fn}` and errors
  on disagreement; the per-function resolution re-compares, so a pre-pass /
  rewrite disagreement — possible only through an alloca region the pre-pass
  cannot see — is a compile error, never a miscompile). Short forms are
  resolved per function from the canonical range; a name with no long form
  anywhere is a compile error at the short form.
  B2 SHARED-TAIL CLONES are the one exception to the canonical rule. A clone
  statement's depth marks are the natural continuation of the jumper's
  tracking (the clone executes at the jump site's rsp; its own `sub`/`and`
  are ordinary code of the augmented body), so a long form on a clone
  statement resolves IN THE CLONE'S OWN CONTEXT — the same real bytes the
  source function's declaration covers, normalized in the jumper's
  coordinates. Clone declarations skip the canonical table entirely (they
  cannot satisfy short forms and cannot disagree with them), must use `%rsp`
  as their base, and — critically — key their buffer ranges and accesses
  into the clone's own coordinate BAND (`st.x86_b2band`, the same shift
  every other clone access gets): a clone entered above the jumper's
  prologue (the chacha dispatch jumps precede the dispatcher's pushes) builds
  its frame INSIDE the jumper's normalized frame territory on mutually
  exclusive paths, and banding moves its buffer home out of the jumper's
  slot space so the two never share bytes. A short form on a clone statement
  is rejected.
- **Per-function scan (x86_64_frame.analyzeFrame, after the fixpoint and B2
  banding).** Runs only on region-carrying, non-resolution runs. It:
  (a) resolves every declaration and checks the range against the frame —
  `lo >= D0 - dDecl` (the declaring statement's provably-allocated stack
  floor: 0 for an ordinary frame — no red zone — and `D0 - dDecl < 0` for a
  mid-function INNER frame, the aesni CBC decrypt shape, whose push+sub
  bytes normalize below the frame base; bytes below the floor were never
  allocated on the declaring path), disjoint from the outstanding
  push/callee-save slots (checked exactly against the declaring statement's
  own save list — a clone's own pushes park their slots below the jumper's
  frame, where the transient `D0 - 8*maxSaves` pad model cannot see them —
  and, in home coordinates, against the transient pad, the outgoing
  call-argument area `[0, 8*maxOutgoingStackArgs)` (a precise intersection
  test — a buffer wholly below the frame base cannot overlap it), and every
  fixed `.alloca` region; "home coordinates" equal the unbanded range for
  ordinary statements and the band-shifted range for clone statements;
  (b) walks all static
  stack accesses (rsp-based ones keyed at `disp + D0 - d` — plus the
  statement's band for clones — at a known
  perturbed depth, matching the rewrite's slot keying — otherwise
  inner-frame buffer stores would silently miss the buffer), marks those
  fully inside a declared range
  (`st.x86StackBufAccess`), rejects boundary straddles, rejects
  `store ptr`/`load ptr` (buffer memory never holds a capability), rejects
  annotated accesses that resolve to no stack address at all, and fails
  closed on pre-`and` rsp traffic sharing bytes with a buffer (pre-and
  numbering and the buffer's coordinate system name different real
  addresses for the same modeled offset); (c)
  marks annotated INDEXED accesses (`st.x86StackBufIdx`) with the resolved
  range, the effective displacement, scale, width, write-ness and alignment;
  (d1) merges overlapping/touching ranges into GROUPS; (d2) — placed after
  the FP cluster and yolo layout, whose sizes the buffer region's start
  depends on — assigns each group a region-relative placeholder base.
  Alignment: the group base must satisfy `base ≡ lo - off_i (mod areq_i)`
  for every aligned access i, which is solvable exactly when the accesses'
  offsets are jointly congruent (pairwise CRT over the power-of-two
  requirements); the region start modulo areq is
  `T = (16 + fpSaveBytes + fpBytes + yoloBytes) mod areq` — numRoots cancels
  because the fpPad widening makes `8*numRoots + fpPad ≡ 0 (mod A)` with A
  the effective frame alignment and `areq | A` — so the placement folds T in
  (the historical formula was the `T ≡ 0 (mod 16)`, single-SysV-residue
  special case; areq-1 groups are indifferent and keep the exact historical
  placement). This is what admits buffers in `and $-N, %rsp`-aligned
  frames: the and shifts all of a buffer's post-and accesses by one dynamic
  slack, so their RELATIVE offsets carry the whole alignment story whatever
  the slack is. A group whose widest requirement exceeds the frame's
  effective alignment is rejected — and the groups' requirements FEED the
  effective alignment (the transform folds `max(cluster areqs, buffer group
  areqs)` into tr.frameAlignReq, and the frame pass reserves the 8-byte
  pre-alignment rsp save when a group needs >16), so a body whose only
  wide-aligned stack traffic lives inside a buffer (the ChaCha20_16x shape)
  gets a dynamically aligned output frame; and (e) materializes the
  defining save of each rep's stack-alias side (see below).
- **Frame layout.** The buffer region sits right below the spill slots:
  computeLayout's `spillBase` (and the driver's spill allocation base)
  includes `bufBytes`, and the root-area pad condition includes it, so the
  pad keeps `8*numRoots + fpPad` a multiple of 16 and every group's residue
  survives. Buffer operands carry region-relative displacements tagged
  `stackBuf = true`; after the walk (once numRoots is known) the transform
  adds the final region base
  `16 + 8*numRoots + fpPad + fpSaveBytes + fpBytes + yoloBytes` to every
  `stackBuf` operand (including the ones inside fail stubs), mirroring
  computeLayout exactly. `cg.regionRedirect` and `cg.lowerSpecial` treat
  `stackBuf` operands like materialized `frameSlot` operands: never
  region-redirected, emitted verbatim (no access check, no slot webs).
- **Static redirection.** A marked static access keeps its instruction and
  gets its memory operand rewritten in place to
  `disp'(%rsp)` — `disp' = group.base + (off - group.lo)` — even when the
  original base was `%rbp` or an alias register (the buffer lives at a fixed
  offset of the synthesized frame's `%rsp`). The FP/SIMD taint scan skips
  buffer accesses, so they are never materialized into clusters, and GPR and
  SIMD accesses to the same bytes lower to the same addresses.
- **Indexed accesses.** The rewrite rewrites the operand to
  `disp'(%rsp,%idx,s)` (tagged `stackBuf`); the transform emits a bounds
  check before the verbatim instruction:
  `idx_min = ceil((lo - dispEff)/scale)`,
  `idx_max = floor((hi - size - dispEff)/scale)`, and a single unsigned
  compare `(idx - idx_min) >=u (idx_max - idx_min + 1)` — overflow-safe in
  both directions (a below-range index wraps the subtraction to a huge
  unsigned value; the buffer's index set is contiguous MOD 2^64, exactly
  what the hardware's SIB wraparound addressing produces, so an index near
  2^64 that genuinely addresses the buffer via wraparound still passes and
  one that lands below it still fails). A 32-bit index register contributes
  its zero-extended low 32 bits (materialized with a `movl` into a fresh
  temp — never a self-movl, which would corrupt other readers of the web).
  The failure stub marshals `filc_optimized_stack_access_fail(offset,
  bufferSize, origin)` with the (recomputed, possibly wrapped) buffer-
  relative offset and the buffer's static size, so the panic reports
  `filc safety error: cannot read/write pointer with ptr >= upper.` over a
  `stack_optimized(offset=...,size=...)` pointer — the same attribution the
  C compiler's stack checks produce.
- **Reps with a stack-alias side.** The transfer's carrier-use rejection is
  relaxed for an annotated rep whose implicit %rsi/%rdi use names a live
  register carrier (exactly one use; `K >= lo` proven statically; the
  dynamic count checked at the rep). The defining save of the carrier (the
  `mov %rsp,%reg` / `leaq K(%rsp),%reg` / carrier copy — located through the
  smap entry's `saveIdx`) is MATERIALIZED into a real
  `lea disp'(%rsp), %reg` by the rewrite: the rep's implicit register then
  has a FRESH web holding the lowered buffer address, so the pin moves
  around the rep cannot corrupt an argument value that shares the register
  (a rep whose alias side rode the shared entry web would write the
  hardware-advanced pointer into an argument's web), and the post-rep
  hardware value lands in the fresh web honestly. At the rep, the alias
  side's check is `N <= hi - K` (the same doubling-adds `N = %rcx*element`
  the hardware computes; overflow-guarded as always), while the other side
  keeps the full capability checks including the dynamic count. Both sides
  may be stack aliases of the same buffer (each side checked
  independently). The alias side's fail stub marshals
  `filc_check_aligned_access_fail` with a NULL lower: a stack buffer has no
  capability, so the runtime's clean
  `cannot read/write pointer with null object` panic is the honest
  attribution (no runtime fail function expresses a dynamic-size failure
  against a static buffer without an object header).
- **By-address accesses (Feature A).** A register web may hold the ADDRESS of
  a declared buffer's bytes. The pipeline has five cooperating pieces:
  (A0) *value leas.* A `leaq K(%rsp), %reg` whose computed normalized offset
  lands inside a declared buffer's range and whose destination the carrier
  scan falls out of (a use shape the carrier discipline cannot legalize) is
  marked `x86StackBufLeaValue`; the rewrite emits it as
  `lea disp'(%rsp), %reg` (tagged `stackBuf`, finalized by the region-base
  shift), so the web's runtime value is exactly the output address of the
  byte the input lea computed. Inside a localcall clone the carrier spelling
  would key alias accesses through the return-address compensation twice
  (the transfer parks clone leas 8 deep AND the alias keying subtracts 8),
  so a clone's buffer-interior lea ALWAYS takes the value form. B2
  shared-tail clone statements are included: their probe tests the lea's
  RAW displacement against the clone's own raw declared ranges
  (`bufB2DeclRaw`, keyed per clone index — in the clone's own frame
  coordinates the declaration and the lea key alike), and the buffer scan's
  phase re-check re-derives the offset EXACTLY in the clone's banded
  coordinates (`off + D0 - d + band`), where a probe/scan disagreement
  fails closed (the lea stays ordinary and the escape detector's business).
  A clone lea whose uses are all memory-only still keeps the carrier path
  (the B2 carrier pass re-marks it; the enc8x shape), so only value-use
  shapes fall out — the fall-out reason is recorded on the statement
  (`x86StackBufLeaValueComputed`) and drives the (C2) identity gating. The
  memory-only-use shapes the carrier discipline legalizes keep today's
  static carrier path (`leaSaveUsesMemoryOnly` re-proves them; an annotated
  rep's alias side is excluded from the exemption via `bufRepRegs` — the rep
  machinery needs the carrier). The escape detector skips value leas: they
  name buffer bytes, and the D9 promotion must not fire for them. Because
  the buffer ranges are only known after the fixpoint, the transfer consults
  a PRE-FIXPOINT probe set (`bufProbeRanges`): the canonical ranges of every
  id long-form-declared in this body (exact for this function's own
  declarations; a subroutine-declared id's canonical range lives in the
  subroutine's coordinates, which a clone's leas only reach through a
  per-caller shift the probe cannot know — such leas keep today's path, a
  false negative, never unsound; a false positive merely stops parking a
  carrier and still routes through the escape detector, which uses the exact
  post-fixpoint ranges). The driver's resolution-only pre-pass has an
  incomplete canonical table, so there the transfer instead SUPPRESSES the
  carrier value-use rejection for lea-form carriers
  (`bufProbeSuppress`) — the pre-pass's marks are re-derived by every later
  run, only the declaration resolution reads them.
  (B3) *by-address marks.* An annotated access whose base does not
  statically resolve to a stack address is marked `x86StackBufAddr = {id,
  reg, dispEff, w, write, areq, group, masked}` — the base web holds the
  buffer byte address (or any integer; the runtime check is the whole
  story). Statically enforced: the base is a general-register web (an
  FP/SIMD or %rip base rejects with a precise message; %rsp/%rbp that cannot
  be proven to address the stack have no web at all and reject), the access
  has no index register (an unbounded index cannot ride a base-only check),
  `store ptr`/`load ptr` reject, the width is computable, and the id
  resolves to a lowered GROUP (canonical, or the clone's own declaration for
  clone statements). A SHORT form is the by-address mode by declaration (any
  general-register web). A LONG form may also ride a computed base — the
  declaration it carries is independent of the access's base (it is spelled
  %rsp-relative and resolves from the statement's own depth context,
  band-aware for B2 clones; phase (a) already registered and frame-checked
  it) — but only when the base web is TAINTED by a buffer value lea: a
  forward dataflow pass (same CFG) seeds the taint at every (A0) value lea's
  destination and spreads it through every modeled GPR definition WITHOUT
  kills (the dec8x xor-toggle base is a tainted web three ALU ops past its
  lea; over-approximation only moves a rejection to a runtime check —
  fail-safe, never unsound). A long form on a register the buffer never
  touched (an argument or heap pointer) keeps the historical rejection (a
  declaration must name the stack bytes it drives on; the short form is the
  by-address spelling).
  (C) *the check.* The transform emits, before the verbatim instruction:
  `t1 = leaq group.base(%rsp)` (tagged `stackBuf`, so the check and the
  buffer's real bytes share the same final shift), `t2 = base - t1 +
  dispEff`, and one overflow-safe unsigned compare
  `(base - t1 + dispEff) >=u (span - w + 1)`, `span = group.hi - group.lo` —
  accepting exactly the addresses whose `dispEff`-offset access lies inside
  the group (an access ENDING exactly at the group's top byte is inside —
  the inclusive idxMax convention of the indexed check; negative `dispEff`
  folds in with wrapping semantics, mirroring the indexed check's modular
  arithmetic). The fail stub marshals
  `filc_optimized_stack_access_fail(offset, size, origin)` with `t2` (the
  possibly wrapped group-relative offset) and the group's span — the same
  attribution shape the indexed stub produces. The ORIGINAL instruction is
  emitted verbatim (original base register, original displacement, no
  computeAddr, no capability machinery; the base web stays live across the
  check because the instruction itself uses it); a lowerable `{%kN}`-masked
  vector move lowers through the frame pass's scratch register with the FULL
  width bounds-checked first (the same unmasked-old-bytes / masked-move /
  store-back sequence the slot lowering produces, riding the RAW operand).
  The static FAST PATH is deliberately not taken: every by-address access is
  runtime-checked even when the base provably still holds the raw value-lea
  result — the lea's emitted displacement and the check share the same
  tagged group base, so they agree by construction.
  (C2) *absolute alignment identity for computed-base groups (the
  xor-toggle feature, the aesni-mb dec8x shape).* A program that COMPUTES on
  a buffer-address web keys arithmetic on ABSOLUTE address bits: the dec8x
  `xorq $0x80, %base` flips the base between the IV and ciphertext halves,
  which is faithful only while the lowered buffer's base byte keeps the
  INPUT buffer's residue mod N. The input guarantees that residue with its
  own `and $-N, %rsp` (the dec8x `sub $256; and $-256; sub $192` frame puts
  the buffer base at residue 0 mod 256, so the entry xor always flips DOWN).
  When the declaring statement is governed by a provable and — the
  `andDomOf` dataflow: the most recent `and $-N, %rsp` on EVERY path, with
  no rsp restore since, and N unambiguous per and-depth — the buffer base's
  residue is exact: `res = (d_and - D0 + o_lo) mod N` (entry_rsp ≡ d_and mod
  N because rsp(d_and) is the and-aligned rsp; a byte's absolute address is
  entry_rsp - D0 + o for normalized o; D0 cancels). A group holding a
  computed web (`x86StackBufLeaValueComputed` — the transfer's value-web
  fall-out reason: not all of the lea's uses are memory-only) derives `abs =
  {res, mod}` from its declarations' common geometry (all members must agree
  on the residue story, and the group's base residue is re-anchored at the
  merged group's low byte). The transform then pads the START of the buffer
  region so `(bufShift + pad + g.base) ≡ res (mod N)`, grows `bufBytes` by
  the pad, and raises the frame's effective alignment to N (uncapped — the
  modulus comes from the input's own and note), so the output rsp is
  N-aligned and the identity holds absolutely at runtime; the fpPad
  widening, the spill base, and the frameSlot shift all mirror the same
  widened alignment. The value lea's emitted displacement and every check's
  group base share the shifted region, so the flipped web value lands on
  the other half's lowered address exactly as the gas program's did, every
  toggled state stays inside the lowered group, and a wrong value still
  traps. Groups without a computed web keep today's placement byte for byte
  (the enc8x carrier shape has no computed web and no identity needs); a
  group whose geometry cannot derive an identity also keeps today's
  placement (a computed base whose semantics depend on absolute bits would
  trap at runtime — the shape is not known to exist outside the and-governed
  dec8x one).
  (D) *the unannotated rejection.* A dataflow pass (same CFG as the fixpoint)
  propagates "possibly holds a buffer byte address" from the (A0) value leas
  through full-width register copies, killing at every modeled GPR
  definition; a memory access whose base is in the propagated set and which
  carries no `#! stack buffer` annotation is a compile error naming the
  buffer ("annotate the access") — the ordinary checked path would trap at
  runtime on the capability-less address. Address-taking leas through the
  web are ordinary value computations (the derived address is an ordinary
  web; by-address mode accepts any web).

- **Determinism.** Groups are sorted by (lo, hi); bases are assigned
  sequentially; declaration resolution order is input order. No hash
  iteration feeds any emitted artifact.

## Stack buffers in localcall clones (Feature B)

A long form inside a LOCAL SUBROUTINE's own text (per-caller-clone callee —
the gf2m `_mul_1x1` tab shape) participates in the canonical table in the
SUBROUTINE'S OWN frame coordinates: the driver pre-pass runs the
resolution-only analysis on each subroutine region (best-effort — a shape
that only exists in the clone's keying context skips the registration, and a
canonical disagreement caught there re-raises as the ordinary user-facing
rejection). Inside each caller's clone the declaration resolves in the
CLONE'S OWN CONTEXT with `k = D0 - d - 8` (the +8 return-address
compensation — the hardware `call` the subroutine was written against pushes
a word the clone model does not store), skips the canonical cross-check
(each caller's clone re-resolves it consistently; a same-named declaration
outside the subroutine at a different range still hits the pre-pass
canonical rejection), and is bounded to the CLONE'S OWN SUB-FRAME: at or
above the clone's own allocated floor (`lo >= D0 - d - 8`) and below the
phantom return-address word (`hi <= D0 - dCloneEntry - 8`, with the entry
depth keyed per clone id from the clone's first instruction). Phase (b)'s
static classification and phase (c)'s indexed marks key clone statements at
`disp + D0 - d - 8` (the same keying the rewrite uses); a short form inside
a clone resolves through the clone's own declaration (recorded per clone id
during phase (a)), or through a declaration in the enclosing function's own
body (whose range clone accesses key into directly); a buffer declared only
in some third function is out of reach. `rep` string ops with buffer
annotations inside clones are rejected (the +8 compensation would need its
own rep alias-side model).

## Verification

Tests live under `filc/tests/` (yolo inputs named `sarcasm*`); from the repo
root, `filc/run-tests -f sarcasm` runs the whole suite and `-t <name>` runs one
test. Each input is assembled, linked with a Fil-C `main`, run, and its results
asserted; OOB and null-capability inputs must trap with the exact first-line
`filc safety error` message, and unsafe inputs must be rejected at compile
time. Extension-dependent tests carry manifest keys (`needsAVX512`,
`needsARMCrypto`, `needsLSE`, `needsFP16`) probed at startup and skip cleanly
when the hardware lacks the feature. Transform output is deterministic across
processes (see the determinism invariant in the transform section).

### The golden-master sweep (committed script)

`projects/sarcasm/sarcasm-golden-sweep.sh` is the explicit, committed
verification step for shared-code changes. It builds the GOLDEN sarcasm from
`git show HEAD:projects/sarcasm/sarcasm/*.luau` into a scratch prefix
(symlinking the already-built `pizfix/bin/minilute` to satisfy install.sh's
launcher shebang) and sweeps EVERY `filc/tests/*/*.s` input — all of
`filc/tests`, not just the `sarcasm-*/` directories (1521 inputs today) —
through BOTH the golden and the currently installed sarcasm (`pizfix/bin/sarcasm`),
with BOTH `--x86_64` and `--arm64`, in `-S` (no-assemble) mode, so it runs on
any host. For every input it compares exit code + stdout + stderr + emitted
output bytes DIRECTLY, golden-vs-current (no set-identity shortcuts), and
reports total comparisons, identical count, and every differing input with a
one-line reason. It exits nonzero if ANY x86_64-arch diff exists — that is the
hard invariant — and prints the arm64 diffs for human review (arm64 diffs are
the arm64 port's disclosed per-round output changes). Options: `--arch
x86_64|arm64|both`, `--scratch <dir>` (default /tmp), `--jobs <n>`, `--quiet`,
`--keep`; per-input scratch is cleaned as it goes. The full two-arch sweep is
2 × 1521 comparisons (≈ 6000 sarcasm invocations; ~4 minutes at `--jobs 8`).

**Methodology rule:** the golden-master sweep compares OUTPUTS DIRECTLY against
HEAD over the full corpus — diff-set identity between variants is NOT a
substitute (the round-5 PTR_ALU regression shipped through a set-identity
check: the round's hoist of ptrflow.luau's propagation list into a shared
`PTR_ALU` table dropped `lea`, 32 pre-existing x86 tests fell to fail-closed
traps, and the diff SET still matched because both variants were diffed
against the same shifted baseline; the direct-output sweep catches it — 32
x86_64 `output-bytes` diffs pre-fix, zero post-fix).

## The OpenSSL 4 arm64 port (sarcastic-openssl4)

`build_sarcastic_openssl4.sh` builds OpenSSL 4.0.3 (the `sarcastic-openssl4`
projeny checkout) on BOTH x86_64 and aarch64 with assembly enabled: the
perlasm generators emit sarcasm annotations (gated on `SARCASM=1` in the
environment) and Fil-C clang assembles the generated `.s`/`.S` files with
sarcasm. This section is the arm64 port's per-file handoff worklist and the
feature inventory the port consumed; the x86_64 shapes live in the sections
above (mont5's `$FR` frame, the rep/`x86_64` cross-function-jump machinery).

### The x86_64 preservation note

The x86_64 sarcasm codegen was verified UNCHANGED by golden-master sweeps over
the full test corpus (all `filc/tests/*/*.s` inputs — 1521 today; the
committed script is `projects/sarcasm/sarcasm-golden-sweep.sh`) in every
round that touched shared code — zero x86_64 output diffs in every sweep —
while actual x86_64 *execution* of the sarcastic OpenSSL build was not run in
the arm64-port session (its container is aarch64). The x86_64 flow's
correctness therefore rests on the zero-diff sweeps plus the unchanged
x86_64-specific paths (every `global ptr`/`funcref`/cross-function feature
this port touched is gated behind the arm64 backend hooks or `SARCASM=1`).

### The 24 arm64 `.S` files: status

Every arm64 assembly file OpenSSL 4.0.3 builds on linux-aarch64 (the
`GENERATE[...]=asm/*.pl` set; the `.S` list under `crypto/` in a completed
build), with the sarcasm state after the arm64 port:

| file | status | notes |
|------|--------|-------|
| `crypto/aes/aesv8-armx.S` | compiling | the localcall clone machinery carries `aesv8_set_enc_key`'s whole-body clones |
| `crypto/aes/aes-sha1-armv8.S` | compiling | multi-block AES+SHA1 stitch |
| `crypto/aes/aes-sha256-armv8.S` | compiling | " |
| `crypto/aes/aes-sha512-armv8.S` | compiling | " |
| `crypto/aes/bsaes-armv8.S` | compiling | `__END__` template substitutions under SARCASM (see below) |
| `crypto/aes/vpaes-armv8.S` | compiling | |
| `crypto/arm64cpuid.S` | compiling | `CRYPTO_memcmp`'s 16-byte fast path got a SARCASM alignment guard (below) |
| `crypto/bn/armv8-mont.S` | compiling | the GC-`.alloca` tp[] regions + the region-relative sliding-window bound (below); the four dispatcher tail-branches run upstream (B1-converted) |
| `crypto/chacha/chacha-armv8.S` | compiling | keeps its dispatcher CALL shims (the B2 sibling joins + the NEON delegation); misaligned buffers route to the scalar path (below) |
| `crypto/ec/ecp_nistz256-armv8.S` | compiling | the largest file (~815 KB generated) |
| `crypto/ec/ecp_sm2p256-armv8.S` | compiling | macro-expanded `ONE`/`xMOD` shapes |
| `crypto/md5/md5-aarch64.S` | compiling | |
| `crypto/modes/aes-gcm-armv8_64.S` | compiling | |
| `crypto/modes/aes-gcm-armv8-unroll8_64.S` | compiling | the EOR3 unroll8 shape; `.alloca` round-key treatment |
| `crypto/modes/ghashv8-armx.S` | compiling | |
| `crypto/poly1305/poly1305-armv8.S` | compiling | funcref pairs, 8-byte-granular message/MAC accesses (below); the two scalar-delegation dispatch branches run upstream (B1-converted) |
| `crypto/sha/keccak1600-armv8.S` | compiling | the KeccakF1600_int local-call clone shape |
| `crypto/sha/sha1-armv8.S` | compiling | |
| `crypto/sha/sha256-armv8.S` | compiling | |
| `crypto/sha/sha512-armv8.S` | compiling | the mid-body `blr`-into-own-block dispatch shape |
| `crypto/sm3/sm3-armv8.S` | compiling | |
| `crypto/sm4/sm4-armv8.S` | compiling | |
| `crypto/sm4/vpsm4-armv8.S` | compiling | the 12-push writeback walk restructured under SARCASM (below) |
| `crypto/sm4/vpsm4_ex-armv8.S` | compiling | " plus the `.rodata` consts split |

Re-gated (SVE/SVE2 and Poly1305-NEON — the honest state: these files ASSEMBLE
under sarcasm — the .inst decoder and the spelled-mnemonic route model them —
but their runtime routing was re-gated after verification found that the
assembled bodies MISCOMPUTE on this machine; not a C fallback: the remaining
assembly paths still run, and the excluded paths are constant-time-equivalent
to the ones that remain; the Fil-C build does not advertise the SVE/SVE2 bits
— see the `__FILC__` gates in `crypto/armcap.c` — and the SARCASM build's
dispatchers do not reference the excluded files):

| file | status | notes |
|------|--------|-------|
| `crypto/chacha/chacha-armv8-sve.S` | re-gated (SVE) | assembles + models; forcing `ARMV8_SVE\|ARMV9_SVE2` and running the real dispatcher produced WRONG CIPHERTEXT (15/27 RFC 7539 VALUE_MISMATCHes in evpciph_chacha.txt; a direct 1MB call differs from the scalar path in ~996k of 1M bytes — every 64-byte block) and a fail-closed bounds panic with exactly-fitting buffers. `crypto/chacha/build.info` drops the file under `SARCASM` and the dispatcher's SVE branch is SARCASM-gated off. NOTE: the SVE1 body additionally cannot execute on this machine at all (VL=128 ⇒ `cntw` = 4 ⇒ `cmp $veclen,4; b.le .Lreturn` returns without doing anything — the dispatcher's residual-length fallback then routes everything to the scalar path), so even a "passing" forced-SVE1 run is vacuous here: the SVE1 body's computation is UNVERIFIED. |
| `crypto/poly1305/poly1305-armv9-sve2.S` | re-gated (SVE2) | " plus wrong MACs then a filc panic; `crypto/poly1305/build.info` drops it under `SARCASM` and poly1305_init's SVE2 override is `!$ENV{SARCASM}`-gated |
| `crypto/poly1305/poly1305-armv8.S` NEON body | re-gated (NEON) | the NEON body assembles + models and the init's function-pointer pair is well-formed, but the body MISCOMPUTES: forcing `ARMV7_NEON` produced 4/27 TAG_VALUE_MISMATCHes in evpmac_poly1305.txt (the round-3 SVE2-override flag-save additionally corrupted the stored NEON function pointer — an `mrs x19, nzcv` save temp landed on the live merged-cap web — causing a filc function-call-check panic; removing the override removed that corruption, exposing the underlying wrong-MAC miscompile). poly1305_init materializes only the generic pointers under SARCASM and runs no csel. The generic Poly1305 assembly path is constant-time-equivalent. |

ChaCha20's NEON body (`ChaCha20_neon`) IS routed and IS verified (forced
`ARMV7_NEON` runs the full evpciph_chacha.txt clean — the SVE re-gate did not
touch it).

Remaining walls (none block the build; each is a fail-closed compile-time
rejection today): SVE/SVE2 vector state (the excluded files above); arm64
`adr` to a data object (its PC-relative span cannot reach the data-object
symbol sarcasm emits); register-valued `add x29, sp, <reg>` establishments;
x29-relative accesses after a proven fp-restore pop (the POPPED anchor state,
below).

### The features the arm64 port added (with the formulas)

The port consumed the shared machinery documented in the sections above
(sig-encoded fast-CC calls, the `.alloca` GC regions with the
`fpAnchorCoord`/depth keying, localcall clones, pointer-flow webs) and added
these arm64-specific pieces (each pinned by `filc/tests/sarcasm-*-arm`
tests):

- **Cross-function dispatch shims** (`chacha/armv8.pl`, and formerly
  `bn/armv8-mont.pl` / `poly1305/armv8.pl` / `sha512-armv8.pl` /
  `ghashv8-armx.pl` / `vpaes-armv8.pl` / `sha1-armv8.pl`): upstream perlasm
  tail-branches between functions (`b.eq __bn_sqr8x_mont`, `cbz
  ...,poly1305_emit`, `b.ne .LChaCha20_neon`) were originally treated with
  inverted-branch + full-CC CALL shims. The shipped tailcall B1 pass converts
  the entry-shape branches, so the mont/sha/ghash/poly1305/vpaes files now
  run their upstream branches verbatim (see the B1 section above for the
  per-branch list); the modeled-shim treatment REMAINS only where it still
  has a job: chacha's ChaCha20_ctr32 entry delegation (its branches target
  the sibling's mid-body labels — B2 stays arm64-unmodelable) and chacha's
  ChaCha20_ctr32_dflt→ChaCha20_neon dispatch (whose shim block also owns the
  misaligned-buffer routing the NEON record path needs). The historical
  poly1305 shim note is still the reason the restored conditional branches
  are safe: poly1305's NEON dispatch falls into the NEON body when the state
  flag is set, and the B1 conditional via block preserves exactly that split
  (the scalar body never consumes a NEON-path base-2^26 state).
- **The GC-`.alloca` tp[] regions** (`armv8-mont.pl`, `x86_64-mont.pl`'s
  `$FR` treatment): upstream lowers sp with `sub tp,sp,#16*num; mov sp,tp`;
  under SARCASM the scratch becomes
  `.alloca x17,#16,$TPs` (x17 = 16*num + 256 slack, a pseudo register base)
  and every tp[] access the body spelled against the moved sp rides the base
  with the SAME offsets. The sliding reduction window's bound is
  **region-relative**: upstream compares the window cursor against x29 (the
  frame bottom — the sp-relative alloca made the region end exactly there);
  the GC region does not, so the bound is `cmp $cnt,($TPs + 2*$num)` — the
  algorithmic top, base+16*num, the same geometry upstream keyed (the window
  slides the same number of steps and the result is unchanged).
- **Natural-alignment routing** (`arm64cpuid.pl`, `poly1305-armv8.pl`,
  `chacha/armv8.pl`): sarcasm's arm64 access model demands 8-byte alignment
  for the wider GPR-pair accesses (the 16-byte `ldp`/`stp`/`ldnp`/`stnp` GPR
  pairs) and natural alignment for the atomics, while the vector/whole-register
  forms check at most their arrangement's element size (ld1-4/st1-4 the
  element size, whole-register transfers and ≤8-byte scalar accesses
  alignment-free — see the "ARM64 non-atomic access width/alignment (issue
  #390)" derivation in the transform.luau section above). Upstream
  arm64 asm relies on the hardware's unaligned-load support; the port routes
  user-buffer accesses (whose alignment the ABI does not guarantee — GCM
  tags, Poly1305 MACs and messages, ChaCha20 keystream inputs/outputs at
  arbitrary TLS record offsets) to alignment-free forms: `CRYPTO_memcmp`'s
  len==16 fast path is `ldp x8,x9` GPR pairs — still 8-demanding — so it
  guards with `tst x0,#7`/`tst x1,#7` and falls back to the byte loop;
  poly1305's message loads spell two 8-byte `ldr`s instead of each `ldp` GPR
  pair (likewise still 8-demanding) and its 16-byte MAC store spells two
  `str`s instead of the `stp`; ChaCha20's two dispatchers route misaligned
  in/out buffers to the scalar path, whose `ldp`/`stp` quad spells 8-byte
  `ldr`/`str` pairs (the NEON body's record accesses still interleave
  16-byte `ldp`/`stp` GPR pairs with the .16b `ld1`/`st1` quads that #390
  made element-aligned, so the routing keeps its job).
  Same bytes, same order, identical arithmetic.
- **The `.arch` extension list** (`arm64cpuid.pl`): the crypto-extension
  mnemonics the default build hand-encodes as `.inst` words are spelled as
  real mnemonics under SARCASM, so `.arch armv8-a+crypto+sm4+sha3` names the
  extensions GNU as gates (SM3 shares the sm4 feature bit).
- **`adrp+add :lo12:` same-file data pairs** (the codegen's `matchAdrpGlobalPair`
  admission): an `adrp xA, sym` immediately followed by the matching
  `add xD, xA, #:lo12:sym` whose symbol is a same-file READONLY data object
  lowers verbatim with a synthesized `adrp/add :lo12:.Lglobalbase_<sym>`
  defining the capability lower — the arm64 shape of x86_64's global lea.
- **The `#! global ptr` getter** (arm64 form): `adrp xD, sym ;! global ptr`
  materializes the EXTERN global's flight pointer through its getter
  (`pizlonated_<sym>`; x0=intval, x1=lower) and seeds the destination web as
  a pointer; the following `[xD, #:lo12:sym]` access rides it (the transform
  strips the matching `:lo12:` index — page(sym) + lo12(sym) is exactly the
  payload address the getter returns). A same-file DATA object is a conflict
  (the pair machinery owns it), a body-local code label is not a global, and
  a same-file FUNCTION is a clean compile-time rejection: the getter exists
  for every function and would hand the body the function OBJECT pointer,
  which the following access would read as data (`#! funcref` + the
  flight-pointer pair is the spelling for function addresses).
- **The fp-anchor coordinate** (see "The x29 frame-slot keying rule" above):
  `fpAnchorCoord = frameSize - establishmentDepth + delta`, keyed
  per-statement by the CFG fixpoint. The port's consumers: x29 frame-slot
  accesses, the region redirect's `stackOff` normalization, `.alloca`
  spill-slot operands, and the fast-CC stack-argument bands. The negative
  `add sp, x29, #imm` restore form is handled by the same algebra as the
  positive one: the post-restore depth is `frameSize - fpAnchorCoord - imm`,
  so `#-16` lands 16 bytes BELOW the anchor's byte (depth anchor+16) —
  verified by the aliasing probes in `sarcasm-fp-reset-add-neg-arm` (store
  via the post-reset `[sp]`, reload via `[x29, #-16]`, and vice versa, with
  distinct neighbor values in the adjacent slots).
- **The fp-restore pop provenance + the POPPED anchor** (`arm64_frame.luau`):
  the single-register pop `ldr x29,[sp],#imm` is accepted only in its
  mirrored-epilogue shape (an earlier push whose saved slot the pop's depth
  provably matches). After a proven pop the anchor enters the POPPED state:
  the modeled x29 still keys the body's own byte, but the HARDWARE x29 holds
  the CALLER's frame pointer, so every later x29-relative access and address
  derivation rejects fail-closed ("the pop restored the CALLER's frame
  pointer into the hardware x29, so the frame slot this access names is in
  the caller's frame") — re-establish x29 with `mov x29, sp` if the body
  needs a frame base after the pop. POPPED is absorbing under CFG joins
  (one path popped ⇒ the merge popped), and a later `mov x29, sp` /
  `add x29, sp, #imm` establishment overrides it. The proven shapes
  (`sarcasm-fp-pop-arm`) all `ret` right after the pop and are unaffected.

- **Split check-address immediates for far memory operands** (`cg.addSubImmWidened`,
  issue #389): the bounds-check address for a memory operand with an immediate
  offset (`cg.computeAddr`'s imm-index branch, and the other arm64
  add/sub-immediate emitters `cg.addImm`/`cg.subImm`/`cg.effAddr`) used to emit a
  single `add/sub xD, xS, #imm`, but imm12 only holds 0..4095 (optionally
  `lsl #12`), while the SCALED load/store forms reach far past that — `ldr q0,
  [x1, #4112]` is valid (byte offsets to 4095*16 = 65520), so the rewritten file
  failed to assemble with "immediate out of range" (wolfSSL's ML-DSA NEON
  matrix-vector multiply: 508 such loads). The emitter now splits the same way
  the frame prologue (`emitAddSub`) and `cmpImmBranchWidened` split their own
  immediates: `add xD, xB, #(off >> 12), lsl #12` + `add xD, xD, #(off & 4095)`.
  Everything the assembler already encodes emits verbatim (single op, unchanged
  text — the negative spellings assemble as the flipped op and 4096-multiples
  ride the `lsl #12` fold), so pre-existing output is byte-identical; offsets
  past the two-op split ceiling (4095*4096 + 4095) fail closed (no valid arm64
  memory operand expresses them). Pinned by `sarcasm-faroff-arm` (the issue's
  exact repro shape, the q/d/w scaled ceilings 65520/32760/16380, the 4095/4096
  imm12 boundary, the unscaled negative form, a far store — all runtime
  verified) and `sarcasm-faroff-oob-arm` (the far-offset check traps on an
  object ending exactly at base+4112, pinning that the check address carries
  the FULL split offset).

### Verification status (arm64)

- `filc/run-tests -f sarcasm` — SUCCESS (the whole suite; the arm64 corpus is
  316 `sarcasm-*-arm` directories — 27 added by the port, the rest by the
  later decoder/tailcall/dispatch rounds — plus six arm64-only
  `sarcasm-reject-global-arm-*` reject tests).
- The golden-master sweep over all 1521 `filc/tests/*/*.s` inputs (the
  committed script `projects/sarcasm/sarcasm-golden-sweep.sh`; see the
  verification section) — zero x86_64 diffs in every round that touched shared
  code (see the preservation note above). The sweep compares OUTPUTS DIRECTLY
  against HEAD over the full corpus; diff-set identity between variants is NOT
  a substitute (the round-5 PTR_ALU regression shipped through a set-identity
  check).
- `build_sarcastic_openssl4.sh` on aarch64: Configure → `make` (all 24 arm64
  `.S` objects + libcrypto/libssl) → `HARNESS_JOBS=8 make test` —
  **366 recipe files, 4407 tests, all passing** (`Result: PASS`), including
  the full TLS 1.3/QUIC/DTLS/ECH suites, `30-test_evp.t`, `80-test_ssl_old.t`
  and the RSA/DSA/ECDSA speed paths through `bn_mul_mont`'s squaring
  reduction — then the script's evp gate: `test/evp_test` over
  `evpciph_chacha.txt` + `evpmac_poly1305.txt` with `OPENSSL_armcap` forced
  to `0x0`/`0x1`/`0x6000`/`0x20000` (all four values come back 0 errors,
  reproducible from the repo on every script run).
- **Known pre-existing Fil-C environment issue (discovered by this
  verification): `getauxval(AT_HWCAP)` and `getauxval(AT_HWCAP2)` return 0 in
  Fil-C processes.** The kernel delivers the real values — a raw
  `/proc/self/auxv` read in a Fil-C process shows `AT_HWCAP` = 0xeff3ffff —
  and `AT_PAGESZ`/`AT_PHDR` come through, but glibc's `getauxval` returns 0
  for the HWCAP keys. Consequence: `OPENSSL_armcap_P` stays 0 at runtime in
  the Fil-C environment (no environment variable set), so the openssl arm64
  feature dispatchers (SVE, NEON, SHA-extension routing — including the
  zunsafe build's) never route away from the scalar paths at runtime; the
  vector paths are compiled, linked, and dispatched-only-when-forced. This is
  PRE-EXISTING (it blanks all aarch64 feature gating in every openssl build,
  Fil-C or sarcastic) and fail-safe (the scalar paths run). A libc
  `getauxval` fix would re-enable the runtime routing — a separate task.
- **Runtime verification of the vector paths (round 4): forcing the armcap
  bits was required to exercise the vector paths at all (the `getauxval`
  issue above), and the results are why the SVE/SVE2 and Poly1305-NEON
  routing is RE-GATED.** An earlier revision of this file claimed the vector
  paths were "KAT-verified ... with forced armcap values" — **that claim was
  WRONG and does not reproduce**: with the bits forced, the sarcasm-built SVE
  ChaCha20 produces wrong ciphertext (15/27 RFC 7539 VALUE_MISMATCHes;
  ~996k/1M bytes wrong on a direct call — every block), the SVE2 Poly1305
  produces wrong MACs and then panics, and the NEON Poly1305 miscomputes (and
  panicked under the round-3 SVE2-override flag-save). Only the NEON ChaCha20
  body verifies clean when forced. The committed end-to-end regression test
  is `filc/tests/sarcasm-dispatch-arm` — it drives the REAL dispatcher
  shapes (the chacha-armv8.S dispatcher + the NEON chacha body + the
  poly1305-armv8.S dispatcher/bodies as checked-in snapshots) with forced
  `OPENSSL_armcap_P` bits and asserts the RFC 8439 vectors for both
  loose-slack and exactly-fitting buffers; see that test's main.c for the
  per-path expectations under the re-gate. The SVE KAT tests
  (`sarcasm-inst-sve-arm`, `sarcasm-inst-sve2-poly-arm`) verify the decode
  and model PRIMITIVES only (small hand-assembled sequences with no
  injected-call liveness pressure) — they do NOT verify the full bodies, and
  this file previously conflated the two.
