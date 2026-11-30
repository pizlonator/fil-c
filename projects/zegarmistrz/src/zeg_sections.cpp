// Copyright (c) 2026 Filip Pizlo. All Rights Reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
// 1. Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
// 2. Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY FILIP PIZLO ``AS IS'' AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL FILIP PIZLO OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
// OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// The section-label host-call registry: scanning guest modules for
// .zegarmistrz_* sections and registering their labeled instructions (see
// Emulator's comment in emulator.h for the mechanism and the guest-side
// include/zegarmistrz.h for the emitting snippets).
//
// A labeled instruction entry is a 4-byte little-endian value in an
// SHT_PROGBITS SHF_ALLOC section named ".zegarmistrz_<request>", holding
// `self_move_addr - entry_addr` (the assembler/linker resolve it
// statically for no-PIE, PIE, and shared objects alike). The scanner
// recomputes the labeled instruction's guest VA from the section's vaddr,
// reads the module's bytes for that address through the module's PT_LOADs
// (file offsets -- the robust path: registration may run before, during,
// or after the segments are mapped), Zydis-decodes the bytes, and demands
// the exact labeled shape (MOV r/m64,r64 reg==rm for the self-moves, XOR
// r32,r32 reg==rm for is-in). Requests that take multiple arguments
// (poison_range: 3, unpoison_range: 2) are N consecutive self-moves per
// invocation, so each module's per-section entry list is chopped into
// consecutive arity-sized runs; a run with any malformed member is dropped
// whole (firing a group with a stale argument register would poison the
// wrong range).
//
// Everything here is best-effort: a foreign library could carry junk
// sections that merely look like ours, so malformed entries and unknown
// suffixes never abort the guest -- they log a -v note and are skipped.

#include "emulator.h"

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <Zydis.h>

namespace {

// The known requests: section-name suffix -> kind + arity (number of
// labeled self-moves per invocation). is_in's labeled instruction is the
// self-xor rather than a self-move but still takes one "argument" (the
// register it sets to 1).
struct ZegReqInfo {
    const char* suffix;
    uint8_t kind;
    uint32_t arity;
};

constexpr ZegReqInfo kZegReqs[] = {
    {"poison_range", Emulator::ZEG_REQ_POISON_RANGE, 3},
    {"unpoison_range", Emulator::ZEG_REQ_UNPOISON_RANGE, 2},
    {"declassify", Emulator::ZEG_REQ_DEC, 1},
    {"is_in", Emulator::ZEG_REQ_IS_IN, 1},
};

constexpr const char* kZegSectionPrefix = ".zegarmistrz_";

// One raw (unvalidated) entry as read from a section, before decoding.
struct ZegRawEntry {
    uint64_t entry_addr; // guest VA of the 4-byte entry itself
    int64_t delta; // the entry's signed value (self_move_addr - entry_addr)
};

// A validated entry: the labeled instruction's guest VA + its argument
// register (self-move/xor reg==rm index 0..15), in section order.
struct ZegValidEntry {
    uint64_t insn_addr;
    uint8_t reg;
};

// Module PT_LOAD, for translating a guest VA into a file offset.
struct ZegLoadSeg {
    uint64_t vaddr; // ELF vaddr (unbiased)
    uint64_t filesz;
    uint64_t off; // file offset of the page holding vaddr
};

void zeg_vnote(Emulator* emu, const std::string& path, const std::string& msg) {
    if (emu && emu->trace_insn)
        fprintf(stderr, "[zegarmistrz] %s: %s\n", path.c_str(), msg.c_str());
}

// Plausibility gate for a registration bias: every executable PT_LOAD of
// the module must be mapped PROT_EXEC at bias+vaddr from THIS file, right
// now. The guest ld.so mmaps an ELF file several times per module (segment
// installs, and transient whole-file header probes); every one of them
// matches file_mapping_info's offset rule and derives a bias arithmetically,
// but only the real load-base mappings have the module's CODE mapped
// executable at bias+vaddr -- a header-probe map is read-only (and the
// initial whole-span map is the first segment's protection only), so both
// fail this check and never poison the registry with a wrong bias. Guest VA
// == host VA, so /proc/self/maps is the guest's own address space.
bool zeg_bias_plausible(uint64_t bias,
                        const std::vector<Elf64_Phdr>& phdrs,
                        const std::string& path) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f)
        return true; // no maps, no opinion (best effort)
    struct MapsEnt {
        uint64_t start, end;
        bool exec;
        std::string path;
    };
    std::vector<MapsEnt> ents;
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long s = 0, e = 0;
        char perms[8] = {0};
        char pathname[3072] = {0};
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %3071[^\n]", &s, &e,
                   perms, pathname) < 3)
            continue;
        MapsEnt ent;
        ent.start = s;
        ent.end = e;
        ent.exec = strchr(perms, 'x') != nullptr;
        ent.path = pathname;
        ents.push_back(std::move(ent));
    }
    fclose(f);
    bool checked_exec_seg = false;
    for (const auto& p : phdrs) {
        if (p.p_type != PT_LOAD || !(p.p_flags & PF_X) || !p.p_filesz)
            continue;
        checked_exec_seg = true;
        uint64_t lo = bias + p.p_vaddr;
        uint64_t hi = lo + p.p_filesz;
        bool covered = false;
        for (const auto& m : ents) {
            // The emulator's own loader (elf_load_object) maps guest images
            // as anonymous file-COPY mappings, so an empty pathname counts;
            // the guest ld.so's file-backed installs carry the path.
            if (m.exec && m.start <= lo && hi <= m.end &&
                (m.path.empty() || m.path == path)) {
                covered = true;
                break;
            }
        }
        if (!covered)
            return false;
    }
    // A module with no executable file-backed segment cannot carry runnable
    // labeled instructions; skip it.
    return checked_exec_seg;
}

