--!nonstrict
-- ARM64 rendering + frame policy for the shared emit loop (emit.luau). Renders IR
-- instruction nodes (lifted or synthesized) back to AArch64 assembly text substituting
-- register allocations, and synthesizes the Fil-C prologue/epilogue/frame. Interface used
-- by emit.emitFip: makeColorNum / usedCalleeSaved / computeLayout / header / prologue /
-- epilogue / rootStore / renderInsn / isSelfMove.

local isa = require("./arm64_isa")
local err = require("./err")

local arm64_render = {}

local function regName(num: number, width: number): string
	if num == -1 then return width == 32 and "wzr" or "xzr" end
	if num == -2 then return "sp" end
	return (width == 32 and "w" or "x") .. tostring(num)
end
arm64_render.regName = regName

-- Render a shift/extend suffix.
local function renderShift(sh): string
	if not sh then return "" end
	if sh.amountText then return " " .. sh.op .. " " .. sh.amountText end
	return " " .. sh.op
end

-- Render one operand. `numOf(op)` returns the physical reg number to use for a reg
-- operand (or nil to use its original name).
local function renderOperand(op, numOf): string
	if op.kind == "reg" then
		local num = numOf and numOf(op)
		local name
		if num ~= nil then name = regName(num, op.width) else name = op.name end
		return name .. renderShift(op.shift)
	elseif op.kind == "imm" then
		return "#" .. op.text
	elseif op.kind == "sym" then
		if op.reloc then return ":" .. op.reloc .. ":" .. op.text end
		return op.text
	elseif op.kind == "mem" then
		local parts = {}
		table.insert(parts, renderOperand(op.base, numOf))
		if op.index then table.insert(parts, renderOperand(op.index, numOf)) end
		if op.shift then
			local s = op.shift.op
			if op.shift.amountText then s = s .. " " .. op.shift.amountText end
			table.insert(parts, s)
		end
		local inner = "[" .. table.concat(parts, ", ") .. "]"
		if op.mulvl then inner = inner .. ", mul vl" end
		if op.writeback == "pre" then inner = inner .. "!" end
		if op.writeback == "post" then
			if op.postShift then
				inner = inner .. ", " .. op.postShift.op .. " " .. (op.postShift.amountText or "")
			end
		end
		return inner
	elseif op.kind == "reglist" then
		-- NEON structure lists pass through verbatim ({v0.16b, v1.16b} / {v0.b}[3]).
		return op.text
	end
	return "?"
end
arm64_render.renderOperand = renderOperand

