--!nonstrict
-- ARM64 codegen: the per-arch instruction emitter used by the shared GIMSO transform
-- (transform.luau). Same interface as x86_64_codegen — static config (calling convention,
-- operand analysis) plus make(ctx) returning neutral "micro-ops" the shared transform
-- composes into access checks, invisicap loads/stores, calls, pollchecks and allocations.

local build = require("./build")
local isa = require("./arm64_isa")
local sig = require("./sig")
local regalloc = require("./regalloc")
local err = require("./err")

local M = {}

M.classify = isa.classify
M.baseMnemonic = function(m) return string.lower(m) end
M.arch = "arm64"

-- This backend implements `//! funcref` (function flight-pointer materialization
-- through the same-file function-object symbol): the poly1305_init shape — the
-- `adrp xD, <fn>` / `add xD, xD, #:lo12:<alias>` pair annotated on its adrp,
-- the selected pointer stored to C through `//! store ptr` strs.
M.funcrefSupport = true
M.precolorName = function(num) return "x" .. num end
M.ALLOCATABLE = isa.ALLOCATABLE

-- This backend implements CROSS-FUNCTION JUMPS (tailcall.luau), B1 shapes: tail
-- branches to signature-annotated function entries and entry-adjacent aliases
-- (rewritten to an annotated `bl` plus a synthetic epilogue by the driver's
-- cross-function-jump pass, the same call+epilogue conversion x86_64 makes) and
-- tail branches to extern symbols carrying inline signature annotations (the
-- bsaes `b AES_cbc_encrypt` shape). The B2 mid-body shared-tail joins stay
-- x86_64-only: validateBody keeps rejecting an arm64 branch to another
-- function's mid-body label (tailcall.classifySite gates the B2 arms to
-- x86_64, so the shape fails closed there).
M.crossFunctionJumps = true

-- Strict raw-body validation (validateBody in transform.luau): unannotated calls,
-- tail calls, unknown/misplaced `;!` annotations, in-body data, and forged
-- addresses are rejected BEFORE any rewriting (indirect CALLS with a signature
-- annotation are supported on arm64 like on x86_64; the shared annotation walk
-- rejects the unsupported indirect shapes). ARM64-only: the x86_64 backend
-- deliberately keeps its historical (looser) acceptance.
M.strictBodyValidation = true

-- This backend implements the float/double signature classes (the transform
-- marshals FP arguments through the v registers and FP returns through v0). The
-- x86_64 backend rejects every FP class at signature validation instead.
M.fpSignatures = true

