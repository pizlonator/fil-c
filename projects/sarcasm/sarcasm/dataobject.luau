--!nonstrict
-- Shared Fil-C data-object (DO) emission, used by BOTH backends' glue. One copy
-- of the emission shape lives here so the x86_64 and arm64 dataGlobals emitters
-- can never diverge: the DO mirrors FilPizlonator's per-global emission
-- (verified against clang -O2 -S output) and its output assembles cleanly on
-- both aarch64 and x86_64 gas (`.type X,@object`, `.section .data.rel.ro,
-- "aw",@progbits` when readonly or `.data` when writable, `.p2align N, 0x0`,
-- the 16-byte header, then the payload at the collected offsets).

local dataobject = {}

local DO_FLAGS_W = "281474976710656"   -- 1 << 48 (ObjectFlagGlobal)
local DO_FLAGS_R = "844424930131968"   -- 3 << 48 (Global | Readonly)

-- Exact integer log2 (the alignments are powers of two by construction; the
-- floating-point math.log route can render 2.9999999999999996, which `as`
-- cannot read).
local function log2int(a)
	local p = 0
	while a > 1 do a = math.floor(a / 2); p += 1 end
	return p
end

function dataobject.emitDataObject(out, doRec)
	local doSym = doRec.doSym
	table.insert(out, "\t.type\t" .. doSym .. ",@object")
	if doRec.readonly then
		table.insert(out, "\t.section\t.data.rel.ro,\"aw\",@progbits")
	else
		table.insert(out, "\t.data")
	end
	table.insert(out, "\t.p2align\t" .. tostring(log2int(doRec.align)) .. ", 0x0")
	table.insert(out, doSym .. ":")
	if doRec.pad > 0 then table.insert(out, "\t.zero\t" .. tostring(doRec.pad)) end
	table.insert(out, "\t.quad\t" .. doSym .. "+" .. tostring(doRec.totalSize))
	table.insert(out, "\t.quad\t0+" .. (doRec.readonly and DO_FLAGS_R or DO_FLAGS_W))
	table.insert(out, doRec.baseSym .. ":")
	-- payload: user labels and data directives at their collected offsets; gaps
	-- (alignment padding) materialize as .zero
	local cursor = 0
	for _, it in doRec.items do
		if it.off > cursor then
			table.insert(out, "\t.zero\t" .. tostring(it.off - cursor))
			cursor = it.off
		end
		if it.kind == "label" then
			-- An exported label is NOT emitted: the unsafe-export alias
			-- (.set <sym>, <doSym>+<payloadOff>) defines it — defining it twice
			-- (label + alias) is an assembler error.
			if it.name ~= doRec.exportedSym then
				table.insert(out, it.name .. ":")
			end
		elseif it.decoded then
			-- string content, re-emitted as .byte lists (the collector decoded
			-- it, so the byte count is exact by construction); an empty string
			-- emits nothing (its size is 0)
			for p = 1, #it.decoded, 16 do
				local chunk = {}
				for k = p, math.min(p + 15, #it.decoded) do
					table.insert(chunk, tostring(it.decoded[k]))
				end
				table.insert(out, "\t.byte\t" .. table.concat(chunk, ","))
			end
		else
			table.insert(out, "\t" .. it.name .. "\t" .. (it.args or ""))
		end
		cursor += it.size or 0
	end
	if cursor < doRec.payloadSize then
		table.insert(out, "\t.zero\t" .. tostring(doRec.payloadSize - cursor))
	end
	table.insert(out, "\t.size\t" .. doSym .. ", " .. tostring(doRec.totalSize))
	table.insert(out, "")
end

return dataobject