-- Render a full instruction node. colorOf: tempId -> regNum (or nil). Handles both lifted
-- nodes (node.stmt + node.opTemp) and synthesized nodes (node.mnemonic + node.operands with
-- op.tempRef / op.fixedNum). The `syntax` arg is ignored (ARM has a single output syntax).
-- `rc` (optional) carries the final frame layout for two re-basings the renderer applies
-- to synthesized stack addressing (see arm64_codegen.luau's cg.loadInArg /
-- cg.beginStackArgs and sarcasm.luau's rewriteSpills):
--   * node.inArgWord — an INCOMING fast-CC stack-argument load (cg.loadInArg). The
--     incoming dense word w sits at [entry_sp + 8*w] — arm64's `bl` pushes NO
--     return-address word (it rides x30) and there is no dynamic frame alignment.
--     At render time the prologue has already dropped sp by layout.total, so the
--     real displacement is layout.total + 8*node.inArgWord (static, always).
--   * node.spillShift — a spill reload/store rewriteSpills created INSIDE an
--     outgoing stack-arg window (cg.beginStackArgs/endStackArgs), where sp was
--     dropped by N over the outgoing area: the spill's displacement gains the
--     window's shift back (its spillOff slot key stays logical, unshifted).
-- Both re-basings patch the node's single memory operand (a plain [sp, #disp]
-- form: sp base, immediate index, no register index, no writeback).
function arm64_render.renderInsn(node, colorOf, syntax, rc): string
	local st = node.stmt or { mnemonic = node.mnemonic, operands = node.operands,
		dotInst = node.dotInst, raw = node.raw, dotInstSveSpelled = node.dotInstSveSpelled }
	-- A decoded `.inst` word (arm64_dotinst.decodeDotInsts) renders its ORIGINAL
	-- raw text verbatim: the word is emitted to the .yolo.s exactly as the input
	-- wrote it (gas assembles `.inst` feature-gate-free, so the output assembles
	-- regardless of `.arch`). No register-allocation machinery can apply — the
	-- decoded statement models no GPR effects and its operands are the word's
	-- unmodeled v-register fields (see arm64_isa.vecEffects). The SVE decoded
	-- words whose GPR fields ARE modeled (arm64_dotinst's guse/gdef/grmw kinds)
	-- also render raw — the pin machinery (arm64_codegen.emitPinned) materializes
	-- the web values into the physical registers around the verbatim word.
	if st.dotInst then
		return "\t" .. (st.raw or ".inst 0x" .. string.format("%08x", st.dotInst))
	end
	-- A SPELLED SVE statement bound to a group (arm64_isa's spelled-SVE dispatch)
	-- likewise renders its original text verbatim: the SVE registers are physical
	-- and unmodeled; only the GPR effects are modeled, via the pin machinery.
	if st.dotInstSveSpelled and st.raw then
		return "\t" .. st.raw
	end
	if (node.inArgWord ~= nil and node.inArgWord ~= false) or node.spillShift then
		if node.stmt then
			err.plain("internal error: stack re-basing on a lifted instruction node")
		end
		if node.inArgWord and node.spillShift then
			-- loadInArg nodes are emitted only by the entry unpack (before any
			-- call's beginStackArgs window opens), and rewriteSpills stamps
			-- spillShift only on spill reload/store nodes it creates inside a
			-- window — so the two can never co-occur (x86_64_render.renderInsn
			-- proves the same invariant for its backend).
			err.plain("internal error: inArgWord inside an outgoing stack-arg window")
		end
		local mem = nil
		for _, o in st.operands do if o.kind == "mem" then mem = o end end
		if not mem or mem.writeback or not mem.base or mem.base.kind ~= "reg"
			or mem.base.fixedNum ~= -2 or (mem.index and mem.index.kind ~= "imm") then
			err.plain("internal error: stack re-basing on a node without a plain [sp, #disp] operand")
		end
		local disp
		if node.inArgWord then
			if not rc or not rc.layout then
				err.plain("internal error: renderInsn without a layout cannot re-base an inArgWord load")
			end
			disp = rc.layout.total + 8 * node.inArgWord
			-- `ldr xT, [sp, #disp]` encodes disp/8 in imm12: at most 32760, 8-byte
			-- aligned (frames this deep are far beyond anything sarcasm has ever
			-- emitted; a frame-plus-words displacement past that is a loud error,
			-- not a silently mis-encoded instruction).
			if disp > 32760 or disp % 8 ~= 0 then
				err.plain("incoming fast-CC stack-argument load needs displacement "
					.. tostring(disp) .. ", beyond the ldr scaled-imm12 encoding "
					.. "(frame too large)")
			end
		else
			disp = (mem.index and (mem.index.value or tonumber(mem.index.text))) or 0
			disp += node.spillShift
		end
		mem.index = { kind = "imm", text = tostring(disp), value = disp }
	end
	local function numOf(op)
		if op.fixedNum ~= nil then return op.fixedNum end
		if op.tempRef ~= nil then return colorOf and colorOf(op.tempRef) end
		if node.opTemp then
			local t = node.opTemp[op]
			if t ~= nil then return colorOf and colorOf(t) end
		end
		return nil
	end
	local function shiftText(sh)
		if sh.amountText then return sh.op .. " " .. sh.amountText end
		return sh.op
	end
	local ops = {}
	for _, op in st.operands do
		if op.kind == "mem" and op.writeback == "post" and op.index then
			local base = "[" .. renderOperand(op.base, numOf) .. "]"
			table.insert(ops, base)
			table.insert(ops, renderOperand(op.index, numOf))
		elseif op.kind == "mem" and op.writeback == "post" and op.postShift then
			local base = "[" .. renderOperand(op.base, numOf) .. "]"
			table.insert(ops, base .. ", " .. op.postShift.op .. " " .. (op.postShift.amountText or ""))
		elseif op.kind == "reg" and op.shift then
			local saved = op.shift
			op.shift = nil
			table.insert(ops, renderOperand(op, numOf))
			op.shift = saved
			table.insert(ops, shiftText(saved))
		elseif op.kind == "imm" and op.shift then
			-- a shifted immediate is a separate comma operand, e.g. `movk x6, #0xbc5, lsl 16`;
			-- dropping the shift would silently corrupt the built constant.
			table.insert(ops, "#" .. op.text)
			table.insert(ops, shiftText(op.shift))
		else
			table.insert(ops, renderOperand(op, numOf))
		end
	end
	if #ops == 0 then return "\t" .. st.mnemonic end
	return "\t" .. st.mnemonic .. "\t" .. table.concat(ops, ", ")
end

-- Physical register number for a rendered operand; nil if not a plain register.
local function physOf(node, op, colorOf)
	if not op or op.kind ~= "reg" then return nil end
	if op.fixedNum ~= nil then return op.fixedNum end
	if op.tempRef ~= nil then return colorOf and colorOf(op.tempRef) end
	if node.opTemp and node.opTemp[op] ~= nil then return colorOf and colorOf(node.opTemp[op]) end
	return nil
end

-- True if `node` renders to `mov Xd, Xd` (same physical register) — a no-op left behind by
-- coalescing. `mov w0, w0` (32-bit) is NOT a no-op (it zero-extends into x0), so only a
-- 64-bit self-move is droppable.
function arm64_render.isSelfMove(node, colorOf)
	local mnem = node.stmt and node.stmt.mnemonic or node.mnemonic
	if not mnem or string.lower(mnem) ~= "mov" then return false end
	local ops = node.stmt and node.stmt.operands or node.operands
	if not ops or #ops ~= 2 then return false end
	if ops[1].kind ~= "reg" or ops[2].kind ~= "reg" or ops[2].shift then return false end
	if (ops[1].width or 64) ~= 64 or (ops[2].width or 64) ~= 64 then return false end
	local a = physOf(node, ops[1], colorOf)
	local b = physOf(node, ops[2], colorOf)
	return a ~= nil and a == b
end

-- Frame layout -----------------------------------------------------------
local function align16(x) return math.floor((x + 15) / 16) * 16 end

-- ARM color name -> physical number (sp -> -2, xzr -> -1, xN/wN -> N).
function arm64_render.makeColorNum(color)
	return function(t)
		local c = color[t]
		if not c then return nil end
		if c == "sp" then return -2 elseif c == "xzr" then return -1 end
		return tonumber(string.match(c, "%d+"))
	end
end

-- Used callee-saved GPRs (x19..x28) in canonical order.
function arm64_render.usedCalleeSaved(color)
	local usedCallee = {}
	for _, r in isa.ALLOCATABLE do
		if isa.CALLEE_SAVED[r] then
			for _, c in color do if c == r then usedCallee[r] = true break end end
		end
	end
	local calleeSaved = {}
	for _, r in isa.CALLEE_SAVED_ORDER do
		if usedCallee[r] then table.insert(calleeSaved, r) end
	end
	return calleeSaved
end

-- Layout: [prev+origin][GC roots][pad?][vector-save area][FP clusters][spills]
-- followed by the callee-saved pairs at the top. The vector-save area
-- (fpSaveBytes — 16 bytes per v-register when the function uses NEON, else 0)
-- reserves the slots the injected-call FP/SIMD save/restore writes; it must
-- match the spillBase computation in sarcasm.luau EXACTLY (roots, the odd-root
-- 8-byte pad, then the FP regions). fpBytes is x86_64-only (materialized FP
-- clusters; arm64 virtualizes NEON slots instead) and is always 0 here.
function arm64_render.computeLayout(calleeSaved, numRoots, spillBytes, fpSaveBytes, fpBytes)
	spillBytes = spillBytes or 0
	fpSaveBytes = fpSaveBytes or 0
	fpBytes = fpBytes or 0
	local fpPad = ((fpSaveBytes + fpBytes) > 0 and numRoots % 2 == 1) and 8 or 0
	local fpRegion = fpPad + fpSaveBytes + fpBytes
	local frameData = align16(16 + 8 * numRoots + fpRegion + spillBytes)
	local saveList = { "x29", "x30" }                          -- fp/lr first (top), then callee-saved
	for _, r in calleeSaved do table.insert(saveList, r) end
	local numSlots = math.ceil(#saveList / 2)
	local saveBytes = numSlots * 16
	local total = align16(frameData + saveBytes)
	local pairs = {}
	for k = 0, numSlots - 1 do
		local r1, r2 = saveList[2 * k + 1], saveList[2 * k + 2]
		local off = total - 16 - 16 * k
		table.insert(pairs, { r1 = r1, r2 = r2, off = off })
	end
	return {
		total = total, fpOff = total - 16, pairs = pairs, frameData = frameData,
		rootBase = 16, spillBase = 16 + 8 * numRoots + fpRegion,
	}
end

-- `op dst, src, #imm` (add/sub), splitting when imm exceeds the 12-bit range so large
-- frames still assemble (imm up to ~16 MB via a shifted second op).
local function emitAddSub(out, op, dst, src, imm)
	if imm <= 4095 then
		table.insert(out, "\t" .. op .. "\t" .. dst .. ", " .. src .. ", #" .. imm)
	elseif (imm % 4096) == 0 then
		table.insert(out, "\t" .. op .. "\t" .. dst .. ", " .. src .. ", #" .. math.floor(imm / 4096) .. ", lsl #12")
	else
		table.insert(out, "\t" .. op .. "\t" .. dst .. ", " .. src .. ", #" .. (imm % 4096))
		table.insert(out, "\t" .. op .. "\t" .. dst .. ", " .. dst .. ", #" .. math.floor(imm / 4096) .. ", lsl #12")
	end
end

-- Save/restore the callee-saved pairs. stp/ldp only allow a ±512 (÷8) offset, so once the
-- callee-saved region sits above that we compute its base once into x8 (reserved scratch)
-- and address the pairs off x8 with small offsets.
local function emitSaves(out, layout, mem)  -- mem = "st"/"ld"
	local savesNeedBase = layout.fpOff > 504
	local base = savesNeedBase and "x8" or "sp"
	if savesNeedBase then emitAddSub(out, "add", "x8", "sp", layout.frameData) end
	local pairOp, singleOp = (mem == "st") and "stp" or "ldp", (mem == "st") and "str" or "ldr"
	for _, p in layout.pairs do
		local off = savesNeedBase and (p.off - layout.frameData) or p.off
		if p.r2 then
			table.insert(out, "\t" .. pairOp .. "\t" .. p.r1 .. ", " .. p.r2 .. ", [" .. base .. ", #" .. off .. "]")
		else
			table.insert(out, "\t" .. singleOp .. "\t" .. p.r1 .. ", [" .. base .. ", #" .. off .. "]")
		end
	end
end

function arm64_render.header(rc)
	local out, sigName = rc.out, rc.sigName
	table.insert(out, "\t.text")
	table.insert(out, "\t.globl\t" .. sigName)
	table.insert(out, "\t.p2align\t2")
	table.insert(out, "\t.type\t" .. sigName .. ",@function")
	table.insert(out, sigName .. ":")
end

function arm64_render.prologue(rc)
	local out, tr, layout = rc.out, rc.tr, rc.layout
	emitAddSub(out, "sub", "sp", "sp", layout.total)
	emitSaves(out, layout, "st")
	emitAddSub(out, "add", "x29", "sp", layout.fpOff)
	-- stack overflow check (x0 = myth at entry)
	table.insert(out, "\tldr\tx9, [x0]")
	table.insert(out, "\tcmp\tsp, x9")
	table.insert(out, "\tb.hs\t.Lsovok_" .. tr.name)
	table.insert(out, "\tb\tfilc_stack_overflow_failure")
	table.insert(out, ".Lsovok_" .. tr.name .. ":")
	-- push filc_frame at sp+0
	table.insert(out, "\tldr\tx9, [x0, #16]")
	table.insert(out, "\tmov\tx8, sp")
	table.insert(out, "\tadrp\tx10, " .. tr.originSym)
	table.insert(out, "\tadd\tx10, x10, :lo12:" .. tr.originSym)
	table.insert(out, "\tstp\tx9, x10, [sp, #0]")
	table.insert(out, "\tstr\tx8, [x0, #16]")
	-- Zero-initialize every GC root slot: root slots are written lazily by rootStore, but
	-- the frame declares all of them from the start, so any safepoint that runs before a
	-- slot's first rootStore would otherwise expose stack garbage to the GC as a live lower.
	for i = 0, (tr.numRoots or 0) - 1 do
		table.insert(out, "\tstr\txzr, [sp, #" .. tostring(layout.rootBase + 8 * i) .. "]")
	end
end

function arm64_render.epilogue(rc)
	local out, layout, mythNum = rc.out, rc.layout, rc.mythNum
	-- pop frame: myth->top_frame = frame.prev  (myth in vMyth's color)
	table.insert(out, "\tldr\tx8, [sp, #0]")
	table.insert(out, "\tstr\tx8, [x" .. mythNum .. ", #16]")
	emitSaves(out, layout, "ld")   -- restore callee-saved (reverse not required for correctness)
	emitAddSub(out, "add", "sp", "sp", layout.total)
end

function arm64_render.rootStore(rc, node)
	local off = rc.layout.rootBase + 8 * node.index
	table.insert(rc.out, "\tstr\tx" .. rc.colorNum(node.temp) .. ", [sp, #" .. off .. "]")
end

return arm64_render
