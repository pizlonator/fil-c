--!nonstrict
-- ARM64 frame policy for the shared frame preprocessor (frame.luau). Provides frame-size
-- analysis and the per-statement rewrite: dropping AAPCS frame setup, virtualizing
-- sp/x29-relative slots as pseudo-registers, and rejecting stack-address escapes.

local sig = require("./sig")
local err = require("./err")
local frameShared = require("./frame")
local isa = require("./arm64_isa")

local arm64_frame = {}

-- Slot virtualization mirrors the x86_64 backend: a stack slot is keyed by its byte
-- offset and shared across access widths (a narrow store and a wider reload of the same
-- offset hit one web, exactly like one memory cell). Since ARM has no partial-width
-- register moves, sub-width accesses are virtualized with explicit extension/insertion:
--   strb w0, [sp, #7]  ->  bfi  xslot7, x0, #0, #8   (preserves upper bits, like memory)
--   ldrb w0, [sp, #7]  ->  uxtb w0, wslot7
--   ldrsb x0, [sp, #7] ->  sxtb x0, wslot7
--   ldrsw x0, [sp, #4] ->  sxtw x0, wslot4

local function isSp(op)
	return op and op.kind == "reg" and (op.name == "sp" or op.name == "wsp")
end
local function isFrameBase(op)
	return op and op.kind == "reg" and (op.name == "sp" or op.name == "x29")
end
local function immVal(op)
	if not op then return 0 end
	if op.kind == "imm" then
		local v = op.value or tonumber(op.text) or 0
		-- A shifted immediate counts at its architectural value: `sub sp, sp, #10, lsl #12`
		-- allocates 40960 bytes, not 10 (how clang/gcc emit large frames).
		local sh = op.shift
		if sh and sh.op == "lsl" and sh.amount then v = v * (2 ^ sh.amount) end
		return v
	end
	return 0
end

-- Callee-saved 64-bit GPR (x19..x28, plus fp x29 and lr x30): the registers an AAPCS
-- prologue/epilogue saves and restores.
local function isSavedReg(op)
	return op and op.kind == "reg" and op.rc == "gpr" and op.width == 64
		and op.num and op.num >= 19 and op.num <= 30
end

-- NEON/FP frame slots (PHASE 2): FP/SIMD registers pass through verbatim (they
-- are never register-allocated), but their STACK accesses must still be modeled.
-- A NEON stack slot virtualizes into the same raw-byte GPR slot webs the GPR
-- mechanism uses, via explicit GPR<->vector moves (the slot is just bytes):
--   str q0, [sp, #16]  ->  fmov xslot16, d0 ; fmov xslot24, v0.d[1]
--   ldr q0, [sp, #16]  ->  fmov d0, xslot16 ; fmov v0.d[1], xslot24
--                          (the FMOV vector-element encoding only exists for the
--                          top half, so the low 64 bits move as the d register)
--   str d8, [sp, #16]  ->  fmov xslot16, d8        (AAPCS callee-saved spill!)
--   str s0, [sp, #16]  ->  fmov wslot16, s0        (32-bit slot view, like str w0)
--   str h0/b0          ->  umov + bfi (narrow store preserves neighboring bytes)
--   ldr s0/h0/b0       ->  fmov s0, wslot (a scalar write zeroes the register's
--                          upper bits, exactly like the ldr it replaces)
-- Vector pairs (stp/ldp/stnp/ldnp of s/d/q) virtualize per element, and the
-- AAPCS callee-saved NEON prologue/epilogue forms (`str d8, [sp, #-32]!` /
-- `ldr d8, [sp], #32`, `stp d8, d9, [sp, #-16]!` / `ldp d8, d9, [sp], #16`)
-- virtualize at their final-sp-relative offset (tracked via ctx.cumAdj, since
-- the writeback's own sp adjustment is frame setup we drop). NEON forms that
-- cannot be virtualized (multi-structure ld2-4/st2-4, replicate ld1r-4r, and
-- lane-indexed single-element forms on a stack base) are rejected cleanly.

-- Byte width of a bare NEON scalar register (b/h/s/d/q/v name prefix).
local function neonScalarWidth(r)
	local p = string.sub(r.name or "", 1, 1)
	if p == "b" then return 1 elseif p == "h" then return 2 elseif p == "s" then return 4
	elseif p == "d" then return 8 else return 16 end  -- q / v
end

-- A v-element operand (v0.d[1] / v3.b[0] / ...) for a synthesized fmov/umov.
local function vElemReg(num, elem, idx)
	return { kind = "reg", rc = "neon", num = num, width = 128,
		name = "v" .. tostring(num) .. "." .. elem .. "[" .. tostring(idx) .. "]",
		element = { elem = elem, index = idx } }
end

-- Fresh scratch GPR number for the h/b store extract (never collides with slot
-- pseudo-registers, which are always positive: see frame.luau's SLOT_BASE).
local function fscratchNum(ctx)
	ctx.fscratchN = (ctx.fscratchN or 0) + 1
	return -(2000 + ctx.fscratchN)
end
local function gprNum(num, width)
	return { kind = "reg", rc = "gpr", num = num, width = width,
		name = (width == 64 and "x" or "w") .. tostring(num) }
end

-- Sub-width loads virtualized as an extending move out of the slot.
local SUB_LOAD = {
	ldrb   = { size = 1, ext = "uxtb" }, ldurb  = { size = 1, ext = "uxtb" },
	ldrsb  = { size = 1, ext = "sxtb" }, ldursb = { size = 1, ext = "sxtb" },
	ldrh   = { size = 2, ext = "uxth" }, ldurh  = { size = 2, ext = "uxth" },
	ldrsh  = { size = 2, ext = "sxth" }, ldursh = { size = 2, ext = "sxth" },
	ldrsw  = { size = 4, ext = "sxtw" }, ldursw = { size = 4, ext = "sxtw" },
	-- Acquire/exclusive loads model as their plain extending form (stack slots are
	-- thread-local, so the ordering semantics are immaterial here).
	ldarb  = { size = 1, ext = "uxtb" }, ldarh  = { size = 2, ext = "uxth" },
	ldxrb  = { size = 1, ext = "uxtb" }, ldaxrb = { size = 1, ext = "uxtb" },
	ldxrh  = { size = 2, ext = "uxth" }, ldaxrh = { size = 2, ext = "uxth" },
	ldapurb = { size = 1, ext = "uxtb" }, ldapurh = { size = 2, ext = "uxth" },
	ldapursb = { size = 1, ext = "sxtb" }, ldapursh = { size = 2, ext = "sxth" },
	ldapursw = { size = 4, ext = "sxtw" },
}

-- Sub-width stores virtualized as a bitfield insert into the slot (byte size).
local SUB_STORE = {
	strb = 1, sturb = 1, stlrb = 1,
	strh = 2, sturh = 2, stlrh = 2,
}

-- Full-width forms: size comes from the data register width (w=4, x=8).
local FULL_LOAD = { ldr = true, ldur = true, ldar = true, ldapr = true, ldapur = true,
	ldxr = true, ldaxr = true }
local FULL_STORE = { str = true, stur = true, stlr = true }
local PAIR_LOAD = { ldp = true, ldnp = true, ldxp = true, ldaxp = true }
local PAIR_STORE = { stp = true, stnp = true }

-- Pre-scan: total frame size (sum of sp decrements), fp offset (x29 = sp + fpOffset),
-- and whether x29 is established as a frame pointer at all (it may be an ordinary GPR,
-- see the sarcasm-rbpgpr-arm test). The usesFp result lets the transform normalize
-- x29-relative alloca bases/offsets into the sp-relative coordinate space (mirroring
-- x86_64's rbp handling) without mistaking an x29-as-GPR function for a framed one.
-- The 4th return is the FP/SIMD frame info (arm64's counterpart of x86_64's fpInfo):
-- { bytes = 0 (arm64 virtualizes NEON slots instead of materializing clusters),
--   saveBytes = the vector-save reservation for the injected-call save/restore —
--   16 bytes per v0..v31 slot when the function touches any NEON register, else 0 }.
-- `sigDesc` (optional) is the function's entry signature: a float/double argument or
-- an FP return rides in the v registers EVEN when the body never names a NEON
-- register (FP args are typically consumed by a call, an FP return produced, without
-- any NEON instruction in the body), so the vector-save reservation must be active —
-- otherwise an injected runtime call (pollcheck slow path, allocation, ptr-store
-- barrier) could silently clobber an FP argument.
-- Incoming yolo stack-argument state for the CURRENT function (set by analyzeFrame,
-- consumed by rewrite; the same module-state idiom x86_64_frame uses):
--   yoloCount — number of AAPCS stack integer-class arguments in the entry signature
--     (the 9th and later non-FP args; FP args never spill to the stack on arm64: at
--     most 8 pass in v0..v7). Such an argument j (0-based index past x7) arrives at
--     [entry_sp + 8*j] — ABOVE the caller's frame — which sits outside the analyzed
--     body frame, so its reads cannot share the ordinary frame-slot band; the rewrite
--     redirects them to the dedicated yolo band (frame.luau's yoloSlotReg), whose webs
--     the transform seeds from the incoming fast-CC dense stack words.
--   (No yolo.base on arm64: FP/vector instructions can never read a yolo argument —
--   all FP arguments ride v0..v7 — so no materialized area exists and the transform's
--   FP-fill loop no-ops.)
local yoloCount = 0

-- The entry signature's class for each yolo slot (analyzeFrame fills it alongside
-- yoloCount): yoloArgTypes[i] = the declared class of the (8+i)-th integer-class
-- argument (sig.luau classes; 7 = TYPE_PTR). The store direction needs it: a store
-- into a POINTER-class incoming slot is rejected fail-closed (a raw store would
-- redefine the slot's intval web while the seeded capability lower stays stale —
-- an incoherent (value, capability) pair), while a scalar slot's web is freely
-- redefinable (the store writes the caller's outgoing window word the argument
-- rode in on — bounded memory, well-defined).
local yoloArgTypes = {}

-- Per-statement net sp adjustment for the CURRENT function (analyzeFrame fills it
-- from the CFG fixpoint in computeDepths, and both the rewrite's frame-coordinate
-- keying and the transform's callsite marshalling — via the yolo context's
-- stackBase hook — read it). Maps statement -> the cumulative sp adjustment
-- (frame.luau/spAdjustmentOf convention: positive = sp lowered) at WHICH that
-- statement executes: sp = entry_sp - cumAdj. The frame-slot band is keyed
-- relative to the DEEPEST sp (entry_sp - frameSize), so a statement's sp-relative
-- accesses need the depth term (frameSize - cumAdj) to land on the same keys at
-- every depth — the same address always keys the same slot web.
local cumAdjByStmt = {}
local curFrameSize = 0

-- Per-statement frame-pointer ANCHOR COORDINATE for the CURRENT function
-- (analyzeFrame fills it from the same CFG fixpoint that fills cumAdjByStmt).
-- The anchor coordinate is the frame coordinate — relative to the deepest sp,
-- entry_sp - frameSize — of the byte x29 NAMES, so an access [x29, #off] keys
-- the slot webs at anchor + off (with the same width/alignment rules the
-- sp-relative keying applies to the coordinate). The derivation: an
-- establishment `mov x29, sp` executing at depth D (sp = entry_sp - D there)
-- sets x29 = entry_sp - D, so the byte x29 names sits at frame coordinate
-- frameSize - D; `add x29, sp, #imm` at depth D sets x29 = entry_sp - D + imm,
-- so the anchor is frameSize - D + imm. For the gcc/clang idioms the
-- establishment runs AT the deepest sp (D = frameSize): the anchor is then 0
-- (`mov x29, sp`) or imm (`add x29, sp, #imm`) — exactly the fpOffset keying
-- the pre-anchor pass used, so every establishment-at-deepest shape keys
-- byte-identically (the fpoff/fpgcc corpus shapes pin this). A body that
-- establishes x29 and THEN lowers sp further (the fprst shape) keys its x29
-- accesses at the TRUE coordinate instead of the fpOffset assumption, which
-- makes an x29 spelling and an sp spelling of one physical byte key ONE web
-- instead of two (the round-4 review repro: at the fpOffset keying the store
-- via x29 and the post-`mov sp, x29` reload via sp landed on different webs —
-- a silent unseeded-web read, not a rejection).
--
-- Three states (a numeric coordinate | FP_ANCHOR_SYNTH | FP_ANCHOR_POISON):
--   FP_ANCHOR_SYNTH — no body establishment has executed on this path: x29
--     still holds the SYNTHESIZED prologue's frame pointer. (That pointer is
--     derivable: arm64_render's prologue ALWAYS emits `add x29, sp,
--     layout.fpOff`, and computeLayout sets fpOff = layout.total - 16, so the
--     synthesized x29 = entry_sp - total + total - 16 = entry_sp - 16 — body
--     coordinate frameSize - 16, independent of layout.total.) x29-based
--     frame-slot accesses under this state reject fail-closed: without a body
--     establishment the author's x29 intent is not expressible in the body's
--     own coordinate space, and keying it at the bare displacement (the
--     pre-anchor behavior) silently guesses.
--   FP_ANCHOR_POISON — the paths reaching the statement disagree: conflicting
--     establishments on different paths, or a path that bypasses the
--     establishment and carries FP_ANCHOR_SYNTH into a join with a numeric
--     anchor. Unprovable — rejects fail-closed.
-- `mov sp, x29` / `add sp, x29, #imm` leave the anchor untouched (the reset
-- moves sp, not x29); the reset's post-reset DEPTH is frameSize - anchor (minus
-- the add form's immediate) — the same value the round-3
-- reset machinery derived as establishmentDepth - delta, now expressed through
-- the one anchor both consumers share.
-- Unreachable statements (no CFG path reaches them) carry no entry: like the
-- depth map's `or frameSize` fallback they execute never, and the rewrite
-- falls back to the pre-anchor fpOffset keying for them, reproducing today's
-- dead-code keys exactly.
local FP_ANCHOR_SYNTH = "synth"
local FP_ANCHOR_POISON = "poison"
-- A proven single-register fp-restore pop (`ldr x29,[sp],#imm`) executed on
-- every path reaching the statement: the modeled x29 still keys the body's own
-- anchor, but the HARDWARE x29 now holds the CALLER's frame pointer (the pop
-- loaded it from the saved-fp slot, which is not part of this frame's
-- coordinate space). Any x29-relative access after the pop would be checked
-- against the body's slot web while the hardware access lands in the CALLER's
-- frame - a silent cross-frame read/write. Fail closed: the popped state
-- rejects x29-based accesses and address derivations with a clean message
-- (re-establish x29 with `mov x29, sp` if the body needs a frame base after
-- the pop). Absorbing under join, exactly like POISON.
local FP_ANCHOR_POPPED = "popped"
local fpAnchorCoordByStmt = {}

-- Per-statement acceptance of the single-register frame-pointer restore pop
-- (`ldr x29,[sp],#imm`) for the CURRENT function (analyzeFrame fills it from the
-- fpPushes provenance pass below): a pop-shaped statement is accepted ONLY when
-- the body contains an earlier push of x29 whose saved slot the pop's depth
-- provably matches (the exact mirrored-epilogue shape). The rewrite's writeback
-- arm consults this map; a pop-shaped statement absent from it rejects
-- fail-closed.
local fpPopProvenance = {}

-- The outgoing-word depth term for the transform's callsite marshalling: the
-- frame coordinate of the word at [sp + 8*w] executed by statement `stmt` is
-- 8*w + stackBase(stmt), where stackBase(stmt) = frameSize - cumAdj(stmt) — the
-- statement's net sp elevation above the deepest sp. At the deepest sp
-- (cumAdj = frameSize) the term is 0: the callsite keys are identical to the
-- pre-depth-aware pass. Returns nil for a statement the rewrite never saw (the
-- caller keys it at the plain, depth-free band — the pre-depth-aware behavior).
function arm64_frame.stackBaseOf(stmt)
	local c = cumAdjByStmt[stmt]
	if c == nil then return nil end
	return curFrameSize - c
end

-- The frame-anchor coordinate at `stmt`, for the ONE other x29-based
-- sp-coordinate consumer: arm64_codegen's region redirect normalizes an
-- `add xD, x29, #imm` alloca-base computation into the sp-relative coordinate
-- space (arm64_codegen's stackOff). Returns the numeric anchor coordinate, or
-- nil when it is not provably numeric (no entry — unreachable statement — or
-- the FP_ANCHOR_SYNTH / FP_ANCHOR_POISON states): the redirect then offers no
-- x29 normalization (it stays sp-direct — the documented round-1/2 limitation)
-- rather than guessing at the fpOffset assumption.
function arm64_frame.fpAnchorCoordOf(stmt)
	local a = fpAnchorCoordByStmt[stmt]
	if a == nil or a == FP_ANCHOR_SYNTH or a == FP_ANCHOR_POISON
		or a == FP_ANCHOR_POPPED then return nil end
	return a
end

-- The signed sp adjustment a statement performs: `sub sp` allocates (+), `add sp`
-- releases (-), a writeback memory operand applies sp := sp +/- index (signed),
-- and the fp restores — `mov sp, x29` ("reset") and `add sp, x29, #imm`
-- ({ reset = imm }) — restore ABSOLUTELY to the frame pointer's own depth below
-- entry (the add form lands imm bytes BELOW the byte x29 names: sp = x29 + imm
-- is depth frameSize - fpAnchorCoord - imm). The anchor derives from the body's
-- own frame-pointer establishment — NOT from fpOffset, which is only correct
-- when x29 was established at the deepest sp (see the anchor derivation above).
-- Consumed by computeDepths (the per-statement CFG depths) and by the rewrite's
-- NEON writeback placement.
local function spAdjustmentOf(st)
	local m = string.lower(st.mnemonic)
	local ops = st.operands
	if (m == "sub" or m == "add") and ops[1] and isSp(ops[1]) and ops[2] and isSp(ops[2])
		and ops[3] and ops[3].kind == "imm" then
		local v = immVal(ops[3])
		return (m == "sub") and v or -v
	end
	if m == "mov" and ops[1] and isSp(ops[1]) and ops[2] and ops[2].name == "x29" then
		return "reset"
	end
	-- `add sp, x29, #imm`: the same absolute restore with an immediate offset
	-- (sp = x29 + imm lands imm bytes BELOW the byte x29 names; an immediate
	-- operand only — a register offset's depth is unprovable and stays
	-- rejected, exactly like a register-valued establishment).
	if m == "add" and ops[1] and isSp(ops[1]) and ops[2] and ops[2].name == "x29"
		and ops[3] and ops[3].kind == "imm" then
		return { reset = immVal(ops[3]) }
	end
	local adj = 0
	for _, o in ops do
		if o.kind == "mem" and o.base and o.base.name == "sp" and o.writeback then
			adj = adj - immVal(o.index)
		end
	end
	return adj
end

-- The frame-pointer establishment a statement performs, as the DELTA its x29
-- gains over the sp it executes at: 0 for `mov x29, sp`, the immediate for
-- `add x29, sp, #imm`, nil for anything else (including `add x29, sp, <reg>`,
-- which analyzeFrame rejects before the fixpoint runs). Mirrors the
-- establishment scan in analyzeFrame.
local function fpEstablishDeltaOf(st)
	local m = string.lower(st.mnemonic)
	local ops = st.operands
	if m == "mov" and ops[1] and ops[1].name == "x29" and ops[2] and ops[2].name == "sp" then
		return 0
	end
	if m == "add" and ops[1] and ops[1].name == "x29" and ops[2] and ops[2].name == "sp"
		and ops[3] and ops[3].kind == "imm" then
		return immVal(ops[3])
	end
	return nil
end

-- Join two anchor states at a CFG merge: equal states keep (numeric or both
-- SYNTH); anything else — differing numerics, or a SYNTH-vs-numeric mix (one
-- path established x29, the other still carries the synthesized prologue's
-- fp) — poisons, and poison stays poison.
local function joinAnchor(a, b)
	if a == FP_ANCHOR_POISON or b == FP_ANCHOR_POISON then return FP_ANCHOR_POISON end
	-- POPPED is absorbing too: one path already restored the caller's fp into
	-- the hardware x29, so a merged path cannot trust any inherited anchor.
	if a == FP_ANCHOR_POPPED or b == FP_ANCHOR_POPPED then return FP_ANCHOR_POPPED end
	if a == b then return a end
	return FP_ANCHOR_POISON
end

-- The net sp depth at every statement, computed over the CFG instead of the
-- statement order: depth(entry) = 0, `sub/add sp` and pre/post-index writeback
-- adjustments accumulate (spAdjustmentOf), and classify's branch targets merge
-- depths at their labels. The LINEAR walk is wrong whenever a label is reached
-- by a branch from a different linear position (gcc's early-exit epilogues: the
-- `cbz x0, .L4` target sits AFTER the main path's mid-body pop in the file, but
-- executes at the branch site's depth) — and the depth-aware frame-coordinate
-- keying would then key (or reject) those accesses at a depth they never run at.
-- Labels are transparent (they take the depth of the next instruction); a label
-- whose incoming paths disagree on the depth is an sp imbalance — the code's
-- epilogue would misbehave on one of the paths — and is rejected cleanly rather
-- than keyed at an unprovable depth. Statements no CFG path reaches (dead code
-- after an unconditional branch/return) keep the pre-depth-aware keying: they
-- execute never, and assuming the deepest sp reproduces the raw-displacement
-- keys exactly.
--
-- `resetDepth` is the frame-pointer anchor depth (the depth below entry sp sits
-- at after a `mov sp, x29` restore; = frameSize - fpAnchorCoord — see
-- analyzeFrame). The survey pass passes nil: a restore then propagates the
-- statement's own depth through untouched, which is enough to LOCATE each
-- frame-pointer establishment's depth — the real anchor is derived from those
-- depths and fed back into the depth pass proper.
--
-- The SAME traversal propagates the per-statement anchor state (returned as the
-- 3rd value): entry = FP_ANCHOR_SYNTH (the synthesized prologue's fp), an
-- establishment statement at depth D redefines it to frameSize - D + delta,
-- everything else inherits, and a CFG merge joins with joinAnchor (equal keep,
-- anything differing poisons). The anchor never feeds back into the depths —
-- the depth transfer is exactly the pre-anchor one — so both passes compute
-- byte-identical depths to the pre-anchor pass; only the extra state is new.
local function computeDepths(body, frameSize, resetDepth)
	local n = #body
	local labelIdx = {}
	for i, st in body do
		if st.kind == "label" then labelIdx[st.name] = i end
	end
	local function nextInsn(j)
		while j <= n do
			if body[j].kind == "insn" then return j end
			j += 1
		end
		return nil
	end
	-- Local-subroutine marks (localcall.luau): a marked local ret is a branch
	-- to the clone's continuations, but it resumes them with the CLONE ENTRY's
	-- state — the clone's own frame machinery (its stp/ldr prologue-epilogue
	-- pair, its sub/add, its own frame-pointer establishment) is dropped
	-- exactly like a top-level frame, so the real sp never moved inside the
	-- clone and the continuation executes at the CALLSITE's depth with the
	-- caller's frame-pointer anchor. Map each local ret to its clone entry's
	-- first insn index; also collect, per clone entry insn, the local rets that
	-- override from it — the fixpoint re-evaluates them whenever the entry's
	-- state changes (the entry is not a CFG predecessor of the ret).
	local localRetEntryOf = {}
	local localRetsByEntry = {}
	for i, st in body do
		if st.kind == "insn" and st.localRet then
			local e = labelIdx[st.localRet.entry]
			if e then
				local ei = nextInsn(e + 1)
				if ei then
					localRetEntryOf[i] = ei
					if not localRetsByEntry[ei] then localRetsByEntry[ei] = {} end
					table.insert(localRetsByEntry[ei], i)
				end
			end
		end
	end
	local depth = {}
	local anchor = {}
	local queue = {}
	local conflict = nil
	local function set(i, d, a)
		if depth[i] == nil then
			depth[i] = d
			anchor[i] = a
			table.insert(queue, i)
		elseif depth[i] ~= d then
			-- a depth disagreement is an sp imbalance — recorded (and rejected
			-- by the caller before anything keys off these maps); the first
			-- arrival's depth/anchor stay in place
			if conflict == nil then conflict = i end
		else
			-- a same-depth re-arrival (a CFG merge) joins the anchor. If the
			-- join CHANGED the anchor — a re-arrival whose state disagrees
			-- with what this statement already carries poisons it — the
			-- statement was ALREADY processed once and its successors were
			-- propagated with the stale pre-join anchor: requeue it so the
			-- joined state re-propagates (the join poisons, and poison must
			-- reach the successors, not just statements first visited after
			-- the merge). Termination: depths never change after the first
			-- assignment, and POISON is absorbing under joinAnchor, so each
			-- statement's anchor transitions at most once (non-poison →
			-- poison) — at most one extra visit per statement.
			local joined = joinAnchor(anchor[i], a)
			if joined ~= anchor[i] then
				anchor[i] = joined
				table.insert(queue, i)
				-- A clone entry's anchor changed: re-evaluate its local rets
				-- (their override reads this state; see above). Only when the
				-- ret's own flow has already reached it (a ret with no depth
				-- has not been processed; its own propagation from the entry
				-- will read the converged state).
				for _, lr in (localRetsByEntry[i] or {}) do
					if depth[lr] ~= nil then table.insert(queue, lr) end
				end
			end
		end
	end
	local first = nextInsn(1)
	if first then set(first, 0, FP_ANCHOR_SYNTH) end
	while #queue > 0 do
		local i = table.remove(queue)
		local st = body[i]
		local c = isa.classify(st)
		local adj = spAdjustmentOf(st)
		local dIn = depth[i] or 0
		local aIn = anchor[i]
		local delta = fpEstablishDeltaOf(st)
		local dOut, aOut
		if delta then
			-- establishment: x29 := entry_sp - dIn + delta, and the byte it
			-- names sits at frame coordinate frameSize - dIn + delta. sp is
			-- untouched (the depth propagates unchanged).
			dOut = dIn
			aOut = frameSize - dIn + delta
		elseif adj == "reset" or (type(adj) == "table" and adj.reset ~= nil) then
			-- `mov sp, x29` / `add sp, x29, #imm` restore absolutely: sp := x29
			-- (+ the add form's immediate), and x29 names the byte at the anchor
			-- coordinate, so the post-restore depth is frameSize - fpAnchorCoord
			-- (minus the add form's immediate — imm bytes BELOW the byte x29
			-- names). The anchor is UNTOUCHED (the reset moves sp, not x29). The
			-- survey pass (resetDepth nil) propagates the statement's own depth
			-- instead — it exists only to locate the frame-pointer
			-- establishment's depth, and the real anchor replaces this value in
			-- the depth pass below.
			dOut = (resetDepth ~= nil) and (resetDepth - ((type(adj) == "table") and adj.reset or 0)) or dIn
			aOut = aIn
		else
			dOut = dIn + adj
			aOut = aIn
			-- The single-register fp-restore pop (`ldr x29,[sp],#imm`, post-index,
			-- positive imm): the mirrored-epilogue teardown the mem arms drop
			-- (with PROVENANCE enforced there). The modeled anchor would key the
			-- body's own byte, but the HARDWARE x29 now holds the CALLER's frame
			-- pointer — mark the anchor POPPED so every later x29-based access
			-- and address derivation rejects fail-closed (see FP_ANCHOR_POPPED).
			-- A later `mov x29, sp` / `add x29, sp, #imm` establishment overrides
			-- this state (the delta arm runs first).
			do
				local mm = string.lower(st.mnemonic)
				local mops = st.operands
				if mm == "ldr" and mops[1] and mops[1].kind == "reg"
					and mops[1].name == "x29" and #mops >= 2
					and mops[2].kind == "mem" and mops[2].base
					and mops[2].base.name == "sp" and mops[2].writeback == "post"
					and mops[2].index and mops[2].index.kind == "imm"
					and (mops[2].index.value or tonumber(mops[2].index.text) or 0) > 0 then
					aOut = FP_ANCHOR_POPPED
				end
			end
		end
		-- Local-ret state override (localcall.luau): the clone's ret resumes
		-- its continuations at the CLONE ENTRY's depth/anchor — the clone's
		-- own frame machinery is dropped exactly like a top-level frame. The
		-- entry's state always exists by the time the ret is processed (the
		-- ret is reachable only through the clone-internal flow, which starts
		-- at the entry), and the localRetsByEntry re-enqueue above re-runs
		-- the ret when the entry's anchor is later joined/poisoned.
		local ei = localRetEntryOf[i]
		if ei and depth[ei] ~= nil then
			dOut = depth[ei]
			aOut = anchor[ei]
		end
		if c.fallsThrough then
			local ni = nextInsn(i + 1)
			if ni then set(ni, dOut, aOut) end
		end
		if c.targets then
			for _, t in c.targets do
				local li = labelIdx[t]
				if li then
					local ti = nextInsn(li + 1)
					if ti then set(ti, dOut, aOut) end
				end
				-- a branch target that names no label in this body left the
				-- function — validateBody rejected it before this pass ran.
			end
		end
	end
	return depth, conflict, anchor
end

function arm64_frame.analyzeFrame(body, sigDesc)
	local frameSize, fpOffset, usesFp = 0, 0, false
	local usesNeon = false
	-- Fresh per-function state: the depth and anchor maps are refilled below (the
	-- CFG fixpoint) and the yolo slot classes come from the entry signature scan
	-- below.
	cumAdjByStmt = {}
	fpAnchorCoordByStmt = {}
	fpPopProvenance = {}
	yoloArgTypes = {}
	-- The body's frame-pointer establishments (`mov x29, sp` / `add x29, sp, #imm`)
	-- and its `mov sp, x29` / `add sp, x29, #imm` restores, collected in the scan
	-- below. A restore's post-restore depth is the establishment's OWN depth minus
	-- the establishment delta (x29 = entry_sp - depth + delta at the establishment,
	-- so sp := x29 [+ imm] lands at depth - delta [- imm]) — NOT frameSize -
	-- fpOffset, which equals that only when x29 was established at the deepest sp
	-- (the gcc idiom). See the anchor derivation below.
	--
	-- The scan also collects the body's PUSHES of the frame pointer — the prologue
	-- idioms `stp x29,x30,[sp,#-N]!` (the pair push) and `str x29,[sp,#-N]!` (the
	-- single push) — as fpPushes. A single-register fp-restore pop (`ldr
	-- x29,[sp],#imm`) is accepted only with PROVENANCE: a push earlier in the body
	-- whose saved slot the pop's depth provably matches (the rewrite checks both,
	-- below). Without a matching push the slot's content is not provable and the
	-- pop is rejected fail-closed.
	local fpEstablish = {}
	local fpResetStmt = nil
	local fpResetIdx = nil
	local fpPushes = {}
	if sigDesc then
		if sigDesc.retTypes[1] and sig.isFpClass(sigDesc.retTypes[1]) then
			usesNeon = true
		else
			for _, t in (sigDesc.argTypes or {}) do
				if sig.isFpClass(t) then
					usesNeon = true
					break
				end
			end
		end
	end
	for i, st in body do
		if st.kind == "insn" then
			local m = string.lower(st.mnemonic)
			local ops = st.operands
			if m == "sub" and ops[1] and ops[1].name == "sp" and ops[2] and ops[2].name == "sp" then
				frameSize += math.abs(immVal(ops[3]))
			elseif m == "mov" and ops[1] and ops[1].name == "x29" and ops[2] and ops[2].name == "sp" then
				fpOffset = 0
				usesFp = true
				table.insert(fpEstablish, { st = st, idx = i, delta = 0 })
			elseif m == "add" and ops[1] and ops[1].name == "x29" and ops[2] and ops[2].name == "sp" then
				if not ops[3] or ops[3].kind ~= "imm" then
					err.at(st, "frame-pointer establishment with a register-valued offset is"
						.. " not supported (its depth below entry is not provable; use"
						.. " `mov x29, sp` or `add x29, sp, #imm`): " .. (st.raw or st.mnemonic))
				end
				fpOffset = immVal(ops[3])
				usesFp = true
				table.insert(fpEstablish, { st = st, idx = i, delta = immVal(ops[3]) })
			elseif m == "mov" and ops[1] and isSp(ops[1]) and ops[2] and ops[2].name == "x29" then
				-- `mov sp, x29` ("reset"): an absolute restore whose depth comes
				-- from the frame-pointer anchor, not from this statement.
				-- Remember it for the anchor derivation below.
				fpResetStmt = st
				fpResetIdx = i
			elseif m == "add" and ops[1] and isSp(ops[1]) and ops[2] and ops[2].name == "x29" then
				-- `add sp, x29, #imm`: the same absolute restore with an immediate
				-- offset (see spAdjustmentOf). A register offset is unprovable —
				-- reject fail-closed, exactly like a register-valued establishment.
				if not ops[3] or ops[3].kind ~= "imm" then
					err.at(st, "sp restore from x29 with a register-valued offset is"
						.. " not supported (its depth below entry is not provable; use"
						.. " `add sp, x29, #imm`): " .. (st.raw or st.mnemonic))
				end
				fpResetStmt = st
				fpResetIdx = i
			elseif m == "stp" or m == "str" then
				-- A PUSH of the frame pointer: `stp x29,x30,[sp,#-N]!` (the pair
				-- prologue) or `str x29,[sp,#-N]!` (the single prologue) — the
				-- pre-index sp-relative saves of x29. Recorded as provenance for
				-- the single-register fp-restore pops (the writeback arm below);
				-- the pair push itself stays pure dropped frame setup, exactly as
				-- before.
				local pushMem = nil
				for _, o in ops do if o.kind == "mem" then pushMem = o break end end
				if pushMem and pushMem.base and pushMem.base.name == "sp"
					and pushMem.writeback == "pre" and pushMem.index
					and pushMem.index.kind == "imm" and immVal(pushMem.index) < 0
					and ops[1] and ops[1].kind == "reg" and ops[1].name == "x29" then
					table.insert(fpPushes, { st = st, idx = i, amt = -immVal(pushMem.index) })
				end
				for _, o in ops do
					if o.kind == "mem" and o.base and o.base.name == "sp" and o.writeback == "pre" then
						frameSize += math.abs(immVal(o.index))
					end
				end
			else
				for _, o in ops do
					if o.kind == "mem" and o.base and o.base.name == "sp" and o.writeback == "pre" then
						frameSize += math.abs(immVal(o.index))
					end
				end
			end
			if not usesNeon then
				for _, o in ops do
					if (o.kind == "reg" and o.rc == "neon") or o.kind == "reglist" then
						usesNeon = true
						break
					end
				end
			end
		end
	end
	local fpInfo = { bytes = 0, saveBytes = usesNeon and (32 * 16) or 0 }
	-- The frame-pointer ANCHOR COORDINATE: the frame coordinate of the byte the
	-- body's own frame pointer names, derivable ONLY from the body's
	-- establishment of x29. `mov x29, sp` executing at depth D names the byte at
	-- coordinate frameSize - D; `add x29, sp, #imm` at depth D names the byte at
	-- frameSize - D + imm (x29 = entry_sp - D + imm there). A `mov sp, x29`
	-- restore then puts sp back at the anchor's depth — frameSize minus the
	-- coordinate (the round-3 model's establishmentDepth - delta, now expressed
	-- through the coordinate the x29 keying shares). Keying the restore at
	-- fpOffset instead is correct only in the gcc spelling (`mov x29, sp` at the
	-- deepest sp, delta 0): when the body establishes the frame pointer and THEN
	-- lowers sp further, the restore must return to the establishment's depth,
	-- and keying it at the deepest sp silently miskeys every post-restore access
	-- (a reload that reads the same address a pre-restore store wrote keys a
	-- different slot web — a silent miscompile, not a rejection).
	--
	-- The anchor needs the establishment's depth, which the depth pass computes —
	-- but the depth pass needs the anchor for the restore's out-depth. Two passes:
	-- a survey pass that propagates depth THROUGH a restore untouched (enough to
	-- locate each establishment's depth), then the real pass with the anchor. The
	-- survey's establishment depths are re-checked against the real pass and any
	-- disagreement rejects: the anchor must be stable or it is not provable.
	-- Bodies with no `mov sp, x29` restore skip all of this — the anchor never
	-- feeds their depth map, and their x29 keying comes purely from the
	-- per-statement anchor propagation below.
	local fpAnchorCoord = nil
	local survey = nil
	if fpResetStmt then
		survey = computeDepths(body, frameSize, nil)
		for _, e in fpEstablish do
			local d = survey[e.idx]
			if d ~= nil then
				local a = frameSize - d + e.delta
				if fpAnchorCoord ~= nil and fpAnchorCoord ~= a then
					err.at(e.st, "conflicting frame-pointer establishments (x29 would sit at"
						.. " different depths below entry on different paths, so an sp restore from x29"
						.. " has no provable depth): " .. (e.st.raw or e.st.mnemonic))
				end
				fpAnchorCoord = a
			end
		end
		if fpAnchorCoord == nil then
			if #fpEstablish == 0 then
				err.at(fpResetStmt, "sp restore from x29 requires the function to establish its"
					.. " own frame pointer (establish x29 with `mov x29, sp` or"
					.. " `add x29, sp, #imm`): " .. (fpResetStmt.raw or fpResetStmt.mnemonic))
			end
			err.at(fpResetStmt, "the frame-pointer establishment is unreachable (no CFG path"
				.. " reaches it), so the sp restore from x29 has no provable depth: "
				.. (fpResetStmt.raw or fpResetStmt.mnemonic))
		end
	end
	-- The per-statement sp depths (the CFG fixpoint above): keyed by statement
	-- identity, consumed by the rewrite (frame coordinates) and — through the
	-- yolo context's stackBase hook — by the transform's callsite marshalling.
	-- The fixpoint's third return is the per-statement anchor state the x29
	-- keying consumes; the reset's out-depth is the survey-derived anchor's
	-- depth (frameSize - fpAnchorCoord) — the same value the pre-anchor pass
	-- used, so the depths here are identical to it.
	local depths, depthConflict, anchors =
		computeDepths(body, frameSize, fpAnchorCoord and (frameSize - fpAnchorCoord) or nil)
	if depthConflict then
		err.at(body[depthConflict], "sp is at different depths on different paths"
			.. " reaching this instruction (an sp imbalance — the epilogue would"
			.. " restore the wrong sp on one of them, and the frame model cannot"
			.. " key its stack accesses); balance the sub/add sp on every path: "
			.. (body[depthConflict].raw or body[depthConflict].mnemonic or "?"))
	end
	if fpResetStmt then
		-- Anchor stability: the real pass must still place every reachable
		-- establishment at the depth the survey pass derived the anchor from.
		-- (Reachability is identical between the passes — the traversal visits
		-- the same statements — so the nil pattern matches.) A disagreement
		-- means the restore feeds back into the establishment's depth and no
		-- fixed anchor exists; rejecting is fail-closed.
		for _, e in fpEstablish do
			if survey[e.idx] ~= depths[e.idx] then
				err.at(e.st, "the frame-pointer establishment's depth is not stable across the"
					.. " sp restore from x29 (the restore feeds back into the establishment's"
					.. " depth, so no provable anchor exists): " .. (e.st.raw or e.st.mnemonic))
			end
		end
		-- The restore itself must see ONE provable anchor: the propagated state
		-- at the restore statement is what the x29 keying would use for the
		-- post-restore depth. FP_ANCHOR_POISON (conflicting establishments
		-- across paths, or a path that bypasses the establishment and carries
		-- the synthesized prologue's fp into the join) and FP_ANCHOR_SYNTH (no
		-- establishment on any path reaching the restore) both leave the
		-- restore's depth unprovable — reject fail-closed with the round-3
		-- messages (the survey checks above fire first for the shapes they
		-- cover, so these cover exactly the path-divergence shapes).
		local ra = anchors[fpResetIdx]
		if ra == FP_ANCHOR_POISON then
			err.at(fpResetStmt, "conflicting frame-pointer establishments (x29 would sit at"
				.. " different depths below entry on different paths, so an sp restore"
				.. " from x29 has no provable depth): " .. (fpResetStmt.raw or fpResetStmt.mnemonic))
		elseif ra == FP_ANCHOR_SYNTH then
			err.at(fpResetStmt, "sp restore from x29 requires the function to establish its"
				.. " own frame pointer (establish x29 with `mov x29, sp` or"
				.. " `add x29, sp, #imm`): " .. (fpResetStmt.raw or fpResetStmt.mnemonic))
		end
	end
	-- Single-register fp-restore pop PROVENANCE (`ldr x29,[sp],#imm`): the exact
	-- mirrored-epilogue shape. For each pop-shaped statement, the body must contain
	-- an EARLIER push of x29 (fpPushes — the pair prologue `stp x29,x30,[sp,#-N]!`
	-- or the single `str x29,[sp,#-N]!`; the latter stays rejected as a memory
	-- access, so in an accepted function only the pair push can carry provenance)
	-- whose saved slot the pop's depth provably matches: the push lowers sp by amt,
	-- so the pop must execute at depth depthAtPush + amt — the pop then pops
	-- exactly the slot the push pushed, and the slot it reads IS the frame's x29
	-- save slot (both spellings of one condition: the pop's coordinate
	-- frameSize - depth equals the push slot's coordinate frameSize -
	-- depthAtPush - amt). The pop must ALSO be a full-frame epilogue pop (its
	-- immediate equals the depth it executes at — sp returns to entry sp, the
	-- shape every single fp pop in this idiom family has) — or, INSIDE A
	-- LOCALCALL CLONE (st.localClone, localcall.luau), the clone-shaped variant:
	-- the pop's immediate equals its depth MINUS the clone entry's depth (sp
	-- returns to the callsite's sp — the clone's prologue pushed its window on
	-- top of the caller's frame, and the pop undoes exactly that window). The
	-- matching push must live in the SAME frame context (top level with a
	-- top-level pop, the same clone id with a clone pop) so a clone's pop cannot
	-- be proven by a foreign statement's push. Anything else (no push, a push
	-- after the pop, a depth mismatch — e.g. a pop of push+extra after a
	-- further `sub sp`, or a partial pop) leaves the slot's content unprovable or
	-- the shape un-epilogue, and the rewrite rejects the pop fail-closed (the
	-- statement is absent from fpPopProvenance).
	-- Clone-entry depths (for the clone-shaped pop condition above): clone id
	-- -> the depth at the clone's entry (the first insn after the clone's entry
	-- label — the depth the localCall jumped the clone in at, i.e. the
	-- callsite's depth). Derived from the clone rets' own localRet marks (every
	-- clone has at least one ret — the fall-off validation rejects otherwise),
	-- which carry both the entry label name and the clone id.
	local cloneEntryDepth = nil
	if #fpPushes > 0 then
		local bodyIdxOf = {}
		for i, st in body do bodyIdxOf[st] = i end
		-- Clone-entry depth lookup needs the body's label index (the rets carry
		-- the clone entry LABEL name): index label -> first insn after it.
		local entryInsnOf = {}
		for i, st in body do
			if st.kind == "label" and entryInsnOf[st.name] == nil then
				local j = i + 1
				while j <= #body and body[j].kind ~= "insn" do j += 1 end
				if j <= #body then entryInsnOf[st.name] = j end
			end
		end
		for i, st in body do
			if st.kind == "insn" and st.localRet and st.localRet.clone ~= nil then
				local j = entryInsnOf[st.localRet.entry]
				if j and depths[j] ~= nil then
					if cloneEntryDepth == nil then cloneEntryDepth = {} end
					cloneEntryDepth[st.localRet.clone] = depths[j]
				end
			end
		end
		for i, st in body do
			if st.kind == "insn" then
				local m = string.lower(st.mnemonic)
				local ops = st.operands
				local mem = nil
				for _, o in ops do if o.kind == "mem" then mem = o break end end
				if m == "ldr" and mem and mem.base and mem.base.name == "sp"
					and mem.writeback == "post" and mem.index and mem.index.kind == "imm"
					and immVal(mem.index) > 0
					and ops[1] and ops[1].kind == "reg" and ops[1].name == "x29" then
					local d = depths[i]
					if d ~= nil and d == immVal(mem.index) then
						for _, p in fpPushes do
							if bodyIdxOf[p.st] < i and p.st.localClone == st.localClone
								and depths[p.idx] ~= nil
								and depths[p.idx] + p.amt == d then
								fpPopProvenance[st] = true
								break
							end
						end
					elseif d ~= nil and st.localClone ~= nil and cloneEntryDepth ~= nil
						and cloneEntryDepth[st.localClone] ~= nil then
						-- The clone-shaped full-window pop: sp returns to the clone
						-- entry's depth (the callsite's sp).
						local ed = cloneEntryDepth[st.localClone]
						if d - immVal(mem.index) == ed then
							for _, p in fpPushes do
								if bodyIdxOf[p.st] < i and p.st.localClone == st.localClone
									and depths[p.idx] ~= nil
									and depths[p.idx] + p.amt == d then
									fpPopProvenance[st] = true
									break
								end
							end
						end
					end
				end
			end
		end
	end
	for i, st in body do
		if st.kind == "insn" then
			-- Unreachable statements (no CFG path reaches them — dead code after
			-- an unconditional branch/return) assume the deepest sp: they execute
			-- never, and it reproduces the pre-depth-aware raw-displacement keys.
			cumAdjByStmt[st] = depths[i] or frameSize
			-- Unreachable statements get no anchor entry: the rewrite falls back
			-- to the pre-anchor fpOffset keying for them, reproducing today's
			-- dead-code keys exactly (they execute never, so any keying is
			-- unobservable — the fallback keeps dead code byte-identical).
			fpAnchorCoordByStmt[st] = anchors[i]
		end
	end
	-- Count the entry signature's AAPCS STACK integer-class arguments: the non-FP
	-- args whose ordinal among the integer args reaches yoloRegCount (8 = x0..x7;
	-- mirrors x86_64_frame's yoloCount scan). FP args pass in v0..v7 and never on
	-- the stack, so only integer-class args contribute.
	yoloCount = 0
	yoloArgTypes = {}
	local yoloInfo = nil
	if sigDesc and sigDesc.argTypes then
		local ordinal = 0
		for _, t in sigDesc.argTypes do
			if not sig.isFpClass(t) then
				if ordinal >= 8 then
					yoloArgTypes[yoloCount] = t
					yoloCount += 1
				end
				ordinal += 1
			end
		end
	end
	-- ALWAYS non-nil on arm64 (count may be 0): the stackBase hook must be
	-- available to the shared transform's callsite marshalling for EVERY arm64
	-- function — a call at a non-deepest depth needs the depth term in its
	-- outgoing-word keys even when the function declares no stack arguments (the
	-- hook is the arm64-only marker; x86_64's yolo info carries no stackBase, so
	-- the shared code keys x86_64 callsites exactly as before). The other fields
	-- stay the documented shape: no base (FP reads impossible — the transform's
	-- FP-fill loop no-ops) and no bytes (no materialized area).
	yoloInfo = { count = yoloCount, fpRead = {}, base = nil, bytes = 0,
		stackBase = arm64_frame.stackBaseOf }
	curFrameSize = frameSize
	return frameSize, fpOffset, usesFp, fpInfo, yoloInfo
end

-- The vector-save reservation arm64 uses when a function's v registers must be
-- preserved across an injected runtime call (16 bytes per v0..v31 slot). The
-- transform forces this reservation for FP-signature functions even when the body
-- touches no NEON register (see transform.luau).
arm64_frame.VEC_SAVE_BYTES = 32 * 16

-- The signed sp adjustment a statement performs, for ctx.cumAdj (the cumulative
-- total of sp adjustments seen so far in body order): `sub sp` allocates (+),
-- `add sp` releases (-), a writeback memory operand applies sp := sp +/- index
-- (signed), and `mov sp, x29` restores absolutely to the frame pointer's own
-- depth below entry ("reset"; see spAdjustmentOf). Used to place NEON
-- callee-saved writeback saves at their final-sp-relative slot offset.
-- Emit a constructed statement (carrying the original raw text for diagnostics).
local function emitInsn(ctx, raw, mnemonic, operands)
	ctx.emit({ kind = "insn", mnemonic = mnemonic, operands = operands, raw = raw })
end

-- A redirected incoming yolo stack-argument read is not real memory: the shared
-- pointer-flow annotations (`;! load ptr` and family) have no store direction to
-- seed and no access to check, so honor none of them (same rejection shape as
-- x86_64_frame's emitYoloRead).
local function rejectYoloAnnotation(st)
	if st.annotation and sig.PTR_ANNOTATIONS[st.annotation] then
		err.at(st, "`" .. st.annotation .. "` on an incoming stack-argument read is not"
			.. " supported (the argument is redirected to a frame slot, not real memory): "
			.. (st.raw or st.mnemonic))
	end
end

-- True if `op` is a NEON data register (bare b/h/s/d/q/v scalar) or any
-- register-list (NEON structure) operand.
local function isNeonData(op)
	return (op and op.kind == "reg" and op.rc == "neon") or (op and op.kind == "reglist")
end

-- A "d"-form (low 64 bits) operand of a vector register, for the q forms: the
-- FMOV vector-element encoding only exists for .d[1] (the top half), so the
-- low half moves as `fmov xN, dK` / `fmov dK, xN`.
local function dFormReg(num)
	return { kind = "reg", rc = "neon", num = num, width = 64, name = "d" .. tostring(num) }
end

-- Virtualize a NEON scalar store of `src` (b/h/s/d/q reg) at slot offset off.
-- `st` is the source statement (threaded for diagnostics: checkBounds location).
local function neonStore(ctx, off, src, raw, st)
	local sz = neonScalarWidth(src)
	ctx.checkBounds(off, sz, true, raw, nil, st)
	if sz == 16 then
		emitInsn(ctx, raw, "fmov", { ctx.slotReg(off, 64), dFormReg(src.num) })
		emitInsn(ctx, raw, "fmov", { ctx.slotReg(off + 8, 64), vElemReg(src.num, "d", 1) })
	elseif sz == 8 then
		emitInsn(ctx, raw, "fmov", { ctx.slotReg(off, 64), src })
	elseif sz == 4 then
		emitInsn(ctx, raw, "fmov", { ctx.slotReg(off, 32), src })
	else
		-- h/b: bitfield insert of the low 16/8 bits, preserving the slot's other
		-- bytes exactly like a narrow memory store (the GPR strh/strb mechanism).
		local sn = fscratchNum(ctx)
		emitInsn(ctx, raw, "umov", { gprNum(sn, 32), vElemReg(src.num, (sz == 2) and "h" or "b", 0) })
		emitInsn(ctx, raw, "bfi", { ctx.slotReg(off, 64), gprNum(sn, 64),
			{ kind = "imm", text = "0", value = 0 },
			{ kind = "imm", text = tostring(sz * 8), value = sz * 8 } })
	end
end

-- Virtualize a NEON scalar load into `dst` (b/h/s/d/q reg) at slot offset off.
local function neonLoad(ctx, off, dst, raw, st)
	local sz = neonScalarWidth(dst)
	ctx.checkBounds(off, sz, false, raw, nil, st)
	if sz == 16 then
		emitInsn(ctx, raw, "fmov", { dFormReg(dst.num), ctx.slotReg(off, 64) })
		emitInsn(ctx, raw, "fmov", { vElemReg(dst.num, "d", 1), ctx.slotReg(off + 8, 64) })
	elseif sz == 8 then
		emitInsn(ctx, raw, "fmov", { dst, ctx.slotReg(off, 64) })
	elseif sz == 4 then
		emitInsn(ctx, raw, "fmov", { dst, ctx.slotReg(off, 32) })
	else
		-- h/b: extend out of the slot, then a scalar fmov — a scalar register
		-- write zeroes the upper bits of the vector register, exactly matching
		-- the ldr h/b it replaces.
		local sn = fscratchNum(ctx)
		emitInsn(ctx, raw, (sz == 2) and "uxth" or "uxtb", { gprNum(sn, 32), ctx.slotReg(off, 32) })
		emitInsn(ctx, raw, "fmov", { { kind = "reg", rc = "neon", num = dst.num, width = 32,
			name = "s" .. tostring(dst.num) }, gprNum(sn, 32) })
	end
end

-- Virtualize a NEON pair (s/d/q element stride e) load/store at [off, off+2e).
local function neonPair(ctx, off, r1, r2, isStore, raw, st)
	local e1, e2 = neonScalarWidth(r1), neonScalarWidth(r2)
	if e1 ~= e2 then
		err.at(st, "NEON register pair with mixed element widths cannot be virtualized: " .. raw)
	end
	if isStore then
		neonStore(ctx, off, r1, raw, st)
		neonStore(ctx, off + e1, r2, raw, st)
	else
		neonLoad(ctx, off, r1, raw, st)
		neonLoad(ctx, off + e1, r2, raw, st)
	end
end

-- Virtualize a single-structure full-vector ld1/st1 ({v0.16b} / {v0.8b} / ...).
-- Per-register bytes are 16 (q semantics) or 8 (d semantics; the ld1 also
-- zeroes the upper half, which the fmov d-form reproduces).
local function neonFullVector(ctx, off, rl, isStore, raw, st)
	local arr = rl.regs[1].arrangement
	local per = arr and arr.lanes and (arr.lanes * ({ b = 1, h = 2, s = 4, d = 8 })[arr.elem] or 0) or 0
	if per ~= 8 and per ~= 16 then
		err.at(st, "NEON stack access with an unsupported arrangement cannot be virtualized: " .. raw)
	end
	local n = rl.regs[1].num
	local asReg = { kind = "reg", rc = "neon", num = n, width = per * 8,
		name = ((per == 16) and "q" or "d") .. tostring(n) }
	if isStore then neonStore(ctx, off, asReg, raw, st) else neonLoad(ctx, off, asReg, raw, st) end
end

-- The frame-anchor coordinate the statement's x29-based frame-slot accesses key
-- at (the frame coordinate of the byte x29 names — see the fpAnchorCoordByStmt
-- derivation above; the access's key is this coordinate plus its displacement,
-- with the same width/alignment rules the sp-relative keying applies). The
-- `legacyBase` argument is the pre-anchor fpOffset fallback for UNREACHABLE
-- statements (no CFG path reaches them, so no anchor was propagated; they
-- execute never, and the fallback reproduces the pre-anchor dead-code keys
-- exactly). A reachable statement whose anchor is FP_ANCHOR_SYNTH (no body
-- establishment on any path reaching it — x29 still holds the synthesized
-- prologue's fp) or FP_ANCHOR_POISON (the paths reaching it disagree) has no
-- provable coordinate: reject fail-closed rather than key the access at a
-- guessed slot.
local function fpAnchorKeyAt(st, legacyBase, raw)
	local a = fpAnchorCoordByStmt[st]
	if a == nil then return legacyBase end
	if a == FP_ANCHOR_POISON then
		err.at(st, "x29's frame-pointer value is not provably consistent on all paths"
			.. " reaching this instruction (the body's frame-pointer establishments"
			.. " conflict across paths, or a path reaches here without establishing"
			.. " x29), so the frame slot this access names cannot be keyed: " .. raw)
	end
	if a == FP_ANCHOR_SYNTH then
		err.at(st, "x29-relative frame-slot accesses require the function to establish"
			.. " its own frame pointer (`mov x29, sp` or `add x29, sp, #imm`), so the"
			.. " frame slot this access names cannot be keyed: " .. raw)
	end
	if a == FP_ANCHOR_POPPED then
		-- A proven fp-restore pop (`ldr x29,[sp],#imm`) executed on every path
		-- reaching this instruction: the hardware x29 holds the CALLER's frame
		-- pointer now, while the modeled anchor still names the body's own
		-- byte. An x29-relative access here would be CHECKED against the body's
		-- slot web but would access the CALLER's frame — a silent cross-frame
		-- read/write. Fail closed (re-establish x29 with `mov x29, sp` if the
		-- body needs a frame base after the pop).
		err.at(st, "x29-relative frame-slot accesses after the frame-pointer restore"
			.. " pop (`ldr x29,[sp],#imm`) are not supported: the pop restored the"
			.. " CALLER's frame pointer into the hardware x29, so the frame slot"
			.. " this access names is in the caller's frame, not this frame's slot"
			.. " web (re-establish x29 with `mov x29, sp` first): " .. raw)
	end
	return a
end

function arm64_frame.rewrite(st, ctx)
	local emit = ctx.emit
	local m = string.lower(st.mnemonic)
	local ops = st.operands

	-- The statement's net sp depth (computeDepths' CFG fixpoint, per-statement):
	-- the sp THIS statement executes at is entry_sp - cumBefore, so its sp-based
	-- accesses re-base onto the deepest-sp coordinate space with the depth term
	-- (frameSize - cumBefore). Unreachable statements (no CFG depth) assume the
	-- deepest sp — they execute never, and it reproduces the pre-depth-aware
	-- raw-displacement keys. (Kept in ctx.cumAdj too: the field is part of the
	-- shared frame context.)
	local cumBefore = cumAdjByStmt[st] or ctx.frameSize
	ctx.cumAdj = cumBefore

	-- `.alloca size, alignment, result`: convert frame-relative (spill-slot) memory
	-- operands to slot pseudo-registers in place, keeping the mnemonic. Only plain
	-- base+immediate slot references convert (sp or x29 base, no writeback, no shift,
	-- no register index); anything else is a clean rejection.
	if m == "alloca" then
		local araw = st.raw or m
		local anewops = {}
		for oi, o in ops do
			if o.kind ~= "mem" then table.insert(anewops, o)
			else
				if o.writeback or o.shift or o.postShift then
					err.at(st, "`.alloca` spill-slot operand must be a plain [sp, #off]/[x29, #off] reference: " .. araw)
				end
				if o.index and o.index.kind ~= "imm" then
					err.at(st, "indexed `.alloca` spill-slot operand is not supported: " .. araw)
				end
				if not isFrameBase(o.base) then
					err.at(st, "`.alloca` operand is not a register, immediate, or frame spill slot: " .. araw)
				end
				-- x29-based spill-slot operands key at the statement's fp anchor
				-- coordinate (the byte x29 names — see fpAnchorKeyAt), the same
				-- rule the mem arms below apply; sp-based ones stay displacement-
				-- relative here and gain the depth term below.
				local abase = (o.base.name == "sp") and 0 or fpAnchorKeyAt(st, ctx.fpOffset, araw)
				local aoff = abase + immVal(o.index)
				-- Depth-aware frame coordinate (same rule as the mem arms below):
				-- an sp-based operand executes at THIS statement's sp (entry_sp -
				-- cumAdj), so its displacement is re-based onto the deepest-sp
				-- coordinate space the slot webs are keyed in. x29-based operands
				-- are already deepest-relative through the anchor coordinate: the
				-- anchor derivation (frameSize - establishmentDepth + delta)
				-- collapses to the fpOffset normalization exactly when the
				-- establishment runs at the deepest sp — the gcc/add-idiom
				-- shapes, which is every shape this arm saw before the anchor
				-- pass existed — so those keys are byte-identical.
				local acoord = aoff
				if o.base.name == "sp" then acoord = aoff - cumBefore + ctx.frameSize end
				ctx.checkBounds(acoord, 8, oi == 3, araw, nil, st)
				table.insert(anewops, ctx.slotReg(acoord, 64))
			end
		end
		emit({ kind = "insn", mnemonic = "alloca", operands = anewops, raw = st.raw, line = st.line, dotAlloca = true })
		return
	end

	-- (PHASE 2 removed the blanket NEON/FP rejection that lived here. NEON/FP
	-- registers now pass through; their stack accesses virtualize below; SVE is
	-- rejected in arm64_isa.classify, which validateBody runs on every
	-- instruction before this pass.)

	-- sp-relative accesses that fall inside a fixed-size alloca region are redirected to the
	-- allocation by the transform; pass them through untouched here.
	local function immVal2(op) return (op and op.kind == "imm") and (op.value or tonumber(op.text) or 0) or nil end
	if m == "add" and ops[2] and ops[2].name == "sp" and ops[1] and ops[1].name ~= "sp" then
		local off = immVal2(ops[3])
		if off and ctx.regionOf(off) then emit(st); return end
	end
	if m == "mov" and ops[2] and ops[2].name == "sp" and ops[1] and ops[1].name ~= "sp" then
		if ctx.regionOf(0) then emit(st); return end
	end
	do
		local mem
		for _, o in ops do if o.kind == "mem" then mem = o end end
		if mem and isFrameBase(mem.base) and not mem.writeback then
			-- x29-based operands normalize through the statement's fp anchor
			-- coordinate (fpAnchorKeyAt), not the fpOffset assumption.
			local base = (mem.base.name == "sp") and 0 or fpAnchorKeyAt(st, ctx.fpOffset, st.raw or m)
			if ctx.regionOf(base + immVal(mem.index)) then emit(st); return end
		end
	end

	local raw = st.raw or m

	-- sp adjustments and fp setup. Constant sp (re)size (`sub/add sp, sp, #imm`) and the
	-- fp setup (`mov x29, sp` / `add x29, sp, #N`) are frame boilerplate we drop; a
	-- register-valued sp adjustment is a dynamic stack allocation, which sarcasm
	-- does not model on the stack pointer (allocate with the `.alloca` directive,
	-- which never touches sp).
	if (m == "sub" or m == "add") and ops[1] and isSp(ops[1]) then
		if ops[2] and isSp(ops[2]) and ops[3] and ops[3].kind == "imm" then return end
		-- `add sp, x29, #imm` (epilogue sp restore from the frame pointer):
		-- dropped like `mov sp, x29` — the depth pass keys the post-restore
		-- statements at frameSize - fpAnchorCoord - imm (see spAdjustmentOf's
		-- reset arms). A register offset falls through to the rejection.
		if ops[2] and ops[2].name == "x29" and ops[3] and ops[3].kind == "imm" then return end
		err.at(st, "dynamic sp adjustment is not supported (allocate with the `.alloca` directive, which never touches sp): " .. raw)
	end
	if (m == "mov" or m == "add") and ops[1] and ops[1].name == "x29" then return end
	if m == "mov" and ops[1] and isSp(ops[1]) then
		if ops[2] and ops[2].name == "x29" then return end  -- `mov sp, x29` (epilogue restore)
		err.at(st, "write to sp from a register is not supported (allocate with the `.alloca` directive, which never touches sp): " .. raw)
	end

	local mem = nil
	for _, o in ops do if o.kind == "mem" then mem = o end end
	if mem and isFrameBase(mem.base) then
		-- Writeback forms (`[sp, #-N]!` / `[sp], #N`): only the AAPCS prologue/epilogue
		-- pair save/restore of callee-saved registers is pure frame setup we may drop.
		-- A plain `str/ldr x30` (or x29) is NOT dropped: in a leaf function gcc reuses
		-- x30 (lr) as a general register and spills it, so those are real values to
		-- virtualize. Anything else with base writeback is a mid-function sp move that
		-- sarcasm's frame model cannot track — reject it rather than silently dropping
		-- the memory access (and the sp update).
		if mem.writeback then
			if mem.base.name == "sp" and (m == "stp" or m == "ldp")
				and isSavedReg(ops[1]) and isSavedReg(ops[2])
				and mem.index and mem.index.kind == "imm"
				and ((m == "stp") == (immVal(mem.index) < 0)) then
				return  -- stp rA, rB, [sp, #-N]! / ldp rA, rB, [sp], #N  (rA,rB in x19..x30)
			end
			-- The single-register frame-pointer restore pop (`ldr x29,[sp],#imm`):
			-- the epilogue idiom's single form, the mirrored counterpart of the
			-- pair pop above. Like the pair pop it is pure frame teardown: the
			-- saved-fp slot read is boilerplate — the matching push wrote the
			-- CALLER's fp, which is not part of this frame's coordinate space (the
			-- body's modeled x29 stays its own anchor) — and the writeback's sp
			-- adjustment is tracked by spAdjustmentOf (post-index: sp rises by imm).
			-- PROVENANCE is enforced by analyzeFrame's fpPopProvenance pass: the
			-- body must contain an earlier push of x29 whose saved slot this pop's
			-- depth provably matches (the exact mirrored-epilogue shape); a pop
			-- without one would restore an unprovable slot — reject fail-closed.
			if mem.base.name == "sp" and m == "ldr" and mem.writeback == "post"
				and ops[1] and ops[1].kind == "reg" and ops[1].name == "x29"
				and mem.index and mem.index.kind == "imm" and immVal(mem.index) > 0 then
				if not fpPopProvenance[st] then
					err.at(st, "'ldr x29,[sp],#imm' has no provable matching push of x29"
						.. " (the single-register frame-pointer restore pop is only"
						.. " modeled in its mirrored-epilogue shape, after the"
						.. " prologue's `stp x29,x30,[sp,#-N]!`): " .. raw)
				end
				return  -- ldr x29, [sp], #N  (the mirrored single fp-restore pop)
			end
			-- NEON callee-saved save/restore writeback forms (`str d8, [sp, #-32]!`
			-- / `ldr d8, [sp], #32`, `stp d8, d9, [sp, #-16]!` / `ldp d8, d9,
			-- [sp], #16`): unlike the GPR pairs these cannot just be DROPPED —
			-- vector registers pass through verbatim, so the caller's d8-d15
			-- values must round-trip through slot webs. The access sits at its
			-- final-sp-relative offset (the writeback's own sp adjustment is
			-- frame setup we drop): pre-index stores allocate (negative index),
			-- post-index loads release (positive index).
			if mem.base.name == "sp" and isNeonData(ops[1]) then
				local isStore = (m == "str" or m == "stur" or m == "stp" or m == "stnp")
				local isLoad = (m == "ldr" or m == "ldur" or m == "ldp" or m == "ldnp")
				local amt = (mem.index and mem.index.kind == "imm") and immVal(mem.index) or nil
				if not amt or not (isStore or isLoad) then
					err.at(st, "frame-relative NEON access with base writeback is not supported "
						.. "(only callee-saved str/ldr/stp/ldp prologue/epilogue forms can be modeled): " .. raw)
				end
				if not ((isStore and mem.writeback == "pre" and amt < 0)
					or (isLoad and mem.writeback == "post" and amt > 0)) then
					err.at(st, "frame-relative NEON access with base writeback is not supported "
						.. "(only callee-saved str/ldr/stp/ldp prologue/epilogue forms can be modeled): " .. raw)
				end
				local off = ctx.frameSize - cumBefore + ((mem.writeback == "pre") and amt or 0)
				if (m == "str" or m == "stur") and ops[1].kind == "reg" then
					neonStore(ctx, off, ops[1], raw, st)
				elseif (m == "ldr" or m == "ldur") and ops[1].kind == "reg" then
					neonLoad(ctx, off, ops[1], raw, st)
				elseif (m == "stp" or m == "stnp") and isNeonData(ops[2]) then
					neonPair(ctx, off, ops[1], ops[2], true, raw, st)
				elseif (m == "ldp" or m == "ldnp") and isNeonData(ops[2]) then
					neonPair(ctx, off, ops[1], ops[2], false, raw, st)
				else
					err.at(st, "frame-relative NEON access with base writeback cannot be "
						.. "virtualized (register-list/lane forms are not supported here): " .. raw)
				end
				return
			end
			err.at(st, "frame-relative memory access with base writeback is not supported "
				.. "(only callee-saved stp/ldp prologue/epilogue forms and the mirrored"
				.. " `ldr x29,[sp],#imm` frame-pointer restore pop can be modeled): " .. raw)
		end

		-- Only plain base+immediate slots are virtualizable (no index register).
		if mem.index and mem.index.kind ~= "imm" then
			err.at(st, "indexed stack-relative access is not supported on arm64: " .. raw)
		end
		-- sp-based accesses key from the displacement relative to the sp THIS
		-- statement executes at; x29-based accesses key from the statement's fp
		-- anchor coordinate (the frame coordinate of the byte x29 names, derived
		-- from the body's own establishment — fpAnchorKeyAt also rejects the
		-- unprovable anchor states fail-closed).
		local base = (mem.base.name == "sp") and 0 or fpAnchorKeyAt(st, ctx.fpOffset, raw)
		local off = base + immVal(mem.index)

		-- Depth-aware frame coordinate. `off` is the displacement relative to the
		-- sp THIS statement executes at (sp = entry_sp - cumAdj, cumAdj the net of
		-- every sp adjustment seen so far — see spAdjustmentOf); the slot band is
		-- keyed relative to the DEEPEST sp (entry_sp - frameSize), so an
		-- sp-based access's coordinate is off - cumAdj + frameSize. One address
		-- keys one slot web at every depth: a read or store executed mid-body
		-- (after an `add sp` release or before the prologue's allocation) keys
		-- the same web as the same displacement at the deepest sp ONLY when it
		-- addresses the same byte. At the deepest sp (cumAdj = frameSize)
		-- coord == off — byte-identical keying to the pre-depth-aware pass for
		-- every existing shape.
		-- x29-relative accesses need no depth term because their base already
		-- IS a frame coordinate: the anchor is frameSize - establishmentDepth +
		-- delta (the byte x29 names, relative to the deepest sp), so coord =
		-- anchor + displacement. When the establishment runs at the deepest sp
		-- (the gcc/clang prologue idioms) the anchor is 0 (`mov x29, sp`) or the
		-- establishment immediate (`add x29, sp, #imm`) — exactly the fpOffset
		-- the pre-anchor pass added — so every establishment-at-deepest shape
		-- keys byte-identically (the fpoff/fpgcc corpus shapes pin this). A body
		-- that establishes x29 and THEN lowers sp further keys its x29 accesses
		-- at the TRUE coordinate, making an x29 spelling and an sp spelling of
		-- one physical byte key ONE web (the round-4 review repro: the fpOffset
		-- assumption split them across two webs — a silent unseeded-web read,
		-- not a rejection). The anchor is provable only when the establishment
		-- is stable on every path reaching the access; conflicting or bypassed
		-- establishments poison the anchor and reject fail-closed (see
		-- fpAnchorKeyAt), as does an x29 access with no body establishment at
		-- all (x29 would still hold the synthesized prologue's fp).
		-- The incoming/outgoing band above the frame is coord >= frameSize (the
		-- incoming AAPCS stack arguments sit at entry + (coord - frameSize)); a
		-- negative coordinate is BELOW the sp the statement executes at (only
		-- reachable through the frame's own transient depths) and stays rejected.
		-- NOTE the band redirect below stays sp-DIRECT: an x29-based access at a
		-- band coordinate never redirects to the incoming-argument webs (the
		-- documented round-1/2 limitation) — it simply fails the bounds check
		-- computed on its coordinate.
		local coord = off
		if mem.base.name == "sp" then coord = off - cumBefore + ctx.frameSize end

		-- The incoming yolo STACK-ARGUMENT word this access names (nil unless the
		-- access is a word-based [sp, #frameSize + 8*i] reference relative to the
		-- sp the statement executes at, with i < yoloCount — i.e. it lands in the
		-- incoming argument band ABOVE the body frame, at frame coordinate
		-- coord = off - cumAdj + frameSize >= frameSize). The 9th and later
		-- AAPCS integer-class arguments arrive ABOVE the caller's frame — outside
		-- [0, frameSize), where the ordinary slot virtualization cannot key them
		-- and the bounds check would reject the access. Loads of a declared
		-- argument redirect to the dedicated yolo band (frame.luau's yoloSlotReg),
		-- whose webs the transform seeds from the incoming fast-CC dense stack
		-- words; stores into a declared SCALAR slot redefine that same web (the
		-- caller's outgoing window word the argument rode in on). Only
		-- load-like instructions consume the redirect on the read side (see the
		-- FULL_LOAD/SUB_LOAD/PAIR_LOAD arms); a NEON form or lea keeps the
		-- ordinary rejection.
		local function yoloBandSlotOf()
			if yoloCount == 0 or mem.base.name ~= "sp" then return nil end
			local aoff = off - cumBefore
			if aoff < 0 or aoff % 8 ~= 0 then return nil end
			local i = aoff / 8
			if i >= yoloCount then return nil end
			return i
		end

		-- NEON/FP stack slots virtualize into the raw-byte GPR slot webs via
		-- explicit GPR<->vector moves (see the note at the top of this file).
		-- The coordinate is the depth-aware one: NEON forms never ride the yolo
		-- band (all FP arguments pass in v0..v7, so no incoming stack word is
		-- ever FP-typed), so a band-coordinate NEON access simply fails the
		-- bounds check below, exactly as the raw displacement did before.
		if isNeonData(ops[1]) then
			if (m == "str" or m == "stur") and ops[1].kind == "reg" then
				neonStore(ctx, coord, ops[1], raw, st)
			elseif (m == "ldr" or m == "ldur") and ops[1].kind == "reg" then
				neonLoad(ctx, coord, ops[1], raw, st)
			elseif (m == "stp" or m == "stnp") and isNeonData(ops[2]) then
				neonPair(ctx, coord, ops[1], ops[2], true, raw, st)
			elseif (m == "ldp" or m == "ldnp") and isNeonData(ops[2]) then
				neonPair(ctx, coord, ops[1], ops[2], false, raw, st)
			elseif (m == "st1" or m == "ld1") and ops[1].kind == "reglist"
				and #ops[1].regs == 1 and ops[1].lane == nil then
				neonFullVector(ctx, coord, ops[1], m == "st1", raw, st)
			else
				-- Multi-structure (ld2-4/st2-4), replicate (ld1r-4r) and
				-- lane-indexed single-element stack accesses cannot be
				-- virtualized — reject cleanly rather than mis-model them.
				err.at(st, "NEON stack access cannot be virtualized "
					.. "(multi-structure, replicate and lane-indexed forms are not"
					.. " supported on a frame base; only plain NEON scalar, pair and"
					.. " single-structure full-vector stack slots are): " .. raw)
			end
			return
		end

		local function dataReg(op, what)
			if op and op.kind == "reg" and (op.rc == "gpr" or op.rc == "zr") then return op end
			err.at(st, "cannot virtualize frame-relative " .. what
				.. " (unsupported data register): " .. raw)
		end
		local function mov(dst, src)
			emit({ kind = "insn", mnemonic = "mov", operands = { dst, src }, raw = st.raw })
		end

		if FULL_STORE[m] then
			local src = dataReg(ops[1], "store")
			local ys = yoloBandSlotOf()
			if ys then
				-- A store into the INCOMING argument band (coord >= frameSize)
				-- whose word is a DECLARED SCALAR incoming argument: model it as a
				-- write of that argument's yolo slot web. The address is the
				-- caller's outgoing-window word the argument rode in on — bounded
				-- memory the function may lawfully reuse (as its own outgoing area
				-- for a call at this shallower depth, or as a rewrite of its own
				-- incoming argument) — and the web's seed (the entry unpack's
				-- incoming fast-CC word) is exactly the memory's prior content, so
				-- the redefinition is hardware-exact. Later reads AND callsite
				-- sources of the band word see the stored value. A POINTER-class
				-- slot rejects fail-closed: the store would redefine the intval
				-- web while the seeded capability lower stays stale — an
				-- incoherent (value, capability) pair the model cannot express.
				if yoloArgTypes[ys] == 7 then
					err.at(st, "store into a pointer-class incoming stack argument is"
						.. " not supported (a raw store would leave the argument's seeded"
						.. " capability lower stale; the capability and its intval would"
						.. " diverge): " .. raw)
				end
				mov(frameShared.yoloSlotReg(ys, src.width), src)
			else
				ctx.checkBounds(coord, (src.width == 32) and 4 or 8, true, raw, nil, st)
				mov(ctx.slotReg(coord, src.width), src)
			end
		elseif SUB_STORE[m] then
			local src = dataReg(ops[1], "store")
			local sz = SUB_STORE[m]
			local ys = yoloBandSlotOf()
			if ys then
				-- Sub-width store into a declared SCALAR incoming slot (word-based,
				-- like the redirecting sub-width loads): a bitfield insert into the
				-- web's low bytes, preserving the seeded upper bytes exactly like a
				-- narrow memory store preserves the neighboring bytes. Pointer
				-- slots reject fail-closed (same incoherence as the full-width
				-- store above); a non-word-based band store falls through to the
				-- bounds check below and rejects on the coordinate.
				if yoloArgTypes[ys] == 7 then
					err.at(st, "store into a pointer-class incoming stack argument is"
						.. " not supported (a raw store would leave the argument's seeded"
						.. " capability lower stale; the capability and its intval would"
						.. " diverge): " .. raw)
				end
				local src64
				if src.rc == "zr" then
					src64 = { kind = "reg", rc = "zr", width = 64, name = "xzr" }
				else
					src64 = { kind = "reg", rc = "gpr", num = src.num, width = 64, name = "x" .. tostring(src.num) }
				end
				emit({ kind = "insn", mnemonic = "bfi",
					operands = { frameShared.yoloSlotReg(ys, 64), src64,
						{ kind = "imm", text = "0", value = 0 },
						{ kind = "imm", text = tostring(sz * 8), value = sz * 8 } },
					raw = st.raw })
			else
				ctx.checkBounds(coord, sz, true, raw, nil, st)
				-- bfi inserts the low sz bytes, preserving the slot's upper bits exactly
				-- like a narrow memory store preserves the neighboring bytes.
				local src64
				if src.rc == "zr" then
					src64 = { kind = "reg", rc = "zr", width = 64, name = "xzr" }
				else
					src64 = { kind = "reg", rc = "gpr", num = src.num, width = 64, name = "x" .. tostring(src.num) }
				end
				emit({ kind = "insn", mnemonic = "bfi",
					operands = { ctx.slotReg(coord, 64), src64,
						{ kind = "imm", text = "0", value = 0 },
						{ kind = "imm", text = tostring(sz * 8), value = sz * 8 } },
					raw = st.raw })
			end
		elseif FULL_LOAD[m] then
			local dst = dataReg(ops[1], "load")
			local ys = yoloBandSlotOf()
			if ys then
				rejectYoloAnnotation(st)
				-- the incoming argument rides a virtual web (the transform seeds it
				-- from the fast-CC dense stack word, capability lower included)
				mov(dst, frameShared.yoloSlotReg(ys, dst.width))
			else
				ctx.checkBounds(coord, (dst.width == 32) and 4 or 8, false, raw, nil, st)
				mov(dst, ctx.slotReg(coord, dst.width))
			end
		elseif SUB_LOAD[m] then
			local dst = dataReg(ops[1], "load")
			local t = SUB_LOAD[m]
			local ys = yoloBandSlotOf()
			if ys then
				rejectYoloAnnotation(st)
				emit({ kind = "insn", mnemonic = t.ext,
					operands = { dst, frameShared.yoloSlotReg(ys, 32) }, raw = st.raw })
			else
				ctx.checkBounds(coord, t.size, false, raw, nil, st)
				emit({ kind = "insn", mnemonic = t.ext,
					operands = { dst, ctx.slotReg(coord, 32) }, raw = st.raw })
			end
		elseif PAIR_STORE[m] then
			local s1, s2 = dataReg(ops[1], "pair store"), dataReg(ops[2], "pair store")
			local e = (s1.width == 32) and 4 or 8  -- element stride: w-pairs pack at 4 bytes
			-- A pair store needs BOTH words inside the frame: its second word at a
			-- band coordinate would write the caller's argument area beyond (or
			-- inside!) the declared incoming slots, which the model cannot name
			-- (the yolo webs are per whole argument word) — the bounds check on
			-- the coordinate rejects it, exactly as the raw displacement did.
			ctx.checkBounds(coord, e * 2, true, raw, nil, st)
			mov(ctx.slotReg(coord, s1.width), s1)
			mov(ctx.slotReg(coord + e, s2.width), s2)
		elseif PAIR_LOAD[m] then
			local d1, d2 = dataReg(ops[1], "pair load"), dataReg(ops[2], "pair load")
			local e = (d1.width == 32) and 4 or 8
			local ys = yoloBandSlotOf()
			if ys then
				rejectYoloAnnotation(st)
				-- Only whole-word pairs redirect: each element maps to the web of one
				-- incoming argument word (words ys and ys+1, both seeded by the
				-- transform's entry unpack). A 32-bit element pair straddles ONE
				-- argument word — its second element would be the word's HIGH half,
				-- a distinct slot web (yoloSlotNum(ys) + 4) nothing ever seeds, so
				-- redirecting it would read an uninitialized register. Fail closed
				-- instead (32-bit views of the low half stay available through the
				-- FULL_LOAD/SUB_LOAD arms).
				if d1.width ~= 64 or d2.width ~= 64 then
					err.at(st, "32-bit pair loads of incoming stack arguments are not "
						.. "supported (use a full-width pair load of whole argument words, "
						.. "or 32-bit loads of the low half of one argument word): " .. raw)
				end
				if ys * 8 + 2 * e > 8 * yoloCount then
					err.at(st, "stack access outside the frame (sp offset " .. coord
						.. ", frame size " .. ctx.frameSize .. "): " .. raw)
				end
				-- an x-pair spans two argument words
				mov(d1, frameShared.yoloSlotReg(ys, d1.width))
				mov(d2, frameShared.yoloSlotReg(ys + e / 8, d2.width))
			else
				ctx.checkBounds(coord, e * 2, false, raw, nil, st)
				mov(d1, ctx.slotReg(coord, d1.width))
				mov(d2, ctx.slotReg(coord + e, d2.width))
			end
		elseif m == "ldpsw" then
			local d1, d2 = dataReg(ops[1], "pair load"), dataReg(ops[2], "pair load")
			ctx.checkBounds(coord, 8, false, raw, nil, st)
			emit({ kind = "insn", mnemonic = "sxtw", operands = { d1, ctx.slotReg(coord, 32) }, raw = st.raw })
			emit({ kind = "insn", mnemonic = "sxtw", operands = { d2, ctx.slotReg(coord + 4, 32) }, raw = st.raw })
		else
			-- Not a load/store sarcasm models (prfm, cas, stxr, ld1/st1, ...): pass the
			-- statement through; the transform cleanly rejects a memory operand it
			-- cannot make memory-safe.
			emit(st)
		end
		return
	end

	-- Reject taking the address of the stack frame (potential escape). Note x29 is NOT
	-- treated as a frame register here: like the x86 backend's rbp-as-GPR handling, input
	-- code may use x29 as an ordinary register when it never establishes a frame pointer
	-- (see the sarcasm-rbpgpr-arm test); only sp is unambiguously the frame.
	if (m == "add" or m == "mov" or m == "sub") then
		for _, o in ops do
			if isSp(o) and ops[1] and not isSp(ops[1]) then
				ctx.rejectEscape(raw, st)
			end
		end
	end

	emit(st)
end

return arm64_frame