// Maps a decoded register to a GPR index 0..15. Only full GPR names are
// accepted (the labeled forms are movq/xorl); partial names (al, ah, ax,
// eax) map to their index but the width check at the call site rejects
// them. Returns -1 for non-GPR registers (incl. RIP).
int zeg_gpr_index(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15)
        return (int)(r - ZYDIS_REGISTER_RAX);
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D)
        return (int)(r - ZYDIS_REGISTER_EAX);
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W)
        return (int)(r - ZYDIS_REGISTER_AX);
    if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_R15B) {
        if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH)
            return (int)(r - ZYDIS_REGISTER_AH); // AH/CH/DH/BH
        if (r >= ZYDIS_REGISTER_SPL && r <= ZYDIS_REGISTER_DIL)
            return 4 + (int)(r - ZYDIS_REGISTER_SPL);
        if (r >= ZYDIS_REGISTER_R8B)
            return 8 + (int)(r - ZYDIS_REGISTER_R8B);
        return (int)(r - ZYDIS_REGISTER_AL);
    }
    return -1;
}

// Decode up to 15 bytes at `addr` and demand the labeled shape:
//  - ZEG_REQ_IS_IN: `xorl %kN,%kN` (XOR r32,r32 with reg == rm);
//  - anything else: `movq %qN,%qN` (MOV r/m64,r64 with reg == rm, which
//    Zydis canonicalizes to two REGISTER operands naming the same GPR --
//    any GPR, including the REX.B r8-r15 forms).
// On success returns true with the argument register's index in *reg.
bool zeg_decode_special(const uint8_t* code, size_t len, uint8_t kind,
                        uint8_t* reg) {
    ZydisDecoder dec;
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64,
                                       ZYDIS_STACK_WIDTH_64)))
        return false;
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code, len, &insn, ops)))
        return false;
    if (insn.operand_count < 2)
        return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER)
        return false;
    if (ops[0].reg.value != ops[1].reg.value)
        return false;
    int idx = zeg_gpr_index(ops[0].reg.value);
    if (idx < 0)
        return false;
    if (kind == Emulator::ZEG_REQ_IS_IN) {
        // xorl %kN,%kN: 32-bit XOR, both operands the same GPR.
        if (insn.mnemonic != ZYDIS_MNEMONIC_XOR || ops[0].size != 32)
            return false;
    } else {
        // movq %qN,%qN: 64-bit MOV, both operands the same GPR.
        if (insn.mnemonic != ZYDIS_MNEMONIC_MOV || ops[0].size != 64)
            return false;
    }
    *reg = (uint8_t)idx;
    return true;
}

} // namespace