-- This backend implements AAPCS/yolo STACK ARGUMENTS: at ENTRY the 9th and later
-- integer-class arguments (which arrive at [sp, #8*i] relative to the caller's
-- frame base — arm64 AAPCS places the first stack argument AT sp: no return
-- address word, no dynamic alignment) are redirected to virtual slot webs fed
-- from the incoming fast-CC dense stack words (arm64_frame + the transform's
-- entry unpack), and at CALLSITES the outgoing stack arguments are ordinary
-- frame slots the transform marshals into the outgoing stack-arg window.
M.yoloStackArgs = true

-- This backend implements GLOBAL VARIABLES (the extern-getter half of the
-- x86_64 machinery): `//! global ptr` on an `adrp xD, sym` page-symbol
-- reference materializes an EXTERN global's flight pointer by calling the
-- global's getter (pizlonated_<sym>; x0=myth, x1=0 -> x0=intval, x1=lower —
-- the cross-module contract FilPizlonator emits for an address-of-global,
-- verified against filcc -S output), seeding the adrp's destination web as a
-- pointer. Same-file data stays with the readonly adrp/add:lo12: pair
-- machinery (the driver's collector scope is unchanged), so a `global ptr`
-- getter annotation on a same-file data object keeps its clean rejection
-- (the pair machinery materializes it; the getter is only for extern
-- globals). `funcref` IS supported here (funcrefSupport above; the round-F
-- port): the annotation rides the adrp of the same pair shape and names a
-- same-file FUNCTION, whose flight pointer materializes through the
-- function-object symbol (the poly1305_init use).
M.globalSupport = true

-- Calling convention. Fast entrypoint: x0=myth; GPR-class args are packed DENSELY
-- into the first SIX registers x2..x7 (a pointer-class arg occupies two consecutive
-- slots -- intval, lower; a scalar-class arg occupies one slot, intval only),
-- matching pizlonated clang output. FLOAT/DOUBLE args do NOT consume GPR slots:
-- they pass in the vector registers v0..v7 in declaration order among the FP args
-- alone (float in the low 32 bits = sN, double in the full dN — two floats never
-- pack one register), exactly like pizlonated clang (verified:
-- long(double,int,float,long) places the double in v0, the int in x2, the float in
-- v1, the long in x3). Dense GPR words beyond the sixth travel on the stack as
-- densely packed 8-byte slots ([entry_sp + 8*w], densely packed in declaration word
-- order — pizlonated clang's exact placement) and sarcasm marshals them in both
-- directions (the entry unpack's loadInArg reads + the callsite's outgoing
-- stack-arg window), so arm64 has no marshalling-side GPR word limit. Signatures
-- are still bounded overall by the signature-number encoding (sig.luau: the entry
-- symbol embeds 1 + Ret + 133*Arg as a double — exact through 2^53, and rendered
-- in scientific notation from 1e21 up, which fails at `as` time; ~19 all-scalar /
-- 18 pointer argument words, both arches). FP args beyond
-- the eighth (v0..v7) are rejected. ret w0=flags, x1=iv, x2=lo, and an FP return
-- rides in v0 (s0/d0). An INDIRECT call passes the callee's function-object lower
-- in x1 (fo) — the same register the CC returns the result intval / ret-size in
-- (they are live on disjoint sides of the call, exactly like x86_64's rsi/rdx
-- overlap with the SysV argument registers). Runtime calls (AAPCS):
-- x0,x1,x2,...; result x0.  yolo params arrive in x{k-1} counting only GPR args
-- (FP yolo params arrive in their v registers and are not modeled as GPR webs).
local DENSE_ARG_REGS = { 2, 3, 4, 5, 6, 7 }
local function denseArgSlot(argTypes, k)
	local slot = 1
	for i = 1, k - 1 do
		if sig.isFpClass(argTypes[i]) then
			-- FP arg (float/double): passes in a v register, consumes no GPR slot
		elseif argTypes[i] == 7 then
			slot += 2                             -- 7 = TYPE_PTR (see sig.luau)
		else
			slot += 1
		end
	end
	return slot
end
-- v-register index (0-based) of the FP arg at declaration position k: the count of
-- FP args before it (FP args allocate v0..v7 in declaration order among FP args).
local function fpArgOrdinal(argTypes, k)
	local m = 0
	for i = 1, k - 1 do
		if sig.isFpClass(argTypes[i]) then m += 1 end
	end
	return m
end
M.cc = {
	myth = 0, retFlag = 0, retIv = 1, retLo = 2,
	fo = 1,                                       -- x1: callee function-object lower at an indirect call
	argIv = function(argTypes, k) return DENSE_ARG_REGS[denseArgSlot(argTypes, k)] end,
	argLo = function(argTypes, k) return DENSE_ARG_REGS[denseArgSlot(argTypes, k) + 1] end,  -- ptr args only
	-- number of dense argument words that fit in registers; dense word w (0-based)
	-- with w >= argRegCount travels on the stack at [entry_sp + 8*w] and is
	-- marshalled (the entry unpack's loadInArg reads + the callsite's outgoing
	-- stack-arg window).
	argRegCount = 6,
	-- 0-based dense word index of argument k's intval word (a pointer's lower word
	-- is at denseSlot+1). FP args consume no dense words.
	denseSlot = function(argTypes, k) return denseArgSlot(argTypes, k) - 1 end,
	-- yolo (AAPCS) integer-argument registers: x0..x7 (EIGHT — the full AAPCS
	-- integer-argument sequence; x8 is the sarcasm scratch register, never an
	-- argument). The 9th and later integer-class arguments arrive on the stack at
	-- [sp, #8*i] above the caller's frame (i = 0-based index past x7) and are
	-- redirected to argument-slot webs (see M.yoloStackArgs).
	yoloRegCount = 8,
	-- yolo input-asm register for argument k. FP args pass in v registers (their
	-- v-reg index is fpArgOrdinal) and consume no yolo GPR: arg k's yolo GPR
	-- register is its 0-based ordinal among the NON-FP args (nil for an FP arg),
	-- and nil for ordinals >= yoloRegCount — those arguments are yolo STACK
	-- arguments (the shared transform's yslot machinery models them).
	yoloArg = function(k, argTypes)
		if argTypes and sig.isFpClass(argTypes[k]) then return nil end
		local n = 0
		if argTypes then
			for i = 1, k - 1 do
				if not sig.isFpClass(argTypes[i]) then n += 1 end
			end
		else
			n = k - 1
		end
		if n >= 8 then return nil end
		return n
	end,
	fpArgOrdinal = fpArgOrdinal,                  -- v-reg index (0-based) of FP arg k
	rtArg = function(k) return k - 1 end,
	rtRet = 0,
	rtRetLo = 1,                                  -- x1 (filc_ptr return: lower word)
}

-- Callsite signature validation (called by the shared transform for each `;! sig` call
-- annotation). The arm64 fast CC packs GPR argument words densely into the SIX
-- registers x2..x7 (a pointer arg = 2 words); dense words beyond the sixth travel on
-- the stack as densely packed 8-byte slots, and sarcasm marshals them (the
-- transform's outgoing stack-arg window) — so a call is not bounded in its GPR
-- argument words. Float/double args are supported on arm64 (they pass in v0..v7, in
-- declaration order among FP args, and the return rides in v0), so at most 8 of them
-- are allowed; long double and the vector classes are rejected by the arch-aware
-- signature class check (same rejection shape as x86_64, which rejects every FP
-- class).
function M.checkCallsiteSig(cs, callee, st)
	sig.checkSupportedClasses(cs, "call to '" .. callee .. "'", { arch = "arm64" }, st)
	local fpArgs = 0
	for k = 1, cs.argWords do
		if sig.isFpClass(cs.argTypes[k]) then fpArgs += 1 end
	end
	if fpArgs > 8 then
		err.at(st, "call to '" .. callee .. "': >8 floating-point arguments not yet supported"
			.. " (this call's signature needs " .. tostring(fpArgs) .. ")")
	end
end

-- Static operand analysis -------------------------------------------------
function M.memOperand(stmt)
	for _, op in stmt.operands do if op.kind == "mem" then return op end end
	return nil
end

-- Fixed-width scalar mnemonics: byte size of the access. Width-varying forms
-- (ldr/str/ldp/stp/atomics) derive their size from the data register below.
local ACCESS = {
	ldrb=1, strb=1, ldrsb=1, ldurb=1, sturb=1, ldursb=1,
	ldarb=1, stlrb=1, ldaprb=1, ldapurb=1, ldapursb=1, ldxrb=1, ldaxrb=1,
	ldrh=2, strh=2, ldrsh=2, ldurh=2, sturh=2, ldursh=2,
	ldarh=2, stlrh=2, ldaprh=2, ldapurh=2, ldapursh=2, ldxrh=2, ldaxrh=2,
	ldrsw=4, ldursw=4, ldapursw=4,
}

-- Byte size of a NEON/FP scalar register from its name prefix (b/h/s/d/q/v).
local function neonSize(r)
	local p = string.sub(r.name or "", 1, 1)
	if p == "b" then return 1 elseif p == "h" then return 2 elseif p == "s" then return 4
	elseif p == "d" then return 8 else return 16 end  -- q / v
end

-- Byte size of one data element of the instruction (first register operand):
-- 4 for wN/sN, 8 for xN/dN, 1/2 for bN/hN, 16 for qN/vN.
local function elemSize(r)
	if r and r.kind == "reg" then
		if r.rc == "neon" then return neonSize(r) end
		if r.width == 32 then return 4 end
	end
	return 8
end

-- NEON single-/multi-structure load/store family: mnemonic -> {min, max}
-- register count (ld1/st1 take 1-4 structures, ld2-4/st2-4 and the replicate
-- loads ld1r..ld4r take exactly N; no replicate stores exist).
local MS_STRUCTS = {
	ld1 = { 1, 4 }, ld2 = { 2, 2 }, ld3 = { 3, 3 }, ld4 = { 4, 4 },
	st1 = { 1, 4 }, st2 = { 2, 2 }, st3 = { 3, 3 }, st4 = { 4, 4 },
	ld1r = { 1, 1 }, ld2r = { 2, 2 }, ld3r = { 3, 3 }, ld4r = { 4, 4 },
}

-- Access byte width of a NEON structure load/store. The data operand is a
-- reglist: full structures are N_structs x (lanes x elem) bytes (legal
-- arrangements give 8 or 16 bytes per register), single-element forms are
-- N_structs x elem bytes, replicate forms (ld1r..ld4r) load ONE element per
-- structure (N_structs x elem bytes). Anything unmodelable is a clean reject —
-- never an under-check.
local function msAccessBytes(stmt, counts, raw)
	local rl = stmt.operands[1]
	local mnem = string.lower(stmt.mnemonic)
	if not rl or rl.kind ~= "reglist" or #rl.regs < counts[1] or #rl.regs > counts[2] then
		err.at(stmt, "NEON structure load/store register list does not match '"
			.. mnem .. "' (cannot size the access): " .. raw)
	end
	local nst = #rl.regs
	local r0 = rl.regs[1]
	if rl.lane ~= nil then
		-- single-element: {v0.b}[3] / {v0.h, v1.h}[1] — the element size comes
		-- from the arrangement qualifier (the lane index sits outside the braces).
		local el = (r0.element and r0.element.elem) or (r0.arrangement and r0.arrangement.elem)
		if not el then
			err.at(stmt, "NEON single-element structure access without an element"
				.. " qualifier cannot be sized: " .. raw)
		end
		return nst * (isa.ELEM_BYTES[el] or 16)
	end
	if r0.element then
		err.at(stmt, "malformed NEON structure register list (cannot size the access): " .. raw)
	end
	local arr = r0.arrangement
	if not arr or not arr.elem then
		err.at(stmt, "NEON structure access without an arrangement qualifier"
			.. " cannot be sized: " .. raw)
	end
	local elemB = isa.ELEM_BYTES[arr.elem] or 16
	if string.sub(mnem, -1) == "r" then
		-- replicate: one element per structure, splatted across the destination.
		return nst * elemB
	end
	if not arr.lanes then
		err.at(stmt, "NEON structure access without a lane count cannot be sized: " .. raw)
	end
	local per = arr.lanes * elemB
	if per ~= 8 and per ~= 16 then
		err.at(stmt, "NEON structure arrangement gives a non-8/16-byte register width"
			.. " (" .. tostring(per) .. " bytes; not a legal shape): " .. raw)
	end
	for i = 2, nst do
		local a2 = rl.regs[i].arrangement
		if not a2 or not a2.lanes or a2.lanes * (isa.ELEM_BYTES[a2.elem] or 16) ~= per then
			err.at(stmt, "mixed NEON structure arrangements cannot be sized: " .. raw)
		end
	end
	return nst * per
end

-- Atomics requiring NATURAL alignment: the hardware faults on unaligned addresses
-- for the LSE RMW family, the load/store-exclusive family, and the (non-RCpc)
-- acquire/release forms — so an unaligned one must produce the filc alignment
-- trap, never a raw hardware Alignment fault. (ldapr/ldapur* are RCpc and
-- tolerate unaligned, like plain loads.)
local NATURAL_ALIGN = {}
for m in pairs(isa.LSE_KIND) do NATURAL_ALIGN[m] = true end
for _, m in { "ldxr", "ldaxr", "ldxrb", "ldaxrb", "ldxrh", "ldaxrh", "ldxp", "ldaxp",
	"ldar", "ldarb", "ldarh", "stlr", "stlrb", "stlrh" } do NATURAL_ALIGN[m] = true end

-- Atomic forms whose ONLY addressing mode is a bare [base] (no offset, index or
-- writeback encoding exists): the LSE family, the exclusive loads/stores, and
-- the acquire/release forms (the ldapur* unscaled RCpc forms excepted — they
-- take a simm9 offset).
local BARE_MEM_ATOMIC = {}
for m in pairs(isa.LSE_KIND) do BARE_MEM_ATOMIC[m] = true end
for _, m in { "ldxr", "ldaxr", "ldxrb", "ldaxrb", "ldxrh", "ldaxrh", "ldxp", "ldaxp",
	"ldar", "ldarb", "ldarh", "ldapr", "ldaprb", "ldaprh",
	"stlr", "stlrb", "stlrh" } do BARE_MEM_ATOMIC[m] = true end

-- Access byte size of a modeled atomic: b/h-suffixed forms are fixed-width, the
-- pair forms (casp, stxp, ldxp/ldaxp) are double the element width, stxr/stlxr's
-- data register is ops[2] (ops[1] is the wN status), everything else takes the
-- first data register's width (w=4, x=8).
local function atomicAccessSize(stmt, m)
	if string.sub(m, -1) == "b" then return 1 end
	if string.sub(m, -1) == "h" then return 2 end
	local ops = stmt.operands
	local kind = isa.LSE_KIND[m]
	if kind == "casp" then return elemSize(ops[1]) * 2 end
	if kind == "stxp" then return elemSize(ops[2]) * 2 end
	if kind == "stxr" then return elemSize(ops[2]) end
	if m == "ldxp" or m == "ldaxp" then return elemSize(ops[1]) * 2 end
	return elemSize(ops[1])
end

-- Element byte size of an arranged NEON structure access: the first register's
-- arrangement (or a lane form's element qualifier) names it. Only called after
-- msAccessBytes has already validated the reglist shape, so the qualifier is
-- always present; the defensive nils keep an unmodelable statement from
-- double-erroring (it falls through to the whole-register rule instead).
local function msElemAlign(stmt)
	local rl = stmt.operands[1]
	if not rl or rl.kind ~= "reglist" or not rl.regs[1] then return nil end
	local r0 = rl.regs[1]
	local el = (r0.element and r0.element.elem) or (r0.arrangement and r0.arrangement.elem)
	if not el then return nil end
	return isa.ELEM_BYTES[el] or 16
end

-- Access size and required alignment for a modeled load/store. Sizes follow the data
-- register class (q-reg accesses are 16 bytes, q-reg pairs 32, ldnp/stnp/ldxp/ldaxp are
-- 16, sub-word scalar forms 1/2/4).
--
-- The alignment rule is derived from the two authorities that constrain it (issue
-- #390: an 8-byte flat rule on wide accesses trapped ordinary 4-byte-aligned buffers
-- through ld1 {v0.16b} / ldr q0, which neither the architecture nor the compiler
-- demands):
--
--  - THE ARCHITECTURE (AArch64_UnalignedAccessFaults in the ISA XML): the plain
--    data-transfer family — every scalar form AND every SIMD/FP form (ldr/str/ldur/
--    stur b/h/s/d/q, ld1-4/st1-4, ld1r-4r, the lane forms, ldnp/stnp, ldp/stp) — is
--    unaligned-tolerant: it faults only when SCTLR_EL1.A is set, which Fil-C kernels
--    leave clear. Only the exclusive/atomic family and the acquire/release forms
--    fault on unaligned addresses (on cores without FEAT_LSE2; the acquire/release
--    forms instead demand that the access fit in one aligned 16-byte granule).
--
--  - THE COMPILER (FilPizlonator): alignment checks are emitted only for accesses
--    whose IR type is a vector or pointer (needToCheckAlignment — integers and
--    float/double are checked with alignment 1, so no scalar GPR access, and no
--    untyped 16/32-byte copy (memcpy / a struct of scalars), demands any alignment;
--    verified: a pizlonated 16-byte struct copy compiles to ldr/str q0 and passes at
--    offset 1). VECTOR accesses demand the ELEMENT size: vld1q_* lowers to a plain
--    `load <N x iM>, align M` (M = the element width), the aarch64_neon_ld1xN/ldN/
--    stN/ld2r-4r/ld2-4lane intrinsics get IAD.Alignment = the vector element size
--    ("we use the element size as the required alignment ... it matches how we check
--    an equivalent plain load/store of one element"), and the sub-word vectors
--    (vld1_s64/vld1_u32/vld1_s16 — .1d/.2s/.4h) demand 8/4/2 the same way. Verified
--    empirically under filcc: ld1 {v0.16b} passes at offset 1, {v0.8h} fails below 2,
--    {v0.4s} below 4, {v0.2d}/{v0.1d} below 8, and the 32-byte {v0.16b,v1.16b} pair
--    passes at 1. The two SINGLE-STRUCTURE outlier forms — the replicate ld1r and the
--    single-structure lane forms (ld1/st1 {v.x}[n]) — are checked at alignment 1,
--    because clang's IRgen lowers their intrinsics to plain integer loads/stores
--    (which the compiler never alignment-checks); the sibling MULTI-structure forms
--    (ld2r-4r, ld2-4 lane) stay intrinsics and get the element size. Sarcasm follows
--    that split exactly.
--
-- So: arranged NEON structure accesses demand their arrangement's element size,
-- except the single-structure replicate/lane forms, which demand nothing; the
-- whole-register SIMD/FP transfer forms (ldr/str/ldur/stur and ldp/stp/ldnp/stnp
-- with a NEON data register) and every scalar access of 8 bytes or fewer demand
-- nothing (align 1); GPR register-pair accesses of 16+ bytes keep the historical
-- fail-closed 8-byte alignment (stricter than both authorities demand for scalar
-- data — unchanged by this rule); and the ATOMICS (LSE RMWs, the exclusive
-- family, ldar/stlr & co) fault on unaligned addresses on LSE2-less hardware and
-- therefore demand NATURAL alignment (size == alignment), which for the pair
-- forms ldxp/ldaxp/stxp/stlxp/casp is 16.
--
-- The align 1 on the whole-register SIMD/FP transfers is the MINIMUM demand any
-- compiled lowering of the same instruction can have — never stricter than the
-- compiler, whatever IR type sits behind it: `ldr q0` is exactly what filcc
-- emits for a vector-typed load (vld1q_u32 compiles to an element-size
-- alignment check (an `and` with mask #3) followed by `ldr q0`), and the
-- demand the compiler puts on that machine instruction varies with the IR
-- type: alignment 1 for <16 x i8>
-- and for the untyped memcpy/struct-of-scalars copies (the common shape behind
-- hand-written asm's bulk copies — see the verified 16-byte struct copy above),
-- but 2/4/8 for wider-element vectors. It is also always tolerated by the
-- hardware (SCTLR.A clear — the SIMD/FP transfer family is unaligned-tolerant,
-- per the architecture authority above). The cost is a residual asymmetry:
-- hand-written asm can now perform unaligned 16/32-byte accesses that compiled
-- vector loads with >= 2-byte-element IR types still trap on — the compiler
-- checks per its IR type, sarcasm per its minimum. Memory safety is unaffected:
-- the access check still covers the full 16/32-byte footprint (bounds) and the
-- store forms still get the CanWrite test, exactly like every other heap write.
function M.accessSizeAlign(stmt)
	local m = string.lower(stmt.mnemonic)
	local ops = stmt.operands
	if NATURAL_ALIGN[m] then
		local sz = atomicAccessSize(stmt, m)
		return sz, sz
	end
	local sz = ACCESS[m]
	if not sz then
		local counts = MS_STRUCTS[m]
		if counts then
			sz = msAccessBytes(stmt, counts, stmt.raw or m)
		elseif m == "ldpsw" then
			sz = 8                      -- pair of signed words
		elseif m == "ldp" or m == "stp" or m == "ldnp" or m == "stnp" then
			sz = elemSize(ops[1]) * 2   -- register pair: two elements
		else
			sz = elemSize(ops[1])       -- single-register forms
		end
	end
	-- Arranged NEON structure access: the arrangement's element size — except the
	-- single-structure replicate/lane forms, which the compiler checks at
	-- alignment 1 (see the derivation above).
	if MS_STRUCTS[m] then
		local ea = msElemAlign(stmt)
		if ea then
			local rl = ops[1]
			local single = #rl.regs == 1 and (string.sub(m, -1) == "r" or rl.lane ~= nil)
			return sz, single and 1 or math.min(ea, 8)
		end
	end
	-- Whole-register SIMD/FP transfer (NEON data register, no arrangement), or any
	-- scalar access of a word or fewer. Unaligned-tolerant in the architecture; in
	-- the compiler, scalars are unchecked, and a whole-register SIMD/FP access's
	-- demand varies with its IR type (1 for <16 x i8> / untyped copies — the
	-- minimum any compiled lowering can have — the element size for wider-element
	-- vectors; see the derivation above), so sarcasm demands that minimum, never
	-- more.
	if sz <= 8 or (ops[1] and ops[1].kind == "reg" and ops[1].rc == "neon") then
		return sz, 1
	end
	-- Wider GPR accesses (ldp/stp of two 64-bit GPRs): the historical fail-closed
	-- 8-byte alignment.
	return sz, 8
end

-- store value operand: `str Xs, [mem]` -> Xs is operands[1] (source-first).
-- The LSE RMWs and store-exclusives also write memory (whatever their mnemonic
-- prefix — swp/ldadd/cas don't start with "st"), so they get the CanWrite check
-- and the store-class trap origin like every other heap write.
function M.isStoreInsn(stmt)
	local m = string.lower(stmt.mnemonic)
	if isa.LSE_KIND[m] then return true end
	return string.sub(m, 1, 2) == "st"
end

function M.isMemInsn(mnem) return isa.isMemInsn(mnem) end

-- Memory-neutral hint passthrough (prfm/prfum — see arm64_isa.isHint): the shared
-- transform's hint arm keys on this hook. x86_64_codegen defines no isHint, so the
-- arm never fires there.
function M.isHint(stmt) return isa.isHint(stmt) end

-- Condition-flag (NZCV) classification for flag liveness at instrumentation points.
M.flagUse = isa.flagUse
M.flagDef = isa.flagDef
M.flagWriteNoDef = isa.flagWriteNoDef
M.flagUseMask = isa.flagUseMask
M.flagDefMask = isa.flagDefMask

-- `;! load ptr` / `;! store ptr` are valid ONLY on a scalar 64-bit load/store
-- (ldr/ldur/str/stur with a 64-bit GPR data register): the invisicap sequence moves
-- exactly one (intval, lower) pair per access. Everything else — pairs, 32-bit or
-- sub-word forms, atomics (whose ordering semantics would be lost), literal loads,
-- NEON data registers, xzr destinations/values, non-memory instructions, and
-- stack-frame bases (sp/x29 are virtualized as slots; there is no heap capability to
-- load/store through) — is rejected here, at the annotation site, instead of crashing
-- or silently corrupting later.
function M.validatePtrAccess(stmt, what)
	local m = string.lower(stmt.mnemonic)
	local raw = stmt.raw or m
	local function bad(why)
		err.at(stmt, "`" .. what .. " ptr` is only valid on a 64-bit scalar "
			.. (what == "load" and "load (ldr/ldur xN, [...])" or "store (str/stur xN, [...])")
			.. ": " .. why .. ": " .. raw)
	end
	local want = (what == "load") and { ldr = true, ldur = true } or { str = true, stur = true }
	if not want[m] then
		if isa.isMemInsn(m) then
			bad("annotated instruction is '" .. m
				.. "' (pairs, sub-word forms and atomics cannot carry a capability)")
		end
		bad("annotated instruction is not a " .. what)
	end
	local mem = M.memOperand(stmt)
	if not mem then
		bad("instruction has no memory operand (a literal-pool load cannot carry a capability)")
	end
	local val = stmt.operands[1]
	if not val or val.kind ~= "reg" or val.rc ~= "gpr" or val.width ~= 64 then
		bad("the " .. (what == "load" and "destination" or "stored value")
			.. " is not a 64-bit GPR register")
	end
	if mem.base and (mem.base.name == "sp" or mem.base.name == "x29") then
		bad("a stack-frame-relative access cannot be an annotated pointer " .. what)
	end
end

-- Base name of a symbol reference: arm64 does no dispexpr splitting, so
-- `adrp x1, t+8` / `add x2, x1, :lo12:t+8` parse to text "t+8" (GAS accepts the
-- offset forms), and upstream also spells negative label-relative offsets
-- (`adrp x23, .Lone_mont-64` — ecp_nistz256's scalar multiplication walks back
-- into the preceding constant). The data-object lookup and the pair matcher
-- strip the "+expr"/"-expr" suffix into the base name (the leading
-- identifier-ish token — the same character set gas labels use here).
local function symBaseName(text)
	return string.match(text or "", "^([%w_.$]+)")
end

-- The `//! global ptr` getter shape on arm64: an `adrp xD, sym` whose symbol
-- operand is a BARE page symbol (no :reloc: decoration, no "+expr" offset —
-- the getter returns the symbol's exact payload address, so an offset form
-- would need address arithmetic the model does not infer). Returns the sym
-- OPERAND, or nil when the statement is not a getter-shaped adrp. Shared by
-- validateBody's shape check (M.validateGlobalPtr), checkForgedAddress's
-- admission, and the shared transform's classification walk, so acceptance and
-- lowering can never diverge.
local function adrpGetterOperand(stmt)
	if stmt == nil or stmt.kind ~= "insn" then return nil end
	if string.lower(stmt.mnemonic or "") ~= "adrp" then return nil end
	local op2 = stmt.operands and stmt.operands[2]
	if not (op2 and op2.kind == "sym" and not op2.reloc) then return nil end
	if string.find(op2.text or "", "+", 1, true) then return nil end
	return op2
end

-- validateBody's `//! global ptr` shape check (the transform calls this hook so
-- each backend states its own accepted shape): on arm64 the annotation rides an
-- `adrp xD, sym` page-symbol reference. The following `[xD, #:lo12:sym]` access
-- rides the getter-provided pointer (the transform strips the matching :lo12:
-- index — page(sym) + lo12(sym) is exactly the payload address the getter
-- returns), so a lea-style arm64 equivalent does not exist and no other shape
-- is accepted.
function M.validateGlobalPtr(st)
	local op2 = adrpGetterOperand(st)
	if not op2 then
		err.at(st, "`global ptr` requires an `adrp xD, sym` statement naming a"
			.. " bare symbol (a page-symbol reference to an extern global; the"
			.. " following [xD, #:lo12:sym] access rides the getter's pointer): "
			.. (st.raw or st.mnemonic or "?"))
	end
end

-- validateBody's `//! funcref` shape check (arm64): the annotation rides the
-- ADRP of an `adrp xD, sym` / `add xD, xD, #:lo12:<alias>` pair — the same
-- bare-page-symbol shape as the `global ptr` getter adrp (the resolution to a
-- FUNCTION happens in the transform's classification walk, which has the
-- driver's function map; a data object or local label is a clean rejection
-- there). The pair's add is rewritten to the flight-pointer symbol by the
-- transform (the adrp's page address changes with it, so the add's :lo12:
-- must name the same symbol).
function M.validateFuncref(st)
	local op2 = adrpGetterOperand(st)
	if not op2 then
		err.at(st, "`funcref` requires an `adrp xD, sym` statement naming a"
			.. " bare function symbol (the pair's `add xD, xD, #:lo12:<alias>`"
			.. " completes the address; the flight pointer materializes through"
			.. " the function-object symbol): " .. (st.raw or st.mnemonic or "?"))
	end
end


-- The classification walk's getter-shape probe: the getter-shaped adrp's sym
-- operand, or nil (see adrpGetterOperand above). Defined on arm64 only — the
-- transform gates its arm64 classification and access-strip walks on this hook,
-- which keeps every x86_64 path byte-identical.
function M.adrpGetterSym(stmt)
	return adrpGetterOperand(stmt)
end

-- The same-file-data `adrp`/`add :lo12:` pair matcher. SHARED with the shared
-- transform (transform.luau calls M.matchAdrpGlobalPair through cgm for its
-- classification walk), so validateBody-time admission and lowering can never
-- diverge. Matches `adrp xA, sym` (ops[2].kind == "sym", no :reloc: decoration,
-- base(sym) resolving in dataGlobals) IMMEDIATELY followed by
-- `add xD, xA, :lo12:sym'` where ops[2] is THE SAME register as the adrp's
-- destination and ops[3] is the :lo12:-relocated SAME base symbol (the add's
-- destination MAY differ from its source — `adrp x1, t; add x2, x1, :lo12:t` is
-- legal). The symbols may carry a "+expr" offset. Anything else (a reloc'd
-- symbol, a :got: form, a non-adjacent add, an unknown base) matches nothing —
-- the caller keeps its rejection. Returns the data-object desc, or nil.
function M.matchAdrpGlobalPair(adrpStmt, nextStmt, dataGlobals)
	if not dataGlobals or not adrpStmt or not nextStmt then return nil end
	if adrpStmt.kind ~= "insn" or nextStmt.kind ~= "insn" then return nil end
	if string.lower(adrpStmt.mnemonic or "") ~= "adrp" then return nil end
	if string.lower(nextStmt.mnemonic or "") ~= "add" then return nil end
	local aOps, dOps = adrpStmt.operands, nextStmt.operands
	if not aOps or not dOps then return nil end
	local dst, symOp = aOps[1], aOps[2]
	if not (dst and dst.kind == "reg") then return nil end
	if not (symOp and symOp.kind == "sym" and not symOp.reloc) then return nil end
	local base = symBaseName(symOp.text)
	if not base or base == "" or not dataGlobals[base] then return nil end
	local addDst, addSrc, addSym = dOps[1], dOps[2], dOps[3]
	if not (addDst and addDst.kind == "reg") then return nil end
	if not (addSrc and addSrc.kind == "reg" and addSrc.name == dst.name) then return nil end
	if not (addSym and addSym.kind == "sym" and addSym.reloc == "lo12") then return nil end
	if symBaseName(addSym.text) ~= base then return nil end
	return dataGlobals[base]
end

-- Reject instructions that forge raw addresses to symbols. adrp/adr to a symbol make a
-- global's address as a plain integer (the capability is lost, so every later access
-- would trap at runtime — and any jump table it points at is rejected as data anyway);
-- `ldr xN, sym` reads a literal-pool entry whose data sarcasm does not emit (the label
-- would dangle). `ldr xN, =constant` stays accepted: GNU as materializes the constant
-- pool in OUR output .text.
--
-- THE EXCEPTIONS: (1) an `adrp xA, sym` that is IMMEDIATELY followed by the
-- matching `add xD, xA, :lo12:sym` and whose symbol resolves to a same-file
-- READONLY data object (the driver's collector) is ADMITTED: the shared
-- transform seeds the pair and lowers it exactly like an x86_64 global lea
-- (verbatim pair + a synthesized `adrp/add :lo12:.Lglobalbase_<sym>` defining
-- the capability lower), so every later access through the pair's result runs
-- the ordinary capability check. `adr` keeps rejecting even to a data object:
-- its PC-relative span cannot reach the data-object symbol sarcasm emits for
-- the payload base. (2) an `adrp xA, sym` carrying the `//! global ptr`
-- annotation (validateBody's cgm.validateGlobalPtr shape-checked it) is
-- ADMITTED to a BARE symbol that is not a same-file data object: the transform
-- materializes the EXTERN global's flight pointer through its getter
-- (pizlonated_<sym>) into the adrp's destination web, seeding it as a pointer.
-- A same-file data object keeps the pair machinery (an annotation there is a
-- conflict — the classification walk reports it when a matching add pair
-- exists, and this rejection catches the bare-adrp spelling), and an "+expr"
-- offset form names an address the getter cannot produce.
function M.checkForgedAddress(stmt, dataGlobals, nextStmt)
	local m = string.lower(stmt.mnemonic)
	local ops = stmt.operands
	if m == "adrp" or m == "adr" then
		local op2 = ops[2]
		if op2 and op2.kind == "sym" then
			if m == "adrp" and dataGlobals
				and M.matchAdrpGlobalPair(stmt, nextStmt, dataGlobals) then
				-- same-file data object addressed by the adrp+add:lo12: pair
				return
			end
			if m == "adrp" and stmt.annotation == "global ptr" then
				local base = symBaseName(op2.text)
				if string.find(op2.text or "", "+", 1, true) then
					err.at(stmt, "`global ptr` target '" .. op2.text
						.. "' carries an offset (the getter returns the symbol's"
						.. " exact payload address, so only a bare symbol is"
						.. " materializable): " .. (stmt.raw or m))
				end
				if dataGlobals and dataGlobals[base] then
					err.at(stmt, "`global ptr` target '" .. op2.text .. "' is a"
						.. " same-file data object (it materializes through the"
						.. " adrp/add:lo12: pair machinery; the getter annotation is"
						.. " only for extern globals): " .. (stmt.raw or m))
				end
				return
			end
			if m == "adrp" and stmt.annotation == "funcref" then
				-- The funcref pair's adrp: admitted here (the target's
				-- function-vs-data-vs-label resolution happens in the
				-- transform's classification walk, which has the driver's
				-- function map); the pair's add is rewritten to the
				-- flight-pointer symbol there.
				local base = symBaseName(op2.text)
				if string.find(op2.text or "", "+", 1, true) then
					err.at(stmt, "`funcref` target '" .. op2.text
						.. "' carries an offset (the flight pointer materializes"
						.. " through the function-object symbol, so only a bare"
						.. " function symbol is materializable): " .. (stmt.raw or m))
				end
				if dataGlobals and dataGlobals[base] then
					err.at(stmt, "`funcref` target '" .. op2.text .. "' is a"
						.. " same-file data object, not a function: " .. (stmt.raw or m))
				end
				return
			end
			-- Unannotated page-symbol reference: mirror the x86_64 guidance
			-- wording (an extern global is materializable through its getter
			-- with `//! global ptr`), with a targeted message for the
			-- same-file data object (its materialization is the adrp/add:lo12:
			-- pair machinery, not the getter). `adr` keeps the raw-forge
			-- rejection: its PC-relative span cannot reach the symbols sarcasm
			-- emits, and there is no getter shape for it. An "+expr" symbol
			-- keeps the forge message too: the getter shape admits bare symbols
			-- only, so the guidance would point at an unusable annotation.
			if m == "adrp" and not op2.reloc
				and not string.find(op2.text or "", "+", 1, true) then
				local base = symBaseName(op2.text)
				if dataGlobals and dataGlobals[base] then
					err.at(stmt, "'" .. m .. "' to symbol '" .. op2.text
						.. "' forges a raw address to a same-file data object"
						.. " (same-file data materializes through the matching"
						.. " `add xD, xA, :lo12:" .. base .. "` pair): "
						.. (stmt.raw or m))
				end
				err.at(stmt, "address of '" .. op2.text .. "' cannot be materialized"
					.. " safely (if '" .. op2.text .. "' is a Fil-C global defined in"
					.. " another module, annotate the instruction with `//! global ptr`): "
					.. (stmt.raw or m))
			end
			err.at(stmt, "'" .. m .. "' to symbol '" .. op2.text
				.. "' forges a raw address to a global (globals cannot be made memory-safe"
				.. " automatically): " .. (stmt.raw or m))
		end
	elseif m == "ldr" then
		local op2 = ops[2]
		if op2 and op2.kind == "sym" and string.sub(op2.text, 1, 1) ~= "=" then
			err.at(stmt, "literal-pool load from symbol '" .. op2.text
				.. "' is not supported (literal pool data cannot be made memory-safe"
				.. " automatically): " .. (stmt.raw or m))
		end
	end
end

-- Ptr-annotation shape classification (used by the shared transform's annotation
-- walk; validatePtrAccess above is the validateBody-time rejection with detailed
-- reasons). Returns "load" (`ldr xN, [..]`), "store" (`str xN, [..]`), or "other".
-- arm64 has no single-instruction memory-destination RMW in its accepted set
-- (checkMemInsn rejects them), so "rmw" never occurs here.
function M.ptrAccessKind(stmt)
	local ops = stmt.operands or {}
	if not M.memOperand(stmt) then return "other" end
	local m = string.lower(stmt.mnemonic)
	local r = ops[1]
	if r and r.kind == "reg" and (r.width or 64) == 64 then
		if m == "ldr" then return "load" end
		if m == "str" then return "store" end
	end
	return "other"
end

-- LSE RMWs supported for `;! atomic load store ptr` on a pointer slot, mapped to
-- the plain arm64 ALU op the runtime-CAS-loop lowering re-executes on the loaded
-- intval (the capability rides through unchanged — see transform.luau's
-- emitAtomicLoadStorePtrLse). swp maps to "mov" — the marker the transform keys
-- on to lower swp to filc_xchg_ptr_with_manual_tracking instead: the new value
-- IS the source (regardless of the old), so it must carry the SOURCE's
-- capability, which the same-lower CAS loop cannot express. The min/max forms
-- are NOT in the table and are rejected (no single capability-preserving ALU op
-- expresses them). The st<op> aliases (no old-value destination) share the
-- table with "" and "l" variants.
local ATOMIC_PTR_RMW = {}
for base, alu in pairs({ ldadd = "add", ldset = "orr", ldeor = "eor", ldclr = "bic" }) do
	for _, v in { "", "a", "l", "al" } do ATOMIC_PTR_RMW[base .. v] = alu end
end
for _, v in { "", "a", "l", "al" } do ATOMIC_PTR_RMW["swp" .. v] = "mov" end
for base, alu in pairs({ stadd = "add", stset = "orr", steor = "eor", stclr = "bic" }) do
	for _, v in { "", "l" } do ATOMIC_PTR_RMW[base .. v] = alu end
end

-- The lowering plan for an annotated pointer RMW (nil when unsupported): the ALU
-- op to re-execute on the loaded intval plus the LSE kind (the transform derives
-- the operand roles from it: swp and ld<op> are ops[1]=source, ops[2]=old-value
-- destination; st<op> has no old-value destination).
function M.atomicRmwPlan(mnemonic)
	local alu = ATOMIC_PTR_RMW[mnemonic]
	if not alu then return nil end
	return { alu = alu, kind = isa.LSE_KIND[mnemonic] }
end

-- Shape validation for the atomic/pointer-RMW annotations (`;! atomic load ptr`,
-- `;! atomic store ptr`, `;! atomic ptr`, `;! load store ptr`,
-- `;! atomic load store ptr`) on arm64. Mirrors the x86_64 contracts
-- (x86_64_codegen.ptrAtomicShape) with arm64 instruction shapes:
--   "atomicload"  — ldr/ldur/ldar/ldapr xN, [...] — runtime atomic pointer load
--   "atomicstore" — str/stur/stlr xN, [...] — runtime atomic pointer store
--   "cas"         — `;! atomic ptr` on cas<a|l|al> xA, xB, [xM] (64-bit only) —
--                   pointer compare-exchange through the runtime; NZCV is
--                   recomputed as (expected − old) so a following b.eq/cset
--                   behaves like x86's cmpxchg flags
--   "atomicrmw"   — `;! atomic load store ptr` on a 64-bit LSE RMW (ldadd/ldset/
--                   ldeor/ldclr/swp or the st<op> aliases) — a real atomic RMW:
--                   ldadd/ldset/ldeor/ldclr via the runtime compare-exchange
--                   loop (the instruction is already atomic, so this is the x86
--                   `lock` form's analog); swp via a single
--                   filc_xchg_ptr_with_manual_tracking call (the new value is
--                   the source operand itself, so it carries the SOURCE's
--                   capability — filcc's C11 atomic_exchange lowering)
-- `;! load store ptr` (the NON-atomic single-instruction form) is rejected:
-- arm64 has no non-atomic memory-destination RMW instruction; the ldr+op+str
-- sequence with separate `;! load ptr` / `;! store ptr` annotations covers the
-- same (each access checked; capability preserved through the slot).
function M.ptrAtomicShape(ann, stmt)
	local raw = stmt.raw or stmt.mnemonic or "?"
	local m = string.lower(stmt.mnemonic)
	local ops = stmt.operands or {}
	local mem = M.memOperand(stmt)

	local function valReg(idx, what)
		local r = ops[idx]
		if not r or r.kind ~= "reg" or r.rc ~= "gpr" or r.width ~= 64 then
			err.at(stmt, "`" .. ann .. "` requires a 64-bit GPR " .. what
				.. " (pointer slots are 8 bytes): " .. raw)
		end
		return r
	end
	-- The hardware atomic forms (ldar/ldapr/stlr/cas/LSE) take a bare [base];
	-- the plain ldr/str forms allow a register/immediate index (the runtime
	-- call receives the effective address). Writeback is rejected everywhere:
	-- no atomic form has it.
	local function checkMemShape(allowIndex)
		if not mem then
			err.at(stmt, "`" .. ann .. "` requires a memory operand: " .. raw)
		end
		if mem.writeback then
			err.at(stmt, "`" .. ann .. "` does not support writeback addressing"
				.. " (no atomic form exists; split the address update from the access): " .. raw)
		end
		if not allowIndex and (mem.index or mem.shift) then
			err.at(stmt, "`" .. ann .. "` on '" .. m .. "' requires a plain [base]"
				.. " memory operand (no offset/index exists in its encoding): " .. raw)
		end
		if not mem.base or mem.base.rc ~= "gpr" then
			err.at(stmt, "`" .. ann .. "` requires a GPR base register"
				.. " (sp/x29 frame slots cannot carry a capability): " .. raw)
		end
	end

	if ann == "atomic load ptr" then
		if not ({ ldr = true, ldur = true, ldar = true, ldapr = true })[m] then
			err.at(stmt, "`atomic load ptr` requires a plain 64-bit scalar load"
				.. " (ldr/ldur/ldar/ldapr xN, [...]): " .. raw)
		end
		valReg(1, "destination")
		checkMemShape(m == "ldr" or m == "ldur")
		return "atomicload"
	end
	if ann == "atomic store ptr" then
		if not ({ str = true, stur = true, stlr = true })[m] then
			err.at(stmt, "`atomic store ptr` requires a plain 64-bit scalar store"
				.. " (str/stur/stlr xN, [...]): " .. raw)
		end
		valReg(1, "stored value")
		checkMemShape(m == "str" or m == "stur")
		return "atomicstore"
	end
	if ann == "atomic ptr" then
		local kind = isa.LSE_KIND[m]
		if kind == "casp" then
			err.at(stmt, m .. " cannot operate on pointers (a 16-byte"
				.. " compare-exchange cannot update an invisicap (intval, lower) pair"
				.. " atomically): " .. raw)
		end
		if kind ~= "cas" then
			err.at(stmt, "`atomic ptr` is only supported on cas (pointer"
				.. " compare-exchange): " .. raw)
		end
		if string.sub(m, -1) == "b" or string.sub(m, -1) == "h" then
			err.at(stmt, "`atomic ptr` requires the 64-bit cas form"
				.. " (pointer slots are 8 bytes): " .. raw)
		end
		valReg(1, "compare/expected register")
		valReg(2, "new-value register")
		checkMemShape(false)
		return "cas"
	end
	if ann == "load store ptr" then
		err.at(stmt, "`load store ptr` is not supported on ARM64: arm64 has no"
			.. " non-atomic single-instruction memory read-modify-write; write the"
			.. " load, op and store as separate instructions annotated `load ptr`"
			.. " and `store ptr` (the capability rides through the slot), or use"
			.. " `atomic load store ptr` on an LSE RMW for the atomic form: " .. raw)
	end
	-- `;! atomic load store ptr`: pointer RMW via the runtime compare-exchange loop.
	if not isa.LSE_KIND[m] then
		err.at(stmt, "`atomic load store ptr` requires an LSE atomic"
			.. " read-modify-write instruction (ldadd/ldset/ldeor/ldclr/swp; arm64 has"
			.. " no plain memory-destination ALU RMW): " .. raw)
	end
	if not ATOMIC_PTR_RMW[m] then
		err.at(stmt, "`atomic load store ptr` is not supported on '" .. m
			.. "' (supported pointer RMWs: ldadd/ldset/ldeor/ldclr/swp and the st<op>"
			.. " aliases; cas wants `atomic ptr`): " .. raw)
	end
	if string.sub(m, -1) == "b" or string.sub(m, -1) == "h" then
		err.at(stmt, "`atomic load store ptr` requires the 64-bit (x-register)"
			.. " form (pointer slots are 8 bytes): " .. raw)
	end
	valReg(1, "operand")
	if isa.LSE_KIND[m] ~= "st" then valReg(2, "operand") end
	checkMemShape(false)
	return "atomicrmw"
end

-- ARM condition suffixes for the neutral cmp/test conditions.
local BCOND = { ult = "b.lo", uge = "b.hs", ugt = "b.hi", ule = "b.ls", eq = "b.eq", ne = "b.ne" }

function M.make(ctx)
	local emit, allocTemp, pColored, temps = ctx.emit, ctx.allocTemp, ctx.pColored, ctx.temps
	local pf = ctx.pf
	-- casNewInRegs: filc_strong_cas_ptr_with_manual_tracking's eighth argument
	-- word (new_value) marshals in x6/x7 under AAPCS64 — the whole (myth, slot,
	-- offset, expected, new) call fits in x0..x7, so arm64 needs no stack
	-- marshalling (x86_64 SysV spills new_value to the stack via pushStackPtr).
	local cg = { cc = M.cc, casNewInRegs = true }

	local function rt(t, w) return build.rt(t, w) end

	-- The transform's dynamic-lower cmov lockstep copy (ptrflow widened a web
	-- merged by a conditional select): the lower temps must be merged
	-- CONDITIONALLY with the SAME condition the iv merge consumed. x86 cmov
	-- encodes the condition in the mnemonic (the generic emission re-spells the
	-- node's own mnemonic); the arm64 csel carries it as a 4th OPERAND and reads
	-- BOTH select sources (`csel xD, xN, xM, cond` = cond ? xN : xM), so the
	-- copy re-spells the operand form: the merged source web's lower sits at the
	-- operand position the iv select placed that web at, and the destination's
	-- pre-widening lower (rmwLo — the rmw input's origin) sits at the other
	-- position. The position test is WEB identity: srcWeb is the merged source's
	-- IV web temp (ptrflow's dynCopy carries it alongside its lower temp), and
	-- node.opTemp[ops[2]] is the iv web the select reads at operand 2 — a web
	-- temp, never the lower temp the copy moves (comparing against `src` would
	-- always miss and pin the merged source's lower to operand 3, inverting the
	-- pairing whenever the iv select placed the merged source at operand 2 —
	-- poly1305_blocks_neon's `csel x16,x17,x16,lo`, whose false arm then checked
	-- the input pointer's iv against .Lzeros' bounds).
	function cg.emitDynCmov(dst, src, node, rmwLo, srcWeb)
		local ops = node.stmt and node.stmt.operands or {}
		local cond = ops[4]
		if cond == nil or not (string.lower(node.stmt.mnemonic or "") == "csel") then
			err.at(node.stmt, "internal error: dynamic-lower copy of a non-csel select")
		end
		if srcWeb == nil then
			err.at(node.stmt, "internal error: dynamic-lower csel copy without a"
				.. " merged-source web identity")
		end
		local s1Lo, s2Lo
		if node.opTemp and node.opTemp[ops[2]] == srcWeb then
			-- the iv select placed the merged source at operand 2
			s1Lo, s2Lo = src, rmwLo
		else
			s1Lo, s2Lo = rmwLo, src
		end
		emit(build.insn("csel", { rt(dst), rt(s1Lo), rt(s2Lo), cond },
			{ defs = { dst }, uses = { s1Lo, s2Lo } }))
	end

	local function br(cc_, lbl) emit(build.insn(cc_, { build.sym(lbl) }, { control = "condbranch", targets = {lbl} })) end

	function cg.move(dst, src, coalesce)
		emit(build.insn("mov", { rt(dst), rt(src) },
			{ defs = {dst}, uses = {src}, move = coalesce and { dst = dst, src = src } or nil }))
	end
	function cg.moveImm(dst, v) emit(build.insn("mov", { rt(dst), build.imm(v) }, { defs = {dst} })) end
	function cg.moveZero(dst) emit(build.insn("mov", { rt(dst), build.xzr() }, { defs = {dst} })) end
	function cg.movBig(dst, hex)
		-- movz/movk chain. Rarely needed: ARM expresses the masks the transform uses as
		-- bitmask immediates directly (see testMaskBranch/maskLow48), so this is a fallback.
		local v = tonumber(hex) or 0
		emit(build.insn("mov", { rt(dst), build.imm(v % 65536) }, { defs = {dst} }))
		for s = 16, 48, 16 do
			local part = math.floor(v / 2 ^ s) % 65536
			if part ~= 0 then
				emit(build.insn("movk", { rt(dst), build.withShift(build.imm(part), "lsl", s) },
					{ defs = {dst}, uses = {dst} }))
			end
		end
	end

	-- loads/stores: ldur/stur for negative (unscaled) offsets, ldr/str otherwise; ldrb for byte.
	-- The nil guards are defense-in-depth: a `;! load ptr`/`;! store ptr` annotation on an
	-- instruction without a usable 64-bit GPR value operand (e.g. a NEON register) funnels
	-- nil here; reject cleanly instead of rendering a nil register.
	local function checkValTemp(t, what)
		if t == nil then
			err.plain(what .. " has no usable 64-bit GPR value register "
				.. "(a pointer load/store annotation requires a plain GPR load/store)")
		end
	end
	function cg.load(dst, base, off, size)
		checkValTemp(dst, "annotated pointer load")
		checkValTemp(base, "annotated pointer load")
		local m = (size == 1) and "ldrb" or ((off < 0) and "ldur" or "ldr")
		local w = (size == 8) and 64 or 32
		emit(build.insn(m, { rt(dst, w), build.mem(rt(base), off ~= 0 and off or nil) }, { defs = {dst}, uses = {base} }))
	end
	function cg.loadIndexed(dst, base, idx, scale, size)
		checkValTemp(dst, "annotated pointer load")
		checkValTemp(base, "annotated pointer load")
		checkValTemp(idx, "annotated pointer load")
		local m = (size == 1) and "ldrb" or "ldr"
		local w = (size == 8) and 64 or 32
		local idxOp = rt(idx)
		if scale and scale > 1 then build.withShift(idxOp, "lsl", math.floor(math.log(scale) / math.log(2))) end
		emit(build.insn(m, { rt(dst, w), build.mem(rt(base), idxOp) }, { defs = {dst}, uses = {base, idx} }))
	end
	function cg.store(src, base, off)
		checkValTemp(src, "annotated pointer store")
		checkValTemp(base, "annotated pointer store")
		local m = (off < 0) and "stur" or "str"
		emit(build.insn(m, { rt(src), build.mem(rt(base), off ~= 0 and off or nil) }, { uses = {src, base} }))
	end
	function cg.storeIndexed(src, base, idx, scale)
		checkValTemp(src, "annotated pointer store")
		checkValTemp(base, "annotated pointer store")
		checkValTemp(idx, "annotated pointer store")
		local idxOp = rt(idx)
		if scale and scale > 1 then build.withShift(idxOp, "lsl", math.floor(math.log(scale) / math.log(2))) end
		emit(build.insn("str", { rt(src), build.mem(rt(base), idxOp) }, { uses = {src, base, idx} }))
	end

	-- INCOMING stack-argument load (entry side of the >6-word fast CC): dense GPR
	-- argument word (argRegCount + wordIdx) arrives at [entry_sp + 8*wordIdx] —
	-- arm64's `bl` pushes NO return-address word (it rides x30) and there is no
	-- dynamic frame alignment, so the incoming dense words sit directly above the
	-- entry sp, densely packed in declaration word order. The load renders AFTER
	-- the prologue (`sub sp, sp, #layout.total`; the callee-saved pairs are saved
	-- INSIDE the frame), when sp sits at the body frame base, so its displacement
	-- is layout.total + 8*wordIdx from the FINAL frame layout: the node carries
	-- inArgWord and arm64_render.renderInsn computes the real displacement at
	-- render time (emit.luau passes it rc).
	function cg.loadInArg(dst, wordIdx)
		local n = build.insn("ldr", { rt(dst), build.mem(build.sp(), 0) },
			{ defs = {dst} })
		n.inArgWord = wordIdx
		emit(n)
	end

	-- A plain [sp, #off] frame-slot load with no modeled base temp (the GC root
	-- slots live at FIXED frame offsets — 16 + 8*index, an ABI constant — so the
	-- displacement needs no layout fixup). Used by the callsite marshalling to
	-- re-read a pointer argument's capability lower from its root slot instead of
	-- keeping the lower web live up to the call.
	function cg.loadFrameSlot(dst, off)
		emit(build.insn("ldr", { rt(dst), build.mem(build.sp(), off) },
			{ defs = {dst} }))
	end

	-- OUTGOING stack-argument window (callsite side of the >6-word fast CC):
	-- dense argument words beyond argRegCount must sit at [sp + 8*j] AT the call,
	-- densely packed in declaration word order (pizlonated clang's exact
	-- placement; the callee reads them at its entry_sp + 8*w — `bl` pushes no
	-- return-address word). sp is dropped over the outgoing area BEFORE the
	-- marshalling stores and restored right after the call (before the
	-- exception-flag test, whose flag rides the w0 result register, which
	-- add/sub do not touch). The marshalling stores (and any spill reloads/stores
	-- regalloc inserts for their sources) then execute INSIDE the adjusted
	-- window: rewriteSpills stamps every spill node it creates there with the
	-- window's shift (node.spillShift), which arm64_render.renderInsn adds back
	-- so the spill still addresses the same frame slot. Only the call itself
	-- (whose def/use temps are all precolored, never spill-rewritten) and the two
	-- adjustments carry no shifted temps. N is a multiple of 16 so sp stays
	-- 16-byte aligned at the call (the arm64 sp-alignment invariant).
	function cg.beginStackArgs(N)
		if N <= 0 or N % 16 ~= 0 then
			err.plain("internal error: stack-arg window size " .. tostring(N)
				.. " is not a positive multiple of 16")
		end
		-- `sub/add sp, sp, #imm` encodes imm12 unscaled: at most 4095, or a
		-- 4096-multiple via the shifted form. Call windows are tiny (8 bytes per
		-- argument word); reject anything larger instead of misencoding it.
		local imm, shift = N, 0
		if imm > 4095 then
			if N % 4096 ~= 0 or (N / 4096) > 4095 then
				err.plain("stack-argument window of " .. tostring(N)
					.. " bytes does not fit the add/sub immediate encodings")
			end
			imm, shift = N / 4096, 12
		end
		local immOp = shift == 0 and build.imm(imm) or build.withShift(build.imm(imm), "lsl", shift)
		local n = build.insn("sub", { build.rp(-2), build.rp(-2), immOp }, {})
		n.shiftBegin = N
		emit(n)
	end
	function cg.endStackArgs(N)
		local imm, shift = N, 0
		if imm > 4095 then
			imm, shift = N / 4096, 12   -- beginStackArgs validated the encoding
		end
		local immOp = shift == 0 and build.imm(imm) or build.withShift(build.imm(imm), "lsl", shift)
		local n = build.insn("add", { build.rp(-2), build.rp(-2), immOp }, {})
		n.shiftEnd = true
		emit(n)
	end
	-- Store one outgoing argument word at [sp, #off] inside the window.
	function cg.storeStackArg(src, off)
		emit(build.insn("str", { rt(src), build.mem(build.sp(), off) },
			{ uses = {src} }))
	end
	-- Store a zero outgoing argument word (a pointer argument whose web carries no
	-- capability marshals a null lower, exactly like emitCapMove's moveZero).
	function cg.storeStackArgZero(off)
		emit(build.insn("str", { build.xzr(), build.mem(build.sp(), off) }, {}))
	end
	-- dst = base + off + idx*scale  (add/sub; base/idx are temps, may be nil)
	function cg.effAddr(dst, base, off, idx, scale)
		if idx then
			local idxOp = rt(idx)
			if scale and scale > 1 then build.withShift(idxOp, "lsl", math.floor(math.log(scale) / math.log(2))) end
			emit(build.insn("add", { rt(dst), rt(base), idxOp }, { defs = {dst}, uses = {base, idx} }))
		elseif off and off ~= 0 then
			cg.addSubImmWidened(off > 0 and "add" or "sub", dst, base, math.abs(off),
				{ defs = {dst}, uses = {base} })
		else
			cg.move(dst, base)
		end
	end
	-- dst = src ± imm for an arbitrary signed immediate: `add/sub xD, xS, #imm`
	-- takes imm12 (0..4095, optionally `lsl #12`), which the assembler folds
	-- further — the negative spellings assemble as the flipped op (`add x0, x1,
	-- #-8` encodes `sub x0, x1, #8`) and 4096-multiples as the shifted form
	-- (`add x0, x1, #4096` encodes `add x0, x1, #1, lsl #12`) — but it cannot
	-- split anything past that. The bounds-check address for a far memory operand
	-- needs the split: `ldr q0, [x1, #4112]` (issue #389; wolfSSL's ML-DSA NEON
	-- matrix-vector multiply hits 508 such loads) is a valid scaled q access
	-- (offsets go to 4095*16 = 65520), yet the check address `add x0, x4, #4112`
	-- fits neither imm12 form, so the rewritten file failed to assemble. Split
	-- the same way the frame prologue (arm64_render's emitAddSub) and
	-- cmpImmBranchWidened split their own immediates — the shifted-high op into
	-- dst, then the low op on top:
	--   effOp dst, src, #(m >> 12), lsl #12
	--   effOp dst, dst, #(m & 4095)
	-- where m = |imm| and effOp is add/sub per the direction src ± m (a `sub`
	-- with a negative immediate, for instance, adds). In the split regime both
	-- addends are non-zero and individually encodable, so two ops always suffice
	-- for m <= 4095*4096 + 4095; the farthest offset a valid arm64 memory operand
	-- can express is the 65520 scaled-q ceiling, deep inside that. Anything
	-- beyond fails closed (no add/sub immediate sequence can express it — and an
	-- instruction whose check address cannot be materialized could not have
	-- encoded the offset itself). Everything the assembler already accepts emits
	-- VERBATIM as the single `op dst, src, #imm` the caller would have emitted
	-- before this helper existed, so output is byte-identical for every offset
	-- that used to assemble.
	function cg.addSubImmWidened(op, dst, src, imm, opts, stmt)
		imm = math.floor(tonumber(imm)
			or err.plain("internal error: bad add/sub immediate " .. tostring(imm)))
		local m = math.abs(imm)
		if m <= 4095 or (m % 4096 == 0 and math.floor(m / 4096) <= 4095) then
			emit(build.insn(op, { rt(dst), rt(src), build.imm(imm) }, opts))
		elseif m <= 4095 * 4096 + 4095 then
			local effOp = ((op == "add") == (imm >= 0)) and "add" or "sub"
			emit(build.insn(effOp, { rt(dst), rt(src),
				build.withShift(build.imm(math.floor(m / 4096)), "lsl", 12) }, opts))
			emit(build.insn(effOp, { rt(dst), rt(dst), build.imm(m % 4096) },
				{ defs = opts.defs, uses = { dst } }))
		elseif stmt then
			err.at(stmt, "memory operand offset " .. tostring(imm)
				.. " is too far for any add/sub immediate sequence: " .. (stmt.raw or "?"))
		else
			err.plain("internal error: add/sub immediate " .. tostring(imm)
				.. " does not fit the add/sub immediate encodings")
		end
	end
	function cg.addImm(dst, src, imm)
		cg.addSubImmWidened("add", dst, src, imm, { defs = {dst}, uses = {src} })
	end
	-- RDVL X8, #mult (SVE): the runtime SVE vector length in bytes, times mult,
	-- into the dedicated scratch register x8 (never a web home, so the raw word's
	-- fixed Rd=8 always matches where regalloc keeps the value). Encoding
	-- 0x04bf5000 | mult<<5 | 8; emitted as a raw .inst word so no assembler
	-- feature gate applies. The SVE load/store access checks use it for their
	-- runtime (VL-scaled) footprint — see transform.luau's SVE access path.
	-- Returns the precolored x8 temp.
	function cg.rdvl(mult)
		local t = pColored(isa.SCRATCH_NUM)
		local word = 0x04bf5000 + mult * 32 + isa.SCRATCH_NUM
		emit(build.insn(".inst", {},
			{ dotInst = word, raw = ".inst\t0x" .. string.format("%08x", word),
				defs = { t } }))
		return t
	end
	function cg.subImm(dst, src, imm)
		cg.addSubImmWidened("sub", dst, src, imm, { defs = {dst}, uses = {src} })
	end
	function cg.subReg(dst, a, b) emit(build.insn("sub", { rt(dst), rt(a), rt(b) }, { defs = {dst}, uses = {a, b} })) end
	function cg.addReg(dst, a, b) emit(build.insn("add", { rt(dst), rt(a), rt(b) }, { defs = {dst}, uses = {a, b} })) end
	function cg.andReg(dst, a, b) emit(build.insn("and", { rt(dst), rt(a), rt(b) }, { defs = {dst}, uses = {a, b} })) end
	function cg.andImmInPlace(dst, mask)
		local m = (mask == -2) and "0xfffffffffffffffe" or mask
		emit(build.insn("and", { rt(dst), rt(dst), build.imm(m) }, { defs = {dst}, uses = {dst} }))
	end
	function cg.maskLow48(dst) emit(build.insn("and", { rt(dst), rt(dst), build.imm("0xffffffffffff") }, { defs = {dst}, uses = {dst} })) end

	-- Save/restore NZCV around an instrumented sequence when the program's flags are
	-- live across the insertion point (see transform.luau's flag liveness scan). The
	-- temp is an ordinary virtual register; regalloc owns it (mrs/msr are cheap and it
	-- may spill freely — sp is stable inside the FIP body).
	function cg.saveFlags()
		local t = allocTemp({ role = "flags" })
		emit(build.insn("mrs", { rt(t), build.sym("nzcv") }, { defs = {t} }))
		return t
	end
	function cg.restoreFlags(t)
		emit(build.insn("msr", { build.sym("nzcv"), rt(t) }, { uses = {t} }))
	end

	function cg.branchZero(reg, lbl) emit(build.insn("cbz", { rt(reg), build.sym(lbl) }, { control = "condbranch", targets = {lbl}, uses = {reg} })) end
	function cg.branchNonZero(reg, lbl) emit(build.insn("cbnz", { rt(reg), build.sym(lbl) }, { control = "condbranch", targets = {lbl}, uses = {reg} })) end
	function cg.cmpBranch(a, b, cond, lbl)
		emit(build.insn("cmp", { rt(a), rt(b) }, { uses = {a, b} })); br(BCOND[cond], lbl)
	end
	function cg.cmpImmBranch(a, imm, cond, lbl)
		emit(build.insn("cmp", { rt(a), build.imm(imm) }, { uses = {a} })); br(BCOND[cond], lbl)
	end
	-- Compare against an arbitrary 64-bit immediate and branch. ARM's `cmp` immediate
	-- is only 12 bits (optionally shifted), so a wider immediate must be widened —
	-- mirroring arm64_glue.callsiteThunk's signature compare:
	--   imm <= 4095              plain `cmp xN, #imm; b.cond`
	--   imm <= 65535             `mov wT, #imm` into a scratch, then cmp-register
	--   high bits fit 12         `sub T, a, #(imm>>12), lsl #12` into a FRESH temp (the
	--                            compared register may be live — e.g. the ret-size
	--                            check reads cc.retIv), then `cmp T, #(imm&4095)`
	--   imm < 2^32               `mov wT, #imm16` + `movk wT, #imm>>16, lsl 16` into a
	--                            scratch, then cmp-register
	--   otherwise                movBig materializes the full constant into a scratch
	--                            (16-bit movz/movk chunks into an x register, so the
	--                            lsl 32/48 chunks encode), then cmp-register
	-- (The sub/cmp pair compares a - (imm & ~4095) against imm & 4095, which decides
	-- the relation exactly; it only engages below 2^24, where both 12-bit halves fit.
	-- Signature numbers with 8 FP arguments reach past 2^32 — e.g. 8552919316 for
	-- double(double x8) — which is what the movBig form is for. Every temp here is
	-- freshly allocated, so the compared register — possibly live, e.g. the ret-size
	-- check's cc.retIv — is never clobbered.)
	function cg.cmpImmBranchWidened(a, imm, cond, lbl)
		imm = math.floor(tonumber(imm)
			or err.plain("internal error: bad compare immediate " .. tostring(imm)))
		if imm <= 4095 then
			cg.cmpImmBranch(a, imm, cond, lbl)
		elseif imm <= 65535 then
			local t = allocTemp({ role = "scratch" })
			emit(build.insn("mov", { rt(t, 32), build.imm(imm) }, { defs = { t } }))
			cg.cmpBranch(a, t, cond, lbl)
		elseif math.floor(imm / 4096) <= 4095 then
			local t = allocTemp({ role = "scratch" })
			emit(build.insn("sub", { rt(t), rt(a), build.withShift(build.imm(math.floor(imm / 4096)), "lsl", 12) },
				{ defs = { t }, uses = { a } }))
			cg.cmpImmBranch(t, imm % 4096, cond, lbl)
		elseif imm < 4294967296 then
			local t = allocTemp({ role = "scratch" })
			emit(build.insn("mov", { rt(t, 32), build.imm(imm % 65536) }, { defs = { t } }))
			emit(build.insn("movk", { rt(t, 32), build.withShift(build.imm(math.floor(imm / 65536)), "lsl", 16) },
				{ defs = { t }, uses = { t } }))
			cg.cmpBranch(a, t, cond, lbl)
		else
			local t = allocTemp({ role = "scratch" })
			cg.movBig(t, imm)
			cg.cmpBranch(a, t, cond, lbl)
		end
	end
	-- dst = src & mask, where mask is a 64-bit constant (hex string or number):
	-- materialize the mask with movz/movk (ARM bitmask immediates cannot express every
	-- constant, e.g. the FUNCTION-type mask 0x780000000000000 is fine but the general
	-- case is not) and use the three-operand and. x86_64 uses its two-operand and —
	-- the shared indirect-call sequence's FUNCTION-type test.
	function cg.andConst(dst, src, mask)
		cg.movBig(dst, mask)
		emit(build.insn("and", { rt(dst), rt(dst), rt(src) },
			{ defs = { dst }, uses = { dst, src } }))
	end
	function cg.testMaskBranch(reg, mask, cond, lbl, width)
		emit(build.insn("tst", { rt(reg, width), build.imm(mask) }, { uses = {reg} })); br(cond == "eq" and "b.eq" or "b.ne", lbl)
	end
	function cg.jump(lbl) emit(build.insn("b", { build.sym(lbl) }, { control = "branch", targets = {lbl}, fallsThrough = false })) end
	function cg.label(name) emit(build.label(name)) end

	function cg.call(sym, uses, clobbers, indirect)
		if indirect then
			local n = build.insn("blr", { rt(sym) }, { control = "call", uses = uses, defs = clobbers })
			emit(n)
			return n
		else
			local n = build.insn("bl", { build.sym(sym) }, { control = "call", uses = uses, defs = clobbers })
			emit(n)
			return n
		end
	end
	function cg.callerSavedClobbers()
		local clob = {}
		for _, rn in isa.CALLER_SAVED_NUMS do table.insert(clob, pColored(rn)) end
		return clob
	end

	-- The fast-path indirect call: call the entrypoint loaded into targetTemp.
	-- `uses` carries every register live at the call (myth, the callee's function-
	-- object lower, the target temp and the marshalled argument registers);
	-- `clobbers` are the caller-saved registers the callee may destroy. The target
	-- temp is an ordinary virtual temp, so regalloc colors it around the clobbers
	-- (it is read AT the blr; never assume the reserved x8 scratch). Returns the
	-- emitted node (the transform tags it with the FP-arg vector uses when the
	-- callsite signature has float/double arguments — see fpVecUses in
	-- expandFpSaves).
	function cg.emitIndirectCallInsn(targetTemp, uses, clobbers)
		local n = build.insn("blr", { rt(targetTemp) },
			{ control = "call", uses = uses, defs = clobbers })
		emit(n)
		return n
	end

	-- The generic (buffer-CC) indirect call: call the callee's generic entrypoint at
	-- [lower+8]. ARM has no memory-indirect call, so load it into a fresh temp and
	-- blr it (x86_64 uses `call *8(%lower)` — see x86_64_codegen).
	function cg.emitGenericIndirectCall(fpLoTemp, uses, clobbers)
		local entryT = allocTemp({ role = "scratch" })
		cg.load(entryT, fpLoTemp, 8, 8)
		local allUses = {}
		for _, t in uses do table.insert(allUses, t) end
		table.insert(allUses, entryT)
		local n = build.insn("blr", { rt(entryT) },
			{ control = "call", uses = allUses, defs = clobbers })
		emit(n)
		return n
	end

	-- FP argument/return marshalling atoms (arm64 fast CC: FP args in v0..v7 in
	-- declaration order among FP args; FP return in v0). These synthesize str/ldr
	-- with a NAMED NEON register operand (regalloc never models vector registers —
	-- the same shape expandFpSaves' save/restore movs use) plus a colored GPR base
	-- temp for the address. The nodes carry a `vecStmt` pseudo-statement so
	-- expandFpSaves' width-liveness sees the vector register effect (a store USES
	-- the FP argument value — it must stay live across any injected call between
	-- the argument's definition and the call; a load DEFINES the FP return value).
	local function neonOperand(name, widthBytes)
		return { kind = "reg", rc = "neon", num = tonumber(string.sub(name, 2)),
			width = widthBytes * 8, name = name }
	end

	-- Register name of FP argument #ordinal (0-based) of the given class:
	-- "d0".."d7" for double, "s0".."s7" for float (the low 32 bits of the v reg).
	function cg.fpArgRegName(class, ordinal)
		local w = sig.fpWidthBytes(class)
			or err.plain("internal error: fpArgRegName on a non-FP class " .. tostring(class))
		return (w == 4 and "s" or "d") .. tostring(ordinal)
	end

	-- Store FP argument #ordinal (class = float/double) into the CC buffer word at
	-- [mythT, #offset] (a float writes the low 4 bytes of the 8-byte slot, exactly
	-- like filcc's generic marshalling).
	function cg.storeFpArg(class, ordinal, mythTemp, offset)
		local w = sig.fpWidthBytes(class)
		local op = neonOperand(cg.fpArgRegName(class, ordinal), w)
		local n = build.insn("str", { op, build.mem(rt(mythTemp), offset) },
			{ uses = { mythTemp } })
		n.vecStmt = { mnemonic = "str", operands = n.operands }
		emit(n)
		return n
	end

	-- Load the FP return value (class = float/double) from the CC buffer word at
	-- [mythT, #offset] into v0 (s0/d0).
	function cg.loadFpRet(class, mythTemp, offset)
		local w = sig.fpWidthBytes(class)
		local op = neonOperand(cg.fpArgRegName(class, 0), w)
		local n = build.insn("ldr", { op, build.mem(rt(mythTemp), offset) },
			{ uses = { mythTemp } })
		n.vecStmt = { mnemonic = "ldr", operands = n.operands }
		emit(n)
		return n
	end

	-- Fail stubs for the shared indirect-call sequence (appended at function end).
	-- filc_check_function_call_fail takes the flight pointer (x0 = intval, x1 =
	-- lower); filc_cc_rets_check_failure takes (x0 = actual size, w1 = expected size,
	-- x2 = 0) — the same argument marshalling filcc's own thunks use. Both are
	-- noreturn plain `bl`s (no PLT reloc on ARM).
	--
	-- NB: on arm64 the ret-size register (cc.retIv = x1) is ALSO the second runtime
	-- argument register, so the rets stub must copy the ACTUAL size out of x1 BEFORE
	-- materializing the expected size into w1 (x86_64's actual-size register rdx is
	-- rtArg(3), disjoint from its rsi = rtArg(2), so it can move in either order).
	function cg.emitIndcallFailStub(list, lbl, ivTemp, loTemp)
		local a1, a2 = M.cc.rtArg(1), M.cc.rtArg(2)
		table.insert(list, build.label(lbl))
		table.insert(list, build.insn("mov", { build.rp(a1), rt(ivTemp) },
			{ defs = { pColored(a1) }, uses = { ivTemp } }))
		table.insert(list, build.insn("mov", { build.rp(a2), rt(loTemp) },
			{ defs = { pColored(a2) }, uses = { loTemp } }))
		-- appended to the list (the stubs flush at function end), never emitted here
		table.insert(list, build.insn("bl", { build.sym("filc_check_function_call_fail") },
			{ control = "call", noreturnCall = true, uses = { pColored(a1), pColored(a2) } }))
	end
	function cg.emitRetsFailStub(list, lbl, actualTemp, expectedBytes)
		local a1, a2, a3 = M.cc.rtArg(1), M.cc.rtArg(2), M.cc.rtArg(3)
		table.insert(list, build.label(lbl))
		table.insert(list, build.insn("mov", { build.rp(a1), rt(actualTemp) },
			{ defs = { pColored(a1) }, uses = { actualTemp } }))
		table.insert(list, build.insn("mov", { build.rp(a2, 32), build.imm(expectedBytes) },
			{ defs = { pColored(a2) } }))
		table.insert(list, build.insn("mov", { build.rp(a3, 32), build.imm(0) },
			{ defs = { pColored(a3) } }))
		table.insert(list, build.insn("bl", { build.sym("filc_cc_rets_check_failure") },
			{ control = "call", noreturnCall = true, uses = { pColored(a1), pColored(a2), pColored(a3) } }))
	end
	function cg.leaGlobal(destPhys, sym)
		emit(build.insn("adrp", { build.rp(destPhys), build.sym(sym) }, { defs = { pColored(destPhys) } }))
		emit(build.insn("add", { build.rp(destPhys), build.rp(destPhys), build.sym(sym, "lo12") },
			{ defs = { pColored(destPhys) }, uses = { pColored(destPhys) } }))
	end

	-- adrp+add :lo12: formation of a symbol address into a virtual temp (the
	-- arm64 counterpart of x86's leaRipSym; used for data-object payload-base
	-- lowers — the synthesized capability lower of a same-file adrp/add:lo12:
	-- pair).
	function cg.leaAdrpLo12(dstTemp, sym)
		emit(build.insn("adrp", { rt(dstTemp), build.sym(sym) }, { defs = { dstTemp } }))
		emit(build.insn("add", { rt(dstTemp), rt(dstTemp), build.sym(sym, "lo12") },
			{ defs = { dstTemp }, uses = { dstTemp } }))
	end

	-- The transform's localcall continuation-address materialization hook
	-- (transform.luau): a same-file label's address into a virtual temp. On
	-- arm64 that is the adrp+add :lo12: pair (the label's page + page offset;
	-- the continuations and clone entries are same-file labels, so the ±4GB
	-- adrp range and the :lo12: add cover them).
	function cg.leaSymAddr(dstTemp, sym)
		cg.leaAdrpLo12(dstTemp, sym)
	end

	function cg.computeAddr(node, mem)
		if mem == nil then
			err.at(node.stmt, "instruction has no memory operand to make memory-safe: "
				.. (node.stmt and node.stmt.raw or "?"))
		end
		local baseTemp = node.opTemp[mem.base]
		if baseTemp == nil then
			-- The base register carries no value we can check (sp/x29/xzr or an
			-- unmodeled register): there is no capability to bounds-check against.
			err.at(node.stmt, "memory operand base '"
				.. ((mem.base and mem.base.name) or "?")
				.. "' has no usable value (cannot prove safety): "
				.. (node.stmt and node.stmt.raw or "?"))
		end
		local indexTemp = (mem.index and mem.index.kind == "reg") and node.opTemp[mem.index] or nil
		if mem.index and mem.index.kind == "reg" and indexTemp == nil then
			err.at(node.stmt, "memory operand index '"
				.. (mem.index.name or "?")
				.. "' has no usable value (cannot prove safety): "
				.. (node.stmt and node.stmt.raw or "?"))
		end
		if mem.index and mem.index.kind ~= "imm" and mem.index.kind ~= "reg" then
			-- e.g. a symbolic :lo12: offset folded into the brackets: the checked
			-- address would not match the accessed address.
			err.at(node.stmt, "memory operand with a symbolic index cannot be made memory-safe: "
				.. (node.stmt and node.stmt.raw or "?"))
		end
		local capLo
		-- `//! use capability xN` (stashed on the node by the transform;
		-- `//! new capability xN` is a deprecated alias): the access is
		-- guarded by the NAMED register's capability, not the base-first
		-- default (validated: the named web carries a capability).
		local capSel = node.useCapTemp or node.newCapTemp
		if capSel and pf.lowerTemp[capSel] then
			capLo = pf.lowerTemp[capSel]
		elseif baseTemp and pf.isPtr[baseTemp] then capLo = pf.lowerTemp[baseTemp]
		elseif indexTemp and pf.isPtr[indexTemp] then capLo = pf.lowerTemp[indexTemp] end
		local effTemp = baseTemp
		if mem.writeback == "post" then
			effTemp = baseTemp
		elseif mem.index and mem.index.kind == "imm" then
			local off = mem.index.value or tonumber(mem.index.text) or 0
			if off ~= 0 then
				effTemp = allocTemp({ role = "eff" })
				-- The bounds-check address must mirror the memory operand's offset,
				-- which the scaled load/store forms scale far past imm12 (q: up to
				-- 65520) — addSubImmWidened splits the materialization so the
				-- rewritten file assembles (issue #389).
				cg.addSubImmWidened(off > 0 and "add" or "sub", effTemp, baseTemp, math.abs(off),
					{ defs = {effTemp}, uses = {baseTemp} }, node.stmt)
			end
		elseif indexTemp then
			effTemp = allocTemp({ role = "eff" })
			local idxOp = rt(indexTemp)
			if mem.shift then build.withShift(idxOp, mem.shift.op, mem.shift.amount) end
			emit(build.insn("add", { rt(effTemp), rt(baseTemp), idxOp }, { defs = {effTemp}, uses = {baseTemp, indexTemp} }))
		end
		return effTemp, capLo
	end

	function cg.markingStateNonzeroBranch(lbl)
		local msp = allocTemp({ role = "scratch" })
		emit(build.insn("adrp", { rt(msp), build.sym("filc_current_marking_state", "got") }, { defs = {msp} }))
		emit(build.insn("ldr", { rt(msp), build.mem(rt(msp), build.sym("filc_current_marking_state", "got_lo12")) }, { defs = {msp}, uses = {msp} }))
		local msv = allocTemp({ role = "scratch" })
		emit(build.insn("ldr", { rt(msv, 32), build.mem(rt(msp), 0) }, { defs = {msv}, uses = {msp} }))
		emit(build.insn("cbnz", { rt(msv, 32), build.sym(lbl) }, { control = "condbranch", targets = {lbl}, uses = {msv} }))
	end
	function cg.exceptionBranch(lbl)
		emit(build.insn("tbnz", { build.rp(M.cc.retFlag, 32), build.imm(0), build.sym(lbl) },
			{ control = "condbranch", targets = {lbl}, uses = { pColored(M.cc.retFlag) } }))
	end
	function cg.clearRetFlag()
		emit(build.insn("mov", { build.rp(M.cc.retFlag, 32), build.wzr() }, { defs = { pColored(M.cc.retFlag) } }))
	end

	function cg.failStub(list, lbl, ivTemp, loTemp, acoSym)
		local a1, a2, a3 = M.cc.rtArg(1), M.cc.rtArg(2), M.cc.rtArg(3)
		table.insert(list, build.label(lbl))
		table.insert(list, build.insn("mov", { build.rp(a1), rt(ivTemp) }, { defs = { pColored(a1) }, uses = {ivTemp} }))
		if loTemp then
			table.insert(list, build.insn("mov", { build.rp(a2), rt(loTemp) }, { defs = { pColored(a2) }, uses = {loTemp} }))
		else
			table.insert(list, build.insn("mov", { build.rp(a2), build.xzr() }, { defs = { pColored(a2) } }))
		end
		table.insert(list, build.insn("adrp", { build.rp(a3), build.sym(acoSym) }, { defs = { pColored(a3) } }))
		table.insert(list, build.insn("add", { build.rp(a3), build.rp(a3), build.sym(acoSym, "lo12") }, { defs = { pColored(a3) }, uses = { pColored(a3) } }))
		table.insert(list, build.insn("bl", { build.sym("filc_optimized_access_check_fail") },
			{ control = "call", noreturnCall = true, uses = { pColored(a1), pColored(a2), pColored(a3) } }))
	end

	-- Redirect an sp-relative address computation landing inside a fixed alloca region to the
	-- allocation pointer (gcc -O0 re-derives the buffer address per use). Returns true if it
	-- replaced the node; a direct stack-relative *access* into a region is rejected.
	-- All matching happens in ONE sp-relative coordinate space: an x29 (frame-pointer)
	-- base is normalized through the statement's fp ANCHOR coordinate — the frame
	-- coordinate of the byte x29 names, derived from the body's own establishment
	-- (arm64_frame.fpAnchorCoordOf; see arm64_frame.analyzeFrame) — exactly like
	-- x86_64's rbp normalization (stackOff in x86_64_codegen.regionRedirect). The
	-- anchor equals fpOffset + imm exactly when the establishment ran at the
	-- deepest sp (the gcc/`add x29, sp, #imm` idioms — every shape this
	-- normalization ever saw), and is nil when it is not provably numeric at this
	-- statement (unreachable, synthesized-only, or poisoned by diverging
	-- establishments): the redirect then stays sp-direct rather than guessing at
	-- the fpOffset assumption.
	local framePolicy = require("./arm64_frame")
	local fctx = ctx.frameCtx
	local function stackOff(st, baseName, imm)
		if baseName == "sp" then return imm end
		if baseName == "x29" and fctx and fctx.usesFp then
			local a = framePolicy.fpAnchorCoordOf(st)
			if a then return a + imm end
			return nil
		end
		return nil  -- not a stack base (e.g. x29 used as an ordinary GPR)
	end
	function cg.regionRedirect(node, regionOf)
		local m = string.lower(node.stmt.mnemonic)
		local ops = node.stmt.operands
		if m == "add" and ops[3] and ops[3].kind == "imm"
			and ops[1] and ops[1].name ~= "sp" then
			local off = ops[2] and stackOff(node.stmt, ops[2].name, ops[3].value or tonumber(ops[3].text))
			local r = off and regionOf(off)
			if r then
				local rd = node.defTemps[1]
				cg.addImm(rd, r.ptrTemp, off - r.base)
				pf.isPtr[rd] = true; pf.lowerTemp[rd] = r.loTemp
				return true
			end
		end
		if m == "mov" and ops[2] and ops[2].name == "sp" and ops[1] and ops[1].name ~= "sp" then
			local r = regionOf(0)
			if r then
				local rd = node.defTemps[1]
				-- sp+0 redirected into the region: buffer + (0 - base), NOT buffer + 0
				-- (the old cg.move form was correct only for a region based at sp+0).
				cg.addImm(rd, r.ptrTemp, -r.base)
				pf.isPtr[rd] = true; pf.lowerTemp[rd] = r.loTemp
				return true
			end
		end
		local mem = M.memOperand(node.stmt)
		if mem and mem.base and not mem.writeback
			and (mem.index == nil or mem.index.kind == "imm") then
			local off = stackOff(mem.base.name,
				(mem.index and mem.index.kind == "imm")
					and (mem.index.value or tonumber(mem.index.text) or 0) or 0)
			if off and regionOf(off) then
				err.at(node.stmt, "direct stack-relative memory access into an alloca region is not supported: " .. node.stmt.raw)
			end
		end
		return false
	end

	-- FP/SIMD save/restore around sarcasm-injected RETURNING runtime calls (the
	-- pollcheck slow path, filc_allocate, the ptr-store aux-ensure/barrier slow
	-- paths). The source program never saw these calls, so its live NEON values
	-- would be silently clobbered by them: AAPCS64 makes v0-v7 and v16-v31 fully
	-- caller-saved (and the Fil-C runtime uses NEON — it is built with a full
	-- NEON toolchain), while v8-v15's low 64 bits are callee-saved (the C callee
	-- preserves those itself, so only their upper halves are ever at risk).
	--
	-- Save/restore is LIVENESS- AND WIDTH-AWARE, mirroring the x86_64 design:
	-- cg.fpSave/fpRestore emit PLACEHOLDER nodes (kind "fpsave"/"fprestore"),
	-- and cg.expandFpSaves — called from transformFunction after the whole body
	-- is emitted, before regalloc — runs a backward per-vector-register WIDTH
	-- liveness over the emitted node stream (semantics from isa.vecEffects) and
	-- replaces each placeholder with exactly the str/ldr the analysis proves
	-- live at that point: a v-reg live only in its low 4 bytes is saved as sN,
	-- 8 as dN, 16 as qN; a v-reg dead across the call emits nothing. v8-v15 are
	-- saved only when live at MORE than 8 bytes (their low 64 bits survive the
	-- call). User calls (the pizlonatedFI* thunks) KILL caller-saved vector
	-- state (v8-v15 degrade to their callee-saved low 8 bytes); the injected
	-- filc_* runtime calls are TRANSPARENT (the placeholder pair preserves the
	-- state). A GPR-only function emits NOTHING (vecSaveBytes == 0: fpSave/
	-- fpRestore emit no placeholders and the hook below is a cheap no-op scan).
	--
	-- The save area sits past the GC root area of the synthesized frame
	-- (reserved by arm64_render.computeLayout; 16 bytes per v-register, slot
	-- for register n at slotBase + 16*n — the reservation is fixed regardless
	-- of how many movs the liveness elides, exactly like x86_64). The expanded
	-- movs carry no temps (named fixed operands; regalloc never models NEON).
	local fpInfo = fctx and fctx.fp
	local vecSaveBytes = (fpInfo and fpInfo.saveBytes) or 0
	function cg.fpSave()
		if vecSaveBytes == 0 then return end  -- no vector state the runtime could clobber
		emit({ kind = "fpsave" })
	end
	function cg.fpRestore()
		if vecSaveBytes == 0 then return end
		emit({ kind = "fprestore" })
	end

	-- Post-transform expansion (arm64): replaces every fpsave/fprestore
	-- placeholder in `out` (spliced in place) with the exact vector save/restore
	-- the width-liveness analysis proves live at that point. `numRoots` is the
	-- final GC root count (the transform passes it; the slot base must match
	-- arm64_render.computeLayout and the spillBase computation in sarcasm.luau).
	function cg.expandFpSaves(out, _fctx, numRoots)
		numRoots = numRoots or 0
		local any = false
		for _, node in out do
			if node.kind == "fpsave" or node.kind == "fprestore" then any = true break end
		end
		if not any then return end
		if vecSaveBytes == 0 then
			-- No vector state: placeholders expand to nothing (belt-and-braces;
			-- fpSave above already emits none in that case).
			for i = #out, 1, -1 do
				if out[i].kind == "fpsave" or out[i].kind == "fprestore" then table.remove(out, i) end
			end
			return
		end

		-- CFG-shaped instruction list parallel to `out` (mirrors the x86_64
		-- hook): labels define blocks; control comes from node.control or the
		-- lifted classification node.c. Calls: injected filc_* runtime calls are
		-- TRANSPARENT (the placeholder pair around them preserves the state);
		-- every other call (pizlonatedFI* user thunks) CLOBBERS v0-v7/v16-v31
		-- and the upper halves of v8-v15 (AAPCS64: d8-d15's low 64 bits are
		-- callee-saved and flow through). The injected global-getter calls
		-- (globalGetter) are transparent like the filc_* runtime calls —
		-- mirroring x86_64: the fpSave/fpRestore pair around them preserves
		-- the vector state.
		local insns = {}
		for idx, node in out do
			if node.kind == "label" then
				table.insert(insns, { isLabelDef = node.name, fallsThrough = true })
			elseif node.kind == "insn" then
				local control = node.control or (node.c and node.c.control) or "none"
				local targets = node.targets or (node.c and node.c.targets)
				local ft = node.fallsThrough
				if ft == nil then ft = node.c and node.c.fallsThrough end
				if ft == nil then ft = true end
				local d = { targets = targets, fallsThrough = ft }
				if control == "call" or control == "indcall" then
					local sym = node.operands and node.operands[1]
					local txt = (sym and sym.kind == "sym") and sym.text or ""
					if not node.stmt
						and (string.sub(txt, 1, 5) == "filc_" or node.globalGetter) then
						d.transparent = true
					else
						d.killAll = true
						-- An FP-argument call CONSUMES the FP argument values the
						-- source program placed in v0..v7 (per AAPCS64 they ride the
						-- call in the vector registers): they are live UP TO the call
						-- even though the call clobbers them. Tagged by the transform
						-- (fpVecUses = { [vregNum] = widthBytes }); applied after the
						-- killAll below so the consumed args are live-before the call
						-- (and get saved around an INJECTED call sitting between the
						-- argument's definition and this call).
						d.fpUses = node.fpVecUses
					end
				elseif node.stmt then
					d.uses, d.defs = isa.vecEffects(node.stmt)
				elseif node.vecStmt then
					-- synthesized FP marshalling (cg.storeFpArg / cg.loadFpRet): the
					-- same vector effects as the user instruction it stands for (a
					-- buffer store USES the FP argument register; a buffer load
					-- DEFINES the FP return register)
					d.uses, d.defs = isa.vecEffects(node.vecStmt)
				end
				table.insert(insns, d)
			else
				-- fpsave/fprestore placeholders, prologue/epilogue/rootstore/raw:
				-- plain fall-through nodes, no vector effect.
				table.insert(insns, { fallsThrough = true })
			end
		end

		-- Backward width-liveness (identical transfer to x86_64, plus the AAPCS
		-- killAll rule): a def with providedWidth p kills liveness at or below
		-- p; a use at width u adds it.
		local function applyNode(d, live)
			if d.killAll then
				for n in pairs(live) do
					if n < 8 or n > 15 then live[n] = nil
					elseif live[n] > 8 then live[n] = 8 end
				end
				-- FP args consumed by the call (see the fpVecUses comment above):
				-- live up to the call even though the call clobbers them.
				if d.fpUses then
					for n, u in pairs(d.fpUses) do
						if (live[n] or 0) < u then live[n] = u end
					end
				end
				return
			end
			if d.transparent or not d.uses then return end
			for n, p in pairs(d.defs) do
				if (live[n] or 0) <= p then live[n] = nil end
			end
			for n, u in pairs(d.uses) do
				if (live[n] or 0) < u then live[n] = u end
			end
		end

		local blocks = regalloc.buildCFG(insns)
		local liveIn, liveOut = {}, {}
		for bi in ipairs(blocks) do liveIn[bi] = {}; liveOut[bi] = {} end
		local function stateEq(a, b)
			for n, w in pairs(a) do if b[n] ~= w then return false end end
			for n, w in pairs(b) do if a[n] ~= w then return false end end
			return true
		end
		local changed = true
		while changed do
			changed = false
			for bi = #blocks, 1, -1 do
				local b = blocks[bi]
				local newOut = {}
				for _, s in b.succ do
					for n, w in pairs(liveIn[s]) do
						if (newOut[n] or 0) < w then newOut[n] = w end
					end
				end
				local live = {}
				for n, w in pairs(newOut) do live[n] = w end
				for k = #b.insns, 1, -1 do applyNode(insns[b.insns[k]], live) end
				if not stateEq(newOut, liveOut[bi]) or not stateEq(live, liveIn[bi]) then
					changed = true
					liveOut[bi] = newOut
					liveIn[bi] = live
				end
			end
		end
		-- per-node live-after (backward within block)
		local liveAfterNode = {}
		for bi, b in blocks do
			local live = {}
			for n, w in pairs(liveOut[bi]) do live[n] = w end
			for k = #b.insns, 1, -1 do
				liveAfterNode[b.insns[k]] = live
				local nl = {}
				for n, w in pairs(live) do nl[n] = w end
				live = nl
				applyNode(insns[b.insns[k]], live)
			end
		end

		-- Expand each placeholder from its local liveness state. The slot base
		-- must match computeLayout/spillBase EXACTLY: [16 + 8*numRoots (+8 pad
		-- when the root count is odd) .. +vecSaveBytes) is the vector-save area;
		-- register n's slot is at slotBase + 16*n.
		local pad = (numRoots % 2 == 1) and 8 or 0
		local slotBase = 16 + 8 * numRoots + pad
		local SAVE_NAME = { [1] = "b", [2] = "h", [4] = "s", [8] = "d", [16] = "q" }
		local function emitPairMovs(isRestore, live, into)
			for n = 0, 31 do
				local w = live[n]
				-- v8-v15's low 64 bits are callee-saved (the C callee preserves
				-- them itself): only their upper halves ever need saving.
				if w and n >= 8 and n <= 15 and w <= 8 then w = nil end
				if w then
					local rn = SAVE_NAME[w]
					if not rn then
						err.plain("internal error: bad live vector width " .. tostring(w))
					end
					local vreg = { kind = "reg", rc = "neon", num = n, width = w * 8, name = rn .. n }
					local slot = build.mem(build.sp(), slotBase + 16 * n)
					if isRestore then
						table.insert(into, build.insn("ldr", { vreg, slot }, {}))
					else
						table.insert(into, build.insn("str", { vreg, slot }, {}))
					end
				end
			end
		end
		local expanded = {}
		for idx, node in out do
			if node.kind == "fpsave" then
				emitPairMovs(false, liveAfterNode[idx] or {}, expanded)
			elseif node.kind == "fprestore" then
				emitPairMovs(true, liveAfterNode[idx] or {}, expanded)
			else
				table.insert(expanded, node)
			end
		end
		for i = #out, 1, -1 do out[i] = nil end
		for _, node in expanded do table.insert(out, node) end
	end

	-- passthrough special-casing: ARM has none (no cltq / lea-with-mem); return false.
	function cg.lowerSpecial(node, mem) return false end

	-- Implicit-GPR pinning (the cas/casp compare register pair; casp's data pair
	-- is a use-only pin). The compare register of an LSE compare-and-swap is an
	-- architectural read-modify-write — read for the compare, written with the
	-- old memory value — so its use and def webs must occupy the physical
	-- register the assembly text names. classify models those effects with
	-- implicit def/use operand tables (node.c.pin); emitPinned copies the
	-- reaching webs into the physical registers before the instruction and the
	-- physical results back out into the fresh def webs after it, exactly like
	-- x86_64's emitPinned for the cmpxchg accumulator. The instruction renders
	-- the pinned explicit operands as their fixed physical registers; regalloc
	-- colors everything else AROUND them via the precolored def/use temps.
	-- (casp's pairs must render at their written even/odd physical numbers —
	-- the hardware encodes a pair as one even register number — so all four
	-- explicit registers are pinned.)
	-- Called by the transform wherever a plain node would be emitted; returns
	-- false for unpinned nodes.
	function cg.emitPinned(node)
		local c = node.c
		local pin = c and c.pin
		if not pin then return false end
		local pinnedNums = {}
		for _, r in (pin.uses or {}) do pinnedNums[r.num] = true end
		for _, r in (pin.defs or {}) do pinnedNums[r.num] = true end
		-- private opTemp copy (spill rewriting mutates it in place)
		local opT = {}
		for k, v in (node.opTemp or {}) do opT[k] = v end
		-- pin-in: every modeled use of a pinned register gets its reaching web
		-- copied into the physical register (same-web duplicates collapse: the
		-- lift keys use webs by register number).
		local moved = {}
		for _, r in (c.uses or {}) do
			if pinnedNums[r.num] and not moved[r.num] then
				moved[r.num] = true
				local t = opT[r]
				if t then cg.move(pColored(r.num), t, true) end
			end
		end
		-- the pinned instruction itself
		local defTemps, useTemps, newops = {}, {}, {}
		for _, o in (node.stmt.operands or {}) do
			if o.kind == "reg" and o.rc == "gpr" and pinnedNums[o.num] then
				table.insert(newops, build.rp(o.num, o.width))
			else
				table.insert(newops, o)
			end
		end
		for _, r in (c.uses or {}) do
			local t = pinnedNums[r.num] and pColored(r.num) or opT[r]
			if t then table.insert(useTemps, t) end
		end
		for _, r in (c.defs or {}) do
			local t = pinnedNums[r.num] and pColored(r.num) or opT[r]
			if t then table.insert(defTemps, t) end
		end
		-- A decoded `.inst` word or a spelled SVE statement renders its ORIGINAL
		-- raw text (the SVE register fields are physical and unmodeled; the pin
		-- moves above/below carry the modeled GPR values). The node also carries
		-- vecStmt so expandFpSaves' width-liveness still sees the instruction's
		-- z/v-register effects (a missing def would over-preserve, but a missing
		-- USE would under-save around an injected call — unsound).
		local raw = nil
		if node.stmt.dotInst or node.stmt.dotInstSveSpelled then
			raw = node.stmt.raw
		end
		emit({
			kind = "insn", synth = true, mnemonic = node.stmt.mnemonic,
			operands = newops, opTemp = opT,
			defTemps = defTemps, useTemps = useTemps,
			control = "none", fallsThrough = true,
			raw = raw, vecStmt = node.stmt,
			dotInst = node.stmt.dotInst,
			dotInstSveSpelled = node.stmt.dotInstSveSpelled,
		})
		-- pin-out: every modeled def of a pinned register gets the physical
		-- register copied out into its fresh web.
		local outDone = {}
		for _, r in (c.defs or {}) do
			local t = opT[r]
			if pinnedNums[r.num] and t and not outDone[t] then
				outDone[t] = true
				cg.move(t, pColored(r.num), true)
			end
		end
		return true
	end

	-- Fail stub for an alignment failure the optimized-access-check origin cannot
	-- express (an alignment wider than a word — casp/stxp/ldxp's 16): the
	-- origin's recorded alignment is word-clamped, so
	-- filc_optimized_access_check_fail could not attribute an in-bounds,
	-- writable, word-aligned-but-not-fully-aligned pointer to ANY failure and
	-- would hit its "Should not be reached" assert (a pas crash, not a clean
	-- trap). filc_check_aligned_access_fail takes the TRUE alignment as a plain
	-- argument and reports it ("alignment requirement of 16 bytes not met during
	-- write") via the usual filc safety panic. Machine-level args: (ptr iv, ptr
	-- lower, bytes, alignment, kind, ptr_name iv, ptr_name lower) — kind is
	-- filc_access_kind (0=read, 1=write); AAPCS64 marshals all seven words in
	-- x0..x6 (a NULL ptr_name iv makes the runtime ignore the name, so the
	-- lower's value is never consulted — write 0 anyway).
	function cg.alignFailStub(list, lbl, ivTemp, loTemp, size, align, isWrite)
		local a = {}
		for k = 1, 7 do a[k] = M.cc.rtArg(k) end
		table.insert(list, build.label(lbl))
		table.insert(list, build.insn("mov", { build.rp(a[1]), rt(ivTemp) }, { defs = { pColored(a[1]) }, uses = {ivTemp} }))
		if loTemp then
			table.insert(list, build.insn("mov", { build.rp(a[2]), rt(loTemp) }, { defs = { pColored(a[2]) }, uses = {loTemp} }))
		else
			table.insert(list, build.insn("mov", { build.rp(a[2]), build.xzr() }, { defs = { pColored(a[2]) } }))
		end
		table.insert(list, build.insn("mov", { build.rp(a[3]), build.imm(size) }, { defs = { pColored(a[3]) } }))
		table.insert(list, build.insn("mov", { build.rp(a[4]), build.imm(align) }, { defs = { pColored(a[4]) } }))
		table.insert(list, build.insn("mov", { build.rp(a[5]), build.imm(isWrite and 1 or 0) }, { defs = { pColored(a[5]) } }))
		table.insert(list, build.insn("mov", { build.rp(a[6]), build.xzr() }, { defs = { pColored(a[6]) } }))
		table.insert(list, build.insn("mov", { build.rp(a[7]), build.xzr() }, { defs = { pColored(a[7]) } }))
		table.insert(list, build.insn("bl", { build.sym("filc_check_aligned_access_fail") },
			{ control = "call", noreturnCall = true, uses = { pColored(a[1]), pColored(a[2]), pColored(a[3]),
				pColored(a[4]), pColored(a[5]), pColored(a[6]), pColored(a[7]) } }))
	end

	-- a memory operand may only appear on a load/store we model; anything else is unmodeled.
	function cg.checkMemInsn(node, mem)
		local mnem = string.lower(node.stmt.mnemonic)
		if not M.isMemInsn(mnem) then
			err.at(node.stmt, "memory operand on non-load/store instruction '"
				.. node.stmt.mnemonic .. "' cannot be made memory-safe: " .. node.stmt.raw)
		end
		if BARE_MEM_ATOMIC[mnem] and (mem.index or mem.shift or mem.writeback) then
			err.at(node.stmt, "'" .. mnem .. "' takes a plain [base] memory operand"
				.. " (no offset, index or writeback exists in its encoding): " .. node.stmt.raw)
		end
		if mem.writeback then
			-- The NEON structure family (ld1-4/st1-4/ld1r-4r) has post-index forms
			-- only: an immediate or a REGISTER index (the base advances by it; the
			-- register is modeled as a use, the base as an RMW, by memRegs). Every
			-- other modeled load/store must use a plain immediate writeback index.
			local msRegPost = MS_STRUCTS[mnem] and mem.writeback == "post"
				and mem.index and mem.index.kind == "reg"
			if not msRegPost and ((mem.index and mem.index.kind ~= "imm") or mem.postShift) then
				err.at(node.stmt, "memory operand with non-immediate writeback index cannot be made memory-safe: "
					.. node.stmt.raw)
			end
			-- The structure family has no pre-index encoding.
			if MS_STRUCTS[mnem] and mem.writeback == "pre" then
				err.at(node.stmt, "NEON structure load/store with pre-index writeback"
					.. " is not part of the modeled subset: " .. node.stmt.raw)
			end
		end
		-- A shift/extend inside the brackets only makes sense with a register index.
		if mem.shift and not (mem.index and mem.index.kind == "reg") then
			err.at(node.stmt, "memory operand has a shift/extend but no index register: " .. node.stmt.raw)
		end
	end

	-- Pure trap for a bad dynamic `.alloca` alignment: `brk #0` raises
	-- deterministically in every build configuration.
	function cg.trap()
		emit(build.insn("brk", { build.imm(0) }, { control = "none", fallsThrough = false, noreturnCall = true }))
	end

	return cg
end

return M
