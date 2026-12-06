--!nonstrict

-- dumpdotinst.luau -- dumps the arm64_dotinst decoder tables (the NEON `.inst`
-- classes and the SVE groups) as JSON for the cross-validation battery. The
-- shell driver sarcasm-arm64-dotinst-validate.sh runs this, then hands the
-- tables to sarcasm-arm64-dotinst-validate.py, which re-implements the
-- decoder's acceptance predicate from them and cross-checks the accepted
-- space against GNU as/objdump in both binutils builds. Run from the sarcasm
-- checkout (the module path is relative): lute dumpdotinst.luau > tables.json
local dotinst = require("./sarcasm/arm64_dotinst")
local t = dotinst.tables()
local function jstr(s) return '"' .. tostring(s) .. '"' end
local parts = {}
local function emitClass(kind, c)
	local fs = {}
	for _, f in (c.fields or {}) do
		fs[#fs+1] = '{"pos":' .. f.pos .. ',"width":' .. f.width .. ',"kind":' .. jstr(f.kind) .. '}'
	end
	local ws = {}
	for _, w in c.words do ws[#ws+1] = tostring(w) end
	local ms = {}
	for _, m in (c.mnems or {}) do ms[#ms+1] = jstr(m) end
	return '{"kind":' .. jstr(kind) .. ',"cls":' .. jstr(c.cls) .. ',"reg":' .. tostring(c.reg)
		.. ',"words":[' .. table.concat(ws, ",") .. '],"fields":[' .. table.concat(fs, ",")
		.. '],"mnems":[' .. table.concat(ms, ",") .. '],"mem":' .. tostring(c.mem == true) .. '}'
end
for _, c in t.neon do parts[#parts+1] = emitClass("neon", c) end
for _, c in t.sve do parts[#parts+1] = emitClass("sve", c) end
print('{"classes":[' .. table.concat(parts, ",") .. ']}')