// See emulator.h. Opens the module, scans its .zegarmistrz_* sections,
// validates every entry, chops the per-section lists into arity runs, and
// atomically replaces the registry's contents for the module's span.
void Emulator::zeg_register_module(const std::string& path, uint64_t bias) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (uint64_t)st.st_size < sizeof(Elf64_Ehdr)) {
        close(fd);
        return;
    }
    size_t sz = (size_t)st.st_size;
    void* map = mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;
    const uint8_t* base = (const uint8_t*)map;
    const uint8_t* eof = base + sz; // end-of-file sentinel

    // Collect first; only touch the registry once everything parsed.
    std::vector<ZegSpecial> fresh;
    uint64_t span_lo = UINT64_MAX; // module span (ELF vaddrs, from PT_LOADs)
    uint64_t span_hi = 0;
    uint32_t group_id = 0;
    std::vector<Elf64_Phdr> phdrs; // kept for the bias plausibility check

    do {
        // ELF64 little-endian x86-64 only (guest modules are that or junk
        // we skip).
        if (memcmp(base, ELFMAG, SELFMAG) != 0 ||
            base[EI_CLASS] != ELFCLASS64 || base[EI_DATA] != ELFDATA2LSB ||
            ((const Elf64_Ehdr*)base)->e_machine != EM_X86_64)
            break;
        const Elf64_Ehdr* h = (const Elf64_Ehdr*)base;

        // PT_LOADs: both the guest-VA span (for validation + stale-entry
        // removal) and the VA->file-offset translation for the labeled
        // instructions' bytes.
        std::vector<ZegLoadSeg> loads;
        {
            if (h->e_phnum == 0 ||
                h->e_phoff > (uint64_t)(eof - base) ||
                h->e_phnum > ((uint64_t)(eof - base) - h->e_phoff) /
                                 sizeof(Elf64_Phdr))
                break;
            phdrs.resize(h->e_phnum);
            memcpy(phdrs.data(), base + h->e_phoff,
                   phdrs.size() * sizeof(Elf64_Phdr));
            for (const auto& p : phdrs) {
                if (p.p_type != PT_LOAD)
                    continue;
                uint64_t lo = p.p_vaddr;
                uint64_t hi = p.p_vaddr + p.p_memsz;
                if (hi < lo)
                    continue;
                if (lo < span_lo)
                    span_lo = lo;
                if (hi > span_hi)
                    span_hi = hi;
                if (p.p_filesz)
                    loads.push_back(
                        {p.p_vaddr, p.p_filesz, p.p_offset});
            }
        }
        if (span_hi <= span_lo)
            break; // nothing mappable; skip (never fatal)

        // Section headers, with extended numbering (real counts live in
        // section 0 when e_shnum/e_shstrndx overflow).
        uint64_t shoff = h->e_shoff;
        uint64_t shent = h->e_shentsize;
        uint64_t shnum = h->e_shnum;
        uint64_t shstrndx = h->e_shstrndx;
        if (shent < sizeof(Elf64_Shdr))
            break;
        Elf64_Shdr sh0;
        bool have_sh0 = false;
        if (shoff && shnum == 0 &&
            shoff <= (uint64_t)(eof - base - sizeof(Elf64_Shdr))) {
            memcpy(&sh0, base + shoff, sizeof(sh0));
            have_sh0 = true;
            shnum = sh0.sh_size;
        }
        if (shstrndx == SHN_XINDEX && have_sh0)
            shstrndx = sh0.sh_link;
        if (!shnum || !shoff || shstrndx >= shnum)
            break;
        if (shoff > (uint64_t)(eof - base) ||
            shnum > ((uint64_t)(eof - base) - shoff) / shent)
            break;
        const Elf64_Shdr* shs = (const Elf64_Shdr*)(base + shoff);
        const Elf64_Shdr* strsh = shs + shstrndx;
        if (strsh->sh_type == SHT_NOBITS ||
            strsh->sh_offset > (uint64_t)(eof - base) ||
            strsh->sh_size > (uint64_t)(eof - base) - strsh->sh_offset)
            break;
        const uint8_t* strtab = base + strsh->sh_offset;
        size_t strsz = strsh->sh_size;

        // The per-request entry lists (one per recognized section), in
        // section order (== program order within the module: the linker
        // concatenates same-named input sections in link order).
        struct ZegSecList {
            uint8_t kind;
            uint32_t arity;
            std::vector<ZegRawEntry> entries;
        };
        std::vector<ZegSecList> lists;
        bool saw_unknown = false;

        for (uint64_t i = 0; i < shnum; i++) {
            const Elf64_Shdr* sh = shs + i;
            if (sh->sh_type != SHT_PROGBITS || !(sh->sh_flags & SHF_ALLOC))
                continue;
            if (sh->sh_size == 0 || (sh->sh_size % 4) != 0 ||
                (sh->sh_addr & 3) != 0)
                continue;
            if (sh->sh_offset > (uint64_t)(eof - base) ||
                sh->sh_size > (uint64_t)(eof - base) - sh->sh_offset)
                continue;
            // Section name: NUL-terminated inside shstrtab.
            if (sh->sh_name >= strsz)
                continue;
            const char* name = (const char*)strtab + sh->sh_name;
            size_t left = strsz - sh->sh_name;
            size_t pfxlen = strlen(kZegSectionPrefix);
            if (left <= pfxlen ||
                memcmp(name, kZegSectionPrefix, pfxlen) != 0)
                continue;
            const char* suffix = name + pfxlen;
            const ZegReqInfo* req = nullptr;
            for (const auto& r : kZegReqs) {
                if (strcmp(suffix, r.suffix) == 0) {
                    req = &r;
                    break;
                }
            }
            if (!req) {
                // Unknown suffix: a newer guest against an older emulator.
                // Skip the whole section (never fatal), note it once.
                if (!saw_unknown) {
                    saw_unknown = true;
                    zeg_vnote(this, path,
                              std::string("unknown zegarmistrz section ") +
                                  name + " (skipping; forward compat)");
                }
                continue;
            }
            size_t n = sh->sh_size / 4;
            if (n % req->arity != 0) {
                // A partial trailing group can only be a foreign/junk
                // section; skip it with a note rather than guess.
                zeg_vnote(this, path,
                          std::string(name) + " entry count " +
                              std::to_string(n) + " not a multiple of " +
                              std::to_string(req->arity) + " (skipping)");
                continue;
            }
            const uint8_t* data = base + sh->sh_offset;
            ZegSecList list;
            list.kind = req->kind;
            list.arity = req->arity;
            list.entries.reserve(n);
            for (size_t j = 0; j < n; j++) {
                uint32_t raw;
                memcpy(&raw, data + j * 4, 4);
                ZegRawEntry e;
                e.entry_addr = sh->sh_addr + j * 4; // ELF vaddr
                e.delta = (int64_t)(int32_t)raw;
                list.entries.push_back(e);
            }
            lists.push_back(std::move(list));
        }

        // Validate + chop. For each request list, walk the entries in
        // order, cutting them into consecutive arity-sized runs; every
        // member of a run must decode to the labeled shape, else the WHOLE
        // run is dropped (its argument registers would be stale).
        for (const auto& list : lists) {
            uint32_t arity = list.arity;
            size_t n = list.entries.size();
            for (size_t base_i = 0; base_i + arity <= n; base_i += arity) {
                ZegValidEntry vals[3];
                bool ok = true;
                for (uint32_t s = 0; s < arity && ok; s++) {
                    const ZegRawEntry& e = list.entries[base_i + s];
                    // ELF vaddr of the labeled instruction: entry vaddr +
                    // the entry's signed delta (modular arithmetic handles
                    // the usual backward delta; junk values fail the span
                    // check below). The labeled instruction must sit
                    // inside the module's own PT_LOAD span (a foreign
                    // section could point anywhere).
                    uint64_t insn_vaddr = e.entry_addr + (uint64_t)e.delta;
                    if (insn_vaddr < span_lo || insn_vaddr >= span_hi) {
                        ok = false;
                        break;
                    }
                    // Read the labeled instruction's bytes through the
                    // PT_LOADs (file offsets -- robust regardless of
                    // mapping state). Short reads (file ends within 15
                    // bytes of the instruction) are zero-padded: Zydis
                    // decodes from the front, so the padding only ever
                    // affects instructions that genuinely run off EOF.
                    const ZegLoadSeg* seg = nullptr;
                    for (const auto& l : loads) {
                        if (insn_vaddr >= l.vaddr &&
                            insn_vaddr - l.vaddr < l.filesz) {
                            seg = &l;
                            break;
                        }
                    }
                    if (!seg) {
                        ok = false;
                        break;
                    }
                    uint64_t foff = seg->off + (insn_vaddr - seg->vaddr);
                    uint8_t code[15] = {0};
                    if (foff < (uint64_t)(eof - base)) {
                        size_t avail = (size_t)((eof - base) - foff);
                        if (avail > sizeof(code))
                            avail = sizeof(code);
                        memcpy(code, base + foff, avail);
                    } else {
                        ok = false;
                        break;
                    }
                    uint8_t reg = 0;
                    if (!zeg_decode_special(code, sizeof(code), list.kind,
                                            &reg)) {
                        ok = false;
                        break;
                    }
                    vals[s].insn_addr = bias + insn_vaddr;
                    vals[s].reg = reg;
                }
                if (!ok) {
                    if (trace_insn) {
                        const ZegRawEntry& e0 = list.entries[base_i];
                        char msg[160];
                        snprintf(msg, sizeof(msg),
                                 "malformed .zegarmistrz entry group at "
                                 "vaddr %#llx (dropping the group)",
                                 (unsigned long long)(bias + e0.entry_addr +
                                                      (uint64_t)e0.delta));
                        zeg_vnote(this, path, msg);
                    }
                    continue;
                }
                ZegSpecial sp;
                sp.group = group_id++;
                sp.arity = arity;
                sp.kind = list.kind;
                for (uint32_t s = 0; s < arity; s++) {
                    sp.addr = vals[s].insn_addr;
                    sp.slot = s;
                    for (uint32_t a = 0; a < arity; a++)
                        sp.regs[a] = vals[a].reg;
                    fresh.push_back(sp);
                }
            }
        }
    } while (false);

    munmap(map, sz);

    if (span_hi <= span_lo || !zeg_bias_plausible(bias, phdrs, path)) {
        if (trace_insn && span_hi > span_lo) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "bias %#llx implausible (no executable segment mapped at "
                     "bias+vaddr -- transient ld.so probe map?) -- not "
                     "registering",
                     (unsigned long long)bias);
            zeg_vnote(this, path, msg);
        }
        return;
    }

    if (trace_insn) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "scanned %s (bias %#llx):", path.c_str(),
                 (unsigned long long)bias);
        // Per-request tally: fresh is slot-ordered, so count by kind.
        unsigned counts[5] = {0, 0, 0, 0, 0};
        for (const auto& sp : fresh)
            if (sp.kind < 5)
                counts[sp.kind]++;
        size_t msglen = strlen(msg);
        snprintf(msg + msglen, sizeof(msg) - msglen,
                 " poison=%u unpoison=%u declassify=%u is_in=%u%s", counts[1],
                 counts[2], counts[3], counts[4],
                 fresh.empty() ? " (none registered)" : "");
        zeg_vnote(this, path, msg);
    }

    // Publish: replace everything registered for the module's span (fresh
    // scan wins over any stale copy -- a module's segments can be mapped
    // more than once, e.g. one file-backed mmap per PT_LOAD, and a
    // dlclose/re-dlopen at the same bias must not stack duplicates).
    if (span_hi > span_lo) {
        std::lock_guard<std::mutex> l(zeg_mu);
        zeg_drop_range(bias + span_lo, span_hi - span_lo);
        if (!fresh.empty()) {
            zeg_specials.insert(zeg_specials.end(), fresh.begin(),
                                fresh.end());
            std::sort(zeg_specials.begin(), zeg_specials.end(),
                      [](const ZegSpecial& a, const ZegSpecial& b) {
                          return a.addr < b.addr;
                      });
        }
        has_specials.store(!zeg_specials.empty(),
                           std::memory_order_relaxed);
    }
}

// See emulator.h. Caller holds zeg_mu.
void Emulator::zeg_drop_range(uint64_t start, uint64_t len) {
    if (!len || zeg_specials.empty())
        return;
    uint64_t end = start + len;
    if (end < start)
        end = UINT64_MAX;
    std::vector<ZegSpecial> out;
    out.reserve(zeg_specials.size());
    for (const auto& sp : zeg_specials) {
        if (sp.addr < start || sp.addr >= end)
            out.push_back(sp);
    }
    zeg_specials.swap(out);
    has_specials.store(!zeg_specials.empty(), std::memory_order_relaxed);
}

// See emulator.h.
void Emulator::zeg_unregister_range(uint64_t start, uint64_t len) {
    std::lock_guard<std::mutex> l(zeg_mu);
    zeg_drop_range(start, len);
}
