--!nonstrict
-- Emits the Fil-C calling-convention "glue" for an exported function: the function
-- getter, the FO (function object), the generic (buffer) entrypoint thunk, the
-- per-function origin objects, and the direct-call alias. These templates are
-- validated against the live runtime (see ABI-NOTES.md / hash.yolo.s).

local glue = {}

local sig = require("./sig")
local err = require("./err")

-- The Fil-C data-object (DO) shape is SHARED with x86_64 (dataobject.luau — one
-- copy, so the two backends' dataGlobals emitters can never diverge).
local dataobject = require("./dataobject")

local FUNCTION_UPPER_FLAGS = "36873221949095936" -- 0x83 << 48

-- Dense fast-CC arg locations: (iv[, lo]) packed consecutively from x2; a scalar
-- arg consumes one slot, a pointer arg two. FLOAT/DOUBLE args consume NO GPR slot:
-- they pass in the vector registers v0..v7, in declaration order among the FP args
-- alone (float = low 32 bits = sN, double = full dN), matching pizlonated clang
-- output (long(double,int,float,long): double->v0, int->x2, float->v1, long->x3).
-- The arm64 fast CC has SIX dense argument GPRs (x2..x7); dense words beyond the
-- sixth travel on the stack as densely packed 8-byte slots at [entry_sp + 8*j]
-- (j = 0-based stack word index, densely packed in declaration word order) — the
-- location tables carry { reg = N } or { stack = j } for each word, and BOTH thunk
-- kinds marshal the stack words (the 2ET builds an outgoing window; the callsite
-- resolver flows them through in place on its fast tail call and reads them back
-- above its frame on the generic path).
local DENSE_ARG_REGS = { 2, 3, 4, 5, 6, 7 }
local function denseArgLocs(argTypes, argWords)
	local ivLoc, loLoc = {}, {}
	local slot = 1
	local function loc(s)
		if s <= #DENSE_ARG_REGS then return { reg = DENSE_ARG_REGS[s] } end
		return { stack = s - 1 - #DENSE_ARG_REGS }
	end
	for k = 1, argWords do
		if sig.isFpClass(argTypes[k]) then
			-- FP arg: passes in a v register, consumes no GPR slot
		elseif argTypes[k] == 7 then   -- TYPE_PTR
			ivLoc[k] = loc(slot)
			loLoc[k] = loc(slot + 1)
			slot += 2
		else
			ivLoc[k] = loc(slot)
			slot += 1
		end
	end
	return ivLoc, loLoc
end

-- v-register name of FP argument k (sN = low 32 bits for float, dN for double; N =
-- the argument's 0-based ordinal among the FP args). Also used for the FP return
-- (ordinal 0: s0/d0).
local function fpArgName(argTypes, k)
	local w = sig.fpWidthBytes(argTypes[k])
		or err.plain("internal error: FP register name for a non-FP argument " .. tostring(k))
	local m = 0
	for i = 1, k - 1 do
		if sig.isFpClass(argTypes[i]) then m += 1 end
	end
	return (w == 4 and "s" or "d") .. tostring(m)
end

-- Function getter: returns the FO flight pointer (intval in x0, lower in x1).
function glue.getter(out, name: string)
	local fo = "pizlonatedFO_" .. name
	table.insert(out, "\t.text")
	table.insert(out, "\t.globl\tpizlonated_" .. name)
	table.insert(out, "\t.p2align\t2")
	table.insert(out, "\t.type\tpizlonated_" .. name .. ",@function")
	table.insert(out, "pizlonated_" .. name .. ":")
	table.insert(out, "\tadrp\tx0, " .. fo .. "+16")
	table.insert(out, "\tadd\tx0, x0, :lo12:" .. fo .. "+16")
	table.insert(out, "\tmov\tx1, x0")
	table.insert(out, "\tret")
	table.insert(out, ".Lfunc_end_getter_" .. name .. ":")
	table.insert(out, "\t.size\tpizlonated_" .. name .. ", .Lfunc_end_getter_" .. name .. "-pizlonated_" .. name)
	table.insert(out, "")
end

-- Generic (buffer-based) entrypoint thunk pizlonated2ET<sig>. Marshals args from the
-- thread CC buffers into the register CC, calls the fast entrypoint, marshals the
-- return value back. argWords/retWords count 8-byte words (FP args occupy one buffer
-- word each, so argBytes counts them too). retIsPtr controls whether the return lower
-- is copied (else zeroed). An FP return (retTypes[1] float/double) comes back from the
-- fast entrypoint in v0 (s0/d0) and is stored into the buffer word at [myth+128] (a
-- float in the low 4 bytes), with a zero lower word at [myth+384] — the ret size
-- stays 8, exactly like filcc's own generic thunks.
function glue.genericThunk(out, signature: number, argWords: number, retWords: number, retIsPtr: boolean, argTypes, retTypes)
	local sym = "pizlonated2ET" .. tostring(signature)
	local argBytes = argWords * 8
	local retBytes = retWords * 8
	local lend = ".LBB_2ET" .. signature
	-- dense CC iv/lo locations for arg k (1-based); lo only for pointer args. FP args
	-- have no GPR location (they load straight into their v registers).
	local ivLoc, loLoc = denseArgLocs(argTypes, argWords)
	-- outgoing stack words needed (dense words beyond the six CC registers), and
	-- the window size (a 16-byte multiple so sp stays 16-aligned at the call).
	local stackWords, winN = 0, 0
	for k = 1, argWords do
		for _, lc in { ivLoc[k], loLoc[k] } do
			if lc and lc.stack then stackWords = math.max(stackWords, lc.stack + 1) end
		end
	end
	if stackWords > 0 then winN = math.ceil(8 * stackWords / 16) * 16 end
	-- The window (`sub/add sp, sp, #winN`) and the argument-size compare
	-- (`cmp x2, #argBytes`) encode plain imm12 fields; the add/sub form also
	-- admits a 4096-multiple via the lsl-12 shifted form. This is the same
	-- guard beginStackArgs applies to the callsite-side window
	-- (arm64_codegen.luau). Sane signatures sit far below the limit (8 bytes
	-- per argument word); an absurd one would otherwise emit an unencodable
	-- immediate that only fails later at `as` time — reject it cleanly here,
	-- before anything is emitted.
	local winImm, winShift = winN, 0
	if winImm > 4095 then
		if winN % 4096 ~= 0 or (winN / 4096) > 4095 then
			err.plain("stack-argument window of " .. tostring(winN)
				.. " bytes does not fit the add/sub immediate encodings in the generic thunk")
		end
		winImm, winShift = winN / 4096, 12
	end
	local winSuffix = (winShift == 12) and ", lsl #12" or ""
	local cmpImm, cmpShift = argBytes, 0
	if cmpImm > 4095 then
		if argBytes % 4096 ~= 0 or (argBytes / 4096) > 4095 then
			err.plain("generic thunk argument-size compare of " .. tostring(argBytes)
				.. " bytes does not fit the cmp immediate encodings in the generic thunk")
		end
		cmpImm, cmpShift = argBytes / 4096, 12
	end
	local cmpSuffix = (cmpShift == 12) and ", lsl #12" or ""
	local retFpName = (retTypes and retTypes[1] and sig.isFpClass(retTypes[1]))
		and ((retTypes[1] == sig.TYPE_FLOAT) and "s0" or "d0") or nil
	table.insert(out, "\t.text")
	table.insert(out, "\t.weak\t" .. sym)
	table.insert(out, "\t.p2align\t2")
	table.insert(out, "\t.type\t" .. sym .. ",@function")
	table.insert(out, sym .. ":")
	table.insert(out, "\tstp\tx30, x19, [sp, #-16]!")
	table.insert(out, "\tcmp\tx2, #" .. tostring(cmpImm) .. cmpSuffix)
	table.insert(out, "\tb.lo\t" .. lend .. "_fail")
	-- load args from the per-argument buffer slots (iv at 128+8i, lower at 384+8i)
	-- into the densely packed CC registers; FP args load into their v registers
	-- (declaration order among the FP args), also from 128+8i.
	for i = 0, argWords - 1 do
		local k = i + 1
		if sig.isFpClass(argTypes[k]) then
			table.insert(out, "\tldr\t" .. fpArgName(argTypes, k) .. ", [x0, #" .. tostring(128 + 8 * i) .. "]")
		else
			if ivLoc[k] and ivLoc[k].reg then
				table.insert(out, "\tldr\tx" .. tostring(ivLoc[k].reg) .. ", [x0, #" .. tostring(128 + 8 * i) .. "]")
			end
			if loLoc[k] and loLoc[k].reg then
				table.insert(out, "\tldr\tx" .. tostring(loLoc[k].reg) .. ", [x0, #" .. tostring(384 + 8 * i) .. "]")
			end
		end
	end
	-- stack-resident dense words: drop an outgoing window over sp and store each
	-- one there (the buffer reads stay x0-relative — unaffected by the sub; x8 is
	-- dead scratch until the target load below). The window closes right after
	-- the call, BEFORE the exception-flag test, so both paths leave sp balanced.
	if winN > 0 then
		table.insert(out, "\tsub\tsp, sp, #" .. tostring(winImm) .. winSuffix)
		for i = 0, argWords - 1 do
			local k = i + 1
			if ivLoc[k] and ivLoc[k].stack then
				table.insert(out, "\tldr\tx8, [x0, #" .. tostring(128 + 8 * i) .. "]")
				table.insert(out, "\tstr\tx8, [sp, #" .. tostring(8 * ivLoc[k].stack) .. "]")
			end
			if loLoc[k] and loLoc[k].stack then
				table.insert(out, "\tldr\tx8, [x0, #" .. tostring(384 + 8 * i) .. "]")
				table.insert(out, "\tstr\tx8, [sp, #" .. tostring(8 * loLoc[k].stack) .. "]")
			end
		end
	end
	table.insert(out, "\tmov\tx19, x0")
	table.insert(out, "\tldr\tx8, [x1]")
	table.insert(out, "\tblr\tx8")
	if winN > 0 then table.insert(out, "\tadd\tsp, sp, #" .. tostring(winImm) .. winSuffix) end
	table.insert(out, "\ttbnz\tw0, #0, " .. lend .. "_exc")
	if retWords >= 1 then
		if retFpName then
			-- FP return: the fast entrypoint left the value in v0 (s0/d0)
			table.insert(out, "\tstr\t" .. retFpName .. ", [x19, #128]")
		else
			table.insert(out, "\tstr\tx1, [x19, #128]")
		end
	end
	table.insert(out, "\tmov\tw1, #" .. tostring(retBytes))
	if retWords >= 1 then
		if retIsPtr then
			table.insert(out, "\tstr\tx2, [x19, #384]")
		else
			table.insert(out, "\tstr\txzr, [x19, #384]")
		end
	end
	table.insert(out, lend .. "_ret:")
	table.insert(out, "\tand\tw0, w0, #0x1")
	table.insert(out, "\tldp\tx30, x19, [sp], #16")
	table.insert(out, "\tret")
	table.insert(out, lend .. "_exc:")
	table.insert(out, "\tb\t" .. lend .. "_ret")
	table.insert(out, lend .. "_fail:")
	table.insert(out, "\tmov\tx0, x2")
	table.insert(out, "\tmov\tw1, #" .. tostring(argBytes))
	table.insert(out, "\tmov\tx2, xzr")
	table.insert(out, "\tbl\tfilc_cc_args_check_failure")
	table.insert(out, "\t.size\t" .. sym .. ", .-" .. sym)
	table.insert(out, "")
end

-- The FO object plus per-function origin objects.
-- numRoots = number of GC pointer-root slots in the frame (matches origin count field).
-- `dbg`, when present, is { filename = <string>, funcLine = <number> } and makes the
-- function origin reference a filename string and carry the function's source line.
function glue.foAndOrigins(out, name: string, signature: number, numRoots: number, dbg)
	local fo = "pizlonatedFO_" .. name
	local strSym = ".Lfilc_string_" .. name
	local fileSym = ".Lfilc_filename_" .. name
	local fnOrigin = ".Lfilc_function_origin_" .. name
	local origin = ".Lfilc_origin_" .. name

	table.insert(out, "\t.type\t" .. fo .. ",@object")
	table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
	table.insert(out, "\t.p2align\t4, 0x0")
	table.insert(out, fo .. ":")
	table.insert(out, "\t.xword\t" .. fo .. "+16")
	table.insert(out, "\t.xword\t(" .. fo .. "+16)+" .. FUNCTION_UPPER_FLAGS)
	table.insert(out, "\t.xword\tpizlonatedFIP" .. tostring(signature) .. "_" .. name)
	table.insert(out, "\t.xword\tpizlonated2ET" .. tostring(signature))
	table.insert(out, "\t.xword\t" .. tostring(signature))
	table.insert(out, "\t.size\t" .. fo .. ", 40")
	table.insert(out, "")

	table.insert(out, "\t.type\t" .. strSym .. ",@object")
	table.insert(out, "\t.section\t.rodata.str1.4,\"aMS\",@progbits,1")
	table.insert(out, "\t.p2align\t2, 0x0")
	table.insert(out, strSym .. ":")
	table.insert(out, "\t.asciz\t\"" .. name .. "\"")
	table.insert(out, "\t.size\t" .. strSym .. ", " .. tostring(#name + 1))
	table.insert(out, "")

	-- optional filename string (only with -g)
	if dbg then
		table.insert(out, "\t.type\t" .. fileSym .. ",@object")
		table.insert(out, "\t.section\t.rodata.str1.4,\"aMS\",@progbits,1")
		table.insert(out, "\t.p2align\t2, 0x0")
		table.insert(out, fileSym .. ":")
		table.insert(out, "\t.asciz\t\"" .. dbg.filename .. "\"")
		table.insert(out, "\t.size\t" .. fileSym .. ", " .. tostring(#dbg.filename + 1))
		table.insert(out, "")
	end

	table.insert(out, "\t.type\t" .. fnOrigin .. ",@object")
	table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
	table.insert(out, "\t.p2align\t4, 0x0")
	table.insert(out, fnOrigin .. ":")
	table.insert(out, "\t.xword\t" .. strSym)
	table.insert(out, "\t.xword\t" .. (dbg and fileSym or "0"))
	table.insert(out, "\t.word\t" .. tostring(numRoots))
	table.insert(out, "\t.zero\t4")
	-- personality_getter = NULL (no landing pads in sarcasm-generated code), but
	-- can_throw/can_catch must be 1: Fil-C unwinding walks the filc_frame chain
	-- (filc_native__Unwind_RaiseException phase 1) and fatals on any frame whose
	-- function origin is !can_catch, or !can_throw without a personality — which
	-- would make a C++ exception through a sarcasm frame terminate instead of
	-- reaching the caller's handler. The exception itself propagates through the
	-- fast-CC return flag, which the FIP's post-call tbnz/exception epilogue
	-- already forwards (matching clang's no-personality frames: can_throw=1,
	-- can_catch=1, personality NULL). has_setjmps = 0, num_stack_auxes = 0.
	table.insert(out, "\t.xword\t0")
	table.insert(out, "\t.byte\t1")   -- can_throw
	table.insert(out, "\t.byte\t1")   -- can_catch
	table.insert(out, "\t.byte\t0")   -- has_setjmps
	table.insert(out, "\t.zero\t1")
	table.insert(out, "\t.word\t0")   -- num_stack_auxes
	table.insert(out, "\t.size\t" .. fnOrigin .. ", 40")
	table.insert(out, "")

	table.insert(out, "\t.type\t" .. origin .. ",@object")
	table.insert(out, "\t.p2align\t3, 0x0")
	table.insert(out, origin .. ":")
	table.insert(out, "\t.xword\t" .. fnOrigin)
	table.insert(out, "\t.word\t" .. tostring(dbg and dbg.funcLine or 0))
	table.insert(out, "\t.word\t0")
	table.insert(out, "\t.size\t" .. origin .. ", 16")
	table.insert(out, "")
end

-- An optimized-access-check origin (one per distinct access site).
-- size = access size in bytes, align = required alignment, isWrite marks a store.
-- `dbg`, when present, is { line = <number> } and gives this access its own source-line
-- origin (rather than sharing the function origin).
function glue.accessOrigin(out, sym: string, size: number, align: number, funcName: string, isWrite: boolean?, dbg)
	local origin = ".Lfilc_origin_" .. funcName
	if dbg then
		-- per-access origin referencing the function origin, with this access's line
		origin = sym .. "_o"
		table.insert(out, "\t.type\t" .. origin .. ",@object")
		table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
		table.insert(out, "\t.p2align\t3, 0x0")
		table.insert(out, origin .. ":")
		table.insert(out, "\t.xword\t.Lfilc_function_origin_" .. funcName)
		table.insert(out, "\t.word\t" .. tostring(dbg.line or 0))
		table.insert(out, "\t.word\t0")
		table.insert(out, "\t.size\t" .. origin .. ", 16")
		table.insert(out, "")
	end
	table.insert(out, "\t.type\t" .. sym .. ",@object")
	table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
	table.insert(out, "\t.p2align\t4, 0x0")
	table.insert(out, sym .. ":")
	table.insert(out, "\t.word\t" .. tostring(size))
	table.insert(out, "\t.byte\t" .. tostring(align))
	table.insert(out, "\t.byte\t0")
	table.insert(out, "\t.byte\t" .. (isWrite and "1" or "0"))
	table.insert(out, "\t.zero\t1")
	table.insert(out, "\t.xword\t" .. origin)
	table.insert(out, "\t.xword\t" .. origin)
	table.insert(out, "\t.xword\t0")
	table.insert(out, "\t.size\t" .. sym .. ", 32")
	table.insert(out, "")
end

-- A plain 16-byte filc_origin record for the masked-access fail stubs (only
-- x86_64 has masked memory accesses; emitted for API symmetry with x86_64_glue).
function glue.maskedOrigin(out, sym: string, funcName: string, dbg)
	table.insert(out, "\t.type\t" .. sym .. ",@object")
	table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
	table.insert(out, "\t.p2align\t3, 0x0")
	table.insert(out, sym .. ":")
	table.insert(out, "\t.xword\t.Lfilc_function_origin_" .. funcName)
	table.insert(out, "\t.word\t" .. tostring(dbg and dbg.line or 0))
	table.insert(out, "\t.word\t0")
	table.insert(out, "\t.size\t" .. sym .. ", 16")
	table.insert(out, "")
end

-- The direct-call alias pizlonatedFI<sig>_<name> = pizlonatedFIP<sig>_<name>.
function glue.alias(out, name: string, signature: number)
	table.insert(out, "\t.globl\tpizlonatedFI" .. tostring(signature) .. "_" .. name)
	table.insert(out, "\t.type\tpizlonatedFI" .. tostring(signature) .. "_" .. name .. ",@function")
	table.insert(out, ".set pizlonatedFI" .. tostring(signature) .. "_" .. name
		.. ", pizlonatedFIP" .. tostring(signature) .. "_" .. name)
end

-- Alias entry labels (tailcall.luau): a `.globl` alias of a function shares the
-- function's body and signature, so its getter and direct-call symbol are plain
-- .set aliases — the alias's function object IS the function's.
function glue.getterAlias(out, aliasName: string, fnName: string, hidden: boolean?)
	table.insert(out, "\t.globl\tpizlonated_" .. aliasName)
	if hidden then table.insert(out, "\t.hidden\tpizlonated_" .. aliasName) end
	table.insert(out, ".set pizlonated_" .. aliasName .. ", pizlonated_" .. fnName)
	table.insert(out, "")
end

function glue.callAlias(out, aliasName: string, fnName: string, signature: number, hidden: boolean?)
	local fiA = "pizlonatedFI" .. tostring(signature) .. "_" .. aliasName
	local fiF = "pizlonatedFI" .. tostring(signature) .. "_" .. fnName
	table.insert(out, "\t.globl\t" .. fiA)
	if hidden then table.insert(out, "\t.hidden\t" .. fiA) end
	table.insert(out, ".set " .. fiA .. ", " .. fiF)
	table.insert(out, "")
end

function glue.originName(funcName: string): string
	return ".Lfilc_origin_" .. funcName
end

-- Same-file data objects (arm64): readonly ro-section blocks (see collectData
-- in sarcasm.luau and DESIGN.md's arm64 global-variables section), including
-- EXPORTED (.globl) labels. Every arm64 DO is readonly — writable sections are
-- never collected — so a locally-referenced DO emits alone (a statically
-- laid-out header makes the access checks work with no runtime registration),
-- while an EXPORTED DO additionally emits the GP flight-pointer cache, the GS
-- slow-init function and the `pizlonated_<sym>` getter (the round-F arm64 port
-- of x86_64_glue's exported-data shapes — the contracts verified against
-- libpas's filc_global_initialization_start/end: start(my_thread, origin, gp,
-- object) returns true when the caller must run end(my_thread); the getter
-- returns the GP's (intval, lower) once populated, materializing the payload
-- address after the slow-init call, exactly the x86 getter's structure).

local dataobject = require("./dataobject")

local function emitDataGP(out, doRec)
	table.insert(out, "\t.type\t" .. doRec.gpSym .. ",@object")
	table.insert(out, "\t.local\t" .. doRec.gpSym)
	table.insert(out, "\t.comm\t" .. doRec.gpSym .. ",16,16")
end

local function emitDataSlowInit(out, doRec)
	local gsSym, gpSym, doSym = doRec.gsSym, doRec.gpSym, doRec.doSym
	local initL = gsSym .. "_init"
	local objAddr = doSym .. (doRec.pad > 0 and ("+" .. tostring(doRec.pad)) or "")
	table.insert(out, "\t.text")
	table.insert(out, "\t.p2align\t4")
	table.insert(out, "\t.type\t" .. gsSym .. ",@function")
	table.insert(out, gsSym .. ":")
	table.insert(out, "\tstp\tx29, x30, [sp, #-32]!")
	table.insert(out, "\tstp\tx19, x20, [sp, #16]")
	table.insert(out, "\tmov\tx19, x0")
	table.insert(out, "\tadrp\tx2, " .. gpSym)
	table.insert(out, "\tadd\tx2, x2, :lo12:" .. gpSym)
	table.insert(out, "\tadrp\tx3, " .. objAddr)
	table.insert(out, "\tadd\tx3, x3, :lo12:" .. objAddr)
	table.insert(out, "\tbl\tfilc_global_initialization_start")
	table.insert(out, "\ttbnz\tw0, #0, " .. initL)
	table.insert(out, "\tldp\tx19, x20, [sp, #16]")
	table.insert(out, "\tldp\tx29, x30, [sp], #32")
	table.insert(out, "\tret")
	table.insert(out, initL .. ":")
	table.insert(out, "\tmov\tx0, x19")
	table.insert(out, "\tbl\tfilc_global_initialization_end")
	table.insert(out, "\tldp\tx19, x20, [sp, #16]")
	table.insert(out, "\tldp\tx29, x30, [sp], #32")
	table.insert(out, "\tret")
	table.insert(out, "\t.size\t" .. gsSym .. ", .-" .. gsSym)
	table.insert(out, "")
end

local function emitDataGetter(out, doRec, sym)
	local gpSym, gsSym, doSym = doRec.gpSym, doRec.gsSym, doRec.doSym
	local slowL = ".Lglobalgetter_slow_" .. sym
	local payloadAddr = doSym .. "+" .. tostring(doRec.pad + 16)
	table.insert(out, "\t.text")
	if doRec.hidden then table.insert(out, "\t.hidden\tpizlonated_" .. sym) end
	table.insert(out, "\t.globl\tpizlonated_" .. sym)
	table.insert(out, "\t.p2align\t4")
	table.insert(out, "\t.type\tpizlonated_" .. sym .. ",@function")
	table.insert(out, "pizlonated_" .. sym .. ":")
	-- Save lr: the slow path's GS call clobbers it (arm64 returns through x30,
	-- while the x86 getter's return address lives on the stack, so its shape
	-- needs no save).
	table.insert(out, "\tstp\tx30, xzr, [sp, #-16]!")
	table.insert(out, "\tadrp\tx8, " .. gpSym)
	table.insert(out, "\tadd\tx8, x8, :lo12:" .. gpSym)
	table.insert(out, "\tldr\tx9, [x8]")
	table.insert(out, "\tldr\tx10, [x8, #8]")
	table.insert(out, "\tcmp\tx9, #0")
	table.insert(out, "\tcset\tx11, eq")
	table.insert(out, "\tcmp\tx10, #0")
	table.insert(out, "\tcset\tx12, eq")
	table.insert(out, "\torr\tx11, x11, x12")
	table.insert(out, "\tcbnz\tx11, " .. slowL)
	table.insert(out, "\tmov\tx0, x9")
	table.insert(out, "\tmov\tx1, x10")
	table.insert(out, "\tldp\tx30, xzr, [sp], #16")
	table.insert(out, "\tret")
	table.insert(out, slowL .. ":")
	-- x0 still holds the caller's myth (the loads went to x9/x10) and x1 still
	-- holds the caller's origin, exactly the x86 getter's rdi/rsi contract.
	table.insert(out, "\tbl\t" .. gsSym)
	table.insert(out, "\tadrp\tx0, " .. payloadAddr)
	table.insert(out, "\tadd\tx0, x0, :lo12:" .. payloadAddr)
	table.insert(out, "\tmov\tx1, x0")
	table.insert(out, "\tldp\tx30, xzr, [sp], #16")
	table.insert(out, "\tret")
	table.insert(out, "\t.size\tpizlonated_" .. sym .. ", .-pizlonated_" .. sym)
	table.insert(out, "")
	-- unsafe-export alias: the plain name addresses the payload (so yolo code
	-- and other modules' references resolve), exactly FilPizlonator's
	-- `.filc_unsafe_export` shape.
	if doRec.hidden then table.insert(out, "\t.hidden\t" .. sym) end
	table.insert(out, "\t.globl\t" .. sym)
	table.insert(out, ".set " .. sym .. ", " .. payloadAddr)
	table.insert(out, "")
end

function glue.dataGlobals(out, dos)
	for _, doRec in dos do
		dataobject.emitDataObject(out, doRec)
		-- Exported DOs need registration (their getter goes through the GP/GS
		-- contract); locally-referenced readonly DOs never hold a
		-- capability-tracked pointer, so they emit only the DO.
		if doRec.exportedSym then
			emitDataGP(out, doRec)
			emitDataSlowInit(out, doRec)
			emitDataGetter(out, doRec, doRec.exportedSym)
		end
	end
end

-- Emit a weak/hidden callsite resolver thunk pizlonatedFI<sig>_NAME for a called
-- external function. It resolves the callee's function object via the pizlonated_NAME
-- getter, validates that it is a function object whose intval is the canonical
-- entrypoint and whose signature matches, then tail-calls the fast entrypoint. On a
-- signature mismatch it marshals through the generic (buffer) calling convention. On a
-- non-function object it raises filc_check_function_call_fail. (Template: clang's
-- pizlonatedFI<sig>_NAME in test3.c output.)
--
-- FP arguments (float/double) ride in v0..v7 and are NEVER spilled by this thunk:
-- everything between entry and the two call sites — the register saves, the getter
-- (adrp/add/mov/ret), the object checks and the signature compare — touches GPRs
-- only, so on the fast path the FP args are still in their v registers when the
-- tail call consumes them, and on the generic path they are stored into the CC
-- buffer straight from there (each at its DECLARATION index, one 8-byte word; a
-- float stores the low 4 bytes and the aux word at 384+8i is zero). An FP return is
-- loaded back from the buffer word at [myth+128] into v0 (s0/d0) after the ret-size
-- check; the ret size stays 8.
function glue.callsiteThunk(out, callee: string, sigDesc)
	local signum = sigDesc.signature
	local sym = "pizlonatedFI" .. tostring(signum) .. "_" .. callee
	local L = ".Lcsr_" .. callee .. "_" .. tostring(signum)

	-- incoming fast-call args arrive densely packed; lo words only for pointer
	-- args. FP args arrive in their v registers (fpArgName) and pass through
	-- unmodeled -- ivLoc[k] is nil for them. Dense words beyond the six CC
	-- registers arrive on the stack at [entry_sp + 8*j] (stack word j), densely
	-- packed in declaration word order -- exactly as the callee's canonical fast
	-- entrypoint expects them -- so the fast tail call needs NO marshalling for
	-- them (they flow through in place: the getter call between touches no stack
	-- above its own frame).
	local ivLoc, loLoc = denseArgLocs(sigDesc.argTypes, sigDesc.argWords)

	-- register save plan: x19 = myth; then one callee-saved HOLD per
	-- REGISTER-resident argument word (two per pointer arg whose intval and
	-- lower are both register-resident: intval + lower), from x20 up. Stashing
	-- the incoming CC across the resolver call takes at most 6 holds (the whole
	-- dense register file x2..x7), so the pool tops out at x20..x25, well within
	-- x19..x28. Stack-resident words need no hold (they stay on the stack), and
	-- FP args need none either (they stay in the v registers).
	local holdWords = 0
	for k = 1, sigDesc.argWords do
		if ivLoc[k] and ivLoc[k].reg then holdWords += 1 end
		if loLoc[k] and loLoc[k].reg then holdWords += 1 end
	end
	assert(holdWords <= 6, "sarcasm: internal error: callsite thunk hold pool overflow")
	-- The fast tail call loads the canonical entrypoint into the first register
	-- past the register-resident dense argument words (x2..x(1+holdWords)) --
	-- exactly pizlonated clang's choice (x4 for 2 words, x6 for 4, x8 for 6) --
	-- so it can never clobber an argument.
	local entryReg = 2 + holdWords
	local myth = 19
	local nextHold = 20
	local args = {}  -- k -> { iv = hold?, ivStack?, lo = hold?, loStack?, isPtr } (GPR args only)
	for k = 1, sigDesc.argWords do
		if ivLoc[k] then
			local isPtr = sigDesc.argTypes[k] == 7
			local ent = { isPtr = isPtr }
			if ivLoc[k].reg then ent.iv = nextHold; nextHold += 1
			else ent.ivStack = ivLoc[k].stack end
			if isPtr then
				if loLoc[k] and loLoc[k].reg then ent.lo = nextHold; nextHold += 1
				else ent.loStack = loLoc[k].stack end
			end
			args[k] = ent
		end
	end
	local saved = { myth }
	for k = 1, sigDesc.argWords do
		if args[k] then
			if args[k].iv then table.insert(saved, args[k].iv) end
			if args[k].lo then table.insert(saved, args[k].lo) end
		end
	end
	local total = math.floor((8 * (1 + #saved) + 15) / 16) * 16
	local argBytes = sigDesc.argWords * 8
	local retBytes = sigDesc.retWords * 8
	local retFpName = (sigDesc.retTypes[1] and sig.isFpClass(sigDesc.retTypes[1]))
		and ((sigDesc.retTypes[1] == sig.TYPE_FLOAT) and "s0" or "d0") or nil

	local function e(s) table.insert(out, s) end
	e("\t.text")
	e("\t.weak\t" .. sym)
	e("\t.hidden\t" .. sym)
	e("\t.p2align\t2")
	e("\t.type\t" .. sym .. ",@function")
	e(sym .. ":")
	e("\tsub\tsp, sp, #" .. total)
	e("\tstr\tx30, [sp, #0]")
	for i, r in saved do e("\tstr\tx" .. r .. ", [sp, #" .. (8 * i) .. "]") end
	-- save incoming CC registers into callee-saved (FP args stay in the v
	-- registers; stack-resident words stay on the stack)
	e("\tmov\tx" .. myth .. ", x0")
	for k = 1, sigDesc.argWords do
		if args[k] then
			if args[k].iv then e("\tmov\tx" .. args[k].iv .. ", x" .. ivLoc[k].reg) end
			if args[k].lo then e("\tmov\tx" .. args[k].lo .. ", x" .. loLoc[k].reg) end
		end
	end
	-- resolve the function object. The getter takes (my_thread, origin): on the
	-- slow path (first initialization of a data object) the runtime swaps the
	-- origin argument into my_thread's top filc_frame, so a stale x1 would
	-- corrupt that frame's origin (and later panic dumps with it). This thunk is
	-- shared by all callers, so it has no single origin to pass -- pass NULL,
	-- exactly like pizlonated clang's own FI thunk (x86_64 emits xorl %esi, %esi).
	e("\tmov\tx1, xzr")
	e("\tbl\tpizlonated_" .. callee)
	e("\tcbz\tx1, " .. L .. "_fail")
	e("\tldur\tx8, [x1, #-8]")
	e("\tmov\tx10, #36028797018963968")          -- 0x80000000000000
	e("\tand\tx9, x8, #0x780000000000000")
	e("\tcmp\tx9, x10")
	e("\tb.ne\t" .. L .. "_fail")
	e("\tand\tx8, x8, #0xffffffffffff")
	e("\tcmp\tx0, x8")
	e("\tb.ne\t" .. L .. "_fail")
	e("\tldr\tx8, [x1, #16]")                      -- signature
	-- Signature compare. `cmp x8, #imm` only takes a 12-bit immediate, so mirror what
	-- pizlonated clang emits for larger signatures: a single movz into w9 when the
	-- signature fits in 16 bits (e.g. 12777), a sub/cmp pair splitting off the top
	-- 12-bit chunk when the high part fits (e.g. 194714 = 47<<12 | 2202), and
	-- movz/movk otherwise (e.g. 23561750). x8/x9 are dead scratch at this point (x9's
	-- last read is the FUNCTION-type compare above, and nothing past the compare --
	-- fast tail call or generic arm -- reads it).
	--
	-- Signatures with 8 FP arguments reach past 2^32 (8 doubles -> 8552919316), where
	-- the movk high half no longer fits 16 bits and `as` rejects the w-form encoding.
	-- Materialize the whole constant into the dead scratch x9 as 16-bit movz/movk
	-- chunks (x-register forms, so the lsl #32/#48 chunks encode; movz zeroes the rest
	-- of x9, so zero chunks are skipped), then compare registers. The sub/cmp split
	-- only engages below 2^24, where both of its 12-bit halves fit, so it cannot
	-- overflow.
	if signum <= 4095 then
		e("\tcmp\tx8, #" .. tostring(signum))
	elseif signum <= 65535 then
		e("\tmov\tw9, #" .. tostring(signum))
		e("\tcmp\tx8, x9")
	elseif math.floor(signum / 4096) <= 4095 then
		e("\tsub\tx8, x8, #" .. tostring(math.floor(signum / 4096)) .. ", lsl #12")
		e("\tcmp\tx8, #" .. tostring(signum % 4096))
	elseif signum < 4294967296 then
		e("\tmov\tw9, #" .. tostring(signum % 65536))
		e("\tmovk\tw9, #" .. tostring(math.floor(signum / 65536)) .. ", lsl #16")
		e("\tcmp\tx8, x9")
	else
		e("\tmovz\tx9, #" .. tostring(signum % 65536))
		local rest = math.floor(signum / 65536)
		local shift = 16
		while rest > 0 do
			local chunk = rest % 65536
			if chunk ~= 0 then
				assert(chunk <= 65535 and shift <= 48,
					"sarcasm: signature " .. tostring(signum) .. " does not fit 64 bits")
				e("\tmovk\tx9, #" .. tostring(chunk) .. ", lsl #" .. tostring(shift))
			end
			rest = math.floor(rest / 65536)
			shift += 16
		end
		e("\tcmp\tx8, x9")
	end
	e("\tb.ne\t" .. L .. "_generic")
	-- direct fast call
	e("\tmov\tx0, x" .. myth)
	for k = 1, sigDesc.argWords do
		if args[k] then
			if args[k].iv then e("\tmov\tx" .. ivLoc[k].reg .. ", x" .. args[k].iv) end
			if args[k].lo then e("\tmov\tx" .. loLoc[k].reg .. ", x" .. args[k].lo) end
			-- stack-resident words flow through in place: the tail call restores
			-- sp to the thunk's entry sp (and the incoming words above it)
			-- exactly as the caller left them. A callee whose entry reads its
			-- own incoming stack words through ITS frame layout (the sarcasm
			-- entry's [sp, #total + 8*w] loads) re-reads them there — the
			-- frame layout is the callee's own, so the words land in exactly
			-- the callee's modeled band; but a callee that re-marshals ITS
			-- own outgoing window from a misread incoming band propagates
			-- garbage — the arm64 total IS the push (the prologue's single
			-- sub), so the band offsets line up by construction.
		end
	end
	for i, r in saved do e("\tldr\tx" .. r .. ", [sp, #" .. (8 * i) .. "]") end
	e("\tldr\tx" .. entryReg .. ", [x1]")
	e("\tldr\tx30, [sp, #0]")
	e("\tadd\tsp, sp, #" .. total)
	e("\tbr\tx" .. entryReg)
	-- generic buffer call. A stack-resident incoming word j sits at
	-- [entry_sp + 8*j]; sp here is entry_sp - total, so it is read back at that
	-- offset from the current sp (x0 is dead scratch: it held the incoming myth,
	-- which the generic arm re-movs into x0 only after these stores).
	e(L .. "_generic:")
	local stackAdj = total
	for k = 1, sigDesc.argWords do
		if sig.isFpClass(sigDesc.argTypes[k]) then
			-- FP arg: still live in its v register (nothing clobbered the v file);
			-- store it at its declaration index (a float = 4-byte store into the
			-- 8-byte slot) with a zero aux word.
			e("\tstr\t" .. fpArgName(sigDesc.argTypes, k) .. ", [x" .. myth .. ", #" .. (128 + 8 * (k - 1)) .. "]")
			e("\tstr\txzr, [x" .. myth .. ", #" .. (384 + 8 * (k - 1)) .. "]")
		else
			if args[k].iv then
				e("\tstr\tx" .. args[k].iv .. ", [x" .. myth .. ", #" .. (128 + 8 * (k - 1)) .. "]")
			else
				e("\tldr\tx0, [sp, #" .. (stackAdj + 8 * args[k].ivStack) .. "]")
				e("\tstr\tx0, [x" .. myth .. ", #" .. (128 + 8 * (k - 1)) .. "]")
			end
			if args[k].lo then
				e("\tstr\tx" .. args[k].lo .. ", [x" .. myth .. ", #" .. (384 + 8 * (k - 1)) .. "]")
			elseif args[k].loStack then
				e("\tldr\tx0, [sp, #" .. (stackAdj + 8 * args[k].loStack) .. "]")
				e("\tstr\tx0, [x" .. myth .. ", #" .. (384 + 8 * (k - 1)) .. "]")
			else
				e("\tstr\txzr, [x" .. myth .. ", #" .. (384 + 8 * (k - 1)) .. "]")
			end
		end
	end
	e("\tmov\tx0, x" .. myth)
	e("\tmov\tw2, #" .. argBytes)
	e("\tldr\tx8, [x1, #8]")
	e("\tblr\tx8")
	e("\ttbnz\tw0, #0, " .. L .. "_exc")
	if sigDesc.retWords >= 1 then
		e("\tcmp\tx1, #" .. tostring(retBytes))
		e("\tb.lo\t" .. L .. "_retfail")
		if retFpName then
			-- FP return: read the buffer word back into v0 (a float = 4-byte load)
			e("\tldr\t" .. retFpName .. ", [x" .. myth .. ", #128]")
		else
			e("\tldr\tx1, [x" .. myth .. ", #128]")
			if sigDesc.retIsPtr then e("\tldr\tx2, [x" .. myth .. ", #384]") end
		end
	end
	e(L .. "_done:")
	for i, r in saved do e("\tldr\tx" .. r .. ", [sp, #" .. (8 * i) .. "]") end
	e("\tand\tw0, w0, #0x1")
	e("\tldr\tx30, [sp, #0]")
	e("\tadd\tsp, sp, #" .. total)
	e("\tret")
	e(L .. "_exc:")
	e("\tb\t" .. L .. "_done")
	e(L .. "_fail:")
	e("\tbl\tfilc_check_function_call_fail")
	if sigDesc.retWords >= 1 then
		e(L .. "_retfail:")
		e("\tmov\tx0, x1")
		e("\tmov\tw1, #" .. retBytes)
		e("\tmov\tx2, xzr")
		e("\tbl\tfilc_cc_rets_check_failure")
	end
	e("\t.size\t" .. sym .. ", .-" .. sym)
	e("")
end

return glue
