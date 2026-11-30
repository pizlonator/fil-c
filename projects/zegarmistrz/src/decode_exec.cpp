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

// Zydis-based x86-64 interpreter. Single dispatch switch in exec_one().
// Per-instruction semantics live in exec_* functions below, grouped by
// category. Memory always flows through mem_* (see mem.h).

#include "decode_exec.h"

#include <Zydis.h>
#include <cfenv>
#include <cmath>
#include <cpuid.h>
#include <csignal>
#include <fcntl.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <x86intrin.h>

#include <string>

#include "cpu.h"
#include "emulator.h"
#include "mem.h"
#include "syscall.h"


// --- engine-wide, taint-free state (moved out of the former anonymous
// namespaces; shared verbatim by both Engine instantiations) ------
namespace {
thread_local ZydisDecoder t_decoder;

thread_local bool t_decoder_init = false;

thread_local ZydisFormatter t_formatter;

thread_local bool t_formatter_init = false;

struct Dec {
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    uint8_t code[15];
};

// Decode one instruction at cpu->rip.  A thread-local direct-mapped cache
// keyed by guest RIP and validated against the actual instruction bytes
// makes fetch+decode cheap for compute-bound loops: Dec is a pure function
// of (RIP, bytes), so a byte-validated hit is exact, and self-modifying or
// rewritten code (byte mismatch, unmapped page) falls back to a full Zydis
// decode automatically.
struct DecCacheEntry {
    uint64_t rip = 0;
    size_t len = 0;
    uint8_t code[15] = {0};
    bool filled = false;
    Dec dec;
};

constexpr unsigned kDecCacheBits = 12;

constexpr size_t kDecCacheSize = 1u << kDecCacheBits;

// Heap-allocated (lazily, per thread): the cache is 4K entries of 1176
// bytes each (~4.6MB per guest thread; a thread_local TLS block that size
// would blow the emulator's per-thread TLS budget and break guest thread
// creation).  4K slots are enough: the working set of even a hot loop over
// hundreds of functions fits, and misses only cost a full Zydis decode.
thread_local DecCacheEntry* t_dec_cache = nullptr;

// === dispatcher / loop / core dump ==========================================


std::mutex g_bus_lock; // emulates the x86 bus lock for LOCK-prefixed insns

// --- cannot-var-time-op: data-dependent execution-time checks ---------------
// Classification follows x86_64_data_dependent_timing.md (repo root):
// §4 known var-time => KNOWN, §5 suspects => PLAUSIBLE, §6+§7 => GUARANTEED.
// Everything else => OTHER (only mode "everything" traps). Branch (CTRL) and
// address (ADDR) dependencies are the existing cannot-branch / cannot-index
// checks and are deliberately NOT re-checked here.
//
// Only mnemonics zegarmistrz actually implements are listed; an unimplemented
// mnemonic classifies as OTHER but never dispatches (it fails later with an
// "unimplemented" guest error -- in "everything" mode such an instruction
// with a tainted operand reports var-time first; both are fatal guest errors).


enum class VarTimeClass { GUARANTEED, KNOWN, PLAUSIBLE, OTHER };

static uint64_t dbg_lo = 0, dbg_hi = 0, dbg_base = 0;

static uint64_t dbg2_lo = 0, dbg2_hi = 0, dbg2_base = 0;

static bool dbg_init = false;

static char dbg_needle[128] = {0};

static char dbg2_needle[128] = {0};

} // namespace

// The whole engine below is a class template over the taint sidecar type:
// Taint (plain, default), HistoryTaint (--history: the same three
// enforcement bits plus a bounded trail of the guest PCs that produced or
// consumed the poison), or DeepHistoryTaint (--history=N/full: the trail's
// steps are recorded guest stacks instead of single PCs). Every former
// file-scope/anonymous-namespace function became a static member and runs
// for any type; the bodies AND the comments are carried over from the
// pre-templating file (member definitions kept at their original
// indentation). Only run_cpu_loop is exported (see the explicit
// instantiations after the class); nothing else here emits external
// symbols. The intentional edits relative to the pre-templating file are:
// the static-member conversion itself, note_store_op (store-PC recording on
// the sidecar passed by mutable reference), the poison_history_of(...)
// argument added to the taint-fault guest_error calls, exec_one's
// zeg_history_pc/zeg_history_seq set, exec_one's registers/emu snapshot for
// records_frames taints (zeg_history_regs/zeg_history_emu feed
// --history=N/full stack recording), the ZegHistStep-valued poison_history_of
// (both history taints store ZegHistStep steps directly: the operation's PC,
// its recording seq, and the recorded stack in callers for the deep modes),
// the catch sites passing e.poison_history,
// check_var_time's offending-operand threading (vt_off), the run_cpu_loop
// wrapper (explicitly instantiated for Taint, HistoryTaint and
// DeepHistoryTaint), and the removal of two in-class forward declarations
// (exec_evex_pcmpeq, exec_evex_movd), plus two compile-warning cleanups (an
// unused local in exec_vpermd and %lx formats in the IFMA debug print).
// The RCPSS/RSQRTSS (and packed RCPPS/RSQRTPS + VEX vrcpps/vrsqrtps)
// approximation results are hardware lookup tables, not IEEE ops, and the
// tables are HOST-RELATIVE: they are probed out of the LOCAL CPU's
// rcpss/rsqrtss lazily, at the first rcp/rcpps/rsqrt/rsqrtps execution
// (zeg_ensure_fp_tables below). No vendor's silicon is hard-coded -- a
// binary moved to a different machine re-probes that machine and follows
// it, so the x86sem rcp/ and rsqrt/ differentials pass on any x86-64 host
// with no manual recalibration step. (That recalibration was the documented
// pain point of the previous committed-table design: the Intel i9-14900HX
// and AMD Zen 5 lookup tables genuinely differ -- 31/140 of the x86sem
// corpus's rcp results and 20/306 of its rsqrt results -- so a committed
// table calibrated on either vendor fails the other vendor's box.)
//
// The model (zeg_rcp_bits/zeg_rsqrt_bits below) has host-independent
// exponent rules and special cases; only the mantissa table contents are
// host-relative:
//   RCP:   sign | (253 - e) << 23 | zeg_rcp_table[m >> zeg_fp_shift]
//          (underflowing exponent -> zero; 0/denormal -> inf; inf -> 0
//          with the sign kept; NaN -> quieted)
//   RSQRT: (190 - ceil(e/2)) << 23 |
//          (e & 1 ? zeg_rsqrt_table_127 : zeg_rsqrt_table_126)[m >> zeg_fp_shift]
//          (0/denormal -> inf; +inf -> 0; -inf/negative finite -> the QNaN
//          indefinite; NaN -> quieted)
// Calibration method (zeg_calibrate_fp_tables below): probe the host on one
// representative input per (mantissa-prefix x exponent-parity) group to
// fill the tables, then verify. The verification has two layers: per
// prefix group, 8 pseudo-random low-mantissa variants must reproduce the
// stored entry bit-exactly (the granularity check -- any intra-group
// variance means the hardware distinguishes more low-mantissa bits than
// the index width, and the calibration refines to a wider table and
// re-verifies), and then the assembled model must reproduce the host
// bit-exactly over a uniform-random sample covering every exponent
// 1..254 (the last two exercise the RCP underflow-to-zero branch) and
// both signs (this pins exponent-independence of the mantissa
// lookup and the odd/even exponent parity split, not just the table). The
// probes are a few hundred thousand rcpss/rsqrtss executions -- about
// 0.7ms -- and are deterministic (fixed-seed LCG), so the calibrated
// tables are identical from run to run.

// The tables are indexed [m >> zeg_fp_shift]. The initial index width is
// the finest any calibrated silicon has needed so far (shift 11: mantissa
// bits [22:11], 4096 entries -- AMD Zen 5; the earlier Intel i9-14900HX
// ignores mantissa bit 11 and simply pairs adjacent entries at this
// width). If the invariance probes ever see variance at this width, the
// calibration refines (shift -= 1, doubling each table) down to the floor
// below. Variance even at the floor is a loud failure: it would be silicon
// outside the model, and no x86-64 host has ever shown it.
static unsigned zeg_fp_shift = 11;
static const unsigned zeg_fp_shift_floor = 8; // bit 8: 32768 entries/table
static uint32_t zeg_rcp_table[1u << (23 - zeg_fp_shift_floor)];
static uint32_t zeg_rsqrt_table_126[1u << (23 - zeg_fp_shift_floor)];
static uint32_t zeg_rsqrt_table_127[1u << (23 - zeg_fp_shift_floor)];

// One host probe: run THIS machine's rcpss (resp. rsqrtss) on one float
// bit pattern and return the result bits.
static inline uint32_t zeg_host_rcpss(uint32_t x) {
    float f, r;
    memcpy(&f, &x, 4);
    _mm_store_ss(&r, _mm_rcp_ss(_mm_set_ss(f)));
    uint32_t out;
    memcpy(&out, &r, 4);
    return out;
}

static inline uint32_t zeg_host_rsqrtss(uint32_t x) {
    float f, r;
    memcpy(&f, &x, 4);
    _mm_store_ss(&r, _mm_rsqrt_ss(_mm_set_ss(f)));
    uint32_t out;
    memcpy(&out, &r, 4);
    return out;
}

// Fixed-seed LCG: the probe inputs -- hence the calibrated tables -- are
// identical from run to run.
static inline uint32_t zeg_probe_rand(uint32_t* st) {
    *st = *st * 1664525u + 1013904223u;
    return *st >> 8;
}

// The hardware RCPSS/RSQRTSS approximations as a model over the calibrated
// tables (only call these after zeg_ensure_fp_tables has calibrated them;
// the exec sites enforce that). Exponent rules and special cases are
// host-independent; the table contents are the only host-relative part.
// Specials: RCP: 0->inf, denormal->inf, inf->0 (sign kept), NaN->quieted;
// RSQRT: 0->inf, denormal->inf, +inf->0, -inf/-finite->the QNaN
// indefinite, NaN->quieted.
static uint32_t zeg_rcp_bits(uint32_t x) {
    uint32_t sign = x & 0x80000000u;
    uint32_t e = (x >> 23) & 0xff;
    uint32_t m = x & 0x7fffffu;
    if (e == 0xff) {
        if (m == 0)
            return sign ? 0x80000000u : 0; // inf -> 0 (sign kept)
        return x | 0x00400000u;            // NaN -> quieted
    }
    if (e == 0)
        return sign | 0x7f800000u;         // zero/denormal -> inf
    int oe = 253 - (int)e;
    if (oe <= 0)
        return sign;                       // underflowing -> zero
    return sign | ((uint32_t)oe << 23) | zeg_rcp_table[m >> zeg_fp_shift];
}

static uint32_t zeg_rsqrt_bits(uint32_t x) {
    uint32_t sign = x & 0x80000000u;
    uint32_t e = (x >> 23) & 0xff;
    uint32_t m = x & 0x7fffffu;
    if (e == 0xff) {
        if (m == 0)
            return sign ? 0xffc00000u : 0; // -inf -> indefinite, +inf -> 0
        return x | 0x00400000u;            // NaN -> quieted
    }
    if (e == 0)
        return sign | 0x7f800000u;         // zero/denormal -> inf
    if (sign)
        return 0xffc00000u;                // negative finite -> indefinite
    int oe = 190 - (e + 1) / 2;            // 190 - ceil(e/2)
    const uint32_t* tbl = (e & 1) ? zeg_rsqrt_table_127 : zeg_rsqrt_table_126;
    return ((uint32_t)oe << 23) | tbl[m >> zeg_fp_shift];
}

// Build the three tables at the index width sh by probing the host on one
// representative input per (mantissa-prefix x exponent-parity) group, then
// verify (see the method comment above): 8 random low-mantissa variants per
// group at the build exponents (granularity check), and the full model over
// every exponent 1..254 with random mantissas and both signs (model check;
// 253/254 exercise the RCP underflow-to-zero branch).
// Representative build exponents: RCP at e=127 (model output exponent field
// 253 - 127 = 126), RSQRT even-parity at e=126 (190 - 127/2 = 127), RSQRT
// odd-parity at e=127 (190 - 128/2 = 126). Every probe input is a
// normalized float and every expected result is normal, so ambient MXCSR
// FTZ/DAZ/RC cannot perturb a probe; the caller still runs the probes under
// the architecturally default MXCSR to keep calibration independent of any
// guest-set FP environment. Returns false with a stderr report if the
// probes contradict the model at this width (intra-group variance -> the
// caller refines; anything else is a loud failure).
static bool zeg_calibrate_fp_tables_at_shift(unsigned sh) {
    const uint32_t nent = 1u << (23 - sh);
    zeg_fp_shift = sh;
    for (uint32_t p = 0; p < nent; p++) {
        uint32_t x = (127u << 23) | (p << sh);
        uint32_t r = zeg_host_rcpss(x);
        if ((r & 0x80000000u) || ((r >> 23) != 126)) {
            fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: host rcpss(%08x) = %08x "
                            "contradicts the model's exponent rule (want exponent field 126)\n",
                    x, r);
            return false;
        }
        zeg_rcp_table[p] = r & 0x7fffffu;
        x = (126u << 23) | (p << sh);
        r = zeg_host_rsqrtss(x);
        if ((r & 0x80000000u) || ((r >> 23) != 127)) {
            fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: host rsqrtss(%08x) = %08x "
                            "contradicts the model's exponent rule (want exponent field 127)\n",
                    x, r);
            return false;
        }
        zeg_rsqrt_table_126[p] = r & 0x7fffffu;
        x = (127u << 23) | (p << sh);
        r = zeg_host_rsqrtss(x);
        if ((r & 0x80000000u) || ((r >> 23) != 126)) {
            fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: host rsqrtss(%08x) = %08x "
                            "contradicts the model's exponent rule (want exponent field 126)\n",
                    x, r);
            return false;
        }
        zeg_rsqrt_table_127[p] = r & 0x7fffffu;
    }
    // Granularity check: the hardware result must be invariant within each
    // index-width mantissa group, or the tables would silently mis-model
    // the low bits the index discards.
    uint32_t st = 0x5eed1234u;
    for (uint32_t p = 0; p < nent; p++) {
        for (int i = 0; i < 8; i++) {
            uint32_t lo = (zeg_probe_rand(&st) >> 13) & ((1u << sh) - 1u);
            uint32_t x = (127u << 23) | (p << sh) | lo;
            uint32_t r = zeg_host_rcpss(x);
            if (r != ((126u << 23) | zeg_rcp_table[p])) {
                fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: rcpss varies within "
                                "the %06x mantissa group at the %u-bit index (%08x -> %08x vs "
                                "group entry %06x)\n",
                        p << sh, 23 - sh, x, r, zeg_rcp_table[p]);
                return false;
            }
            x = (126u << 23) | (p << sh) | lo;
            r = zeg_host_rsqrtss(x);
            if (r != ((127u << 23) | zeg_rsqrt_table_126[p])) {
                fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: rsqrtss varies within "
                                "the %06x mantissa group (even exponents) at the %u-bit index "
                                "(%08x -> %08x vs group entry %06x)\n",
                        p << sh, 23 - sh, x, r, zeg_rsqrt_table_126[p]);
                return false;
            }
            x = (127u << 23) | (p << sh) | lo;
            r = zeg_host_rsqrtss(x);
            if (r != ((126u << 23) | zeg_rsqrt_table_127[p])) {
                fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: rsqrtss varies within "
                                "the %06x mantissa group (odd exponents) at the %u-bit index "
                                "(%08x -> %08x vs group entry %06x)\n",
                        p << sh, 23 - sh, x, r, zeg_rsqrt_table_127[p]);
                return false;
            }
        }
    }
    // Model check: the assembled model (exponent rules + calibrated tables)
    // must reproduce this host bit-exactly at every exponent class, both
    // signs included -- this is what makes the table usable for all inputs,
    // not just the build exponents. 384 uniform-random mantissas per
    // exponent per op family (deterministic seed). The sweep runs through
    // exponent 254 so the model's RCP underflow-to-zero branch (the
    // `253 - e <= 0` rule, reached at exponents 253 and 254) is checked
    // against the host too, not just the normal-path exponent classes;
    // RSQRT stays on its normal path at those exponents.
    st = 0xc0ffeeu;
    for (uint32_t e = 1; e <= 254; e++) {
        for (int i = 0; i < 384; i++) {
            uint32_t m = zeg_probe_rand(&st) & 0x7fffffu;
            uint32_t x = ((i & 1) ? 0x80000000u : 0u) | (e << 23) | m;
            if (zeg_host_rcpss(x) != zeg_rcp_bits(x)) {
                fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: model rcp(%08x) = %08x "
                                "but host rcpss = %08x (exponent %u)\n",
                        x, zeg_rcp_bits(x), zeg_host_rcpss(x), e);
                return false;
            }
            if (zeg_host_rsqrtss(x) != zeg_rsqrt_bits(x)) {
                fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: model rsqrt(%08x) = %08x "
                                "but host rsqrtss = %08x (exponent %u)\n",
                        x, zeg_rsqrt_bits(x), zeg_host_rsqrtss(x), e);
                return false;
            }
        }
    }
    return true;
}

// The one-time calibration: probe under the architecturally default MXCSR
// (all exceptions masked, round-to-nearest, no FTZ/DAZ; restored after --
// a guest may have changed the host MXCSR before its first rcpss), refine
// the index width if the granularity check demands it, and optionally dump
// the calibrated tables for cross-host comparison (ZEG_DUMP_FP_TABLES=<path>).
static bool zeg_calibrate_fp_tables(void) {
    const unsigned saved_csr = _mm_getcsr();
    _mm_setcsr(0x1f80u);
    unsigned sh = 11;
    bool ok = false;
    for (;;) {
        ok = zeg_calibrate_fp_tables_at_shift(sh);
        if (ok)
            break;
        if (sh == zeg_fp_shift_floor) {
            fprintf(stderr, "zegarmistrz: rcp/rsqrt host calibration FAILED: rcpss/rsqrtss "
                            "mantissa lookups still vary within %u-entry groups at the %u-bit "
                            "index floor (or contradict the exponent model); this CPU's "
                            "approximation hardware is outside the calibrated model\n",
                    1u << (23 - zeg_fp_shift_floor), 23 - zeg_fp_shift_floor);
            break;
        }
        fprintf(stderr, "zegarmistrz: rcp/rsqrt calibration: variance at the %u-bit mantissa "
                        "index; refining to %u entries/table\n",
                23 - sh, 1u << (23 - sh - 1));
        sh--;
    }
    _mm_setcsr(saved_csr);
    if (ok && getenv("ZEG_DUMP_FP_TABLES") != nullptr) {
        const char* path = getenv("ZEG_DUMP_FP_TABLES");
        FILE* f = fopen(path, "w");
        if (f == nullptr) {
            fprintf(stderr, "zegarmistrz: cannot write ZEG_DUMP_FP_TABLES=%s\n", path);
        } else {
            const uint32_t nent = 1u << (23 - zeg_fp_shift);
            const struct { const char* name; const uint32_t* tbl; } tabs[3] = {
                {"rcp", zeg_rcp_table},
                {"rsqrt126", zeg_rsqrt_table_126},
                {"rsqrt127", zeg_rsqrt_table_127},
            };
            fprintf(f, "# zegarmistrz calibrated rcp/rsqrt tables: index shift %u "
                       "(%u entries/table)\n",
                    zeg_fp_shift, nent);
            for (const auto& t : tabs) {
                fprintf(f, "%s\n", t.name);
                for (uint32_t i = 0; i < nent; i++)
                    fprintf(f, "%08x%s", t.tbl[i], ((i & 7) == 7 || i + 1 == nent) ? "\n" : " ");
            }
            fclose(f);
        }
    }
    return ok;
}

// Lazy once-trigger for the calibration. Thread-safe: guest threads run on
// host threads (pthread_create in src/syscall.cpp), so two guest threads
// can reach their first rcpss concurrently; the C++11 magic static makes
// the calibration run exactly once even then.
static bool zeg_ensure_fp_tables(void) {
    static bool ok = zeg_calibrate_fp_tables();
    return ok;
}


template<typename TaintT>
struct Engine {
    using Taint = TaintT;
    using CPU = ::CPU<TaintT>;
    using GPRValue = ::GPRValue<TaintT>;
    using XMMValue = ::XMMValue<TaintT>;
    using VecVal = ::VecVal<TaintT>;
    using GuestError = ::GuestError<TaintT>;

    // Offending value's poison trail for GuestError ({} for plain Taint):
    // a list of ZegHistSteps, one per recorded operation (the operation's PC
    // + its recording seq; the deep modes keep the recorded stack in each
    // step's callers).
    static std::vector<ZegHistStep> poison_history_of(const Taint& t) {
        if constexpr (TaintT::has_history)
            return t.history;
        else
            return {};
    }

    // Store-side history recording + poison-map folding. The engine's
    // mem_note_store call sites go through this so the sidecar carrying the
    // stored value's provenance records the store PC. Where the site stages
    // a copy of the value (scalar stores via op_store's Val, push64's
    // parameter, staged vector results), the note lands on that staging
    // object and is transient with it; where the sidecar is a live register
    // sidecar (e.g. the vector-store sites pass cpu->xmm[i].taint) the note
    // is durable. The store lands durably in the destination bytes' poison
    // history too: mem_note_store writes the stored value's trail (which
    // ends with this store PC) plus the store PC into each destination
    // byte, so later loads inherit the whole journey through memory
    // (see mem_note_store).
    static void note_store_op(CPU* cpu, uint64_t addr, size_t size, Taint& t) {
        if constexpr (TaintT::has_history)
                         t.note_op_pc();
        mem_note_store(cpu, addr, size, t);
    }


// --- operand access --------------------------------------------------------

    struct Val {
        uint64_t v = 0;
        Taint taint;
    };

    static void ensure_decoder() {
        if (!t_decoder_init) {
            ZydisDecoderInit(&t_decoder, ZYDIS_MACHINE_MODE_LONG_64,
                             ZYDIS_STACK_WIDTH_64);
            t_decoder_init = true;
        }
        if (!t_formatter_init) {
            ZydisFormatterInit(&t_formatter, ZYDIS_FORMATTER_STYLE_INTEL);
            t_formatter_init = true;
        }
    }

    static const Dec& fetch_decode(CPU* cpu) {
        ensure_decoder();
        uint8_t raw[15];
        size_t n = mem_read_code(cpu, cpu->rip, raw);
        if (!t_dec_cache)
            t_dec_cache = new DecCacheEntry[kDecCacheSize];
        DecCacheEntry& e = t_dec_cache[(cpu->rip >> 2) & (kDecCacheSize - 1)];
        if (e.filled && e.rip == cpu->rip && e.len == n &&
            memcmp(e.code, raw, n) == 0)
            return e.dec;
        Dec d;
        memset(&d, 0, sizeof(d));
        memcpy(d.code, raw, n);
        if (!ZYAN_SUCCESS(
                ZydisDecoderDecodeFull(&t_decoder, d.code, n, &d.insn, d.ops)))
            guest_error(cpu, "bad instruction encoding (decode failed)", cpu->rip);
        if (d.insn.length == 0 || d.insn.length > (ZyanU8)n)
            guest_error(cpu, "bad instruction length", cpu->rip);
        e.rip = cpu->rip;
        e.len = n;
        memcpy(e.code, raw, n);
        e.dec = d;
        e.filled = true;
        return e.dec;
    }
// Number of addressable operands: explicit + implicit, in decoded order,
// skipping hidden ones (RFLAGS, implicit RSP/RIP snapshots, ...). All
// exec_* handlers index d.ops[] in this space, e.g. `test al, 1` is
// op0=AL(implicit), op1=imm(explicit).

    static int explicit_ops(const Dec& d) {
        int n = 0;
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility != ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                n++;
        }
        return n;
    }

// --- register mapping ------------------------------------------------------
// GPR: returns index 0..15, size in bytes (1/2/4/8), shift in bits (0 or 8
// for AH/CH/DH/BH).
    static bool reg_to_gpr(ZydisRegister r, int& idx, int& size, int& shift) {
        shift = 0;
        if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_R15B) {
            size = 1;
            switch (r) {
            case ZYDIS_REGISTER_AL: idx = 0; return true;
            case ZYDIS_REGISTER_CL: idx = 1; return true;
            case ZYDIS_REGISTER_DL: idx = 2; return true;
            case ZYDIS_REGISTER_BL: idx = 3; return true;
            case ZYDIS_REGISTER_AH: idx = 0; shift = 8; return true;
            case ZYDIS_REGISTER_CH: idx = 1; shift = 8; return true;
            case ZYDIS_REGISTER_DH: idx = 2; shift = 8; return true;
            case ZYDIS_REGISTER_BH: idx = 3; shift = 8; return true;
            case ZYDIS_REGISTER_SPL: idx = 4; return true;
            case ZYDIS_REGISTER_BPL: idx = 5; return true;
            case ZYDIS_REGISTER_SIL: idx = 6; return true;
            case ZYDIS_REGISTER_DIL: idx = 7; return true;
            default: idx = 8 + (r - ZYDIS_REGISTER_R8B); return true;
            }
        }
        if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W) {
            size = 2;
            idx = r - ZYDIS_REGISTER_AX;
            return true;
        }
        if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) {
            size = 4;
            idx = r - ZYDIS_REGISTER_EAX;
            return true;
        }
        if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) {
            size = 8;
            idx = r - ZYDIS_REGISTER_RAX;
            return true;
        }
        return false;
    }

// Vector register: index 0..31, width in bytes (16/32/64).
    static bool reg_to_vec(ZydisRegister r, int& idx, int& width) {
        if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM31) {
            idx = r - ZYDIS_REGISTER_XMM0;
            width = 16;
            return true;
        }
        if (r >= ZYDIS_REGISTER_YMM0 && r <= ZYDIS_REGISTER_YMM31) {
            idx = r - ZYDIS_REGISTER_YMM0;
            width = 32;
            return true;
        }
        if (r >= ZYDIS_REGISTER_ZMM0 && r <= ZYDIS_REGISTER_ZMM31) {
            idx = r - ZYDIS_REGISTER_ZMM0;
            width = 64;
            return true;
        }
        return false;
    }

// --- flags -----------------------------------------------------------------

    static bool parity8(uint8_t v) {
        v ^= v >> 4;
        v ^= v >> 2;
        v ^= v >> 1;
        return (v & 1) == 0;
    }

    static uint64_t mask_for(int w) {
        if (w == 8)
            return ~0ULL;
        return (w == 4) ? 0xffffffffULL : (w == 2) ? 0xffffULL : 0xffULL;
    }

    static void flags_add(CPU* cpu, int w, uint64_t a, uint64_t b, uint64_t r) {
        uint64_t m = mask_for(w);
        a &= m;
        b &= m;
        r &= m;
        unsigned bits = w * 8;
        cpu->set_flag(FLAG_CF, r < a);
        bool sa = (a >> (bits - 1)) & 1, sb = (b >> (bits - 1)) & 1,
            sr = (r >> (bits - 1)) & 1;
        cpu->set_flag(FLAG_OF, (sa == sb) && (sr != sa));
        cpu->set_flag(FLAG_ZF, r == 0);
        cpu->set_flag(FLAG_SF, sr);
        cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
        cpu->set_flag(FLAG_AF, ((a ^ b ^ r) & 0x10) != 0);
    }

    static void flags_sub(CPU* cpu, int w, uint64_t a, uint64_t b, uint64_t r) {
        uint64_t m = mask_for(w);
        a &= m;
        b &= m;
        r &= m;
        unsigned bits = w * 8;
        cpu->set_flag(FLAG_CF, a < b);
        bool sa = (a >> (bits - 1)) & 1, sb = (b >> (bits - 1)) & 1,
            sr = (r >> (bits - 1)) & 1;
        cpu->set_flag(FLAG_OF, (sa != sb) && (sr != sa));
        cpu->set_flag(FLAG_ZF, r == 0);
        cpu->set_flag(FLAG_SF, sr);
        cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
        cpu->set_flag(FLAG_AF, ((a ^ b ^ r) & 0x10) != 0);
    }

    static void flags_logic(CPU* cpu, int w, uint64_t r) {
        r &= mask_for(w);
        cpu->set_flag(FLAG_CF, false);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_ZF, r == 0);
        cpu->set_flag(FLAG_SF, (r >> (w * 8 - 1)) & 1);
        cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
        cpu->set_flag(FLAG_AF, false);
    }

// Condition codes shared by Jcc/SETcc/CMOVcc.
    static bool eval_cond(CPU* cpu, ZydisMnemonic m) {
        bool cf = cpu->cf(), pf = cpu->pf(), zf = cpu->zf(), sf = cpu->sf(),
            of = cpu->of();
        switch (m) {
        case ZYDIS_MNEMONIC_JO:
        case ZYDIS_MNEMONIC_SETO:
        case ZYDIS_MNEMONIC_CMOVO: return of;
        case ZYDIS_MNEMONIC_JNO:
        case ZYDIS_MNEMONIC_SETNO:
        case ZYDIS_MNEMONIC_CMOVNO: return !of;
        case ZYDIS_MNEMONIC_JB:
        case ZYDIS_MNEMONIC_SETB:
        case ZYDIS_MNEMONIC_CMOVB: return cf;
        case ZYDIS_MNEMONIC_JNB:
        case ZYDIS_MNEMONIC_SETNB:
        case ZYDIS_MNEMONIC_CMOVNB: return !cf;
        case ZYDIS_MNEMONIC_JZ:
        case ZYDIS_MNEMONIC_SETZ:
        case ZYDIS_MNEMONIC_CMOVZ: return zf;
        case ZYDIS_MNEMONIC_JNZ:
        case ZYDIS_MNEMONIC_SETNZ:
        case ZYDIS_MNEMONIC_CMOVNZ: return !zf;
        case ZYDIS_MNEMONIC_JBE:
        case ZYDIS_MNEMONIC_SETBE:
        case ZYDIS_MNEMONIC_CMOVBE: return cf || zf;
        case ZYDIS_MNEMONIC_JNBE:
        case ZYDIS_MNEMONIC_SETNBE:
        case ZYDIS_MNEMONIC_CMOVNBE: return !cf && !zf;
        case ZYDIS_MNEMONIC_JS:
        case ZYDIS_MNEMONIC_SETS:
        case ZYDIS_MNEMONIC_CMOVS: return sf;
        case ZYDIS_MNEMONIC_JNS:
        case ZYDIS_MNEMONIC_SETNS:
        case ZYDIS_MNEMONIC_CMOVNS: return !sf;
        case ZYDIS_MNEMONIC_JP:
        case ZYDIS_MNEMONIC_SETP:
        case ZYDIS_MNEMONIC_CMOVP: return pf;
        case ZYDIS_MNEMONIC_JNP:
        case ZYDIS_MNEMONIC_SETNP:
        case ZYDIS_MNEMONIC_CMOVNP: return !pf;
        case ZYDIS_MNEMONIC_JL:
        case ZYDIS_MNEMONIC_SETL:
        case ZYDIS_MNEMONIC_CMOVL: return sf != of;
        case ZYDIS_MNEMONIC_JNL:
        case ZYDIS_MNEMONIC_SETNL:
        case ZYDIS_MNEMONIC_CMOVNL: return sf == of;
        case ZYDIS_MNEMONIC_JLE:
        case ZYDIS_MNEMONIC_SETLE:
        case ZYDIS_MNEMONIC_CMOVLE: return zf || (sf != of);
        case ZYDIS_MNEMONIC_JNLE:
        case ZYDIS_MNEMONIC_SETNLE:
        case ZYDIS_MNEMONIC_CMOVNLE: return !zf && (sf == of);
        default: return false;
        }
    }

    static bool is_jcc(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_JO:
        case ZYDIS_MNEMONIC_JNO:
        case ZYDIS_MNEMONIC_JB:
        case ZYDIS_MNEMONIC_JNB:
        case ZYDIS_MNEMONIC_JZ:
        case ZYDIS_MNEMONIC_JNZ:
        case ZYDIS_MNEMONIC_JBE:
        case ZYDIS_MNEMONIC_JNBE:
        case ZYDIS_MNEMONIC_JS:
        case ZYDIS_MNEMONIC_JNS:
        case ZYDIS_MNEMONIC_JP:
        case ZYDIS_MNEMONIC_JNP:
        case ZYDIS_MNEMONIC_JL:
        case ZYDIS_MNEMONIC_JNL:
        case ZYDIS_MNEMONIC_JLE:
        case ZYDIS_MNEMONIC_JNLE: return true;
        default: return false;
        }
    }

    static bool is_setcc(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_SETO:
        case ZYDIS_MNEMONIC_SETNO:
        case ZYDIS_MNEMONIC_SETB:
        case ZYDIS_MNEMONIC_SETNB:
        case ZYDIS_MNEMONIC_SETZ:
        case ZYDIS_MNEMONIC_SETNZ:
        case ZYDIS_MNEMONIC_SETBE:
        case ZYDIS_MNEMONIC_SETNBE:
        case ZYDIS_MNEMONIC_SETS:
        case ZYDIS_MNEMONIC_SETNS:
        case ZYDIS_MNEMONIC_SETP:
        case ZYDIS_MNEMONIC_SETNP:
        case ZYDIS_MNEMONIC_SETL:
        case ZYDIS_MNEMONIC_SETNL:
        case ZYDIS_MNEMONIC_SETLE:
        case ZYDIS_MNEMONIC_SETNLE: return true;
        default: return false;
        }
    }

    static bool is_cmovcc(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_CMOVO:
        case ZYDIS_MNEMONIC_CMOVNO:
        case ZYDIS_MNEMONIC_CMOVB:
        case ZYDIS_MNEMONIC_CMOVNB:
        case ZYDIS_MNEMONIC_CMOVZ:
        case ZYDIS_MNEMONIC_CMOVNZ:
        case ZYDIS_MNEMONIC_CMOVBE:
        case ZYDIS_MNEMONIC_CMOVNBE:
        case ZYDIS_MNEMONIC_CMOVS:
        case ZYDIS_MNEMONIC_CMOVNS:
        case ZYDIS_MNEMONIC_CMOVP:
        case ZYDIS_MNEMONIC_CMOVNP:
        case ZYDIS_MNEMONIC_CMOVL:
        case ZYDIS_MNEMONIC_CMOVNL:
        case ZYDIS_MNEMONIC_CMOVLE:
        case ZYDIS_MNEMONIC_CMOVNLE: return true;
        default: return false;
        }
    }


// Compute linear address of a memory operand WITHOUT any cannot-index
// checks. next_rip = address of the following instruction (for
// RIP-relative). Only callers that never actually access memory (LEA,
// which is pure address arithmetic) may use this directly; anything that
// touches memory must go through resolve_mem below.
    static uint64_t compute_ea(CPU* cpu, const ZydisDecodedOperand& op, uint64_t next_rip) {
        uint64_t base = 0, index = 0, scale = op.mem.scale ? op.mem.scale : 1;
        bool has_base = false;
        if (op.mem.base != ZYDIS_REGISTER_NONE) {
            if (op.mem.base == ZYDIS_REGISTER_RIP) {
                base = next_rip;
                has_base = true;
            } else {
                int idx, size, shift;
                if (!reg_to_gpr(op.mem.base, idx, size, shift))
                    guest_error(cpu, "unsupported base register in memory operand");
                base = cpu->gpr[idx].val;
                has_base = true;
            }
        }
        if (op.mem.index != ZYDIS_REGISTER_NONE) {
            int idx, size, shift;
            if (!reg_to_gpr(op.mem.index, idx, size, shift))
                guest_error(cpu, "unsupported index register in memory operand");
            uint64_t iv = cpu->gpr[idx].val;
            // Index is used at its natural width; 32-bit index is zero-extended.
            if (size == 4)
                iv &= 0xffffffffULL;
            else if (size == 2)
                iv &= 0xffffULL;
            else if (size == 1)
                iv &= 0xffULL;
            index = iv * scale;
        }
        int64_t disp = op.mem.disp.has_displacement ? op.mem.disp.value : 0;
        // LEA semantics: the result is base + index*scale + disp -- segment
        // overrides are IGNORED (real LEA computes only the offset), so no
        // fs/gs base is added here. resolve_mem adds it for real accesses.
        uint64_t addr = (has_base ? base : 0) + index + (uint64_t)(int64_t)disp;
        return addr;
    }

// Compute linear address of a memory operand that the instruction is about
// to access. A cannot-index-tainted register may not feed the address of
// any instruction that touches memory (base or index, doc 3.1), so this
// faults on them. LEA deliberately bypasses this via compute_ea above: it
// computes an address without ever touching memory. Unlike compute_ea
// (which computes the offset only, ignoring segment overrides like real
// LEA), this adds the fs/gs segment base for actual accesses.
    static uint64_t resolve_mem(CPU* cpu, const ZydisDecodedOperand& op, uint64_t next_rip) {
        if (op.mem.base != ZYDIS_REGISTER_NONE &&
            op.mem.base != ZYDIS_REGISTER_RIP) {
            int idx, size, shift;
            if (!reg_to_gpr(op.mem.base, idx, size, shift))
                guest_error(cpu, "unsupported base register in memory operand");
            if (cpu->gpr[idx].taint.cannot_index)
                guest_error(cpu, "tainted (cannot-index) value used as address base",
                            0, poison_history_of(cpu->gpr[idx].taint));
        }
        if (op.mem.index != ZYDIS_REGISTER_NONE) {
            int idx, size, shift;
            if (!reg_to_gpr(op.mem.index, idx, size, shift))
                guest_error(cpu, "unsupported index register in memory operand");
            if (cpu->gpr[idx].taint.cannot_index)
                guest_error(cpu, "tainted (cannot-index) value used as address index",
                            0, poison_history_of(cpu->gpr[idx].taint));
        }
        uint64_t addr = compute_ea(cpu, op, next_rip);
        if (op.mem.segment == ZYDIS_REGISTER_FS)
            addr += cpu->fs_base;
        else if (op.mem.segment == ZYDIS_REGISTER_GS)
            addr += cpu->gs_base;
        return addr;
    }

// Load an explicit operand as an integer of its operand size.
    static Val op_load(CPU* cpu, const Dec& d, int oi) {
        const auto& op = d.ops[oi];
        Val r;
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            if (op.reg.value == ZYDIS_REGISTER_RIP) {
                r.v = cpu->rip + d.insn.length;
                return r;
            }
            int idx, size, shift;
            if (!reg_to_gpr(op.reg.value, idx, size, shift))
                guest_error(cpu, "unsupported register operand");
            uint64_t full = cpu->gpr[idx].val;
            r.v = (full >> shift) & mask_for(size);
            r.taint = cpu->gpr[idx].taint;
            return r;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned bytes = op.size / 8;
            switch (bytes) {
            case 1: r.v = mem_load8(cpu, addr); break;
            case 2: r.v = mem_load16(cpu, addr); break;
            case 4: r.v = mem_load32(cpu, addr); break;
            case 8: r.v = mem_load64(cpu, addr); break;
            default: guest_error(cpu, "unsupported memory operand size");
            }
            // Poisoning: loads from cannot-branch/index memory taint the value.
            mem_get_taint(addr, bytes, &r.taint);
            return r;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            if (op.imm.is_signed)
                r.v = (uint64_t)op.imm.value.s;
            else
                r.v = op.imm.value.u;
            return r;
        }
        guest_error(cpu, "unsupported operand type in op_load");
    }

// Store an integer to an explicit register/memory operand.
    static void op_store(CPU* cpu, const Dec& d, int oi, Val v) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, size, shift;
            if (!reg_to_gpr(op.reg.value, idx, size, shift))
                guest_error(cpu, "unsupported register operand");
            uint64_t full = cpu->gpr[idx].val;
            if (size == 4 && shift == 0) {
                // 32-bit writes zero-extend.
                full = v.v & 0xffffffffULL;
            } else if (size == 8) {
                full = v.v;
            } else {
                uint64_t m = mask_for(size) << shift;
                full = (full & ~m) | ((v.v & mask_for(size)) << shift);
            }
            cpu->gpr[idx].val = full;
            cpu->gpr[idx].taint = v.taint;
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned bytes = op.size / 8;
            switch (bytes) {
            case 1: mem_store8(cpu, addr, (uint8_t)v.v); break;
            case 2: mem_store16(cpu, addr, (uint16_t)v.v); break;
            case 4: mem_store32(cpu, addr, (uint32_t)v.v); break;
            case 8: mem_store64(cpu, addr, v.v); break;
            default: guest_error(cpu, "unsupported memory operand size");
            }
            // Poisoning: a stored tainted value poisons the destination.
            note_store_op(cpu, addr, bytes, v.taint);
            return;
        }
        guest_error(cpu, "cannot store to non-register/memory operand");
    }

// Vector operand byte access. Optional taint out-params (cb/ci) report the
// cannot-branch/index taint of the loaded bytes (register sidecar or memory
// poison); vec_store_bytes takes the stored value's taint for mem_note_store
// and propagates register sidecars.
    static void vec_load_bytes(CPU* cpu, const Dec& d, int oi, uint8_t* out, unsigned n,
                               Taint* t = nullptr) {
        const auto& op = d.ops[oi];
        if (t)
            t->clear();
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported vector register");
            memcpy(out, cpu->xmm[idx].bytes, n);
            if (t)
                *t = cpu->xmm[idx].taint;
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            mem_load_bytes(cpu, addr, out, n);
            if (t)
                mem_get_taint(addr, n, t);
            else {
                Taint tmp;
                mem_get_taint(addr, n, &tmp);
                (void)tmp;
            }
            return;
        }
        guest_error(cpu, "unsupported vector operand");
    }

    static void vec_store_bytes(CPU* cpu, const Dec& d, int oi, const uint8_t* in, unsigned n,
                                bool zero_upper, unsigned total_width, Taint t) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported vector register");
            memcpy(cpu->xmm[idx].bytes, in, n);
            cpu->xmm[idx].taint = t;
            if (zero_upper) {
                unsigned zfrom = n < total_width ? n : total_width;
                // VEX: zero everything above n up to 64? No: VEX128 zeros
                // bits[255:128]... but upper ZMM bits: VEX zeros only up to
                // max VL? Real hardware: VEX-encoded insns zero bits above VL
                // up to 512 (actually up to MAXVL=512 for AVX512-capable? No:
                // VEX zeros upper bits of the full ZMM? VEX zeroes bits
                // MAXVL-1:VL where MAXVL is 512 if AVX512... on this host,
                // VEX128 zeros ymm upper + zmm upper? Yes: VEX zeros DEST[MAXVL-1:VL].
                // Phase 1: zero everything above n.
                if (zfrom < MAX_VEC_BYTES)
                    memset(cpu->xmm[idx].bytes + zfrom, 0, MAX_VEC_BYTES - zfrom);
            }
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            mem_store_bytes(cpu, addr, in, n);
            note_store_op(cpu, addr, n, t);
            return;
        }
        guest_error(cpu, "cannot store vector to operand");
    }

// VecVal overloads: taint lives in VecVal.taint. Raw-pointer overloads
// above (for sub-vectors) use Taint as well (no bool pairs).
    static void vec_load_bytes(CPU* cpu, const Dec& d, int oi, VecVal& out, unsigned n) {
        const auto& op = d.ops[oi];
        out.taint.clear();
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported vector register");
            memcpy(out.bytes, cpu->xmm[idx].bytes, n);
            out.taint = cpu->xmm[idx].taint;
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            mem_load_bytes(cpu, addr, out.bytes, n);
            mem_get_taint(addr, n, &out.taint);
            return;
        }
        guest_error(cpu, "unsupported vector operand");
    }

    static void vec_store_bytes(CPU* cpu, const Dec& d, int oi, const VecVal& in, unsigned n,
                                bool zero_upper, unsigned total_width) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported vector register");
            memcpy(cpu->xmm[idx].bytes, in.bytes, n);
            cpu->xmm[idx].taint = in.taint;
            if (zero_upper) {
                unsigned zfrom = n < total_width ? n : total_width;
                if (zfrom < MAX_VEC_BYTES)
                    memset(cpu->xmm[idx].bytes + zfrom, 0, MAX_VEC_BYTES - zfrom);
            }
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            mem_store_bytes(cpu, addr, in.bytes, n);
            Taint t = in.taint;
            note_store_op(cpu, addr, n, t);
            return;
        }
        guest_error(cpu, "cannot store vector to operand");
    }

// --- taint helpers ---------------------------------------------------------
// All computation propagates the OR of inputs' taint bits (cannot-branch,
// cannot-index, cannot-var-time-op as whole Taint values), except self-xor
// (and self-sub) of the same register, which produce untagged zero.

    static void flags_taint2(CPU* cpu, Val a, Val b) {
        cpu->flags_taint = a.taint | b.taint;
    }

    static void flags_taint1(CPU* cpu, Val a) {
        cpu->flags_taint = a.taint;
    }

    static void flags_clear(CPU* cpu) {
        cpu->flags_taint.clear();
    }

    static void check_flags_taint(CPU* cpu, const char* what) {
        // Orthogonality invariant: branch conditions are the cannot-branch
        // dimension. cannot-index NEVER fires here -- it only guards memory
        // address computations, so branching on a cannot-index-poisoned value
        // (e.g. a key byte compared inside libc) must run.
        if (cpu->flags_taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) value used in branch condition",
                        0, poison_history_of(cpu->flags_taint));
        (void)what;
    }

// True when all explicit register vector operands denote the same register
// (self-xor idiom: result is zero regardless of input, taint clears).
    static bool vec_self_op(const Dec& d) {
        int first = -1;
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                continue;
            if (d.ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER)
                return false;
            int idx, width;
            if (!reg_to_vec(d.ops[i].reg.value, idx, width))
                return false;
            if (first < 0)
                first = idx;
            else if (first != idx)
                return false;
        }
        return first >= 0;
    }

    static uint64_t next_rip(CPU* cpu, const Dec& d) { return cpu->rip + d.insn.length; }

    static void push64(CPU* cpu, uint64_t v, Taint t = Taint()) {
        uint64_t rsp = cpu->gpr[ZG_RSP].val - 8;
        if (cpu->gpr[ZG_RSP].taint.cannot_index)
            guest_error(cpu, "tainted RSP used by push",
                        0, poison_history_of(cpu->gpr[ZG_RSP].taint));
        mem_store64(cpu, rsp, v);
        // Record the stored value's taint on the new stack slot: a clean push
        // clears stale poison (via clear-on-store), a tainted push poisons it.
        note_store_op(cpu, rsp, 8, t);
        // RSP taint tracks the pointer only: it keeps its old taint (normally
        // clean) and must NOT OR in the stored value's taint. Otherwise every
        // push of a tainted value would taint RSP and all later RSP-relative
        // accesses would false-positive in resolve_mem.
        cpu->gpr[ZG_RSP].val = rsp;
    }

// Pop preserving the stack slot's taint (loaded bytes' poison sidecar).
// RSP itself keeps its old taint; only .val advances.
    static Val pop64(CPU* cpu) {
        uint64_t rsp = cpu->gpr[ZG_RSP].val;
        if (cpu->gpr[ZG_RSP].taint.cannot_index)
            guest_error(cpu, "tainted RSP used by pop",
                        0, poison_history_of(cpu->gpr[ZG_RSP].taint));
        uint64_t v = mem_load64(cpu, rsp);
        Val r;
        r.v = v;
        mem_get_taint(rsp, 8, &r.taint);
        cpu->gpr[ZG_RSP].val = rsp + 8;
        return r;
    }

    static void trace_insn(CPU* cpu, const Dec& d) {
        char buf[256];
        if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(
                             &t_formatter, &d.insn, d.ops, d.insn.operand_count_visible, buf,
                             sizeof(buf), cpu->rip, nullptr)))
            fprintf(stderr, "[zegarmistrz:tid=%d] %#lx: %s\n", cpu->tid, cpu->rip, buf);
        else
            fprintf(stderr, "[zegarmistrz:tid=%d] %#lx: <unformattable>\n", cpu->tid,
                    cpu->rip);
        fflush(stderr);
    }

    [[noreturn]] static void unimplemented(CPU* cpu, const Dec& d, const char* what) {
        static thread_local char msg[256];
        const char* m = ZydisMnemonicGetString(d.insn.mnemonic);
        snprintf(msg, sizeof(msg), "unimplemented %s (%s)", m ? m : "?", what);
        guest_error(cpu, msg, cpu->rip);
    }


// === integer ALU / data movement ============================================
// All exec_* take (CPU*, const Dec&) and update RIP on success.

    static int common_int_width(const Dec& d) {
        // Width from first explicit operand with nonzero size.
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                continue;
            if (d.ops[i].visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT)
                continue;
            if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER ||
                d.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (d.ops[i].size)
                    return d.ops[i].size / 8;
            }
        }
        // Fallback: implicit register operands (e.g. AL in `test al, 1`).
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                continue;
            if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER ||
                d.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (d.ops[i].size)
                    return d.ops[i].size / 8;
            }
        }
        guest_error<Taint>(nullptr, "cannot determine operand width");
    }


// Target of a near branch/call operand (relative imm or absolute reg/mem).
    static uint64_t branch_target(CPU* cpu, const Dec& d, int oi) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint64_t base = cpu->rip + d.insn.length;
            if (op.imm.is_relative) {
                int64_t off = op.imm.is_signed ? op.imm.value.s : (int64_t)op.imm.value.u;
                return base + (uint64_t)off;
            }
            return op.imm.is_signed ? (uint64_t)op.imm.value.s : op.imm.value.u;
        }
        Val v = op_load(cpu, d, oi);
        // Orthogonality invariant: the branch target is control flow, so only
        // the cannot-branch dimension applies. It is not a memory address --
        // cannot-index never fires here.
        if (v.taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) branch target",
                        0, poison_history_of(v.taint));
        return v.v;
    }

    // === section-label host calls ==========================================
    //
    // Guest modules request host services with LABELED instructions instead
    // of a magic call target: next to the instruction that carries the
    // request sits a 4-byte back-reference in an ELF section named
    // ".zegarmistrz_<request>" (emitted by include/zegarmistrz.h; scanned by
    // zeg_sections.cpp, which fills the Emulator registry this dispatch
    // reads). The labeled instruction itself is a no-op (a `movq %qN,%qN`
    // self-move, or the `xorl %kN,%kN` self-xor for is-in), so native
    // execution is unaffected; under the emulator, executing a registered
    // instruction fires the whole request (a multi-argument request's
    // registration carries every argument register, pre-resolved from the
    // group's consecutive self-moves at registration time, and only the
    // group's FIRST self-move is registered -- the rest execute as the
    // plain no-ops they are). Guests without any labeled module never touch
    // this code: every hook is gated on emu->has_specials (a relaxed atomic
    // that is false until some module registers a label).

    // Registry lookup by instruction RIP. Copies the hit into *out and
    // returns true: the registry mutex is released before the request
    // fires, so the caller must not hold on to registry-internal pointers
    // (a concurrent dlopen/dlclose may replace the vector's contents).
    static bool zeg_lookup(CPU* cpu, uint64_t rip, Emulator::ZegSpecial* out) {
        if (!cpu->emu->has_specials.load(std::memory_order_relaxed))
            return false;
        std::lock_guard<std::mutex> l(cpu->emu->zeg_mu);
        const std::vector<Emulator::ZegSpecial>& v = cpu->emu->zeg_specials;
        size_t lo = 0, hi = v.size();
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (v[mid].addr < rip)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo >= v.size() || v[lo].addr != rip)
            return false;
        *out = v[lo];
        return true;
    }

    // Fire a whole request at the group's FIRST labeled instruction: read
    // every pre-resolved argument register (registration decoded them from
    // the group's consecutive self-moves) and issue the request.
    // zeg_history_pc is this firing instruction's PC (set pre-advance at
    // exec_one entry), which is what the poison-history trails record as
    // the poisoning call site.
    static void zeg_fire_group(CPU* cpu, const Emulator::ZegSpecial& sp) {
        uint64_t args[3] = {0, 0, 0};
        for (uint32_t i = 0; i < sp.arity && i < 3; i++)
            args[i] = cpu->gpr[sp.regs[i]].val;
        zeg_fire_request(cpu, sp.kind, args);
    }

    // A MOV executed: is it one of ours? Only the exact labeled shape (a
    // register==register self-move) can be, and the registry decides by
    // RIP. Returns true when the instruction was a labeled one (the caller
    // still runs the ordinary no-op move + RIP advance afterwards -- the
    // self-move's architectural effect is exact either way).
    static bool zeg_mov_special(CPU* cpu, const Dec& d) {
        if (d.ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            d.ops[1].type != ZYDIS_OPERAND_TYPE_REGISTER ||
            d.ops[0].reg.value != d.ops[1].reg.value)
            return false;
        Emulator::ZegSpecial sp;
        if (!zeg_lookup(cpu, cpu->rip, &sp))
            return false;
        if (sp.kind == Emulator::ZEG_REQ_UNPOISON_INT64) {
            // Unpoison-int64: the whole GPR loses its taint (the value is
            // untouched -- the self-move is a no-op). The defensive
            // re-check just keeps registration and decode in agreement.
            int idx, size, shift;
            if (reg_to_gpr(d.ops[0].reg.value, idx, size, shift) &&
                idx == (int)sp.regs[0])
                cpu->gpr[idx].taint.clear();
            return true;
        }
        if (sp.kind == Emulator::ZEG_REQ_POISON_RANGE ||
            sp.kind == Emulator::ZEG_REQ_UNPOISON_RANGE) {
            // This is the group's FIRST (and only registered) self-move:
            // fire the whole request, reading every pre-resolved argument
            // register.
            zeg_fire_group(cpu, sp);
            return true;
        }
        return false; // is-in labels live on the self-xor, not a move
    }

    static void exec_mov(CPU* cpu, const Dec& d) {
        // Section-label host calls: a labeled self-move fires its request
        // (unpoison-int64 / poison / unpoison) and then falls through to
        // the exact no-op move below. Gated on has_specials so guests
        // without labeled modules pay only one relaxed atomic load here.
        if (cpu->emu->has_specials.load(std::memory_order_relaxed))
            zeg_mov_special(cpu, d);
        Val s = op_load(cpu, d, 1);
        op_store(cpu, d, 0, s);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_lea(CPU* cpu, const Dec& d) {
        // LEA computes an address but never accesses memory: it is pure
        // arithmetic (compilers emit it for ordinary adds like `x = y + 42`),
        // so it must NOT trip the cannot-index checks, which only apply to
        // instructions that actually touch memory. The taint still propagates
        // into the destination: the result is derived from the address
        // registers, so a later real memory access through it (or a var-time op
        // on it) still faults.
        if (d.ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY)
            guest_error(cpu, "LEA without memory operand");
        Val v;
        v.v = compute_ea(cpu, d.ops[1], cpu->rip + d.insn.length);
        const auto& op = d.ops[1];
        Taint t;
        if (op.mem.base != ZYDIS_REGISTER_NONE &&
            op.mem.base != ZYDIS_REGISTER_RIP) {
            int idx, size, shift;
            if (reg_to_gpr(op.mem.base, idx, size, shift))
                t |= cpu->gpr[idx].taint;
        }
        if (op.mem.index != ZYDIS_REGISTER_NONE) {
            int idx, size, shift;
            if (reg_to_gpr(op.mem.index, idx, size, shift))
                t |= cpu->gpr[idx].taint;
        }
        v.taint = t;
        op_store(cpu, d, 0, v);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_xchg(CPU* cpu, const Dec& d) {
        Val a = op_load(cpu, d, 0);
        Val b = op_load(cpu, d, 1);
        op_store(cpu, d, 0, b);
        op_store(cpu, d, 1, a);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_push(CPU* cpu, const Dec& d) {
        Val v = op_load(cpu, d, 0);
        push64(cpu, v.v, v.taint);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pop(CPU* cpu, const Dec& d) {
        Val val = pop64(cpu);
        op_store(cpu, d, 0, val);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_leave(CPU* cpu, const Dec& d) {
        // MOV RSP,RBP semantics: RSP takes RBP's value and pointer taint.
        cpu->gpr[ZG_RSP].val = cpu->gpr[ZG_RBP].val;
        cpu->gpr[ZG_RSP].taint = cpu->gpr[ZG_RBP].taint;
        Val v = pop64(cpu);
        cpu->gpr[ZG_RBP].val = v.v;
        cpu->gpr[ZG_RBP].taint = v.taint;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_enter(CPU* cpu, const Dec& d) {
        // ENTER imm16, imm8. Rare; implement the general form.
        Val alloc = op_load(cpu, d, 0); // bytes to allocate
        Val nesting = op_load(cpu, d, 1);
        // Preserve taint across the frame pushes (push64 keeps RSP taint but
        // records slot taint via mem_note_store).
        push64(cpu, cpu->gpr[ZG_RBP].val, cpu->gpr[ZG_RBP].taint);
        uint64_t frame = cpu->gpr[ZG_RSP].val;
        // RBP at this point still holds the old frame pointer for the copies.
        Taint old_rsp_taint = cpu->gpr[ZG_RSP].taint;
        unsigned level = (unsigned)nesting.v & 0x1f;
        if (level > 0) {
            for (unsigned i = 1; i < level; i++) {
                uint64_t a = cpu->gpr[ZG_RBP].val - i * 8;
                // The nesting copies read [RBP - i*8]: a real memory access
                // whose address depends on RBP (doc 3.1), so a cannot-index
                // taint on RBP must fault here (like the RSP checks in
                // push/pop/ret).
                if (cpu->gpr[ZG_RBP].taint.cannot_index)
                    guest_error(cpu, "tainted RBP used by enter",
                                0, poison_history_of(cpu->gpr[ZG_RBP].taint));
                uint64_t w = mem_load64(cpu, a);
                Taint t;
                mem_get_taint(a, 8, &t);
                Val wv;
                wv.v = w;
                wv.taint = t;
                (void)wv;
                push64(cpu, w, t);
            }
            push64(cpu, frame, old_rsp_taint);
        }
        cpu->gpr[ZG_RBP].val = frame;
        cpu->gpr[ZG_RBP].taint = old_rsp_taint;
        // New RSP = frame - alloc: pointer derived from frame and alloc size, so
        // it inherits both the old RSP taint and the alloc-size taint. The
        // nesting level controls the loop above (branch-like), so its taint
        // propagates too.
        cpu->gpr[ZG_RSP].val = frame - (alloc.v & 0xffff);
        cpu->gpr[ZG_RSP].taint = old_rsp_taint | alloc.taint | nesting.taint;
        cpu->rip = next_rip(cpu, d);
    }

// ADD/SUB/ADC/SBB/CMP/AND/OR/XOR/TEST shared core.
    static void exec_alu(CPU* cpu, const Dec& d, ZydisMnemonic m) {
        int n = explicit_ops(d);
        if (n < 2)
            guest_error(cpu, "alu needs 2 operands");
        Val dst = op_load(cpu, d, 0);
        Val src = op_load(cpu, d, 1);
        int w = common_int_width(d);
        uint64_t dm = mask_for(w);
        uint64_t a = dst.v & dm, b = src.v & dm;
        bool is_zero_idiom = (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                              d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                              d.ops[0].reg.value == d.ops[1].reg.value);
        Val out;
        switch (m) {
        case ZYDIS_MNEMONIC_ADD: {
            uint64_t r = (a + b) & dm;
            flags_add(cpu, w, a, b, r);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_ADC: {
            uint64_t c = cpu->cf() ? 1 : 0;
            unsigned bits = w * 8;
            uint64_t m = mask_for(w);
            __uint128_t full = (__uint128_t)(a & m) + (b & m) + c;
            uint64_t r = (uint64_t)full & m;
            cpu->set_flag(FLAG_CF, ((full >> bits) & 1) != 0);
            bool sa = ((a & m) >> (bits - 1)) & 1, sb = ((b & m) >> (bits - 1)) & 1;
            bool sr = (r >> (bits - 1)) & 1;
            // OF: signed overflow of (dst + src + CF). The textbook
            // same-sign/different-result-sign rule extends EXACTLY to the
            // carry-in form (brute-force verified for every 8-bit
            // (dst, src, CF) triple against true arithmetic, and
            // probe-verified against the hardware oracle on 8/16/32/64-bit
            // corners). The previous of1^of2 carry decomposition inverted
            // the carry-in term: e.g. adc with 0x7f + 0x00 + CF=1 = 0x80 is
            // signed overflow (hardware OF=1) but the old code produced 0.
            cpu->set_flag(FLAG_OF, (sa == sb) && (sr != sa));
            cpu->set_flag(FLAG_ZF, r == 0);
            cpu->set_flag(FLAG_SF, sr);
            cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
            cpu->set_flag(FLAG_AF, ((a ^ b ^ r) & 0x10) != 0);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_CMP: {
            if (m == ZYDIS_MNEMONIC_SUB && is_zero_idiom) {
                // sub reg,reg == 0: clears taint like xor.
                flags_logic(cpu, w, 0);
                flags_clear(cpu);
                out.v = 0;
                out.taint.clear();
                op_store(cpu, d, 0, out);
                cpu->rip = next_rip(cpu, d);
                return;
            }
            uint64_t r = (a - b) & dm;
            flags_sub(cpu, w, a, b, r);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_SBB: {
            uint64_t c = cpu->cf() ? 1 : 0;
            unsigned bits = w * 8;
            uint64_t m = mask_for(w);
            uint64_t av = a & m, bv = b & m;
            uint64_t r = (av - bv - c) & m;
            cpu->set_flag(FLAG_CF, av < bv || (av == bv && c != 0));
            bool sa = (av >> (bits - 1)) & 1, sb = (bv >> (bits - 1)) & 1;
            bool sr = (r >> (bits - 1)) & 1;
            // OF: signed overflow of (dst - src - CF): the textbook
            // different-sign/different-result-sign rule extended exactly to
            // the borrow-in form (brute-force verified over every 8-bit
            // (dst, src, CF) triple and probe-verified against the hardware
            // oracle on 8/16/32/64-bit corners; the previous of1^of2
            // decomposition inverted the borrow-in term).
            cpu->set_flag(FLAG_OF, (sa != sb) && (sr != sa));
            cpu->set_flag(FLAG_ZF, r == 0);
            cpu->set_flag(FLAG_SF, sr);
            cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
            cpu->set_flag(FLAG_AF, ((av ^ bv ^ r) & 0x10) != 0);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_TEST: {
            uint64_t r = a & b;
            flags_logic(cpu, w, r);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_OR: {
            uint64_t r = a | b;
            flags_logic(cpu, w, r);
            out.v = r;
            break;
        }
        case ZYDIS_MNEMONIC_XOR: {
            if (is_zero_idiom) {
                // The labeled is-in self-xor (.zegarmistrz_is_in): instead
                // of the hardware zero, the emulator produces 1 -- that is
                // how is_in_zegarmistrz() reports presence (the same
                // instruction natively is a plain xor and yields 0). Flags
                // are computed from the produced result; op_store's 32-bit
                // view zero-extends, so the full GPR reads exactly 1.
                Emulator::ZegSpecial sp;
                if (cpu->emu->has_specials.load(std::memory_order_relaxed) &&
                    zeg_lookup(cpu, cpu->rip, &sp) &&
                    sp.kind == Emulator::ZEG_REQ_IS_IN) {
                    flags_logic(cpu, w, 1);
                    out.v = 1;
                    out.taint.clear();
                    op_store(cpu, d, 0, out);
                    cpu->rip = next_rip(cpu, d);
                    return;
                }
                flags_logic(cpu, w, 0);
                flags_clear(cpu);
                out.v = 0;
                out.taint.clear();
                if (m == ZYDIS_MNEMONIC_XOR) {
                    op_store(cpu, d, 0, out);
                    cpu->rip = next_rip(cpu, d);
                    return;
                }
            }
            uint64_t r = a ^ b;
            flags_logic(cpu, w, r);
            out.v = r;
            break;
        }
        default: guest_error(cpu, "bad alu op");
        }
        // Taint propagation (except zero idiom handled above).
        // ADC and SBB consume CF, so flags_taint flows into both result and flags.
        if (m == ZYDIS_MNEMONIC_ADC || m == ZYDIS_MNEMONIC_SBB) {
            Taint t = dst.taint | src.taint | cpu->flags_taint;
            out.taint = t;
            cpu->flags_taint = t;
        } else {
            out.taint = dst.taint | src.taint;
            flags_taint2(cpu, dst, src);
        }
        if (m == ZYDIS_MNEMONIC_CMP || m == ZYDIS_MNEMONIC_TEST) {
            cpu->rip = next_rip(cpu, d);
            return;
        }
        op_store(cpu, d, 0, out);
        // LOCK-prefixed read-modify-write on memory should be atomic. Since we
        // did load-then-store, add atomicity via host CAS retry for the mem case.
        // (Phase 1: single-threaded-correct; helper-thread races on the same
        // word are benign for the hello corpus which uses futexes properly.)
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_incdec(CPU* cpu, const Dec& d, bool is_inc) {
        Val v = op_load(cpu, d, 0);
        int w = common_int_width(d);
        uint64_t m = mask_for(w);
        uint64_t a = v.v & m;
        uint64_t r = is_inc ? (a + 1) & m : (a - 1) & m;
        bool old_cf = cpu->cf();
        if (is_inc)
            flags_add(cpu, w, a, 1, r);
        else
            flags_sub(cpu, w, a, 1, r);
        cpu->set_flag(FLAG_CF, old_cf); // INC/DEC preserve CF
        Val out;
        out.v = r;
        out.taint = v.taint;
        flags_taint1(cpu, v);
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_neg(CPU* cpu, const Dec& d) {
        Val v = op_load(cpu, d, 0);
        int w = common_int_width(d);
        uint64_t m = mask_for(w);
        uint64_t a = v.v & m;
        uint64_t r = (-a) & m;
        flags_sub(cpu, w, 0, a, r);
        Val out;
        out.v = r;
        out.taint = v.taint;
        flags_taint1(cpu, v);
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_not(CPU* cpu, const Dec& d) {
        Val v = op_load(cpu, d, 0);
        int w = common_int_width(d);
        Val out;
        out.v = (~v.v) & mask_for(w);
        out.taint = v.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_shift(CPU* cpu, const Dec& d, ZydisMnemonic m) {
        Val dst = op_load(cpu, d, 0);
        Val cnt = op_load(cpu, d, 1);
        int w = common_int_width(d);
        unsigned bits = w * 8;
        uint64_t count = cnt.v & (bits == 64 ? 63 : 31);
        uint64_t a = dst.v & mask_for(w);
        Val out;
        out.taint = dst.taint | cnt.taint;
        if (count == 0) {
            cpu->rip = next_rip(cpu, d);
            return;
        }
        uint64_t r = 0;
        bool cf = false, of = false;
        if (m == ZYDIS_MNEMONIC_SHL) {
            r = (a << count) & mask_for(w);
            cf = (a >> (bits - count)) & 1;
            if (count == 1)
                of = ((r >> (bits - 1)) & 1) ^ cf;
        } else if (m == ZYDIS_MNEMONIC_SHR) {
            r = (a >> count) & mask_for(w);
            cf = (a >> (count - 1)) & 1;
            if (count == 1)
                of = (a >> (bits - 1)) & 1;
        } else if (m == ZYDIS_MNEMONIC_SAR) {
            // w is in bytes: 1/2/4/8.
            if (w == 1)
                r = (uint64_t)(int64_t)((int8_t)a >> (count & 7)) & 0xff;
            else if (w == 2)
                r = (uint64_t)(int64_t)((int16_t)a >> (count & 15)) & 0xffff;
            else if (w == 4)
                r = (uint64_t)(int64_t)((int32_t)a >> (count & 31)) & 0xffffffffULL;
            else
                r = (uint64_t)((int64_t)a >> count);
            cf = (a >> (count - 1)) & 1;
            if (count == 1)
                of = false;
        } else if (m == ZYDIS_MNEMONIC_ROL) {
            count %= bits;
            r = ((a << count) | (a >> (bits - count))) & mask_for(w);
            cf = r & 1;
            if (count == 1)
                of = ((r >> (bits - 1)) & 1) ^ cf;
        } else if (m == ZYDIS_MNEMONIC_ROR) {
            count %= bits;
            r = ((a >> count) | (a << (bits - count))) & mask_for(w);
            cf = (r >> (bits - 1)) & 1;
            if (count == 1)
                of = ((r >> (bits - 1)) & 1) ^ ((r >> (bits - 2)) & 1);
        } else if (m == ZYDIS_MNEMONIC_RCL || m == ZYDIS_MNEMONIC_RCR) {
            unsigned total = bits + 1;
            uint64_t c = count % total;
            __uint128_t big = (__uint128_t)a | ((__uint128_t)(cpu->cf() ? 1 : 0) << bits);
            __uint128_t mod = (__uint128_t)1 << total;
            if (m == ZYDIS_MNEMONIC_RCL)
                big = ((big << c) | (big >> (total - c))) % mod;
            else
                big = ((big >> c) | (big << (total - c))) % mod;
            cf = (big >> bits) & 1;
            r = (uint64_t)big & mask_for(w);
            if (c == 1)
                of = ((r >> (bits - 1)) & 1) ^ cf;
            out.taint |= cpu->flags_taint;
        } else {
            guest_error(cpu, "bad shift op");
        }
        cpu->set_flag(FLAG_CF, cf);
        if (count == 1)
            cpu->set_flag(FLAG_OF, of);
        if (m == ZYDIS_MNEMONIC_SHL || m == ZYDIS_MNEMONIC_SHR || m == ZYDIS_MNEMONIC_SAR) {
            cpu->set_flag(FLAG_ZF, (r & mask_for(w)) == 0);
            cpu->set_flag(FLAG_SF, (r >> (bits - 1)) & 1);
            cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
        }
        out.v = r;
        cpu->flags_taint = out.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_imul(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        int w = common_int_width(d);
        Val out;
        if (n == 1) {
            // One-operand signed multiply: RDX:RAX = RAX * src.
            Val src = op_load(cpu, d, 0);
            if (w == 1) {
                int16_t r = (int16_t)(int8_t)(cpu->gpr[ZG_RAX].val & 0xff) *
                    (int8_t)(src.v & 0xff);
                cpu->gpr[ZG_RAX].val =
                    (cpu->gpr[ZG_RAX].val & ~0xffffULL) | ((uint16_t)r);
                bool o = r != (int8_t)r;
                cpu->set_flag(FLAG_CF, o);
                cpu->set_flag(FLAG_OF, o);
            } else if (w == 2) {
                int32_t r = (int32_t)(int16_t)(cpu->gpr[ZG_RAX].val & 0xffff) *
                    (int16_t)(src.v & 0xffff);
                cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | (r & 0xffff);
                cpu->gpr[ZG_RDX].val = (cpu->gpr[ZG_RDX].val & ~0xffffULL) | ((r >> 16) & 0xffff);
                bool o = r != (int16_t)r;
                cpu->set_flag(FLAG_CF, o);
                cpu->set_flag(FLAG_OF, o);
            } else if (w == 4) {
                int64_t r = (int64_t)(int32_t)(cpu->gpr[ZG_RAX].val & 0xffffffffULL) *
                    (int32_t)(src.v & 0xffffffffULL);
                cpu->gpr[ZG_RAX].val = (uint32_t)r;
                cpu->gpr[ZG_RDX].val = (uint32_t)(r >> 32);
                bool o = r != (int32_t)r;
                cpu->set_flag(FLAG_CF, o);
                cpu->set_flag(FLAG_OF, o);
            } else {
                __int128 r = (__int128)(int64_t)cpu->gpr[ZG_RAX].val * (int64_t)src.v;
                cpu->gpr[ZG_RAX].val = (uint64_t)r;
                cpu->gpr[ZG_RDX].val = (uint64_t)(r >> 64);
                bool o = r != (int64_t)r;
                cpu->set_flag(FLAG_CF, o);
                cpu->set_flag(FLAG_OF, o);
            }
            cpu->set_flag(FLAG_ZF, false);
            cpu->set_flag(FLAG_SF, false);
            cpu->set_flag(FLAG_PF, false);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        Val s1 = op_load(cpu, d, n - 1); // last operand is source/imm
        Val s0 = (n == 3) ? op_load(cpu, d, 1) : op_load(cpu, d, 0);
        if (w == 1) {
            int16_t r = (int8_t)s0.v * (int8_t)s1.v;
            out.v = (uint8_t)r;
            bool o = r != (int8_t)r;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else if (w == 2) {
            int32_t r = (int16_t)s0.v * (int16_t)s1.v;
            out.v = (uint16_t)r;
            bool o = r != (int16_t)r;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else if (w == 4) {
            int64_t r = (int64_t)(int32_t)s0.v * (int32_t)s1.v;
            out.v = (uint32_t)r;
            bool o = r != (int32_t)r;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else {
            __int128 r = (__int128)(int64_t)s0.v * (int64_t)s1.v;
            out.v = (uint64_t)r;
            bool o = r != (int64_t)r;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        }
        cpu->set_flag(FLAG_ZF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_PF, false);
        out.taint = s0.taint | s1.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_mul(CPU* cpu, const Dec& d) {
        Val src = op_load(cpu, d, 0);
        int w = common_int_width(d);
        if (w == 1) {
            uint16_t r = (uint8_t)(cpu->gpr[ZG_RAX].val & 0xff) * (uint8_t)(src.v & 0xff);
            cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | r;
            bool o = (r & 0xff00) != 0;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else if (w == 2) {
            uint32_t r = (uint16_t)(cpu->gpr[ZG_RAX].val & 0xffff) * (uint16_t)(src.v & 0xffff);
            cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | (r & 0xffff);
            cpu->gpr[ZG_RDX].val = (cpu->gpr[ZG_RDX].val & ~0xffffULL) | ((r >> 16) & 0xffff);
            bool o = (r & 0xffff0000) != 0;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else if (w == 4) {
            uint64_t r = (uint64_t)(uint32_t)(cpu->gpr[ZG_RAX].val & 0xffffffffULL) *
                (uint32_t)(src.v & 0xffffffffULL);
            cpu->gpr[ZG_RAX].val = (uint32_t)r;
            cpu->gpr[ZG_RDX].val = (uint32_t)(r >> 32);
            bool o = (r >> 32) != 0;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        } else {
            __uint128_t r = (__uint128_t)cpu->gpr[ZG_RAX].val * src.v;
            cpu->gpr[ZG_RAX].val = (uint64_t)r;
            cpu->gpr[ZG_RDX].val = (uint64_t)(r >> 64);
            bool o = (r >> 64) != 0;
            cpu->set_flag(FLAG_CF, o);
            cpu->set_flag(FLAG_OF, o);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_div(CPU* cpu, const Dec& d, bool is_signed) {
        Val src = op_load(cpu, d, 0);
        int w = common_int_width(d);
        if (w == 1) {
            uint16_t dvd = cpu->gpr[ZG_RAX].val & 0xffff;
            if (is_signed) {
                int8_t ds = (int8_t)(src.v & 0xff);
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                int16_t q = (int16_t)dvd / ds;
                int8_t r = (int16_t)dvd % ds;
                if (q != (int8_t)q)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val =
                    (cpu->gpr[ZG_RAX].val & ~0xffffULL) | ((uint8_t)q) | ((uint16_t)(uint8_t)r << 8);
            } else {
                uint8_t ds = src.v & 0xff;
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                // Quotient overflow: the 8-bit DIV's quotient must fit in AL
                // (AX/ds > 0xff raises #DE, same as the signed form's check
                // below). This check was missing, so e.g. `divb %bl` with
                // AX=0xffff, BL=1 silently wrote the 16-bit quotient into AX
                // instead of raising #DE at the faulting instruction.
                if (dvd / ds > 0xff)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) |
                    (uint16_t)(dvd / ds) | ((uint16_t)(dvd % ds) << 8);
            }
        } else if (w == 2) {
            uint32_t dvd =
                (cpu->gpr[ZG_RAX].val & 0xffff) | ((cpu->gpr[ZG_RDX].val & 0xffff) << 16);
            if (is_signed) {
                int16_t ds = (int16_t)(src.v & 0xffff);
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                int32_t q = (int32_t)dvd / ds;
                int16_t r = (int32_t)dvd % ds;
                if (q != (int16_t)q)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | (uint16_t)q;
                cpu->gpr[ZG_RDX].val = (cpu->gpr[ZG_RDX].val & ~0xffffULL) | (uint16_t)r;
            } else {
                uint16_t ds = src.v & 0xffff;
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                if (dvd / ds > 0xffff)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | (uint16_t)(dvd / ds);
                cpu->gpr[ZG_RDX].val = (cpu->gpr[ZG_RDX].val & ~0xffffULL) | (uint16_t)(dvd % ds);
            }
        } else if (w == 4) {
            uint64_t dvd = (cpu->gpr[ZG_RAX].val & 0xffffffffULL) |
                (cpu->gpr[ZG_RDX].val << 32);
            if (is_signed) {
                int32_t ds = (int32_t)(src.v & 0xffffffffULL);
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                int64_t q = (int64_t)dvd / ds;
                int32_t r = (int64_t)dvd % ds;
                if (q != (int32_t)q)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (uint32_t)q;
                cpu->gpr[ZG_RDX].val = (uint32_t)r;
            } else {
                uint32_t ds = src.v & 0xffffffffULL;
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                if (dvd / ds > 0xffffffffULL)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (uint32_t)(dvd / ds);
                cpu->gpr[ZG_RDX].val = (uint32_t)(dvd % ds);
            }
        } else {
            __uint128_t dvd =
                (__uint128_t)cpu->gpr[ZG_RAX].val | ((__uint128_t)cpu->gpr[ZG_RDX].val << 64);
            if (is_signed) {
                int64_t ds = (int64_t)src.v;
                if (!ds)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                __int128 q = (__int128)dvd / ds;
                int64_t r = (__int128)dvd % ds;
                if (q != (int64_t)q)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (uint64_t)q;
                cpu->gpr[ZG_RDX].val = (uint64_t)r;
            } else {
                if (!src.v)
                    guest_error(cpu, "guest SIGFPE (integer divide by zero)", cpu->rip);
                if (cpu->gpr[ZG_RDX].val >= src.v)
                    guest_error(cpu, "guest SIGFPE (integer overflow)", cpu->rip);
                cpu->gpr[ZG_RAX].val = (uint64_t)(dvd / src.v);
                cpu->gpr[ZG_RDX].val = (uint64_t)(dvd % src.v);
            }
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movzx(CPU* cpu, const Dec& d) {
        Val s = op_load(cpu, d, 1);
        Val out;
        out.v = s.v; // op_load already masks to source width; zero-extend is free
        out.taint = s.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movsx(CPU* cpu, const Dec& d) {
        Val s = op_load(cpu, d, 1);
        int sw = d.ops[1].size / 8;
        int64_t sv;
        if (sw == 1)
            sv = (int8_t)s.v;
        else if (sw == 2)
            sv = (int16_t)s.v;
        else
            sv = (int32_t)s.v;
        Val out;
        out.v = (uint64_t)sv;
        out.taint = s.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_setcc(CPU* cpu, const Dec& d) {
        // SETcc materializes the flag condition as 0/1: the output is derived
        // from flags, so the flags taint propagates (like Jcc, but as data
        // rather than a fault).
        Val out;
        out.v = eval_cond(cpu, d.insn.mnemonic) ? 1 : 0;
        out.taint = cpu->flags_taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cmovcc(CPU* cpu, const Dec& d) {
        // CMOVcc leaks the flag condition into the destination whether or not
        // the move happens, so flags taint propagates on both paths.
        bool take = eval_cond(cpu, d.insn.mnemonic);
        if (take) {
            Val s = op_load(cpu, d, 1);
            s.taint |= cpu->flags_taint;
            op_store(cpu, d, 0, s);
        } else if (!cpu->flags_taint.empty()) {
            // Not taken: taint the destination in place (CMOV dest is always a
            // register, so this load+store is side-effect free).
            Val cur = op_load(cpu, d, 0);
            cur.taint |= cpu->flags_taint;
            op_store(cpu, d, 0, cur);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cbw(CPU* cpu, const Dec& d) {
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_CBW:
            cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) |
                (uint16_t)(int16_t)(int8_t)(cpu->gpr[ZG_RAX].val & 0xff);
            break;
        case ZYDIS_MNEMONIC_CWDE:
            cpu->gpr[ZG_RAX].val = (uint64_t)(int64_t)(int32_t)(int16_t)(cpu->gpr[ZG_RAX].val & 0xffff);
            break;
        case ZYDIS_MNEMONIC_CDQE:
            cpu->gpr[ZG_RAX].val = (uint64_t)(int64_t)(int32_t)(cpu->gpr[ZG_RAX].val & 0xffffffffULL);
            break;
        case ZYDIS_MNEMONIC_CWD: {
            int32_t v = (int32_t)(int16_t)(cpu->gpr[ZG_RAX].val & 0xffff);
            cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffffULL) | (uint16_t)v;
            cpu->gpr[ZG_RDX].val = (cpu->gpr[ZG_RDX].val & ~0xffffULL) | (uint16_t)(v >> 16);
            break;
        }
        case ZYDIS_MNEMONIC_CDQ: {
            int64_t v = (int64_t)(int32_t)(cpu->gpr[ZG_RAX].val & 0xffffffffULL);
            cpu->gpr[ZG_RAX].val = (uint32_t)v;
            cpu->gpr[ZG_RDX].val = (uint32_t)(v >> 32);
            break;
        }
        case ZYDIS_MNEMONIC_CQO: {
            __int128 v = (__int128)(int64_t)cpu->gpr[ZG_RAX].val;
            cpu->gpr[ZG_RDX].val = (uint64_t)(v >> 64);
            break;
        }
        default: guest_error(cpu, "bad sign-extend op");
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_bswap(CPU* cpu, const Dec& d) {
        Val v = op_load(cpu, d, 0);
        Val out;
        out.v = __builtin_bswap64(v.v) >> (64 - 8 * common_int_width(d));
        if (common_int_width(d) == 4)
            out.v = __builtin_bswap32((uint32_t)v.v);
        out.taint = v.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_bit_test(CPU* cpu, const Dec& d) {
        // BT/BTS/BTR/BTC.
        Val base = op_load(cpu, d, 0);
        Val off = op_load(cpu, d, 1);
        int w = common_int_width(d);
        unsigned bits = w * 8;
        // For mem operands the bit offset can exceed width (address adjusts);
        // implement the full semantics.
        int64_t bit = (int64_t)off.v;
        Val out = base;
        out.taint = base.taint | off.taint;
        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // The bit offset is an address component for the memory form
            // (address = m + (r >> 3), doc 3.1): cannot-index, not var-time.
            if (off.taint.cannot_index)
                guest_error(cpu, "tainted (cannot-index) value used as BT bit offset",
                            0, poison_history_of(off.taint));
            int64_t byte_off;
            unsigned bit_in_byte;
            if (bit >= 0) {
                byte_off = bit / 8;
                bit_in_byte = bit % 8;
            } else {
                byte_off = -(((-bit) + 7) / 8);
                bit_in_byte = (unsigned)((bit - byte_off * 8));
            }
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length) + (uint64_t)byte_off;
            uint8_t byte = mem_load8(cpu, addr);
            cpu->set_flag(FLAG_CF, (byte >> bit_in_byte) & 1);
            // CF is the tested bit, which comes from memory: the tested byte's
            // taint ORs into the flags taint (a later branch on CF is a leak).
            Taint bt;
            mem_get_taint(addr, 1, &bt);
            cpu->flags_taint = cpu->flags_taint | bt;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTS)
                mem_store8(cpu, addr, byte | (1u << bit_in_byte));
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTR)
                mem_store8(cpu, addr, byte & ~(1u << bit_in_byte));
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTC)
                mem_store8(cpu, addr, byte ^ (1u << bit_in_byte));
        } else {
            unsigned b = ((bit % (int64_t)bits) + bits) % bits;
            uint64_t m = mask_for(w);
            cpu->set_flag(FLAG_CF, ((base.v & m) >> b) & 1);
            // The tested bit is derived from both operands (base value and bit
            // offset): their taints OR into the flags sidecar so a later Jcc on
            // CF cannot leak a cannot-branch value. (The bit offset of the
            // memory form is INDEX-checked above.)
            cpu->flags_taint = cpu->flags_taint | base.taint | off.taint;
            uint64_t r = base.v & m;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTS)
                r |= (1ULL << b);
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTR)
                r &= ~(1ULL << b);
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_BTC)
                r ^= (1ULL << b);
            out.v = r;
            op_store(cpu, d, 0, out);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_bsfbsr(CPU* cpu, const Dec& d, bool is_bsr) {
        Val s = op_load(cpu, d, 1);
        int w = common_int_width(d);
        uint64_t v = s.v & mask_for(w);
        Val out;
        out.taint = s.taint;
        if (v == 0) {
            cpu->set_flag(FLAG_ZF, true);
            // dest undefined on zero; leave it.
        } else {
            cpu->set_flag(FLAG_ZF, false);
            /* BSR: index of the most significant set bit of the w*8-bit source.
               v is zero-extended into a 64-bit value, so clzll(v) counts the
               (64 - w*8) missing high bits too: 63 - clzll(v) already yields the
               correct w-bit bit index for every operand width (e.g. 32-bit
               BSR(0x3f) = 5).  Subtracting (64 - w*8) again would report
               index - (64 - w*8), which for 32-bit operands is a garbage negative
               (BSR(0x3f) = 0xffffffe5).  libpas's count-leading-zeroes bit scans
               (used by the page-sharing scavenger) turned that into wild indices
               that corrupted pas_segregated_directory last_empty_plus_one and
               crashed the guest. */
            out.v = is_bsr ? (63 - __builtin_clzll(v)) : __builtin_ctzll(v);
            op_store(cpu, d, 0, out);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_popcnt(CPU* cpu, const Dec& d) {
        Val s = op_load(cpu, d, 1);
        int w = common_int_width(d);
        Val out;
        out.v = __builtin_popcountll(s.v & mask_for(w));
        out.taint = s.taint;
        cpu->set_flag(FLAG_CF, false);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->set_flag(FLAG_PF, false);
        cpu->set_flag(FLAG_ZF, out.v == 0);
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_tzcnt_lzcnt(CPU* cpu, const Dec& d, bool is_tzcnt) {
        Val s = op_load(cpu, d, 1);
        int w = common_int_width(d);
        uint64_t v = s.v & mask_for(w);
        Val out;
        out.taint = s.taint;
        if (is_tzcnt)
            out.v = (v == 0) ? w * 8 : __builtin_ctzll(v);
        else
            out.v = (v == 0) ? w * 8 : (__builtin_clzll(v) - (64 - w * 8));
        cpu->set_flag(FLAG_CF, v == 0);
        cpu->set_flag(FLAG_ZF, out.v == 0);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->set_flag(FLAG_PF, false);
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cmpxchg(CPU* cpu, const Dec& d) {
        Val dst = op_load(cpu, d, 0);
        Val src = op_load(cpu, d, 1);
        int w = common_int_width(d);
        uint64_t m = mask_for(w);
        uint64_t acc;
        int acc_idx = (w == 1) ? ZG_RAX : (w == 2) ? ZG_RAX : (w == 4) ? ZG_RAX : ZG_RAX;
        (void)acc_idx;
        if (w == 1)
            acc = cpu->gpr[ZG_RAX].val & 0xff;
        else if (w == 2)
            acc = cpu->gpr[ZG_RAX].val & 0xffff;
        else if (w == 4)
            acc = cpu->gpr[ZG_RAX].val & 0xffffffffULL;
        else
            acc = cpu->gpr[ZG_RAX].val;
        uint64_t dv = dst.v & m, sv = src.v & m;
        uint64_t r = (acc - dv) & m;
        flags_sub(cpu, w, acc, dv, r);
        if (acc == dv) {
            Val out;
            out.v = sv;
            out.taint = src.taint;
            op_store(cpu, d, 0, out);
        } else {
            uint64_t full = cpu->gpr[ZG_RAX].val;
            if (w == 1)
                full = (full & ~0xffULL) | dv;
            else if (w == 2)
                full = (full & ~0xffffULL) | dv;
            else if (w == 4)
                full = dv; // zero-extend
            else
                full = dv;
            cpu->gpr[ZG_RAX].val = full;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_xadd(CPU* cpu, const Dec& d) {
        Val dst = op_load(cpu, d, 0);
        Val src = op_load(cpu, d, 1);
        int w = common_int_width(d);
        uint64_t m = mask_for(w);
        uint64_t r = (dst.v + src.v) & m;
        flags_add(cpu, w, dst.v & m, src.v & m, r);
        Val to_dst;
        to_dst.v = r;
        to_dst.taint = dst.taint | src.taint;
        Val to_src;
        to_src.v = dst.v & m;
        to_src.taint = dst.taint;
        // Store SRC (the old dst) FIRST: when DST and SRC are the same
        // register (e.g. `xadd %al,%al`), the register's final value is the
        // SUM -- the hardware oracle shows dst+src winning the aliasing
        // race, so the destination write must happen last.
        op_store(cpu, d, 1, to_src);
        op_store(cpu, d, 0, to_dst);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_lahf_sahf(CPU* cpu, const Dec& d) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LAHF) {
            uint8_t ah = 0;
            if (cpu->cf())
                ah |= 0x01;
            ah |= 0x02;
            if (cpu->pf())
                ah |= 0x04;
            if (cpu->af())
                ah |= 0x10;
            if (cpu->zf())
                ah |= 0x40;
            if (cpu->sf())
                ah |= 0x80;
            cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xff00ULL) | ((uint64_t)ah << 8);
            cpu->gpr[ZG_RAX].taint |= cpu->flags_taint;
        } else {
            uint8_t ah = (cpu->gpr[ZG_RAX].val >> 8) & 0xff;
            cpu->set_flag(FLAG_CF, ah & 0x01);
            cpu->set_flag(FLAG_PF, ah & 0x04);
            cpu->set_flag(FLAG_AF, ah & 0x10);
            cpu->set_flag(FLAG_ZF, ah & 0x40);
            cpu->set_flag(FLAG_SF, ah & 0x80);
            cpu->flags_taint |= cpu->gpr[ZG_RAX].taint;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_flag_simple(CPU* cpu, const Dec& d) {
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_STC: cpu->set_flag(FLAG_CF, true); break;
        case ZYDIS_MNEMONIC_CLC: cpu->set_flag(FLAG_CF, false); break;
        case ZYDIS_MNEMONIC_CMC: cpu->set_flag(FLAG_CF, !cpu->cf()); break;
        case ZYDIS_MNEMONIC_STD: cpu->set_flag(FLAG_DF, true); break;
        case ZYDIS_MNEMONIC_CLD: cpu->set_flag(FLAG_DF, false); break;
        default: guest_error(cpu, "bad flag op");
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movbe(CPU* cpu, const Dec& d) {
        Val s = op_load(cpu, d, 1);
        int w = common_int_width(d);
        Val out;
        if (w == 2)
            out.v = __builtin_bswap16((uint16_t)s.v);
        else if (w == 4)
            out.v = __builtin_bswap32((uint32_t)s.v);
        else if (w == 8)
            out.v = __builtin_bswap64(s.v);
        else
            guest_error(cpu, "bad movbe width");
        out.taint = s.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }


// === control flow / strings / system ========================================


    static void exec_call(CPU* cpu, const Dec& d) {
        // Far calls (ptr operands) are unsupported.
        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_POINTER)
            guest_error(cpu, "far call unsupported");
        // Resolve the target BEFORE pushing: an rsp-relative indirect call
        // (`call *N(%rsp)`, the tail-call idiom) reads its target through
        // the CALLER's RSP, so the push must not happen first.
        uint64_t target = branch_target(cpu, d, 0);
        push64(cpu, next_rip(cpu, d));
        cpu->rip = target;
    }

    static void exec_ret(CPU* cpu, const Dec& d) {
        uint64_t rsp = cpu->gpr[ZG_RSP].val;
        if (cpu->gpr[ZG_RSP].taint.cannot_index)
            guest_error(cpu, "tainted RSP used by ret",
                        0, poison_history_of(cpu->gpr[ZG_RSP].taint));
        uint64_t target = mem_load64(cpu, rsp);
        Taint t;
        mem_get_taint(rsp, 8, &t);
        // Orthogonality invariant: the return address is control flow, so only
        // the cannot-branch dimension applies. (The RSP check above stays: RSP
        // IS a memory address.)
        if (t.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) return address",
                        0, poison_history_of(t));
        cpu->gpr[ZG_RSP].val = rsp + 8;
        int n = explicit_ops(d);
        if (n >= 1) {
            Val v = op_load(cpu, d, 0);
            cpu->gpr[ZG_RSP].val += v.v & 0xffff;
        }
        cpu->rip = target;
    }

    static void exec_jmp(CPU* cpu, const Dec& d) {
        cpu->rip = branch_target(cpu, d, 0);
    }

    static void exec_jcc(CPU* cpu, const Dec& d) {
        Val c = op_load(cpu, d, 0); // target (also validates taint via branch_target below)
        (void)c;
        check_flags_taint(cpu, "jcc");
        uint64_t target = branch_target(cpu, d, 0);
        if (eval_cond(cpu, d.insn.mnemonic))
            cpu->rip = target;
        else
            cpu->rip = next_rip(cpu, d);
    }

    static void exec_jcxz(CPU* cpu, const Dec& d) {
        int w = (d.insn.mnemonic == ZYDIS_MNEMONIC_JCXZ)    ? 2
            : (d.insn.mnemonic == ZYDIS_MNEMONIC_JECXZ) ? 4
            : 8;
        uint64_t m = mask_for(w);
        // Orthogonality invariant: RCX here is a branch condition (CTRL), not a
        // memory address, so only the cannot-branch dimension applies.
        if (cpu->gpr[ZG_RCX].taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) RCX in jcxz",
                        0, poison_history_of(cpu->gpr[ZG_RCX].taint));
        uint64_t cx = cpu->gpr[ZG_RCX].val & m;
        if (cx == 0)
            cpu->rip = branch_target(cpu, d, 0);
        else
            cpu->rip = next_rip(cpu, d);
    }

    static void exec_loop(CPU* cpu, const Dec& d) {
        int w = (d.insn.attributes & ZYDIS_ATTRIB_HAS_ADDRESSSIZE) ? 4 : 8;
        // Orthogonality invariant: RCX here is a loop counter (control flow),
        // not a memory address, so only the cannot-branch dimension applies.
        if (cpu->gpr[ZG_RCX].taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) RCX in loop",
                        0, poison_history_of(cpu->gpr[ZG_RCX].taint));
        check_flags_taint(cpu, "loop");
        if (w != 8) {
            uint64_t m = mask_for(w);
            cpu->gpr[ZG_RCX].val = (cpu->gpr[ZG_RCX].val & ~m) |
                ((cpu->gpr[ZG_RCX].val - 1) & m);
        } else {
            cpu->gpr[ZG_RCX].val--;
        }
        uint64_t cx = cpu->gpr[ZG_RCX].val & mask_for(w);
        bool take = false;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_LOOP: take = cx != 0; break;
        case ZYDIS_MNEMONIC_LOOPE: take = cx != 0 && cpu->zf(); break;
        case ZYDIS_MNEMONIC_LOOPNE: take = cx != 0 && !cpu->zf(); break;
        default: guest_error(cpu, "bad loop op");
        }
        if (take)
            cpu->rip = branch_target(cpu, d, 0);
        else
            cpu->rip = next_rip(cpu, d);
    }

// --- string ops ------------------------------------------------------------

    static uint64_t rep_count(CPU* cpu, const Dec& d) {
        // Address-size determines counter width; assume 64-bit (ABI default).
        if (d.insn.attributes & ZYDIS_ATTRIB_HAS_ADDRESSSIZE)
            return cpu->gpr[ZG_RCX].val & 0xffffffffULL;
        return cpu->gpr[ZG_RCX].val;
    }

    static void rep_set_count(CPU* cpu, const Dec& d, uint64_t v) {
        if (d.insn.attributes & ZYDIS_ATTRIB_HAS_ADDRESSSIZE)
            cpu->gpr[ZG_RCX].val = (cpu->gpr[ZG_RCX].val & ~0xffffffffULL) | (v & 0xffffffffULL);
        else
            cpu->gpr[ZG_RCX].val = v;
    }

    static bool has_rep(const Dec& d) {
        return (d.insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                     ZYDIS_ATTRIB_HAS_REPNE)) != 0;
    }

    static bool has_repe(const Dec& d) {
        return (d.insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) != 0;
    }

    static bool has_repne(const Dec& d) {
        return (d.insn.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0;
    }

    static int string_width(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_MOVSB:
        case ZYDIS_MNEMONIC_CMPSB:
        case ZYDIS_MNEMONIC_SCASB:
        case ZYDIS_MNEMONIC_LODSB:
        case ZYDIS_MNEMONIC_STOSB: return 1;
        case ZYDIS_MNEMONIC_MOVSW:
        case ZYDIS_MNEMONIC_CMPSW:
        case ZYDIS_MNEMONIC_SCASW:
        case ZYDIS_MNEMONIC_LODSW:
        case ZYDIS_MNEMONIC_STOSW: return 2;
        case ZYDIS_MNEMONIC_MOVSD:
        case ZYDIS_MNEMONIC_CMPSD:
        case ZYDIS_MNEMONIC_SCASD:
        case ZYDIS_MNEMONIC_LODSD:
        case ZYDIS_MNEMONIC_STOSD: return 4;
        case ZYDIS_MNEMONIC_MOVSQ:
        case ZYDIS_MNEMONIC_CMPSQ:
        case ZYDIS_MNEMONIC_SCASQ:
        case ZYDIS_MNEMONIC_LODSQ:
        case ZYDIS_MNEMONIC_STOSQ: return 8;
        default: break;
        }
        // Generic MOVS/CMPS/SCAS/LODS/STOS: operand size decides.
        return 0;
    }

    static void check_si_di_taint(CPU* cpu) {
        if (cpu->gpr[ZG_RSI].taint.cannot_index || cpu->gpr[ZG_RDI].taint.cannot_index)
            guest_error(cpu, "tainted (cannot-index) RSI/RDI in string op", 0,
                        poison_history_of(cpu->gpr[ZG_RSI].taint.cannot_index
                                          ? cpu->gpr[ZG_RSI].taint
                                          : cpu->gpr[ZG_RDI].taint));
    }

    static void check_rep_taint(CPU* cpu, const Dec& d) {
        if (!has_rep(d))
            return;
        // Orthogonality invariant: the rep count is a loop counter (control
        // flow), not a memory address, so only the cannot-branch dimension
        // applies to RCX here (compare data of CMPS/SCAS is checked in
        // exec_string with cannot-branch too; addresses stay on check_si_di_taint).
        if (cpu->gpr[ZG_RCX].taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) RCX in rep string op",
                        0, poison_history_of(cpu->gpr[ZG_RCX].taint));
        // Doc 4.4: for REP MOVS/STOS/LODS the RCX iteration count is a VAL
        // dependency (microcode picks among ERMSB/FSRM/fast paths by count), so
        // a cannot-var-time-op-poisoned count makes the instruction's execution
        // time data-dependent. Doc 4.4 is KNOWN, so this fires in every mode.
        // REPE/REPNE CMPS/SCAS keep RCX classified CTRL (their data-dependent
        // trip count is covered by the cannot-branch check above and the
        // compared-value check in exec_string), so they must NOT trap here.
        ZydisMnemonic m = d.insn.mnemonic;
        bool count_is_val =
            (m == ZYDIS_MNEMONIC_MOVSB || m == ZYDIS_MNEMONIC_MOVSW ||
             m == ZYDIS_MNEMONIC_MOVSD || m == ZYDIS_MNEMONIC_MOVSQ ||
             m == ZYDIS_MNEMONIC_STOSB || m == ZYDIS_MNEMONIC_STOSW ||
             m == ZYDIS_MNEMONIC_STOSD || m == ZYDIS_MNEMONIC_STOSQ ||
             m == ZYDIS_MNEMONIC_LODSB || m == ZYDIS_MNEMONIC_LODSW ||
             m == ZYDIS_MNEMONIC_LODSD || m == ZYDIS_MNEMONIC_LODSQ);
        if (count_is_val && cpu->gpr[ZG_RCX].taint.cannot_var_time_op)
            guest_error(cpu,
                        "tainted (cannot-var-time-op) RCX in rep MOVS/STOS/LODS "
                        "(count is a data-dependent timing operand)",
                        0, poison_history_of(cpu->gpr[ZG_RCX].taint));
    }

    static void exec_string(CPU* cpu, const Dec& d) {
        int w = string_width(d.insn.mnemonic);
        if (!w) {
            // Generic form: size from first explicit mem operand.
            for (int i = 0; i < d.insn.operand_count; i++) {
                if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT &&
                    d.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && d.ops[i].size) {
                    w = d.ops[i].size / 8;
                    break;
                }
            }
            if (!w)
                guest_error(cpu, "cannot determine string width");
        }
        check_si_di_taint(cpu);
        check_rep_taint(cpu, d);
        int64_t step = cpu->df() ? -w : w;
        bool rep = has_rep(d);
        uint64_t count = rep ? rep_count(cpu, d) : 1;
        ZydisMnemonic m = d.insn.mnemonic;
        bool is_cmps = (m == ZYDIS_MNEMONIC_CMPSB || m == ZYDIS_MNEMONIC_CMPSW ||
                        m == ZYDIS_MNEMONIC_CMPSD || m == ZYDIS_MNEMONIC_CMPSQ);
        bool is_scas = (m == ZYDIS_MNEMONIC_SCASB || m == ZYDIS_MNEMONIC_SCASW ||
                        m == ZYDIS_MNEMONIC_SCASD || m == ZYDIS_MNEMONIC_SCASQ);
        bool is_movs = (m == ZYDIS_MNEMONIC_MOVSB || m == ZYDIS_MNEMONIC_MOVSW ||
                        m == ZYDIS_MNEMONIC_MOVSQ || m == ZYDIS_MNEMONIC_MOVSD);
        // Note: MOVSD collides with SSE movsd; Zydis distinguishes by operands
        // (string form has implicit/mem operands). If explicit operands look
        // like xmm regs, this isn't a string op - but the dispatcher routes by
        // operand shape, so reaching here means string form.
        bool is_stos = (m == ZYDIS_MNEMONIC_STOSB || m == ZYDIS_MNEMONIC_STOSW ||
                        m == ZYDIS_MNEMONIC_STOSD || m == ZYDIS_MNEMONIC_STOSQ);
        bool is_lods = (m == ZYDIS_MNEMONIC_LODSB || m == ZYDIS_MNEMONIC_LODSW ||
                        m == ZYDIS_MNEMONIC_LODSD || m == ZYDIS_MNEMONIC_LODSQ);
        uint64_t si = cpu->gpr[ZG_RSI].val;
        uint64_t di = cpu->gpr[ZG_RDI].val;
        uint64_t ax = cpu->gpr[ZG_RAX].val & mask_for(w);
        Taint ax_taint = cpu->gpr[ZG_RAX].taint;
        // SCAS compares the fixed AL/AX/EAX/RAX against memory inside a rep loop
        // whose iteration count depends on the data (doc 4.4 CTRL), so a tainted
        // (cannot-branch) AL/AX/EAX/RAX leaks through the loop trip count.
        if (rep && is_scas && ax_taint.cannot_branch)
            guest_error(cpu, "tainted (cannot-branch) value in rep CMPS/SCAS",
                        0, poison_history_of(ax_taint));
        uint64_t done = 0;
        for (uint64_t i = 0; i < count; i++) {
            if (is_movs) {
                uint64_t v;
                switch (w) {
                case 1: v = mem_load8(cpu, si); break;
                case 2: v = mem_load16(cpu, si); break;
                case 4: v = mem_load32(cpu, si); break;
                default: v = mem_load64(cpu, si); break;
                }
                Taint mtaint;
                mem_get_taint(si, w, &mtaint);
                switch (w) {
                case 1: mem_store8(cpu, di, (uint8_t)v); break;
                case 2: mem_store16(cpu, di, (uint16_t)v); break;
                case 4: mem_store32(cpu, di, (uint32_t)v); break;
                default: mem_store64(cpu, di, v); break;
                }
                note_store_op(cpu, di, w, mtaint);
                si += step;
                di += step;
                done++;
            } else if (is_stos) {
                switch (w) {
                case 1: mem_store8(cpu, di, (uint8_t)ax); break;
                case 2: mem_store16(cpu, di, (uint16_t)ax); break;
                case 4: mem_store32(cpu, di, (uint32_t)ax); break;
                default: mem_store64(cpu, di, ax); break;
                }
                note_store_op(cpu, di, w, ax_taint);
                di += step;
                done++;
            } else if (is_lods) {
                switch (w) {
                case 1: ax = mem_load8(cpu, si); break;
                case 2: ax = mem_load16(cpu, si); break;
                case 4: ax = mem_load32(cpu, si); break;
                default: ax = mem_load64(cpu, si); break;
                }
                mem_get_taint(si, w, &ax_taint);
                si += step;
                done++;
            } else if (is_scas || is_cmps) {
                if (rep) {
                    // REPE/REPNE CMPS/SCAS stop at the first mismatch/match, so
                    // the iteration count is a secret-dependent loop (doc 4.4
                    // CTRL): a cannot-branch value reaching the compared data is
                    // a leak. Checked per iteration (the strings move).
                    Taint cbt;
                    if (is_cmps)
                        mem_get_taint(si, w, &cbt);
                    mem_get_taint(di, w, &cbt);
                    if (cbt.cannot_branch)
                        guest_error(cpu, "tainted (cannot-branch) value in rep CMPS/SCAS",
                                    0, poison_history_of(cbt));
                }
                uint64_t b;
                Taint sctaint;
                if (is_scas) {
                    switch (w) {
                    case 1: b = mem_load8(cpu, di); break;
                    case 2: b = mem_load16(cpu, di); break;
                    case 4: b = mem_load32(cpu, di); break;
                    default: b = mem_load64(cpu, di); break;
                    }
                    mem_get_taint(di, w, &sctaint);
                    di += step;
                } else {
                    uint64_t a;
                    switch (w) {
                    case 1: a = mem_load8(cpu, si); b = mem_load8(cpu, di); break;
                    case 2: a = mem_load16(cpu, si); b = mem_load16(cpu, di); break;
                    case 4: a = mem_load32(cpu, si); b = mem_load32(cpu, di); break;
                    default: a = mem_load64(cpu, si); b = mem_load64(cpu, di); break;
                    }
                    Taint s_taint;
                    mem_get_taint(si, w, &s_taint);
                    si += step;
                    di += step;
                    ax = a;
                    ax_taint = s_taint;
                }
                uint64_t r = (ax - b) & mask_for(w);
                flags_sub(cpu, w, ax, b, r);
                cpu->flags_taint = ax_taint | sctaint;
                done++;
                if (rep) {
                    // REPE/REPZ continues while ZF=1; REPNE while ZF=0.
                    // Plain REP prefix on CMPS/SCAS behaves as REPE.
                    bool repe = has_repe(d) || (!has_repne(d) && rep);
                    bool cond = repe ? cpu->zf() : !cpu->zf();
                    if (!cond) {
                        break;
                    }
                }
            } else {
                guest_error(cpu, "bad string op");
            }
        }
        cpu->gpr[ZG_RSI].val = si;
        cpu->gpr[ZG_RDI].val = di;
        if (is_lods) {
            if (w == 4)
                cpu->gpr[ZG_RAX].val = ax; // zero-extends
            else if (w == 8)
                cpu->gpr[ZG_RAX].val = ax;
            else
                cpu->gpr[ZG_RAX].val =
                    (cpu->gpr[ZG_RAX].val & ~mask_for(w)) | (ax & mask_for(w));
            cpu->gpr[ZG_RAX].taint = ax_taint;
        }
        if (is_stos || is_lods) {
            // AL/AX/EAX/RAX already handled: STOS uses ax snapshot; LODS wrote back.
        }
        if (rep)
            rep_set_count(cpu, d, count - done);
        cpu->rip = next_rip(cpu, d);
    }

// --- system ---------------------------------------------------------------

    static void exec_syscall(CPU* cpu, const Dec& d) {
        emulate_syscall(cpu, d.insn.length);
    }

    static void exec_cpuid(CPU* cpu, const Dec& d) {
        unsigned leaf = (unsigned)cpu->gpr[ZG_RAX].val;
        unsigned sub = (unsigned)cpu->gpr[ZG_RCX].val;
        unsigned a = 0, b = 0, c = 0, e = 0;
        // Full passthrough: the emulator reports exactly what the host CPU
        // reports, hypervisor leaves included (the host hypervisor's own
        // signature shows through -- a guest can tell it is emulated by the
        // labeled is-in instruction, not by a fake CPUID identity). The one
        // deliberate lie is the feature masking below: we hide what the
        // interpreter cannot EXECUTE (state it does not model would corrupt
        // the guest), which is a capability report, not an identity claim.
        __cpuid_count(leaf, sub, a, b, c, e);
        // Hide AMX (tile) state, CET, and UINTR, which the interpreter does
        // not model (clean errors if used). AVX-VNNI-INT8 and HRESET are in
        // the same boat.
        if (leaf == 7 && sub == 0) {
            b &= ~((1u << 24) | (1u << 25)); // AMX-BF16, AMX-TILE
            e &= ~((1u << 3) | (1u << 4) | (1u << 5)); // AMX-INT8, AVX-VNNI-INT8, AMX-FP16
        }
        if (leaf == 7 && sub == 1) {
            a &= ~((1u << 3) | (1u << 4) | (1u << 5) | (1u << 21) | (1u << 22)); // AMX-FP16, HRESET, UINTR, CET...
        }
        cpu->gpr[ZG_RAX].val = a;
        cpu->gpr[ZG_RBX].val = b;
        cpu->gpr[ZG_RCX].val = c;
        cpu->gpr[ZG_RDX].val = e;
        for (int r : {ZG_RAX, ZG_RBX, ZG_RCX, ZG_RDX}) {
            cpu->gpr[r].taint.clear();
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_xgetbv(CPU* cpu, const Dec& d) {
        unsigned leaf = (unsigned)cpu->gpr[ZG_RCX].val;
        unsigned a = 0, e = 0;
        asm volatile("xgetbv" : "=a"(a), "=d"(e) : "c"(leaf));
        cpu->gpr[ZG_RAX].val = a;
        cpu->gpr[ZG_RDX].val = e;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_rdtsc(CPU* cpu, const Dec& d, bool tscp) {
        unsigned aux = 0;
        uint64_t t = __rdtsc();
        if (tscp)
            __rdtscp(&aux);
        cpu->gpr[ZG_RAX].val = (uint32_t)t;
        cpu->gpr[ZG_RDX].val = (uint32_t)(t >> 32);
        if (tscp)
            cpu->gpr[ZG_RCX].val = aux;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pushf(CPU* cpu, const Dec& d) {
        int w = d.insn.stack_width / 8;
        if (w != 2 && w != 8)
            w = 8;
        uint64_t v = cpu->rflags;
        if (w == 2)
            push64(cpu, v & 0xffff, cpu->flags_taint);
        else
            // Push the user-visible flags: CF, PF, AF, ZF, SF, DF, OF (plus the
            // always-one bit 1).  The old mask (0x00fcfffe) dropped CF, which
            // broke flag save/restore via pushfq/popfq in guests that use it
            // (e.g. the SARCASM-annotated OpenSSL assembly).
            push64(cpu, v & 0x00fcffff, cpu->flags_taint); // mask reserved bits
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_popf(CPU* cpu, const Dec& d) {
        Val v = pop64(cpu);
        // Only user-modifiable bits.
        const uint64_t mask = FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF |
            FLAG_DF | FLAG_OF;
        cpu->rflags = (cpu->rflags & ~mask) | (v.v & mask) | 0x2;
        // Flags restored from a tainted stack slot inherit its taint.
        cpu->flags_taint = v.taint;
        cpu->rip = next_rip(cpu, d);
    }


// === vectors (SSE/AVX) ======================================================

    static bool is_vex(const Dec& d) {
        return (d.insn.attributes & ZYDIS_ATTRIB_HAS_VEX) != 0;
    }

    static bool is_evex(const Dec& d) {
        return (d.insn.attributes & ZYDIS_ATTRIB_HAS_EVEX) != 0;
    }

// Destination vector width in bytes for a vec op (16 or 32). EVEX is
// rejected by the dispatcher before we get here.
    static unsigned vec_width(const Dec& d) {
        unsigned bytes = d.ops[0].size / 8;
        if (bytes != 16 && bytes != 32 && bytes != 64)
            guest_error<Taint>(nullptr, "bad vector width");
        return bytes;
    }

// Load the two sources for a 2-operand legacy op (a=dst, b=src) or a
// 3-operand VEX op (a=src1, b=src2). Returns width in bytes. Optional
// cb/ci receive the OR of both sources' cannot-branch/index taint.
    static unsigned vec_sources(CPU* cpu, const Dec& d, VecVal& a, VecVal& b) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        if (is_vex(d) && n >= 3) {
            vec_load_bytes(cpu, d, 1, a, w);
            vec_load_bytes(cpu, d, 2, b, w);
        } else {
            vec_load_bytes(cpu, d, 0, a, w);
            vec_load_bytes(cpu, d, 1, b, w);
        }
        return w;
    }

    static void vec_store_dst(CPU* cpu, const Dec& d, const VecVal& out, unsigned w) {
        int n = explicit_ops(d);
        bool vex = is_vex(d);
        if (vex && n >= 3)
            vec_store_bytes(cpu, d, 0, out, w, true, w);
        else
            vec_store_bytes(cpu, d, 0, out, w, false, w);
    }

    static bool is_aligned_move(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVAPD:
        case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_MOVNTPS:
        case ZYDIS_MNEMONIC_MOVNTPD:
        case ZYDIS_MNEMONIC_MOVNTDQA:
        case ZYDIS_MNEMONIC_VMOVNTPS:
        case ZYDIS_MNEMONIC_VMOVNTPD:
        case ZYDIS_MNEMONIC_VMOVNTDQ:
        case ZYDIS_MNEMONIC_VMOVNTDQA: return true;
        default: return false;
        }
    }

    static void exec_vec_move(CPU* cpu, const Dec& d) {
        unsigned w = vec_width(d);
        int n = explicit_ops(d);
        // Direction: dst is op0. Source may be reg or mem.
        VecVal tmp;
        if (d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // store
            vec_load_bytes(cpu, d, 1, tmp, w);
            if (is_aligned_move(d.insn.mnemonic)) {
                uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
                if (addr & (w >= 16 ? 15 : 0))
                    guest_error(cpu, "guest SIGSEGV (unaligned vector store)", addr);
            }
            vec_store_bytes(cpu, d, 0, tmp, w, false, w);
        } else {
            // load (reg <- reg/mem)
            if (d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                is_aligned_move(d.insn.mnemonic)) {
                uint64_t addr = resolve_mem(cpu, d.ops[1], cpu->rip + d.insn.length);
                if (addr & 15)
                    guest_error(cpu, "guest SIGSEGV (unaligned vector load)", addr);
            }
            vec_load_bytes(cpu, d, 1, tmp, w);
            bool vex = is_vex(d);
            vec_store_bytes(cpu, d, 0, tmp, w, vex, w);
        }
        (void)n;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vec_logic(CPU* cpu, const Dec& d, int kind) {
        // kind: 0=AND 1=OR 2=XOR 3=ANDN
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        // Self-xor (vpxor/xorps reg,reg,reg with all sources identical) clears
        // taint: the result is zero regardless of input.
        if (kind == 2 && vec_self_op(d)) {
            memset(o, 0, w);
            o.taint.clear();
            vec_store_dst(cpu, d, o, w);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        for (unsigned i = 0; i < w; i++) {
            if (kind == 0)
                o[i] = a[i] & b[i];
            else if (kind == 1)
                o[i] = a[i] | b[i];
            else if (kind == 2)
                o[i] = a[i] ^ b[i];
            else
                o[i] = (~a[i]) & b[i];
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pcmpeq(CPU* cpu, const Dec& d, unsigned lane, bool gt) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        memset(o, 0, w);
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, lane);
            memcpy(&bv, b + i, lane);
            bool hit;
            if (!gt) {
                hit = (av == bv);
            } else if (lane == 1) {
                hit = ((int8_t)av > (int8_t)bv);
            } else if (lane == 2) {
                hit = ((int16_t)av > (int16_t)bv);
            } else if (lane == 4) {
                hit = ((int32_t)av > (int32_t)bv);
            } else {
                hit = ((int64_t)av > (int64_t)bv);
            }
            if (hit)
                memset(o + i, 0xff, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_padd(CPU* cpu, const Dec& d, unsigned lane, bool sub) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, lane);
            memcpy(&bv, b + i, lane);
            uint64_t r = sub ? av - bv : av + bv;
            memcpy(o + i, &r, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pmull(CPU* cpu, const Dec& d, unsigned lane) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, lane);
            memcpy(&bv, b + i, lane);
            uint64_t r;
            if (lane == 2)
                r = (uint16_t)((int16_t)av * (int16_t)bv);
            else if (lane == 4)
                r = (uint32_t)((int32_t)av * (int32_t)bv);
            else
                r = av * bv;
            memcpy(o + i, &r, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pminmax(CPU* cpu, const Dec& d, unsigned lane, bool is_signed, bool is_max) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, lane);
            memcpy(&bv, b + i, lane);
            bool take_b;
            if (is_signed) {
                int64_t sa, sb;
                if (lane == 1) { sa = (int8_t)av; sb = (int8_t)bv; }
                else if (lane == 2) { sa = (int16_t)av; sb = (int16_t)bv; }
                else { sa = (int32_t)av; sb = (int32_t)bv; }
                take_b = is_max ? (sb > sa) : (sb < sa);
            } else {
                take_b = is_max ? (bv > av) : (bv < av);
            }
            memcpy(o + i, take_b ? b + i : a + i, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pmovmskb(CPU* cpu, const Dec& d) {
        unsigned w = d.ops[1].size / 8;
        if (w != 16 && w != 32 && w != 64)
            guest_error(cpu, "bad pmovmskb width");
        VecVal b;
        vec_load_bytes(cpu, d, 1, b, w);
        uint64_t mask = 0;
        for (unsigned i = 0; i < w; i++) {
            if (b[i] & 0x80)
                mask |= (1ULL << i);
        }
        Val out;
        out.v = mask;
        out.taint = b.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movmskps(CPU* cpu, const Dec& d, bool is_pd) {
        unsigned w = d.ops[1].size / 8;
        unsigned lane = is_pd ? 8 : 4;
        VecVal b;
        vec_load_bytes(cpu, d, 1, b, w);
        uint64_t mask = 0;
        for (unsigned i = 0; i < w; i += lane) {
            if (b[i + lane - 1] & 0x80)
                mask |= (1ULL << (i / lane));
        }
        Val out;
        out.v = mask;
        out.taint = b.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pshift_dq(CPU* cpu, const Dec& d, bool left) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, o;
        // Legacy PSLLDQ/PSRLDQ shift their dst operand in place (dst == src1);
        // the VEX form (VPSLLDQ ymm1, ymm2, imm8) shifts op1 and only writes op0.
        vec_load_bytes(cpu, d, is_vex(d) && n >= 3 ? 1 : 0, a, w);
        Val imm = op_load(cpu, d, n - 1);
        unsigned cnt = (unsigned)imm.v;
        // PSLLDQ/SRLDQ shift each 128-bit lane (Zydis: VEX128 single lane).
        unsigned lanes = w >= 16 ? (is_vex(d) && w == 32 ? 2 : w / 16) : 1;
        (void)lanes;
        memset(o, 0, w);
        if (cnt < 16) {
            // Shift within each 128-bit lane.
            for (unsigned lane = 0; lane < w; lane += 16) {
                for (unsigned i = 0; i < 16; i++) {
                    int src = left ? (int)i - (int)cnt : (int)i + (int)cnt;
                    if (src >= 0 && src < 16)
                        o[lane + i] = a[lane + src];
                }
            }
        }
        o.taint = a.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pshift_bits(CPU* cpu, const Dec& d, unsigned lane, int kind) {
        // kind: 0=left logical 1=right logical 2=right arithmetic
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, o, c;
        // Legacy PSLLW/D/Q shift their dst operand in place (dst == src1, and
        // the last operand is the count); the VEX 3-operand form (VPSLLQ ymm1,
        // ymm2, imm8) shifts op1 and only writes op0.  (Zydis: op0 = dst/W,
        // op1 = src/R, op2 = count/R.)
        vec_load_bytes(cpu, d, is_vex(d) && n >= 3 ? 1 : 0, a, w);
        unsigned cnt;
        if (d.ops[n - 1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            cnt = (unsigned)op_load(cpu, d, n - 1).v;
        } else {
            vec_load_bytes(cpu, d, n - 1, c, 16);
            cnt = c[0] | (c[1] << 8);
        }
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t v = 0;
            memcpy(&v, a + i, lane);
            uint64_t r;
            if (cnt >= lane * 8) {
                r = (kind == 2 && lane < 8 && (v >> (lane * 8 - 1))) ? ~0ULL : 0;
            } else if (kind == 0) {
                r = v << cnt;
            } else if (kind == 1) {
                r = v >> cnt;
            } else {
                if (lane == 2)
                    r = (uint16_t)((int16_t)v >> cnt);
                else if (lane == 4)
                    r = (uint32_t)((int32_t)v >> cnt);
                else
                    r = v >> cnt;
            }
            memcpy(o + i, &r, lane);
        }
        o.taint = a.taint | c.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

// VEX variable shifts (VPSLLVD/VPSLLVQ, VPSRLVD/VPSRLVQ, VPSRAVD): per-lane
// counts from the second source's lanes.  Like the immediate forms and the
// EVEX variable forms (exec_evex_shift), the count is NOT masked: a count >=
// the element width yields 0 (sign-fill for the arithmetic form) -- see the
// hardware-verification note in exec_evex_shift (masking first broke glibc's
// vectorized poly1305 limb reduction on a count of exactly the element width).
    static void exec_pshift_var(CPU* cpu, const Dec& d, unsigned lane, int kind) {
        // kind: 0=left logical 1=right logical 2=right arithmetic
        VecVal a, c, o;
        unsigned w = vec_sources(cpu, d, a, c);
        for (unsigned i = 0; i < w; i += lane) {
            uint64_t v = 0, cv = 0;
            memcpy(&v, a + i, lane);
            memcpy(&cv, c + i, lane);
            uint64_t r;
            if (cv >= lane * 8) {
                r = (kind == 2 && (v >> (lane * 8 - 1))) ? ~0ULL : 0;
            } else if (kind == 0) {
                r = v << cv;
            } else if (kind == 1) {
                r = v >> cv;
            } else {
                r = (uint32_t)((int32_t)v >> cv);
            }
            memcpy(o + i, &r, lane);
        }
        o.taint = a.taint | c.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pshufd(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, o;
        vec_load_bytes(cpu, d, n - 2, a, w);
        unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned lane = 0; lane < w; lane += 16) {
            for (unsigned i = 0; i < 4; i++) {
                unsigned sel = (order >> (i * 2)) & 3;
                memcpy(o + lane + i * 4, a + lane + sel * 4, 4);
            }
        }
        o.taint = a.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pshufb(CPU* cpu, const Dec& d) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned lane = 0; lane < w; lane += 16) {
            for (unsigned i = 0; i < 16; i++) {
                uint8_t c = b[lane + i];
                o[lane + i] = (c & 0x80) ? 0 : a[lane + (c & 0xf)];
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_shufpd(CPU* cpu, const Dec& d, bool is_ps) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, b, o;
        vec_sources(cpu, d, a, b);
        unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
        unsigned lane = is_ps ? 4 : 8;
        // Per 128-bit lane; VEX256 VSHUFPS restarts its bit pairs per lane,
        // VSHUFPD indexes imm bits globally (see the in-loop comment below).
        for (unsigned L = 0; L < w; L += 16) {
            unsigned le = 16 / lane;
            for (unsigned i = 0; i < le; i++) {
                if (is_ps) {
                    unsigned sel = (order >> (i * 2)) & 3;
                    const uint8_t* src = (i < 2) ? a : b;
                    memcpy(o + L + i * lane, src + L + sel * lane, lane);
                } else {
                    // SHUFPD: output qword i selects WITHIN one source, not
                    // between them: the low qword (i=0) stays in DEST
                    // (imm[0]=0 -> DEST.q0, 1 -> DEST.q1) and the high qword
                    // (i=1) stays in SRC (imm[1]=0 -> SRC.q0, 1 -> SRC.q1).
                    // Hardware-verified (i9-14900HX): with DEST=[A,A] and
                    // SRC=[B,B] every imm8 yields [A.lo, B.lo]; gcc -O0 folds
                    // _mm_shuffle_pd imm0 to UNPCKLPD and imm3 to UNPCKHPD,
                    // pinning DEST.lo / SRC.hi as the imm=0 endpoints. The
                    // old code instead picked the SOURCE by the imm bit
                    // ([imm0?SRC.q0:DEST.q0, imm1?SRC.q1:DEST.q1]), which
                    // swapped halves on imm=1/3 (gcc -O3 keccakf1600
                    // reference1600 divergence: the 8 per-round shufpd $1
                    // sites each swapped a pair of theta columns).
                    //
                    // The imm bits index GLOBAL qwords at 256-bit (VEX.256
                    // hardware: imm=5 gives [src1.q1, src2.q0, src1.q3,
                    // src2.q2] -- the upper lane uses imm bits 2 and 3, unlike
                    // VSHUFPS which restarts its bit pairs per lane).
                    unsigned sel = (order >> ((L / 8) + i)) & 1;
                    const uint8_t* src = (i == 0) ? a : b;
                    memcpy(o + L + i * lane, src + L + sel * lane, lane);
                }
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pshuflw(CPU* cpu, const Dec& d, bool high) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, o;
        vec_load_bytes(cpu, d, n - 2, a, w);
        unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned lane = 0; lane < w; lane += 16) {
            memcpy(o + lane, a + lane, 16);
            unsigned base = high ? 8 : 0;
            for (unsigned i = 0; i < 4; i++) {
                unsigned sel = (order >> (i * 2)) & 3;
                memcpy(o + lane + base + i * 2, a + lane + base + sel * 2, 2);
            }
        }
        o.taint = a.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_punpck(CPU* cpu, const Dec& d, unsigned lane, bool high) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        // Legacy PUNPCK interleaves within each 128-bit lane: dst = a, src = b.
        for (unsigned L = 0; L < w; L += 16) {
            unsigned elems = 16 / lane;
            unsigned half = elems / 2;
            for (unsigned i = 0; i < half; i++) {
                unsigned k = high ? half + i : i;
                memcpy(o + L + (2 * i) * lane, a + L + k * lane, lane);
                memcpy(o + L + (2 * i + 1) * lane, b + L + k * lane, lane);
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_ptest(CPU* cpu, const Dec& d) {
        unsigned w = d.ops[0].size / 8;
        if (w != 16 && w != 32)
            guest_error(cpu, "bad ptest width");
        VecVal a, b;
        vec_load_bytes(cpu, d, 0, a, w);
        vec_load_bytes(cpu, d, 1, b, w);
        cpu->flags_taint = a.taint | b.taint;
        bool zf = true, cf = true;
        for (unsigned i = 0; i < w; i++) {
            if ((a[i] & b[i]) != 0)
                zf = false;
            if ((~a[i] & b[i]) != 0)
                cf = false;
        }
        cpu->set_flag(FLAG_ZF, zf);
        cpu->set_flag(FLAG_CF, cf);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->set_flag(FLAG_PF, false);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movd(CPU* cpu, const Dec& d, bool is_q) {
        // MOVD/MOVQ between GPR and XMM.
        // Legacy SSE MOVD/MOVQ clears the rest of the 128-bit XMM only; the
        // VEX.128 (and EVEX.128) forms additionally clear the upper 128 bits of
        // the corresponding YMM/ZMM (VEX zeroing rule).  Getting this wrong
        // leaves stale lanes that poison downstream IFMA/shuffle code (observed
        // with openssl's poly1305-x86_64.pl, which reloads key powers with VEX
        // vmovq and then multiplies all four lanes).
        size_t zbytes = (is_vex(d) || is_evex(d)) ? MAX_VEC_BYTES : 16;
        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int di, ds, dsh, si, ss, ssh;
            bool d_is_gpr = reg_to_gpr(d.ops[0].reg.value, di, ds, dsh);
            bool s_is_gpr = reg_to_gpr(d.ops[1].reg.value, si, ss, ssh);
            if (d_is_gpr && !s_is_gpr) {
                int vi = -1, vw = 0;
                reg_to_vec(d.ops[1].reg.value, vi, vw);
                uint64_t v = 0;
                memcpy(&v, cpu->xmm[vi].bytes, is_q ? 8 : 4);
                Val out;
                out.v = v;
                // The vector sidecar is whole-register: the extracted element
                // carries it.  The old code left out.taint clean, laundering
                // vector poison into a GPR (movq r64, xmm of a poisoned load).
                out.taint = cpu->xmm[vi].taint;
                op_store(cpu, d, 0, out);
            } else if (!d_is_gpr && s_is_gpr) {
                int vi = -1, vw = 0;
                reg_to_vec(d.ops[0].reg.value, vi, vw);
                Val s = op_load(cpu, d, 1);
                memset(cpu->xmm[vi].bytes, 0, zbytes);
                memcpy(cpu->xmm[vi].bytes, &s.v, is_q ? 8 : 4);
                // Sidecar: the moved GPR value's taint follows into the vector.
                cpu->xmm[vi].taint = s.taint;
            } else if (!d_is_gpr && !s_is_gpr) {
                // MOVQ xmm1, xmm2 -- the reg-reg encodings of both the load
                // form (F3 0F 7E /r, what gcc emits for `movq %xmm, %xmm`,
                // e.g. curve25519-donna's field arithmetic) and the store form
                // (66 0F D6 /r with mod=11).  The old code errored
                // "bad movd operands" on this legal low-quadword move.
                // Hardware-verified: BOTH legacy reg-reg forms zero the
                // destination's upper 64 bits (bits 127:64), leaving the
                // upper YMM untouched; the VEX forms additionally zero bits
                // MAXVL-1:128 (the VEX zeroing rule) -- exactly the zbytes
                // scheme the xmm<-GPR path below implements.  So mirror it.
                int di = -1, dw = 0, si = -1, sw = 0;
                if (!reg_to_vec(d.ops[0].reg.value, di, dw) ||
                    !reg_to_vec(d.ops[1].reg.value, si, sw))
                    guest_error(cpu, "bad movd operands");
                memset(cpu->xmm[di].bytes, 0, zbytes);
                memcpy(cpu->xmm[di].bytes, cpu->xmm[si].bytes, 8);
                // The destination's old bytes are fully replaced (low
                // quadword overwritten, upper zeroed), so the sidecar is the
                // source's -- merging the old sidecar would keep taint on a
                // value that no longer holds any old bytes.
                cpu->xmm[di].taint = cpu->xmm[si].taint;
            } else {
                guest_error(cpu, "bad movd operands");
            }
        } else if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            int vi = -1, vw = 0;
            if (!reg_to_vec(d.ops[1].reg.value, vi, vw))
                guest_error(cpu, "bad movd operands");
            // op1 is index 1? For MOVD m32, xmm: ops[0]=mem, ops[1]=xmm.
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            if (is_q)
                mem_store64(cpu, addr, *(uint64_t*)cpu->xmm[vi].bytes);
            else
                mem_store32(cpu, addr, *(uint32_t*)cpu->xmm[vi].bytes);
            // Poisoning: the stored (clean or tainted) value follows the bytes.
            note_store_op(cpu, addr, is_q ? 8 : 4, cpu->xmm[vi].taint);
        } else {
            // load: xmm <- mem
            int vi = -1, vw = 0;
            if (!reg_to_vec(d.ops[0].reg.value, vi, vw))
                guest_error(cpu, "bad movd operands");
            uint64_t addr = resolve_mem(cpu, d.ops[1], cpu->rip + d.insn.length);
            memset(cpu->xmm[vi].bytes, 0, zbytes);
            if (is_q)
                *(uint64_t*)cpu->xmm[vi].bytes = mem_load64(cpu, addr);
            else
                *(uint32_t*)cpu->xmm[vi].bytes = mem_load32(cpu, addr);
            // Sidecar: the loaded bytes' poison follows into the vector.
            mem_get_taint(addr, is_q ? 8 : 4, &cpu->xmm[vi].taint);
        }
        cpu->rip = next_rip(cpu, d);
    }

// Scalar single/double helpers.
    static double vec_f64(const uint8_t* b) {
        double v;
        memcpy(&v, b, 8);
        return v;
    }

    static float vec_f32(const uint8_t* b) {
        float v;
        memcpy(&v, b, 4);
        return v;
    }

    // Raw-bit readers for the NaN checks in exec_sse_scalar (see
    // quiet_nan_bits64 for why the NaN operand is resolved by bits).
    static uint64_t vec_bits64(const uint8_t* b) {
        uint64_t v;
        memcpy(&v, b, 8);
        return v;
    }

    static uint32_t vec_bits32(const uint8_t* b) {
        uint32_t v;
        memcpy(&v, b, 4);
        return v;
    }

    static void exec_sse_scalar(CPU* cpu, const Dec& d, int kind) {
        // kind: 0=ADD 1=MUL 2=SUB 3=DIV 4=SQRT 5=MAX 6=MIN 7=CMP
        // dst is xmm (op0), src is xmm/mem (op1, maybe op2 for VEX).
        bool is_sd = (d.insn.mnemonic == ZYDIS_MNEMONIC_ADDSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MULSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_SUBSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_DIVSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_SQRTSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MAXSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MINSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_CMPSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_UCOMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_COMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VADDSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMULSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VSUBSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VDIVSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VSQRTSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMAXSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMINSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VCMPSD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VUCOMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VCOMISD);
        int n = explicit_ops(d);
        VecVal ab, bb;
        int dsti = -1, dstw = 0;
        if (!reg_to_vec(d.ops[0].reg.value, dsti, dstw))
            guest_error(cpu, "bad scalar fp dst");
        if (is_vex(d) && n >= 3) {
            vec_load_bytes(cpu, d, 1, ab, 16);
            vec_load_bytes(cpu, d, 2, bb, 16);
        } else {
            memcpy(ab, cpu->xmm[dsti].bytes, 16);
            vec_load_bytes(cpu, d, n - 1, bb, 16);
        }
        if (kind == 8 || kind == 9) {
            // RCPSS/RSQRTSS: the hardware approximation on the SOURCE element
            // (unary like SQRT); the upper lanes behave like SQRT's (legacy
            // keeps the dest, VEX takes them from src1).
            if (is_sd)
                guest_error(cpu, "bad scalar fp kind");
            // The tables are host-calibrated lazily; a probe failure (which
            // no x86-64 host can produce) is a loud guest error.
            if (!zeg_ensure_fp_tables())
                guest_error(cpu,
                            "rcp/rsqrt host calibration unavailable (host probe failed; "
                            "see the emulator's stderr)");
            uint32_t bits;
            memcpy(&bits, bb, 4);
            uint32_t rb = (kind == 8) ? zeg_rcp_bits(bits) : zeg_rsqrt_bits(bits);
            memcpy(cpu->xmm[dsti].bytes, &rb, 4);
            cpu->xmm[dsti].taint |= ab.taint | bb.taint;
            if (is_vex(d) && n >= 3) {
                memcpy(cpu->xmm[dsti].bytes + 4, ab + 4, 12);
                memset(cpu->xmm[dsti].bytes + 16, 0, 48);
            }
        } else if (kind <= 6) {
            if (is_sd) {
                double a = vec_f64(ab), b = vec_f64(bb), r = 0;
                // ADD/SUB/MUL/DIV with a NaN operand: the FIRST (dest/src1)
                // operand's NaN wins, quieted -- resolved explicitly so the
                // result cannot depend on how gcc orders the host add's
                // Intel operands (see quiet_nan_bits64).
                if (kind <= 3 && is_nan_bits64(vec_bits64(ab))) {
                    r = quiet_nan_bits64(vec_bits64(ab));
                } else if (kind <= 3 && is_nan_bits64(vec_bits64(bb))) {
                    r = quiet_nan_bits64(vec_bits64(bb));
                } else
                switch (kind) {
                case 0: r = a + b; break;
                case 1: r = a * b; break;
                case 2: r = a - b; break;
                case 3: r = a / b; break;
                // SQRT is unary on the SOURCE operand (bb = xmm2/m64 for
                // legacy SQRTSD xmm1, xmm2 and the VEX third operand):
                // sqrt(a) here computed sqrt of the DESTINATION's old value,
                // so `sqrtss %xmm0,%xmm1` left xmm1 untouched on the oracle
                // trace and the emulator wrote sqrt(old xmm1) instead.
                case 4: r = __builtin_sqrt(b); break;
                case 5: r = a > b ? a : b; break;
                case 6: r = a < b ? a : b; break;
                }
                memcpy(cpu->xmm[dsti].bytes, &r, 8);
                cpu->xmm[dsti].taint |= ab.taint | bb.taint;
                if (is_vex(d) && n >= 3) {
                    // VEX: copy upper lanes from src1.
                    memcpy(cpu->xmm[dsti].bytes + 8, ab + 8, 8);
                    memset(cpu->xmm[dsti].bytes + 16, 0, 48);
                }
            } else {
                float a = vec_f32(ab), b = vec_f32(bb), r = 0;
                // See the is_sd branch above for the NaN rule.
                if (kind <= 3 && is_nan_bits32(vec_bits32(ab))) {
                    r = quiet_nan_bits32(vec_bits32(ab));
                } else if (kind <= 3 && is_nan_bits32(vec_bits32(bb))) {
                    r = quiet_nan_bits32(vec_bits32(bb));
                } else
                switch (kind) {
                case 0: r = a + b; break;
                case 1: r = a * b; break;
                case 2: r = a - b; break;
                case 3: r = a / b; break;
                // Unary on the SOURCE (see the is_sd comment above).
                case 4: r = __builtin_sqrtf(b); break;
                case 5: r = a > b ? a : b; break;
                case 6: r = a < b ? a : b; break;
                }
                memcpy(cpu->xmm[dsti].bytes, &r, 4);
                cpu->xmm[dsti].taint |= ab.taint | bb.taint;
                if (!(is_vex(d) && n >= 3)) {
                    // Legacy: preserve upper bytes (already in place).
                } else {
                    memcpy(cpu->xmm[dsti].bytes + 4, ab + 4, 12);
                    memset(cpu->xmm[dsti].bytes + 16, 0, 48);
                }
            }
        } else {
            // CMP: imm predicate in last operand.
            unsigned pred = (unsigned)op_load(cpu, d, n - 1).v & 7;
            bool r;
            if (is_sd) {
                double a = vec_f64(ab), b = vec_f64(bb);
                switch (pred) {
                case 0: r = a == b; break;
                case 1: r = a < b; break;
                case 2: r = a <= b; break;
                case 3: r = (a != a) || (b != b); break;
                case 4: r = a != b; break;
                case 5: r = !(a < b); break;
                case 6: r = !(a <= b); break;
                default: r = (a == a) && (b == b); break;
                }
                uint64_t m = r ? ~0ULL : 0;
                memcpy(cpu->xmm[dsti].bytes, &m, 8);
                cpu->xmm[dsti].taint |= ab.taint | bb.taint;
            } else {
                float a = vec_f32(ab), b = vec_f32(bb);
                switch (pred) {
                case 0: r = a == b; break;
                case 1: r = a < b; break;
                case 2: r = a <= b; break;
                case 3: r = (a != a) || (b != b); break;
                case 4: r = a != b; break;
                case 5: r = !(a < b); break;
                case 6: r = !(a <= b); break;
                default: r = (a == a) && (b == b); break;
                }
                uint32_t m = r ? ~0u : 0;
                memcpy(cpu->xmm[dsti].bytes, &m, 4);
                cpu->xmm[dsti].taint |= ab.taint | bb.taint;
            }
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_ucomi(CPU* cpu, const Dec& d) {
        bool is_sd = (d.insn.mnemonic == ZYDIS_MNEMONIC_UCOMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_COMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VUCOMISD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VCOMISD);
        VecVal a, b;
        vec_load_bytes(cpu, d, 0, a, 16);
        vec_load_bytes(cpu, d, 1, b, 16);
        cpu->flags_taint = a.taint | b.taint;
        bool unordered = false, zf = false, cf = false;
        if (is_sd) {
            double x = vec_f64(a), y = vec_f64(b);
            unordered = (x != x) || (y != y);
            if (unordered) {
                zf = true;
                cf = true;
            } else if (x == y) {
                zf = true;
                cf = false;
            } else if (x < y) {
                cf = true;
            }
        } else {
            float x = vec_f32(a), y = vec_f32(b);
            unordered = (x != x) || (y != y);
            if (unordered) {
                zf = true;
                cf = true;
            } else if (x == y) {
                zf = true;
            } else if (x < y) {
                cf = true;
            }
        }
        cpu->set_flag(FLAG_ZF, zf);
        cpu->set_flag(FLAG_PF, unordered);
        cpu->set_flag(FLAG_CF, cf);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cvtsi2s(CPU* cpu, const Dec& d, bool to_sd) {
        int n = explicit_ops(d);
        Val s = op_load(cpu, d, n - 1);
        int sw = d.ops[n - 1].size / 8;
        int64_t iv = (sw == 8) ? (int64_t)s.v : (sw == 4) ? (int32_t)s.v : (int16_t)s.v;
        int dsti = -1, dstw = 0;
        reg_to_vec(d.ops[0].reg.value, dsti, dstw);
        if (to_sd) {
            double v = (double)iv;
            memcpy(cpu->xmm[dsti].bytes, &v, 8);
        } else {
            float v = (float)iv;
            memcpy(cpu->xmm[dsti].bytes, &v, 4);
        }
        // The result derives from the converted integer: propagate its taint.
        cpu->xmm[dsti].taint |= s.taint;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cvts2si(CPU* cpu, const Dec& d, bool from_sd, bool truncate) {
        int n = explicit_ops(d);
        VecVal b;
        vec_load_bytes(cpu, d, n - 1, b, 16);
        int dw = d.ops[0].size / 8; // 4 or 8
        Val out;
        const uint64_t inval = (dw == 8) ? 0x8000000000000000ULL : 0x80000000ULL;
        // CVTT*S2SI truncates toward zero; CVT*S2SI rounds per MXCSR.RC
        // (round-to-nearest-even in the default MXCSR the corpus runs with).
        // NaN and out-of-range results give the integer indefinite value.
        if (from_sd) {
            double v = vec_f64(b);
            if (!truncate && v == v)
                v = __builtin_roundeven(v);
            if (v != v || v > 9.223372036854776e18 || v < -9.223372036854776e18)
                out.v = inval;
            else if (dw == 8)
                out.v = (int64_t)v;
            else {
                double r = (int64_t)v;
                if (r > 2147483647.0 || r < -2147483648.0)
                    out.v = inval;
                else
                    out.v = (int32_t)v;
            }
        } else {
            float v = vec_f32(b);
            if (!truncate && v == v)
                v = __builtin_roundevenf(v);
            if (v != v || v > 9.223372036854776e18f || v < -9.223372036854776e18f)
                out.v = inval;
            else if (dw == 8)
                out.v = (int64_t)v;
            else {
                double r = (int64_t)v;
                if (r > 2147483647.0 || r < -2147483648.0)
                    out.v = inval;
                else
                    out.v = (int32_t)v;
            }
        }
        out.taint = b.taint;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cvtss2sd(CPU* cpu, const Dec& d, bool to_sd) {
        int n = explicit_ops(d);
        VecVal b;
        vec_load_bytes(cpu, d, n - 1, b, 16);
        int dsti = -1, dstw = 0;
        reg_to_vec(d.ops[0].reg.value, dsti, dstw);
        if (to_sd) {
            double v = (double)vec_f32(b);
            memcpy(cpu->xmm[dsti].bytes, &v, 8);
            cpu->xmm[dsti].taint |= b.taint;
        } else {
            float v = (float)vec_f64(b);
            memcpy(cpu->xmm[dsti].bytes, &v, 4);
            cpu->xmm[dsti].taint |= b.taint;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_packed_fp(CPU* cpu, const Dec& d, int kind) {
        // kind: 0=ADD 1=MUL 2=SUB 3=DIV 4=SQRT 5=MAX 6=MIN
        bool is_pd = (d.insn.mnemonic == ZYDIS_MNEMONIC_ADDPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MULPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_SUBPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_DIVPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_SQRTPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MAXPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_MINPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VADDPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMULPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VSUBPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VDIVPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VSQRTPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMAXPD ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_VMINPD);
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        unsigned lane = is_pd ? 8 : 4;
        if (kind == 8 || kind == 9) {
            // RCPPS/RSQRTPS: the hardware approximation per lane.
            if (is_pd)
                guest_error(cpu, "bad packed fp kind");
            // See the scalar RCPSS/RSQRTSS site for the lazy host
            // calibration of the tables.
            if (!zeg_ensure_fp_tables())
                guest_error(cpu,
                            "rcp/rsqrt host calibration unavailable (host probe failed; "
                            "see the emulator's stderr)");
            for (unsigned i = 0; i < w; i += 4) {
                uint32_t bits;
                memcpy(&bits, b + i, 4);
                uint32_t r = (kind == 8) ? zeg_rcp_bits(bits) : zeg_rsqrt_bits(bits);
                memcpy(o + i, &r, 4);
            }
            o.taint = a.taint | b.taint;
            vec_store_dst(cpu, d, o, w);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        for (unsigned i = 0; i < w; i += lane) {
            if (is_pd) {
                uint64_t xb, yb;
                memcpy(&xb, a + i, 8);
                memcpy(&yb, b + i, 8);
                double x, y;
                memcpy(&x, &xb, 8);
                memcpy(&y, &yb, 8);
                double r = 0; // every switch kind assigns; -Wall wants this
                if (kind <= 3 && is_nan_bits64(xb)) {
                    // ADD/SUB/MUL/DIV with a NaN operand: deliver the
                    // FIRST operand's NaN quieted (see quiet_nan_bits64
                    // for the rule and why this cannot be delegated to
                    // the host instruction below).
                    r = quiet_nan_bits64(xb);
                } else if (kind <= 3 && is_nan_bits64(yb)) {
                    r = quiet_nan_bits64(yb);
                } else {
                    switch (kind) {
                    case 0: r = x + y; break;
                    case 1: r = x * y; break;
                    case 2: r = x - y; break;
                    case 3: r = x / y; break;
                    // SQRT is unary on the SOURCE operand: SQRTPD xmm1, xmm2
                    // computes sqrt(xmm2) per lane; the old code squared the
                    // destination's old value (a) instead.
                    case 4: r = __builtin_sqrt(y); break;
                    case 5: r = x > y ? x : y; break;
                    case 6: r = x < y ? x : y; break;
                    }
                }
                memcpy(o + i, &r, 8);
            } else {
                uint32_t xb, yb;
                memcpy(&xb, a + i, 4);
                memcpy(&yb, b + i, 4);
                float x, y;
                memcpy(&x, &xb, 4);
                memcpy(&y, &yb, 4);
                float r = 0; // every switch kind assigns; -Wall wants this
                if (kind <= 3 && is_nan_bits32(xb)) {
                    // See the is_pd branch above for the NaN rule.
                    r = quiet_nan_bits32(xb);
                } else if (kind <= 3 && is_nan_bits32(yb)) {
                    r = quiet_nan_bits32(yb);
                } else {
                    switch (kind) {
                    case 0: r = x + y; break;
                    case 1: r = x * y; break;
                    case 2: r = x - y; break;
                    case 3: r = x / y; break;
                    // Unary on the SOURCE (see the is_pd comment above).
                    case 4: r = __builtin_sqrtf(y); break;
                    case 5: r = x > y ? x : y; break;
                    case 6: r = x < y ? x : y; break;
                    }
                }
                memcpy(o + i, &r, 4);
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX {er} embedded-rounding helpers ------------------------------------
// The EVEX.b=1 reg-reg encodings of the ER-capable FP instructions select a
// STATIC rounding mode (RC = the L'L bits: 00=RNE 01=RD 10=RU 11=RZ) that
// overrides MXCSR.RC for that one instruction.  The host arithmetic below
// runs under fesetround() so the delivered bits match hardware exactly.
// Hardware-probed on Zen 5 (Ryzen AI MAX+ 395):
//   * packed 512-bit reg-reg: all four RC modes execute and differ on
//     rounding-sensitive inputs (tie inputs: RNE/RZ -> down, RU -> up,
//     RD -> down); RD turns x+(-x) and x-x into -0 while the exact-zero
//     results stay +0 under RNE/RU/RZ;
//   * the er mode OVERRIDES MXCSR.RC (MXCSR.RC=RD + er-RN gives RNE bits);
//   * scalar (LIG) reg-reg: b=1 is also embedded ROUNDING (not just SAE) --
//     all four L'L encodings execute and round per the encoded RC, again
//     overriding MXCSR.RC; b=1 on the scalar MEMORY forms #UDs (and Zydis
//     decode-fails those encodings, so they never reach this handler);
//   * the er encodings are ALWAYS the 512-bit form regardless of the L'L
//     value (L'L is the RC, not the vector length; the register encodings
//     make the operands zmm);
//   * NaN delivery is mode-independent (first-NaN-wins, quieted), and
//     inf-inf / 0*inf still deliver the x86 QNaN indefinite.
// The emulator never otherwise perturbs the host FP environment, and the
// save/restore brackets each single op, so no other code path observes the
// switched mode.
    static int er_fenv_rc(unsigned ll) {
        // ll: 0=RNE 1=RD 2=RU 3=RZ (the raw L'L bits).
        switch (ll & 3) {
        case 1: return FE_DOWNWARD;
        case 2: return FE_UPWARD;
        case 3: return FE_TOWARDZERO;
        default: return FE_TONEAREST;
        }
    }

    static double er_f64(int fenv_rc, int kind, double x, double y) {
        int saved = fegetround();
        fesetround(fenv_rc);
        double r;
        switch (kind) {
        case 0: r = x + y; break;
        case 1: r = x * y; break;
        default: r = x - y; break;
        }
        fesetround(saved);
        return r;
    }

    static float er_f32(int fenv_rc, int kind, float x, float y) {
        int saved = fegetround();
        fesetround(fenv_rc);
        float r;
        switch (kind) {
        case 0: r = x + y; break;
        case 1: r = x * y; break;
        default: r = x - y; break;
        }
        fesetround(saved);
        return r;
    }

// EVEX packed + scalar float ADD/MUL/SUB (kind: 0=ADD 1=MUL 2=SUB), matching
// exec_packed_fp / exec_sse_scalar's NaN rule (first-NaN-wins, quieted --
// NEVER delegated to the host instruction, see quiet_nan_bits64) with the
// EVEX extras: {k1} write-mask merge/{z}, {1toN} embedded broadcast memory
// sources, and the {er} static rounding control above.
    static void exec_evex_fp(CPU* cpu, const Dec& d, int kind, bool is_pd,
                             bool scalar) {
        unsigned elem = is_pd ? 8 : 4;
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex fp add/sub/mul needs 3 operands");
        // Embedded rounding detection.  Packed: Zydis sets avx.rounding.mode
        // exactly for the b=1 reg-reg (ER) definitions.  Scalar: Zydis only
        // reports has_sae for those definitions (rounding stays INVALID), so
        // the RC is decoded from the raw L'L bits; the scalar memory+b=1
        // encodings are rejected by the decoder, so any b=1 that reaches this
        // handler is the legal reg-reg ER form.
        bool er = false;
        int fenv_rc = FE_TONEAREST;
        if (scalar) {
            if (d.insn.raw.evex.b) {
                er = true;
                fenv_rc = er_fenv_rc(((unsigned)d.insn.raw.evex.L2 << 1) |
                                     (unsigned)d.insn.raw.evex.L);
            }
        } else {
            if (d.insn.avx.rounding.mode != ZYDIS_ROUNDING_MODE_INVALID) {
                er = true;
                fenv_rc = er_fenv_rc(
                    (unsigned)d.insn.avx.rounding.mode -
                    (unsigned)ZYDIS_ROUNDING_MODE_RN);
            }
        }
        if (!er) {
            // Non-ER forms round per MXCSR.RC (the guest's LDMXCSR value,
            // which the emulator models) -- hardware-probed on Zen 5:
            // MXCSR.RC=RD changes the plain (b=0) vaddps/vaddss results (RD
            // turns 1+(-1) into -0 and rounds ties down).  The er forms
            // override MXCSR.RC entirely.  RC=RNE (the reset value) keeps er
            // false, so the common path runs at the host default with zero
            // fenv traffic.  (The VEX/legacy exec_packed_fp/exec_sse_scalar
            // handlers predate this and still run at the host rounding mode;
            // the corpus never changes MXCSR.RC before FP adds, so they are
            // unaffected -- this is the EVEX family's hardware-faithful
            // behavior.)
            unsigned mrc = (cpu->mxcsr >> 13) & 3;
            if (mrc != 0) {
                er = true;
                fenv_rc = er_fenv_rc(mrc);
            }
        }
        if (scalar) {
            // VADDSS-style: dest = xmm (op0), SRC1 = vvvv (op1, register),
            // SRC2 = op2 (xmm / m32 / m64).  Only the LOW element is computed
            // and masked ({k1} bit 0; merging keeps the old dest element, {z}
            // zeroes it); DEST[127:elem] := SRC1[127:elem] ALWAYS (even with
            // {z} and a masked-off low element -- hardware-probed), and
            // DEST[MAXVL-1:128] := 0 (the usual EVEX/VEX zeroing rule, which
            // evex_store applies for the w=16 store).
            VecVal a, b2;
            evex_load(cpu, d, ex[1], a, 16, 0);   // SRC1: register; unmasked read
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, 1, zeroing);
            if (d.ops[ex[2]].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                evex_load(cpu, d, ex[2], b2, 16, 0);
            } else {
                // m32/m64: ONE element, read iff k1[0].  NOTE: the T1S form
                // does NOT get evex_load's all-zero-merge read corner --
                // hardware-probed on Zen 5: a merge-masked-off scalar memory
                // source (k1[0]=0) does not touch the operand, unlike the
                // packed FV forms whose merge-k1=0 still reads the whole
                // operand.  Bits 1-7 of the mask are ignored (probed).
                // §4.7: WHICH lane is touched is decided by the mask, so the
                // op has data-dependent timing whenever a {k} write mask is
                // active -- a tainted k1 faults here exactly like the packed
                // path (via evex_load) and the vmovss/vmovsd load form.
                // check_evex_mem_mask no-ops for unmasked forms and k0, and
                // the mask VALUE is irrelevant (the mask register content
                // itself is the timing input).
                check_evex_mem_mask(cpu, d);
                if (kbits & 1) {
                    uint64_t addr = resolve_mem(cpu, d.ops[ex[2]],
                                                cpu->rip + d.insn.length);
                    mem_load_bytes(cpu, addr, b2, elem);
                    mem_get_taint(addr, elem, &b2.taint);
                }
            }
            VecVal o;
            memset(o, 0, 16);
            o.taint = a.taint | b2.taint;
            if (kbits & 1) {
                if (is_pd) {
                    uint64_t xb, yb;
                    memcpy(&xb, a, 8);
                    memcpy(&yb, b2, 8);
                    double r;
                    if (is_nan_bits64(xb)) {
                        r = quiet_nan_bits64(xb);
                    } else if (is_nan_bits64(yb)) {
                        r = quiet_nan_bits64(yb);
                    } else {
                        double x, y;
                        memcpy(&x, &xb, 8);
                        memcpy(&y, &yb, 8);
                        r = er ? er_f64(fenv_rc, kind, x, y)
                               : (kind == 0 ? x + y
                                          : kind == 1 ? x * y : x - y);
                    }
                    memcpy(o, &r, 8);
                } else {
                    uint32_t xb, yb;
                    memcpy(&xb, a, 4);
                    memcpy(&yb, b2, 4);
                    float r;
                    if (is_nan_bits32(xb)) {
                        r = quiet_nan_bits32(xb);
                    } else if (is_nan_bits32(yb)) {
                        r = quiet_nan_bits32(yb);
                    } else {
                        float x, y;
                        memcpy(&x, &xb, 4);
                        memcpy(&y, &yb, 4);
                        r = er ? er_f32(fenv_rc, kind, x, y)
                               : (kind == 0 ? x + y
                                          : kind == 1 ? x * y : x - y);
                    }
                    memcpy(o, &r, 4);
                }
            } else if (zeroing) {
                // Low element zeroed; upper bits still from SRC1.
            } else {
                // Merging with k1[0]=0: the dest's old low element survives
                // (and its taint flows into the result).
                VecVal oldv;
                evex_old(cpu, d, ex[0], oldv, 16);
                memcpy(o, oldv, elem);
                o.taint |= oldv.taint;
            }
            // DEST[127:elem] := SRC1[127:elem] unconditionally.
            memcpy(o + elem, a + elem, 16 - elem);
            // Store as a fully-enabled 16-byte lane: the final bytes (including
            // the merge/{z} decision) are already built above; evex_store just
            // writes them and zeroes bits MAXVL-1:128.
            VecVal old_dummy;
            memset(old_dummy, 0, 16);
            evex_store(cpu, d, ex[0], o, old_dummy, 16, 16, 1, false);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        // Packed: w = the EVEX vector width; SRC1 = vvvv (register), SRC2 =
        // vvvv-free rm (register / m64,m128,m256,m512 / {1toN} broadcast).
        unsigned w = evex_width(cpu, d);
        VecVal a, b2, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b2, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            if (is_pd) {
                uint64_t xb, yb;
                memcpy(&xb, a + i, 8);
                memcpy(&yb, b2 + i, 8);
                double r;
                if (is_nan_bits64(xb)) {
                    // See quiet_nan_bits64: the FIRST (SRC1) operand's NaN
                    // wins, quieted; the er/rounding mode never changes it.
                    r = quiet_nan_bits64(xb);
                } else if (is_nan_bits64(yb)) {
                    r = quiet_nan_bits64(yb);
                } else {
                    double x, y;
                    memcpy(&x, &xb, 8);
                    memcpy(&y, &yb, 8);
                    r = er ? er_f64(fenv_rc, kind, x, y)
                           : (kind == 0 ? x + y : kind == 1 ? x * y : x - y);
                }
                memcpy(o + i, &r, 8);
            } else {
                uint32_t xb, yb;
                memcpy(&xb, a + i, 4);
                memcpy(&yb, b2 + i, 4);
                float r;
                if (is_nan_bits32(xb)) {
                    r = quiet_nan_bits32(xb);
                } else if (is_nan_bits32(yb)) {
                    r = quiet_nan_bits32(yb);
                } else {
                    float x, y;
                    memcpy(&x, &xb, 4);
                    memcpy(&y, &yb, 4);
                    r = er ? er_f32(fenv_rc, kind, x, y)
                           : (kind == 0 ? x + y : kind == 1 ? x * y : x - y);
                }
                memcpy(o + i, &r, 4);
            }
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b2.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movsd_sse(CPU* cpu, const Dec& d) {
        // Distinguish load/store/reg forms by operand types.
        int dsti = -1, dstw = 0, srci = -1, srcw = 0;
        bool dst_is_vec = (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           reg_to_vec(d.ops[0].reg.value, dsti, dstw));
        bool src_is_vec = (d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           reg_to_vec(d.ops[1].reg.value, srci, srcw));
        if (dst_is_vec && src_is_vec) {
            if (is_vex(d) && explicit_ops(d) >= 3) {
                // VEX 3-operand form (SDM VMOVSD xmm1, xmm2, xmm3):
                // dst[63:0] = src2 (ops[2])[63:0] and dst[127:64] =
                // src1 (ops[1])[127:64]; VEX.128 zeroes the bits above 127.
                int s2i = -1, s2w = 0;
                if (!reg_to_vec(d.ops[2].reg.value, s2i, s2w))
                    guest_error(cpu, "bad vmovsd src2");
                uint64_t lo;
                memcpy(&lo, cpu->xmm[s2i].bytes, 8);
                memcpy(cpu->xmm[dsti].bytes, &lo, 8);
                memcpy(cpu->xmm[dsti].bytes + 8, cpu->xmm[srci].bytes + 8, 8);
                memset(cpu->xmm[dsti].bytes + 16, 0, MAX_VEC_BYTES - 16);
                // The result derives from both sources: OR their taints.
                cpu->xmm[dsti].taint = cpu->xmm[srci].taint | cpu->xmm[s2i].taint;
            } else {
                // reg-reg: copy low 64 bits (the legacy form keeps the upper).
                memcpy(cpu->xmm[dsti].bytes, cpu->xmm[srci].bytes, 8);
                // Sidecar: the moved half's taint follows (mirrors movss).
                cpu->xmm[dsti].taint = cpu->xmm[srci].taint;
            }
        } else if (dst_is_vec) {
            // load m64: low 64 bits, zero upper.
            uint64_t addr = resolve_mem(cpu, d.ops[1], cpu->rip + d.insn.length);
            uint64_t v = mem_load64(cpu, addr);
            memcpy(cpu->xmm[dsti].bytes, &v, 8);
            memset(cpu->xmm[dsti].bytes + 8, 0, 56);
            // Sidecar: the loaded bytes' poison follows (8 bytes).
            mem_get_taint(addr, 8, &cpu->xmm[dsti].taint);
        } else {
            // store m64: low 64 bits.
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            mem_store64(cpu, addr, *(uint64_t*)cpu->xmm[srci].bytes);
            // Poisoning: the stored value's taint follows the bytes.
            note_store_op(cpu, addr, 8, cpu->xmm[srci].taint);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movss_sse(CPU* cpu, const Dec& d) {
        int dsti = -1, dstw = 0, srci = -1, srcw = 0;
        bool dst_is_vec = (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           reg_to_vec(d.ops[0].reg.value, dsti, dstw));
        bool src_is_vec = (d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           reg_to_vec(d.ops[1].reg.value, srci, srcw));
        if (dst_is_vec && src_is_vec) {
            if (is_vex(d) && explicit_ops(d) >= 3) {
                // VEX 3-operand form (SDM VMOVSS xmm1, xmm2, xmm3):
                // dst[31:0] = src2 (ops[2])[31:0] and dst[127:32] =
                // src1 (ops[1])[127:32]; VEX.128 zeroes the bits above 127.
                int s2i = -1, s2w = 0;
                if (!reg_to_vec(d.ops[2].reg.value, s2i, s2w))
                    guest_error(cpu, "bad vmovss src2");
                uint32_t lo;
                memcpy(&lo, cpu->xmm[s2i].bytes, 4);
                memcpy(cpu->xmm[dsti].bytes, &lo, 4);
                memcpy(cpu->xmm[dsti].bytes + 4, cpu->xmm[srci].bytes + 4, 12);
                memset(cpu->xmm[dsti].bytes + 16, 0, MAX_VEC_BYTES - 16);
                // The result derives from both sources: OR their taints.
                cpu->xmm[dsti].taint = cpu->xmm[srci].taint | cpu->xmm[s2i].taint;
            } else {
                // reg-reg: copy low 32 bits (the legacy form keeps the upper).
                memcpy(cpu->xmm[dsti].bytes, cpu->xmm[srci].bytes, 4);
                // Sidecar: the moved half's taint follows.
                cpu->xmm[dsti].taint = cpu->xmm[srci].taint;
            }
        } else if (dst_is_vec) {
            uint64_t addr = resolve_mem(cpu, d.ops[1], cpu->rip + d.insn.length);
            uint32_t v = mem_load32(cpu, addr);
            memcpy(cpu->xmm[dsti].bytes, &v, 4);
            memset(cpu->xmm[dsti].bytes + 4, 0, 60);
            mem_get_taint(addr, 4, &cpu->xmm[dsti].taint);
        } else {
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            mem_store32(cpu, addr, *(uint32_t*)cpu->xmm[srci].bytes);
            note_store_op(cpu, addr, 4, cpu->xmm[srci].taint);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movlp(CPU* cpu, const Dec& d, bool high, bool is_pd) {
        (void)is_pd;
        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // store form: m64 <- xmm low/high half (legacy MOVLPS/MOVLPS-
            // family and the VEX VMOVLPS/VMOVHPD store forms; hardware-
            // verified: VMOVHPD m64, xmm stores xmm[127:64], VMOVLPS m64, xmm
            // stores xmm[63:0]).
            int srci = -1, srcw = 0;
            if (!reg_to_vec(d.ops[1].reg.value, srci, srcw))
                guest_error(cpu, "bad movlps src");
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            uint64_t v;
            memcpy(&v, cpu->xmm[srci].bytes + (high ? 8 : 0), 8);
            mem_store64(cpu, addr, v);
            note_store_op(cpu, addr, 8, cpu->xmm[srci].taint);
        } else if (d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            int dsti = -1, dstw = 0;
            if (!reg_to_vec(d.ops[0].reg.value, dsti, dstw))
                guest_error(cpu, "bad movlps dst");
            uint64_t addr = resolve_mem(cpu, d.ops[1], cpu->rip + d.insn.length);
            uint64_t v = mem_load64(cpu, addr);
            memcpy(cpu->xmm[dsti].bytes + (high ? 8 : 0), &v, 8);
            Taint t;
            mem_get_taint(addr, 8, &t);
            cpu->xmm[dsti].taint |= t;
        } else if (explicit_ops(d) >= 3 && d.ops[2].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // VEX 3-operand load: VMOVLPS/VMOVLPD xmm1, xmm2, m64 ->
            // xmm1 = [m64, xmm2[127:64]]; VMOVHPS/VMOVHPD xmm1, xmm2, m64 ->
            // xmm1 = [xmm2[63:0], m64] (both hardware-verified).  The VEX
            // form zeroes the dest above the 128-bit result.
            int dsti = -1, dstw = 0, srci = -1, srcw = 0;
            if (!reg_to_vec(d.ops[0].reg.value, dsti, dstw))
                guest_error(cpu, "bad vmovlps dst");
            if (!reg_to_vec(d.ops[1].reg.value, srci, srcw))
                guest_error(cpu, "bad vmovlps src");
            uint64_t addr = resolve_mem(cpu, d.ops[2], cpu->rip + d.insn.length);
            uint64_t v = mem_load64(cpu, addr);
            if (!high)
                memcpy(cpu->xmm[dsti].bytes, &v, 8);
            else
                memcpy(cpu->xmm[dsti].bytes + 8, &v, 8);
            memcpy(cpu->xmm[dsti].bytes + (high ? 0 : 8),
                   cpu->xmm[srci].bytes + (high ? 0 : 8), 8);
            Taint t;
            mem_get_taint(addr, 8, &t);
            cpu->xmm[dsti].taint = cpu->xmm[srci].taint | t;
            memset(cpu->xmm[dsti].bytes + 16, 0, MAX_VEC_BYTES - 16);
        } else {
            int dsti = -1, dstw = 0, srci = -1, srcw = 0;
            if (!reg_to_vec(d.ops[0].reg.value, dsti, dstw))
                guest_error(cpu, "bad movlps dst");
            if (!reg_to_vec(d.ops[1].reg.value, srci, srcw))
                guest_error(cpu, "bad movlps src");
            uint64_t v;
            memcpy(&v, cpu->xmm[srci].bytes + (high ? 8 : 0), 8);
            memcpy(cpu->xmm[dsti].bytes + (high ? 8 : 0), &v, 8);
            // The moved half's taint follows; the other half keeps its own (the
            // sidecar is per-register, so merge like movhlps/movlhps).
            cpu->xmm[dsti].taint |= cpu->xmm[srci].taint;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movhlps(CPU* cpu, const Dec& d, bool hl) {
        // Legacy 2-operand reg-reg (0F 12/16 with mod=11) and the VEX
        // 3-operand forms (VMOVHLPS/VMOVLHPS xmm1, xmm2, xmm3), the
        // reg-reg spellings of the 0F 12/16 family that clang emits for the
        // Keccak-times4 lane interleaves in djb's supercop newhope512cca
        // avx2 kernel.  Hardware-verified on this host:
        //   legacy MOVHLPS: dst[63:0] = src[127:64], dst[127:64] kept, the
        //   upper YMM untouched; legacy MOVLHPS: dst[127:64] = src[63:0];
        //   VMOVHLPS x1,x2,x3: dst = [x3[127:64], x2[127:64]];
        //   VMOVLHPS x1,x2,x3: dst = [x2[63:0], x3[63:0]];
        //   the VEX forms zero the dest above the 128-bit result (VEX
        //   zeroing), the legacy forms leave the upper YMM unchanged.
        int dsti = -1, dstw = 0, srci = -1, srcw = 0;
        if (!reg_to_vec(d.ops[0].reg.value, dsti, dstw))
            guest_error(cpu, "bad movhlps dst");
        if (!reg_to_vec(d.ops[1].reg.value, srci, srcw))
            guest_error(cpu, "bad movhlps src");
        if (explicit_ops(d) >= 3) {
            int src2i = -1, src2w = 0;
            if (!reg_to_vec(d.ops[2].reg.value, src2i, src2w))
                guest_error(cpu, "bad movhlps src2");
            if (hl) {
                // VMOVHLPS: dst[63:0] = third[127:64], dst[127:64] =
                // second[127:64].
                memcpy(cpu->xmm[dsti].bytes, cpu->xmm[src2i].bytes + 8, 8);
                memcpy(cpu->xmm[dsti].bytes + 8, cpu->xmm[srci].bytes + 8, 8);
            } else {
                // VMOVLHPS: dst[63:0] = second[63:0], dst[127:64] =
                // third[63:0].
                memcpy(cpu->xmm[dsti].bytes, cpu->xmm[srci].bytes, 8);
                memcpy(cpu->xmm[dsti].bytes + 8, cpu->xmm[src2i].bytes, 8);
            }
            cpu->xmm[dsti].taint = cpu->xmm[srci].taint | cpu->xmm[src2i].taint;
            memset(cpu->xmm[dsti].bytes + 16, 0, MAX_VEC_BYTES - 16);
        } else {
            if (hl) {
                // MOVHLPS: dst[63:0] = src[127:64].
                memcpy(cpu->xmm[dsti].bytes, cpu->xmm[srci].bytes + 8, 8);
            } else {
                // MOVLHPS: dst[127:64] = src[63:0].
                memcpy(cpu->xmm[dsti].bytes + 8, cpu->xmm[srci].bytes, 8);
            }
            // The moved half's taint follows (dst merges with its other half).
            cpu->xmm[dsti].taint |= cpu->xmm[srci].taint;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_ldmxcsr(CPU* cpu, const Dec& d, bool load) {
        uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
        if (load)
            cpu->mxcsr = mem_load32(cpu, addr);
        else
            mem_store32(cpu, addr, cpu->mxcsr);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_rdrand(CPU* cpu, const Dec& d, bool seed) {
        // Host passthrough with retry; CF=1 on success.
        Val out;
        bool ok = false;
        uint64_t v = 0;
        for (int i = 0; i < 10 && !ok; i++) {
            unsigned char rc;
            if (common_int_width(d) == 8 && d.ops[0].size == 64) {
                unsigned long long x = 0;
                if (seed)
                    asm volatile("rdseed %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                else
                    asm volatile("rdrand %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                v = x;
            } else if (d.ops[0].size == 16) {
                unsigned short x = 0;
                if (seed)
                    asm volatile("rdseed %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                else
                    asm volatile("rdrand %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                v = x;
            } else {
                unsigned x = 0;
                if (seed)
                    asm volatile("rdseed %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                else
                    asm volatile("rdrand %0; setc %1" : "=r"(x), "=qm"(rc) :: "cc");
                v = x;
            }
            ok = rc;
        }
        cpu->set_flag(FLAG_CF, ok);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_ZF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->set_flag(FLAG_PF, false);
        out.v = v;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_crc32(CPU* cpu, const Dec& d) {
        Val acc = op_load(cpu, d, 0);
        Val src = op_load(cpu, d, 1);
        int sw = d.ops[1].size / 8;
        uint32_t crc = (uint32_t)acc.v;
        if (sw == 1) {
            asm volatile("crc32b %1, %0" : "+r"(crc) : "rm"((uint8_t)src.v));
        } else if (sw == 2) {
            asm volatile("crc32w %1, %0" : "+r"(crc) : "rm"((uint16_t)src.v));
        } else if (sw == 4) {
            asm volatile("crc32l %1, %0" : "+r"(crc) : "rm"((uint32_t)src.v));
        } else {
            uint64_t c = acc.v;
            asm volatile("crc32q %1, %0" : "+r"(c) : "rm"(src.v));
            Val out;
            out.v = c;
            op_store(cpu, d, 0, out);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        Val out;
        out.v = crc;
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vzero(CPU* cpu, const Dec& d, bool all) {
        // VZEROUPPER zeroes bits 255:128 of YMM0-15 (and, on AVX-512
        // hardware, the upper halves of ZMM0-15 too -- the SDM's VZEROUPPER
        // pseudo-code zeroes YMMi[255:128] AND the zmm upper state of
        // registers 0-15 is also dropped). VZEROALL zeroes the ENTIRE
        // YMM0-15 registers (all 256 bits; the emulator's zmm model zeroes
        // the full 64-byte register, which also drops any zmm upper state).
        // Both leave XMM0-15 low 128 bits alone (VZEROUPPER) / leave nothing
        // (VZEROALL); neither touches registers 16-31. Hardware check:
        // vzeroall after loading ymm1 = {0x1, 0x100000000} gives ymm1 = 0
        // (the native oracle), not a vzeroupper-style upper-half clear.
        int nregs = 16;
        for (int i = 0; i < nregs; i++) {
            if (all) {
                memset(cpu->xmm[i].bytes, 0, MAX_VEC_BYTES);
                cpu->xmm[i].taint.clear();
            } else {
                memset(cpu->xmm[i].bytes + 16, 0, MAX_VEC_BYTES - 16);
            }
        }
        (void)d;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vbroadcast(CPU* cpu, const Dec& d) {
        // VBROADCASTSS/SD/F128 + VPBROADCASTB/W/D/Q.
        unsigned w = vec_width(d);
        int n = explicit_ops(d);
        VecVal src;
        unsigned elem = 4;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VBROADCASTSS:
        case ZYDIS_MNEMONIC_VPBROADCASTD: elem = 4; break;
        case ZYDIS_MNEMONIC_VBROADCASTSD:
        case ZYDIS_MNEMONIC_VPBROADCASTQ: elem = 8; break;
        case ZYDIS_MNEMONIC_VPBROADCASTB: elem = 1; break;
        case ZYDIS_MNEMONIC_VPBROADCASTW: elem = 2; break;
        case ZYDIS_MNEMONIC_VBROADCASTF128:
        case ZYDIS_MNEMONIC_VBROADCASTI128: elem = 16; break;
        default: guest_error(cpu, "bad broadcast");
        }
        {
            const auto& sop = d.ops[n - 1];
            int ridx, rwidth;
            if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                !reg_to_vec(sop.reg.value, ridx, rwidth)) {
                // GPR source (e.g. vpbroadcastd ymm, eax).
                Val g = op_load(cpu, d, n - 1);
                memcpy(src, &g.v, elem);
                src.taint = g.taint;
            } else {
                vec_load_bytes(cpu, d, n - 1, src, elem);
            }
        }
        VecVal out;
        for (unsigned i = 0; i < w; i += elem)
            memcpy(out + i, src, elem);
        out.taint = src.taint;
        vec_store_bytes(cpu, d, 0, out, w, true, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vextract(CPU* cpu, const Dec& d, bool insert) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d); // dest width for extract (16), src for insert
        Val imm = op_load(cpu, d, n - 1);
        if (!insert) {
            // VEXTRACTF128/I128 xmm/mem, ymm, imm.
            VecVal src;
            vec_load_bytes(cpu, d, 1, src, 32);
            unsigned off = ((unsigned)imm.v & 1) ? 16 : 0;
            {
                Taint t = src.taint;
                // Sub-vector store via raw pointer: need Taint explicitly.
                // The VEX zeroing rule applies to the REGISTER destination:
                // the SDM zeroes DEST[255:128] (and everything above, up to
                // MAXVL) when the extracted lane lands in a register --
                // hardware-verified on Zen 5 (the /tmp/inv653 min2 trace:
                // ymm0[255:128] is zero after vextracti128 $0x0,%ymm4,%xmm0,
                // stale on the emulator side).  A MEMORY destination stores
                // 16 bytes and touches no register, so zero_upper there is
                // irrelevant.
                bool reg_dest =
                    d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER;
                vec_store_bytes(cpu, d, 0, (const uint8_t*)(src.bytes + off), 16,
                                reg_dest, 16, t);
            }
        } else {
            // VINSERTF128/I128 ymm, ymm, xmm/mem, imm.
            VecVal a, b, o;
            vec_load_bytes(cpu, d, 1, a, 32);
            vec_load_bytes(cpu, d, 2, b, 16);
            memcpy(o, a, 32);
            unsigned off = ((unsigned)imm.v & 1) ? 16 : 0;
            memcpy(o + off, b, 16);
            o.taint = a.taint | b.taint;
            vec_store_bytes(cpu, d, 0, o, 32, true, 32);
            (void)w;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vperm2(CPU* cpu, const Dec& d) {
        // VPERM2F128 / VPERM2I128.
        int n = explicit_ops(d);
        VecVal a, b, o;
        vec_load_bytes(cpu, d, 1, a, 32);
        vec_load_bytes(cpu, d, 2, b, 32);
        unsigned sel = (unsigned)op_load(cpu, d, n - 1).v;
        const uint8_t* lanes[4] = {a, a + 16, b, b + 16};
        for (int i = 0; i < 2; i++) {
            unsigned s = (sel >> (i * 4)) & 3;
            bool zero = (sel >> (i * 4 + 3)) & 1; // bit 3/7
            if (zero)
                memset(o + i * 16, 0, 16);
            else
                memcpy(o + i * 16, lanes[s], 16);
        }
        o.taint = a.taint | b.taint;
        vec_store_bytes(cpu, d, 0, o, 32, true, 32);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vpermil(CPU* cpu, const Dec& d, bool is_pd, bool var) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        if (n == 3 && d.ops[2].type == ZYDIS_OPERAND_TYPE_REGISTER)
            var = true;
        VecVal a, c, o;
        unsigned lane = is_pd ? 8 : 4;
        if (var) {
            vec_load_bytes(cpu, d, n - 2, a, w);
            vec_load_bytes(cpu, d, n - 1, c, w);
        } else {
            vec_load_bytes(cpu, d, n - 2, a, w);
            unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
            for (unsigned i = 0; i < 8; i++)
                c[i] = (order >> (i * (is_pd ? 1 : 2))) & (is_pd ? 1 : 3);
        }
        for (unsigned L = 0; L < w; L += 16) {
            unsigned elems = 16 / lane;
            for (unsigned i = 0; i < elems; i++) {
                // The IMM form's controls are CONSECUTIVE imm bits consumed
                // GLOBALLY for PD and per-128-bit-lane for PS. Hardware
                // (i9-14900HX, differential sweep): vpermilpd $3 with
                // src=[a0,a1,a2,a3] gives [a1,a1,a2,a2] and $0xC gives
                // [a0,a0,a3,a3] -- dest.q[j] selects within its 128-bit
                // lane's pair by imm bit j with j the GLOBAL dest qword
                // number (12 of 16 immediates diverged when the upper lane
                // restarted at bit 0: $3 gave [a1,a1,a3,a3], $0xC gave
                // [a0,a0,a2,a2]). VPERMILPS instead restarts its 2-bit
                // pairs per lane (imm8 only has four pairs), matching
                // SHUFPS/VPSHUFD. The VARIABLE form reads BIT 1 of each
                // control element: VPERMILPS bits [1:0] of each control
                // dword, but VPERMILPD bit 1 of each control qword
                // (hardware-verified on VEX.256 ymm: bit 1 of control q0
                // flips only dest.q0 to a1, dest.q1 stays a0; bits 0/2 do
                // nothing). The old code used the imm-form bit positions for
                // the variable form, so PD controls read bit 0.
                unsigned sel = var ? ((c[L + i * lane] >> (is_pd ? 1 : 0)) & (elems - 1))
                                   : (c[(is_pd ? (L / 8) : 0) + i] & (elems - 1));
                memcpy(o + L + i * lane, a + L + sel * lane, lane);
            }
        }
        o.taint = a.taint | c.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vpermpd(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        VecVal a, o;
        vec_load_bytes(cpu, d, n - 2, a, 32);
        unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned i = 0; i < 4; i++) {
            unsigned sel = (order >> (i * 2)) & 3;
            memcpy(o + i * 8, a + sel * 8, 8);
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, 32, true, 32);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vpermq(CPU* cpu, const Dec& d) {
        // VPERMQ ymm, ymm/mem, imm.
        int n = explicit_ops(d);
        VecVal a, o;
        vec_load_bytes(cpu, d, n - 2, a, 32);
        unsigned order = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned i = 0; i < 4; i++) {
            unsigned sel = (order >> (i * 2)) & 3;
            memcpy(o + i * 8, a + sel * 8, 8);
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, 32, true, 32);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vpermd(CPU* cpu, const Dec& d, unsigned elem) {
        // VPERMD/VPERMPS ymm1, ymm2, ymm3/m256: dst[i] = src3[idx[i]], where the
        // index vector is the FIRST source (op1) and the data is op2.  Indices
        // are taken modulo the lane count (hw ignores high bits).
        VecVal a, b, o;
        vec_load_bytes(cpu, d, 1, a, 32);
        vec_load_bytes(cpu, d, 2, b, 32);
        unsigned lanes = 32 / elem;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t ix = 0;
            memcpy(&ix, a + i * elem, elem);
            unsigned sel = (unsigned)(ix % lanes);
            memcpy(o + i * elem, b + sel * elem, elem);
        }
        o.taint = a.taint | b.taint;
        vec_store_bytes(cpu, d, 0, o, 32, true, 32);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pblendvb(CPU* cpu, const Dec& d) {
        // PBLENDVB / VPBLENDVB: mask from XMM0 (implicit) or op2 (VEX).
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, b, m, o;
        if (is_vex(d) && n == 4) {
            vec_load_bytes(cpu, d, 1, a, w);
            vec_load_bytes(cpu, d, 2, b, w);
            vec_load_bytes(cpu, d, 3, m, w);
        } else {
            vec_load_bytes(cpu, d, 0, a, w);
            vec_load_bytes(cpu, d, 1, b, w);
            memcpy(m, cpu->xmm[0].bytes, w);
            m.taint = cpu->xmm[0].taint;
        }
        for (unsigned i = 0; i < w; i++)
            o[i] = (m[i] & 0x80) ? b[i] : a[i];
        o.taint = a.taint | b.taint | m.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_blendps(CPU* cpu, const Dec& d, bool is_pd) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        unsigned lane = is_pd ? 8 : 4;
        VecVal a, b, o;
        vec_sources(cpu, d, a, b);
        unsigned sel = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned i = 0; i < w; i += lane) {
            bool take = (sel >> (i / lane)) & 1;
            memcpy(o + i, take ? b + i : a + i, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pblendw(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        unsigned sel = (unsigned)op_load(cpu, d, n - 1).v;
        for (unsigned i = 0; i < w; i += 2) {
            bool take = (sel >> (i / 2)) & 1;
            memcpy(o + i, take ? b + i : a + i, 2);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static long double& fpu_st(CPU* cpu, int i) { return cpu->st[(cpu->fpu_top + i) & 7]; }

// === x87 FPU ================================================================


// Taint sidecar for x87 stack registers, indexed exactly like fpu_st() (i is
// relative to TOP). x87 taint is per-register (no byte granularity) and does
// not survive FXSAVE/XSAVE snapshots (xsave_legacy_read clears it).
    static Taint& fpu_st_taint(CPU* cpu, int i) {
        return cpu->st_taint[(cpu->fpu_top + i) & 7];
    }

    static void fpu_push(CPU* cpu, long double v, Taint t = Taint()) {
        cpu->fpu_top = (cpu->fpu_top - 1) & 7;
        cpu->st[cpu->fpu_top] = v;
        cpu->st_taint[cpu->fpu_top] = t;
    }

    static long double fpu_pop(CPU* cpu) {
        long double v = cpu->st[cpu->fpu_top];
        // The popped register becomes empty: drop its taint so a later push (or
        // a stray read of the empty slot) cannot resurrect it.
        cpu->st_taint[cpu->fpu_top].clear();
        cpu->fpu_top = (cpu->fpu_top + 1) & 7;
        return v;
    }

    static long double x87_mem_load(CPU* cpu, const Dec& d, int oi, Taint* t = nullptr) {
        unsigned bytes = d.ops[oi].size / 8;
        uint64_t addr = resolve_mem(cpu, d.ops[oi], cpu->rip + d.insn.length);
        if (t)
            mem_get_taint(addr, bytes, t);
        if (bytes == 4) {
            float v;
            mem_load_bytes(cpu, addr, (uint8_t*)&v, 4);
            return (long double)v;
        } else if (bytes == 8) {
            double v;
            mem_load_bytes(cpu, addr, (uint8_t*)&v, 8);
            return (long double)v;
        } else if (bytes == 10) {
            // 80-bit extended: 64-bit mantissa + 16-bit exponent/sign.
            uint64_t man = mem_load64(cpu, addr);
            uint16_t exp = mem_load16(cpu, addr + 8);
            long double v;
            // Convert via host FPU: store bytes then load as long double
            // (host x86-64 long double is 80-bit extended).
            uint8_t buf[16] = {0};
            memcpy(buf, &man, 8);
            memcpy(buf + 8, &exp, 2);
            memcpy(&v, buf, 16);
            return v;
        }
        guest_error(cpu, "bad x87 mem size");
    }

    static void x87_mem_store(CPU* cpu, const Dec& d, int oi, long double v, Taint t = Taint()) {
        unsigned bytes = d.ops[oi].size / 8;
        uint64_t addr = resolve_mem(cpu, d.ops[oi], cpu->rip + d.insn.length);
        if (bytes == 4) {
            float f = (float)v;
            mem_store_bytes(cpu, addr, (uint8_t*)&f, 4);
        } else if (bytes == 8) {
            double dd = (double)v;
            mem_store_bytes(cpu, addr, (uint8_t*)&dd, 8);
        } else if (bytes == 10) {
            uint8_t buf[16] = {0};
            memcpy(buf, &v, 16); // host long double layout == 80-bit extended
            mem_store_bytes(cpu, addr, buf, 10);
        } else {
            guest_error(cpu, "bad x87 mem size");
        }
        // Poisoning: the stored ST(0) value's taint follows the bytes.
        note_store_op(cpu, addr, bytes, t);
    }

    static void x87_compare(CPU* cpu, long double a, long double b, bool to_eflags) {
        // C0->CF, C2->PF, C3->ZF.
        bool c0 = false, c2 = false, c3 = false;
        if (a != a || b != b) {
            c0 = c2 = c3 = true;
        } else if (a == b) {
            c3 = true;
        } else if (a < b) {
            c0 = true;
        }
        if (to_eflags) {
            cpu->set_flag(FLAG_CF, c0);
            cpu->set_flag(FLAG_PF, c2);
            cpu->set_flag(FLAG_ZF, c3);
            cpu->set_flag(FLAG_OF, false);
            cpu->set_flag(FLAG_SF, false);
            cpu->set_flag(FLAG_AF, false);
        } else {
            cpu->fsw = (cpu->fsw & ~0x4700) | (c0 ? 0x0100 : 0) | (c2 ? 0x0400 : 0) |
                (c3 ? 0x4000 : 0);
        }
    }

    static int x87_st_index(CPU* cpu, const Dec& d, int oi) {
        ZydisRegister r = d.ops[oi].reg.value;
        if (r < ZYDIS_REGISTER_ST0 || r > ZYDIS_REGISTER_ST7)
            guest_error(cpu, "bad x87 stack register");
        return r - ZYDIS_REGISTER_ST0;
    }

    static void exec_x87(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_FLD: {
            if (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int si = x87_st_index(cpu, d, 0);
                fpu_push(cpu, fpu_st(cpu, si), fpu_st_taint(cpu, si));
            } else {
                Taint t;
                fpu_push(cpu, x87_mem_load(cpu, d, 0, &t), t);
            }
            break;
        }
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP: {
            long double v = fpu_st(cpu, 0);
            Taint t = fpu_st_taint(cpu, 0);
            if (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int si = x87_st_index(cpu, d, 0);
                fpu_st(cpu, si) = v;
                if (si == 0)
                    fpu_st_taint(cpu, si) |= t;
                else
                    fpu_st_taint(cpu, si) = t;
            } else {
                x87_mem_store(cpu, d, 0, v, t);
            }
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_FSTP)
                fpu_pop(cpu);
            break;
        }
        case ZYDIS_MNEMONIC_FILD: {
            unsigned bytes = d.ops[0].size / 8;
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            Taint t;
            mem_get_taint(addr, bytes, &t);
            if (bytes == 2)
                fpu_push(cpu, (int16_t)mem_load16(cpu, addr), t);
            else if (bytes == 4)
                fpu_push(cpu, (int32_t)mem_load32(cpu, addr), t);
            else if (bytes == 8)
                fpu_push(cpu, (int64_t)mem_load64(cpu, addr), t);
            else
                guest_error(cpu, "bad FILD size");
            break;
        }
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP: {
            unsigned bytes = d.ops[0].size / 8;
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            long double v = fpu_st(cpu, 0);
            Taint t0 = fpu_st_taint(cpu, 0);
            bool trunc = (d.insn.mnemonic == ZYDIS_MNEMONIC_FISTTP);
            long double rv = trunc ? __builtin_truncl(v) : __builtin_roundl(v);
            if (bytes == 2)
                mem_store16(cpu, addr, (int16_t)rv);
            else if (bytes == 4)
                mem_store32(cpu, addr, (int32_t)rv);
            else if (bytes == 8)
                mem_store64(cpu, addr, (int64_t)rv);
            else
                guest_error(cpu, "bad FIST size");
            // Poisoning: the stored (converted) ST(0) value keeps ST(0)'s taint.
            note_store_op(cpu, addr, bytes, t0);
            if (d.insn.mnemonic != ZYDIS_MNEMONIC_FIST)
                fpu_pop(cpu);
            break;
        }
        case ZYDIS_MNEMONIC_FLDZ: fpu_push(cpu, 0.0L); break;
        case ZYDIS_MNEMONIC_FLD1: fpu_push(cpu, 1.0L); break;
        case ZYDIS_MNEMONIC_FLDPI: fpu_push(cpu, 3.14159265358979323846L); break;
        case ZYDIS_MNEMONIC_FLDL2T: fpu_push(cpu, 3.32192809488736234787L); break;
        case ZYDIS_MNEMONIC_FLDL2E: fpu_push(cpu, 1.44269504088896340736L); break;
        case ZYDIS_MNEMONIC_FLDLG2: fpu_push(cpu, 0.30102999566398119521L); break;
        case ZYDIS_MNEMONIC_FLDLN2: fpu_push(cpu, 0.69314718055994530942L); break;
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIADD:
        case ZYDIS_MNEMONIC_FISUB:
        case ZYDIS_MNEMONIC_FIMUL:
        case ZYDIS_MNEMONIC_FIDIV: {
            bool is_p = (d.insn.mnemonic == ZYDIS_MNEMONIC_FADDP ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FMULP ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FSUBP ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FDIVP ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FSUBRP ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FDIVRP);
            bool is_i = (d.insn.mnemonic == ZYDIS_MNEMONIC_FIADD ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FISUB ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FIMUL ||
                         d.insn.mnemonic == ZYDIS_MNEMONIC_FIDIV);
            long double a = fpu_st(cpu, 0), b = 0;
            Taint ta = fpu_st_taint(cpu, 0), tb;
            int dsti = 0;
            if (n == 0) {
                // FADD ST(0),ST(1) implicit form? Actually no-operand FADDP etc.
                b = fpu_st(cpu, 1);
                tb = fpu_st_taint(cpu, 1);
                dsti = 1;
            } else if (d.ops[n - 1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                Taint mt;
                if (is_i) {
                    unsigned bytes = d.ops[n - 1].size / 8;
                    uint64_t addr =
                        resolve_mem(cpu, d.ops[n - 1], cpu->rip + d.insn.length);
                    if (bytes == 2)
                        b = (int16_t)mem_load16(cpu, addr);
                    else if (bytes == 4)
                        b = (int32_t)mem_load32(cpu, addr);
                    else
                        guest_error(cpu, "bad FILD size");
                    mem_get_taint(addr, bytes, &mt);
                } else {
                    b = x87_mem_load(cpu, d, n - 1, &mt);
                }
                tb = mt;
                dsti = 0;
            } else {
                // st, st(i) form: dst is op0.
                dsti = x87_st_index(cpu, d, 0);
                int srci = (n > 1) ? x87_st_index(cpu, d, 1) : 0;
                b = fpu_st(cpu, srci);
                tb = fpu_st_taint(cpu, srci);
                a = fpu_st(cpu, dsti);
                ta = fpu_st_taint(cpu, dsti);
            }
            long double r = 0;
            switch (d.insn.mnemonic) {
            case ZYDIS_MNEMONIC_FADD:
            case ZYDIS_MNEMONIC_FADDP:
            case ZYDIS_MNEMONIC_FIADD: r = a + b; break;
            case ZYDIS_MNEMONIC_FMUL:
            case ZYDIS_MNEMONIC_FMULP:
            case ZYDIS_MNEMONIC_FIMUL: r = a * b; break;
            case ZYDIS_MNEMONIC_FSUB:
            case ZYDIS_MNEMONIC_FSUBP:
            case ZYDIS_MNEMONIC_FISUB: r = a - b; break;
            case ZYDIS_MNEMONIC_FDIV:
            case ZYDIS_MNEMONIC_FDIVP:
            case ZYDIS_MNEMONIC_FIDIV: r = a / b; break;
            case ZYDIS_MNEMONIC_FSUBR:
            case ZYDIS_MNEMONIC_FSUBRP: r = b - a; break;
            default: r = b / a; break;
            }
            // Result taint: OR of the ST(0)/ST(i)/memory input taints.
            Taint rt = ta | tb;
            if (is_p) {
                fpu_st(cpu, dsti) = r;
                fpu_st_taint(cpu, dsti) = rt;
                fpu_pop(cpu);
            } else {
                fpu_st(cpu, dsti) = r;
                fpu_st_taint(cpu, dsti) = rt;
            }
            break;
        }
        case ZYDIS_MNEMONIC_FCOM:
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FUCOM:
        case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FICOMP: {
            long double a = fpu_st(cpu, 0), b = 0;
            if (n == 0) {
                b = fpu_st(cpu, 1);
            } else if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_FICOMP) {
                    unsigned bytes = d.ops[0].size / 8;
                    uint64_t addr =
                        resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
                    if (bytes == 2)
                        b = (int16_t)mem_load16(cpu, addr);
                    else
                        b = (int32_t)mem_load32(cpu, addr);
                } else {
                    b = x87_mem_load(cpu, d, 0);
                }
            } else {
                b = fpu_st(cpu, x87_st_index(cpu, d, 0));
            }
            x87_compare(cpu, a, b, false);
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_FCOMP ||
                d.insn.mnemonic == ZYDIS_MNEMONIC_FUCOMP ||
                d.insn.mnemonic == ZYDIS_MNEMONIC_FICOMP)
                fpu_pop(cpu);
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_FUCOMPP ||
                     d.insn.mnemonic == ZYDIS_MNEMONIC_FCOMPP) {
                fpu_pop(cpu);
                fpu_pop(cpu);
            }
            break;
        }
        case ZYDIS_MNEMONIC_FCOMI:
        case ZYDIS_MNEMONIC_FUCOMI:
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVNU: {
            long double a = fpu_st(cpu, 0);
            int bi = x87_st_index(cpu, d, n - 1);
            long double b = fpu_st(cpu, bi);
            Taint ta = fpu_st_taint(cpu, 0), tb = fpu_st_taint(cpu, bi);
            bool cmp = (d.insn.mnemonic == ZYDIS_MNEMONIC_FCOMI ||
                        d.insn.mnemonic == ZYDIS_MNEMONIC_FUCOMI ||
                        d.insn.mnemonic == ZYDIS_MNEMONIC_FCOMIP ||
                        d.insn.mnemonic == ZYDIS_MNEMONIC_FUCOMIP);
            if (cmp) {
                x87_compare(cpu, a, b, true);
                // EFLAGS-writing x87 compares: the condition flags derive from
                // the compared ST values, so their taint becomes the flags taint
                // (a later Jcc on those flags is the branch-side leak).
                cpu->flags_taint = ta | tb;
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_FCOMIP ||
                    d.insn.mnemonic == ZYDIS_MNEMONIC_FUCOMIP)
                    fpu_pop(cpu);
            } else {
                // FCMOVcc: condition on integer flags like CMOVcc.
                ZydisMnemonic eq = ZYDIS_MNEMONIC_INVALID;
                switch (d.insn.mnemonic) {
                case ZYDIS_MNEMONIC_FCMOVB: eq = ZYDIS_MNEMONIC_CMOVB; break;
                case ZYDIS_MNEMONIC_FCMOVE: eq = ZYDIS_MNEMONIC_CMOVZ; break;
                case ZYDIS_MNEMONIC_FCMOVBE: eq = ZYDIS_MNEMONIC_CMOVBE; break;
                case ZYDIS_MNEMONIC_FCMOVU: eq = ZYDIS_MNEMONIC_CMOVP; break;
                case ZYDIS_MNEMONIC_FCMOVNB: eq = ZYDIS_MNEMONIC_CMOVNB; break;
                case ZYDIS_MNEMONIC_FCMOVNE: eq = ZYDIS_MNEMONIC_CMOVNZ; break;
                case ZYDIS_MNEMONIC_FCMOVNBE: eq = ZYDIS_MNEMONIC_CMOVNBE; break;
                default: eq = ZYDIS_MNEMONIC_CMOVNP; break;
                }
                if (eval_cond(cpu, eq)) {
                    fpu_st(cpu, 0) = b;
                    fpu_st_taint(cpu, 0) = ta | tb;
                }
            }
            break;
        }
        case ZYDIS_MNEMONIC_FNSTSW: {
            if (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                cpu->gpr[ZG_RAX].val =
                    (cpu->gpr[ZG_RAX].val & ~0xffffULL) | cpu->fsw;
            } else {
                uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
                mem_store16(cpu, addr, cpu->fsw);
            }
            break;
        }
        case ZYDIS_MNEMONIC_FLDCW: {
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            cpu->fcw = mem_load16(cpu, addr);
            break;
        }
        case ZYDIS_MNEMONIC_FNSTCW: {
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            mem_store16(cpu, addr, cpu->fcw);
            break;
        }
        case ZYDIS_MNEMONIC_FLDENV: {
            // 28-byte m28byte environment (32-bit protected-mode layout):
            // FCW[0:2], FSW[4:6], FTW[8:10], FIP[12:16], FCS[16:20],
            // FDP[20:24], FDS[24:28]. We model FCW/FSW/TOP; addresses ignored.
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            uint8_t env[28];
            mem_load_bytes(cpu, addr, env, 28);
            uint16_t fcw = 0, fsw = 0;
            memcpy(&fcw, env + 0, 2);
            memcpy(&fsw, env + 4, 2);
            cpu->fcw = fcw;
            cpu->fsw = (uint16_t)((fsw & ~(7u << 11)) | (cpu->fsw & (7u << 11)));
            cpu->fpu_top = (fsw >> 11) & 7;
            break;
        }
        case ZYDIS_MNEMONIC_FNSTENV: {
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            uint8_t env[28];
            memset(env, 0, sizeof(env));
            uint16_t fsw = (uint16_t)((cpu->fsw & ~(7u << 11)) |
                                      ((cpu->fpu_top & 7) << 11));
            uint16_t ftw = 0;
            for (int i = 0; i < 8; i++) {
                // Tag word: assume all regs valid (tag 0) — minimal model.
                (void)i;
            }
            ftw = 0x0000;
            memcpy(env + 0, &cpu->fcw, 2);
            memcpy(env + 4, &fsw, 2);
            memcpy(env + 8, &ftw, 2);
            mem_store_bytes(cpu, addr, env, 28);
            break;
        }
        case ZYDIS_MNEMONIC_FCHS: fpu_st(cpu, 0) = -fpu_st(cpu, 0); break;
        case ZYDIS_MNEMONIC_FABS: fpu_st(cpu, 0) = __builtin_fabsl(fpu_st(cpu, 0)); break;
        case ZYDIS_MNEMONIC_FXCH:
            if (n == 0) {
                long double t = fpu_st(cpu, 0);
                fpu_st(cpu, 0) = fpu_st(cpu, 1);
                fpu_st(cpu, 1) = t;
                Taint tt = fpu_st_taint(cpu, 0);
                fpu_st_taint(cpu, 0) = fpu_st_taint(cpu, 1);
                fpu_st_taint(cpu, 1) = tt;
            } else {
                int i = x87_st_index(cpu, d, n - 1);
                long double t = fpu_st(cpu, 0);
                fpu_st(cpu, 0) = fpu_st(cpu, i);
                fpu_st(cpu, i) = t;
                Taint tt = fpu_st_taint(cpu, 0);
                fpu_st_taint(cpu, 0) = fpu_st_taint(cpu, i);
                fpu_st_taint(cpu, i) = tt;
            }
            break;
        case ZYDIS_MNEMONIC_FRNDINT:
            fpu_st(cpu, 0) = __builtin_roundl(fpu_st(cpu, 0));
            break;
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1: {
            long double a = fpu_st(cpu, 0), b = fpu_st(cpu, 1);
            fpu_st(cpu, 0) = __builtin_fmodl(a, b);
            // The result derives from both ST(0) and ST(1) (exponent reduction).
            fpu_st_taint(cpu, 0) |= fpu_st_taint(cpu, 1);
            break;
        }
        case ZYDIS_MNEMONIC_FSCALE:
            fpu_st(cpu, 0) = fpu_st(cpu, 0) * __builtin_powil(2.0L, __builtin_truncl(fpu_st(cpu, 1)));
            fpu_st_taint(cpu, 0) |= fpu_st_taint(cpu, 1);
            break;
        case ZYDIS_MNEMONIC_FSQRT: fpu_st(cpu, 0) = __builtin_sqrtl(fpu_st(cpu, 0)); break;
        case ZYDIS_MNEMONIC_FSIN: fpu_st(cpu, 0) = __builtin_sinl(fpu_st(cpu, 0)); break;
        case ZYDIS_MNEMONIC_FCOS: fpu_st(cpu, 0) = __builtin_cosl(fpu_st(cpu, 0)); break;
        case ZYDIS_MNEMONIC_F2XM1:
            fpu_st(cpu, 0) = __builtin_powil(2.0L, fpu_st(cpu, 0)) - 1.0L;
            break;
        case ZYDIS_MNEMONIC_FYL2X: {
            long double r = __builtin_log2l(fpu_st(cpu, 0)) * fpu_st(cpu, 1);
            // The result derives from ST(0) and ST(1); it replaces the popped ST(0).
            Taint rt = fpu_st_taint(cpu, 0) | fpu_st_taint(cpu, 1);
            fpu_pop(cpu);
            fpu_st(cpu, 0) = r;
            fpu_st_taint(cpu, 0) = rt;
            break;
        }
        case ZYDIS_MNEMONIC_FPATAN: {
            long double r = __builtin_atan2l(fpu_st(cpu, 1), fpu_st(cpu, 0));
            Taint rt = fpu_st_taint(cpu, 0) | fpu_st_taint(cpu, 1);
            fpu_pop(cpu);
            fpu_st(cpu, 0) = r;
            fpu_st_taint(cpu, 0) = rt;
            break;
        }
        case ZYDIS_MNEMONIC_FPTAN: {
            long double v = __builtin_tanl(fpu_st(cpu, 0));
            fpu_st(cpu, 0) = v;
            fpu_push(cpu, 1.0L); // the pushed 1.0 is a constant (clean)
            break;
        }
        case ZYDIS_MNEMONIC_FSINCOS: {
            long double v = fpu_st(cpu, 0);
            fpu_st(cpu, 0) = __builtin_sinl(v);
            // cos(v) derives from ST(0)'s value: propagate its taint.
            fpu_push(cpu, __builtin_cosl(v), fpu_st_taint(cpu, 0));
            break;
        }
        case ZYDIS_MNEMONIC_FTST:
            x87_compare(cpu, fpu_st(cpu, 0), 0.0L, false);
            break;
        case ZYDIS_MNEMONIC_FXAM:
            // Examine: set C3/C2/C0 from class. Simplify: normal nonzero.
            cpu->fsw = (cpu->fsw & ~0x4700) | 0x0400; // C2: normal
            if (fpu_st(cpu, 0) == 0.0L)
                cpu->fsw = (cpu->fsw & ~0x4700) | 0x4000; // C3: zero
            break;
        case ZYDIS_MNEMONIC_FFREE:
        case ZYDIS_MNEMONIC_FNOP:
            break;
        case ZYDIS_MNEMONIC_FINCSTP:
            cpu->fpu_top = (cpu->fpu_top + 1) & 7;
            break;
        case ZYDIS_MNEMONIC_FDECSTP:
            cpu->fpu_top = (cpu->fpu_top - 1) & 7;
            break;
        case ZYDIS_MNEMONIC_FNINIT:
            cpu->fpu_top = 0;
            cpu->fcw = 0x037f;
            cpu->fsw = 0;
            // FPU reset: all stack registers become empty (drop any taint).
            for (int i = 0; i < 8; i++)
                cpu->st_taint[i].clear();
            break;
        case ZYDIS_MNEMONIC_FNCLEX:
            cpu->fsw &= ~0x7f;
            break;
        case ZYDIS_MNEMONIC_FBLD: {
            // BCD load m80 -> st0. Rare; implement basic.
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            uint8_t bcd[10];
            mem_load_bytes(cpu, addr, bcd, 10);
            bool neg = bcd[9] & 0x80;
            long double v = 0;
            for (int i = 8; i >= 0; i--) {
                v = v * 100.0L + (bcd[i] & 0xf) + ((bcd[i] >> 4) & 0xf) * 10.0L;
            }
            int top2 = (bcd[9] & 0x7f);
            v += (long double)(top2 & 0xf) * 1e18L + (long double)((top2 >> 4) & 0x7) * 1e19L;
            Taint t;
            mem_get_taint(addr, 10, &t);
            fpu_push(cpu, neg ? -v : v, t);
            break;
        }
        case ZYDIS_MNEMONIC_FBSTP: {
            Taint t0 = fpu_st_taint(cpu, 0); // capture before the pop clears it
            long double v = fpu_pop(cpu);
            bool neg = v < 0;
            if (neg)
                v = -v;
            uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
            uint8_t bcd[10] = {0};
            for (int i = 0; i < 9; i++) {
                unsigned d0 = (unsigned)__builtin_fmodl(v, 10.0L);
                v = __builtin_floorl(v / 10.0L);
                unsigned d1 = (unsigned)__builtin_fmodl(v, 10.0L);
                v = __builtin_floorl(v / 10.0L);
                bcd[i] = d0 | (d1 << 4);
            }
            unsigned hi = (unsigned)__builtin_fmodl(v, 100.0L);
            bcd[9] = (hi / 10) << 4 | (hi % 10);
            if (neg)
                bcd[9] |= 0x80;
            mem_store_bytes(cpu, addr, bcd, 10);
            // Poisoning: the converted ST(0) value keeps ST(0)'s taint.
            note_store_op(cpu, addr, 10, t0);
            break;
        }
        default:
            unimplemented(cpu, d, "x87");
        }
        cpu->rip = next_rip(cpu, d);
    }

// === misc integer/SIMD odds and ends ========================================

    static void exec_shld_shrd(CPU* cpu, const Dec& d, bool is_shld) {
        int n = explicit_ops(d);
        Val dst = op_load(cpu, d, 0);
        Val src = op_load(cpu, d, 1);
        Val cnt = op_load(cpu, d, 2);
        int w = common_int_width(d);
        unsigned bits = w * 8;
        uint64_t c = cnt.v & (bits == 64 ? 63 : 31);
        Val out;
        uint64_t m = mask_for(w);
        if (c == 0) {
            // Count 0: the flags are not affected and memory is not written,
            // but hardware DOES write the destination REGISTER with the
            // unshifted value -- observed on the native oracle: a 32-bit
            // SHLD with CL=64 (masked count 0) still zero-extends the upper
            // half of the destination register (rbx 0x...ffffffff ->
            // 0x00000000ffffffff), and a 64-bit/16-bit write merges as usual.
            if (d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                out.v = dst.v & m;
                out.taint = dst.taint;
                op_store(cpu, d, 0, out);
            }
            cpu->rip = next_rip(cpu, d);
            return;
        }
        uint64_t r;
        if (c <= bits) {
            if (is_shld) {
                r = ((dst.v << c) | (src.v >> (bits - c))) & m;
                cpu->set_flag(FLAG_CF, (dst.v >> (bits - c)) & 1);
            } else {
                r = ((dst.v >> c) | (src.v << (bits - c))) & m;
                cpu->set_flag(FLAG_CF, (dst.v >> (c - 1)) & 1);
            }
            if (c == 1)
                cpu->set_flag(FLAG_OF, (((r >> (bits - 1)) & 1) != (((dst.v & m) >> (bits - 1)) & 1)));
        } else {
            // Count > operand size (only possible for 16-bit operands, where
            // the masked count can reach 31 > 16): the SDM marks the result
            // and every flag undefined ("(* Bad parameters *)": "DEST is
            // undefined; CF, OF, SF, ZF, AF, PF are undefined"), and real
            // silicon is genuinely vendor-divergent there. This model is the
            // INTEL rule (probe-verified on ~1500 (dst, src, CL) combos on an
            // i9-14900HX; the same rule QEMU's translate.c implements with
            // its "A:B:A" comment): the swapped-pair shift -- the same
            // SHLD/SHRD formula with SRC in the destination role and an
            // effective count of c - bits -- with CF taken from the swapped
            // source. AMD Zen 5 instead computes ROL16/ROR16(src, c - bits)
            // with CF=0 and ZF/SF/PF from that result (probed deterministically
            // over counts 0..64 x multiple (dst,src) shapes on a Ryzen AI
            // MAX+ 395). Since no single rule matches both vendors, the
            // x86sem comparator tolerates the dest GPR and all six flags in
            // this regime (compare-traces.py shift_profile/undef_dest_slot);
            // do NOT switch this code to either vendor's rule, or the suite
            // fails on the other vendor's hardware. OF is NOT reliably
            // defined by the silicon in this regime on either vendor, so it
            // is left untouched, as the SDM permits.
            unsigned eff = (unsigned)(c - bits); // 1..15
            if (is_shld) {
                r = ((src.v << eff) | (dst.v >> (bits - eff))) & m;
                cpu->set_flag(FLAG_CF, (src.v >> (bits - eff)) & 1);
            } else {
                r = ((src.v >> eff) | (dst.v << (bits - eff))) & m;
                cpu->set_flag(FLAG_CF, (src.v >> (eff - 1)) & 1);
            }
        }
        cpu->set_flag(FLAG_ZF, r == 0);
        cpu->set_flag(FLAG_SF, (r >> (bits - 1)) & 1);
        cpu->set_flag(FLAG_PF, parity8((uint8_t)r));
        out.v = r;
        out.taint = dst.taint | src.taint | cnt.taint;
        op_store(cpu, d, 0, out);
        (void)n;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cmpxchg8b(CPU* cpu, const Dec& d) {
        uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
        uint64_t rax = cpu->gpr[ZG_RAX].val & 0xffffffffULL;
        uint64_t rdx = cpu->gpr[ZG_RDX].val & 0xffffffffULL;
        uint64_t expect = rax | (rdx << 32);
        uint64_t cur = mem_load64(cpu, addr);
        if (cur == expect) {
            uint64_t nv = (cpu->gpr[ZG_RBX].val & 0xffffffffULL) |
                ((cpu->gpr[ZG_RCX].val & 0xffffffffULL) << 32);
            mem_store64(cpu, addr, nv);
            cpu->set_flag(FLAG_ZF, true);
        } else {
            cpu->gpr[ZG_RAX].val = (uint32_t)cur;
            cpu->gpr[ZG_RDX].val = (uint32_t)(cur >> 32);
            cpu->set_flag(FLAG_ZF, false);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cmpxchg16b(CPU* cpu, const Dec& d) {
        uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
        if (addr & 15)
            guest_error(cpu, "guest SIGSEGV (unaligned cmpxchg16b)", addr);
        uint8_t cur[16], want[16], nw[16];
        mem_load_bytes(cpu, addr, cur, 16);
        memcpy(want, &cpu->gpr[ZG_RAX].val, 8);
        memcpy(want + 8, &cpu->gpr[ZG_RDX].val, 8);
        if (memcmp(cur, want, 16) == 0) {
            memcpy(nw, &cpu->gpr[ZG_RBX].val, 8);
            memcpy(nw + 8, &cpu->gpr[ZG_RCX].val, 8);
            mem_store_bytes(cpu, addr, nw, 16);
            cpu->set_flag(FLAG_ZF, true);
        } else {
            memcpy(&cpu->gpr[ZG_RAX].val, cur, 8);
            memcpy(&cpu->gpr[ZG_RDX].val, cur + 8, 8);
            cpu->set_flag(FLAG_ZF, false);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movnti(CPU* cpu, const Dec& d) {
        Val s = op_load(cpu, d, 1);
        op_store(cpu, d, 0, s);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_bmi_simple(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        Val s0 = op_load(cpu, d, n == 3 ? 1 : 0);
        Val s1 = op_load(cpu, d, n == 3 ? 2 : (n == 2 ? 1 : 0));
        int w = common_int_width(d);
        uint64_t m = mask_for(w);
        Val out;
        out.taint = s0.taint | s1.taint;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_ANDN:
            out.v = (~(s0.v & m) & s1.v) & m;
            flags_logic(cpu, w, out.v);
            cpu->flags_taint = out.taint;
            break;
        case ZYDIS_MNEMONIC_BLSI:
            out.v = ((-(int64_t)(s1.v & m))) & (s1.v & m) & m;
            cpu->set_flag(FLAG_CF, (s1.v & m) != 0);
            cpu->set_flag(FLAG_ZF, out.v == 0);
            cpu->set_flag(FLAG_SF, (out.v >> (w * 8 - 1)) & 1);
            cpu->set_flag(FLAG_OF, false);
            cpu->flags_taint = out.taint;
            break;
        case ZYDIS_MNEMONIC_BLSMSK: {
            uint64_t t = s1.v & m;
            out.v = ((t - 1) ^ t) & m;
            cpu->set_flag(FLAG_CF, t == 0);
            cpu->set_flag(FLAG_ZF, false);
            cpu->set_flag(FLAG_SF, false);
            cpu->set_flag(FLAG_OF, false);
            cpu->flags_taint = out.taint;
            break;
        }
        case ZYDIS_MNEMONIC_BLSR: {
            uint64_t t = s1.v & m;
            out.v = (t & (t - 1)) & m;
            cpu->set_flag(FLAG_CF, t == 0);
            cpu->set_flag(FLAG_ZF, out.v == 0);
            cpu->set_flag(FLAG_SF, (out.v >> (w * 8 - 1)) & 1);
            cpu->set_flag(FLAG_OF, false);
            cpu->flags_taint = out.taint;
            break;
        }
        case ZYDIS_MNEMONIC_BZHI: {
            Val idx = op_load(cpu, d, 2);
            // Intel uses only SRC2[7:0] as the BZHI index.
            unsigned k = (unsigned)(idx.v & 0xff);
            unsigned bits = w * 8;
            // k < bits <= 64 here, so (1ULL << k) is well-defined for every k,
            // including k == 0: the mask must be 0 (every bit of the source lies
            // "above the index" and gets zeroed). The previous 64-bit form,
            // ~0ULL >> (64 - k), shifted by 64 when k == 0 -- undefined behavior
            // that x86 executes as a shift by 0, leaving the mask all-ones and
            // turning BZHI into a no-op. glibc's __memset_avx512_unaligned_erms
            // runs BZHI with index 0 for every length that is a multiple of 64,
            // so the bogus all-ones mask made the following vmovdqu8 store a full
            // 64 bytes past the end of the memset region.
            out.taint |= idx.taint;
            if (k < bits) {
                out.v = (s0.v & m) & ((1ULL << k) - 1);
                cpu->set_flag(FLAG_CF, false);
            } else {
                out.v = s0.v & m;
                cpu->set_flag(FLAG_CF, true);
            }
            cpu->set_flag(FLAG_ZF, out.v == 0);
            cpu->set_flag(FLAG_SF, (out.v >> (bits - 1)) & 1);
            cpu->set_flag(FLAG_OF, false);
            cpu->flags_taint = out.taint;
            break;
        }
        case ZYDIS_MNEMONIC_SHLX:
        case ZYDIS_MNEMONIC_SHRX:
        case ZYDIS_MNEMONIC_SARX: {
            Val cnt = op_load(cpu, d, 2);
            unsigned c = (unsigned)cnt.v & (w == 8 ? 63 : 31);
            uint64_t t = s0.v & m;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_SHLX)
                out.v = (t << c) & m;
            else if (d.insn.mnemonic == ZYDIS_MNEMONIC_SHRX)
                out.v = (t >> c) & m;
            else {
                if (w == 8)
                    out.v = (uint64_t)((int64_t)t >> c);
                else if (w == 4)
                    out.v = (uint32_t)((int32_t)t >> c);
                else
                    out.v = t >> c;
            }
            out.taint |= cnt.taint;
            break;
        }
        case ZYDIS_MNEMONIC_RORX: {
            Val cnt = op_load(cpu, d, 2);
            unsigned bits = w * 8;
            unsigned c = (unsigned)cnt.v & (bits - 1);
            uint64_t t = s0.v & m;
            out.v = ((t >> c) | (t << (bits - c))) & m;
            out.taint |= cnt.taint;
            break;
        }
        case ZYDIS_MNEMONIC_MULX: {
            // MULX r32a, r32b, r/m: r32a=high, r32b=low (implicit RDX).
            Val src = op_load(cpu, d, 2);
            Taint mul_taint = cpu->gpr[ZG_RDX].taint | src.taint;
            if (w == 4) {
                uint64_t r = (uint64_t)(uint32_t)(cpu->gpr[ZG_RDX].val & 0xffffffffULL) *
                    (uint32_t)(src.v & 0xffffffffULL);
                Val hi, lo;
                hi.v = (uint32_t)(r >> 32);
                lo.v = (uint32_t)r;
                hi.taint = mul_taint;
                lo.taint = mul_taint;
                op_store(cpu, d, 0, hi);
                op_store(cpu, d, 1, lo);
            } else {
                __uint128_t r = (__uint128_t)cpu->gpr[ZG_RDX].val * src.v;
                Val hi, lo;
                hi.v = (uint64_t)(r >> 64);
                lo.v = (uint64_t)r;
                hi.taint = mul_taint;
                lo.taint = mul_taint;
                op_store(cpu, d, 0, hi);
                op_store(cpu, d, 1, lo);
            }
            cpu->rip = next_rip(cpu, d);
            return;
        }
        case ZYDIS_MNEMONIC_PEXT:
        case ZYDIS_MNEMONIC_PDEP: {
            Val mask = op_load(cpu, d, 2);
            uint64_t t = s0.v & m, mk = mask.v & m, r = 0;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_PEXT) {
                unsigned k = 0;
                for (unsigned i = 0; i < (unsigned)w * 8; i++) {
                    if ((mk >> i) & 1) {
                        if ((t >> i) & 1)
                            r |= (1ULL << k);
                        k++;
                    }
                }
            } else {
                unsigned k = 0;
                for (unsigned i = 0; i < (unsigned)w * 8; i++) {
                    if ((mk >> i) & 1) {
                        if ((t >> k) & 1)
                            r |= (1ULL << i);
                        k++;
                    }
                }
            }
            out.v = r & m;
            break;
        }
        case ZYDIS_MNEMONIC_ADCX:
        case ZYDIS_MNEMONIC_ADOX: {
            bool cf_in = (d.insn.mnemonic == ZYDIS_MNEMONIC_ADCX) ? cpu->cf() : cpu->of();
            uint64_t t = (s0.v & m) + (s1.v & m) + (cf_in ? 1 : 0);
            out.v = t & m;
            bool cout = (t >> (w * 8)) & (w == 8 ? 1 : 1);
            // carry out computation for sub-64 widths:
            __uint128_t full = (__uint128_t)(s0.v & m) + (s1.v & m) + (cf_in ? 1 : 0);
            cout = (bool)((full >> (w * 8)) & 1);
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_ADCX)
                cpu->set_flag(FLAG_CF, cout);
            else
                cpu->set_flag(FLAG_OF, cout);
            out.taint |= cpu->flags_taint;
            cpu->flags_taint |= out.taint;
            break;
        }
        default:
            guest_error(cpu, "bad BMI op");
        }
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pinsr(CPU* cpu, const Dec& d, bool insert) {
        int n = explicit_ops(d);
        unsigned lane = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_PINSRB:
        case ZYDIS_MNEMONIC_VPINSRB:
        case ZYDIS_MNEMONIC_PEXTRB:
        case ZYDIS_MNEMONIC_VPEXTRB: lane = 1; break;
        case ZYDIS_MNEMONIC_PINSRW:
        case ZYDIS_MNEMONIC_VPINSRW:
        case ZYDIS_MNEMONIC_PEXTRW:
        case ZYDIS_MNEMONIC_VPEXTRW:
            lane = 2;
            break;
        case ZYDIS_MNEMONIC_PINSRD:
        case ZYDIS_MNEMONIC_VPINSRD:
        case ZYDIS_MNEMONIC_PEXTRD:
        case ZYDIS_MNEMONIC_VPEXTRD: lane = 4; break;
        case ZYDIS_MNEMONIC_PINSRQ:
        case ZYDIS_MNEMONIC_VPINSRQ:
        case ZYDIS_MNEMONIC_PEXTRQ:
        case ZYDIS_MNEMONIC_VPEXTRQ: lane = 8; break;
        default: guest_error(cpu, "bad pinsr op");
        }
        unsigned count = (d.insn.mnemonic == ZYDIS_MNEMONIC_PINSRW ||
                          d.insn.mnemonic == ZYDIS_MNEMONIC_VPINSRW ||
                          d.insn.mnemonic == ZYDIS_MNEMONIC_PEXTRW ||
                          d.insn.mnemonic == ZYDIS_MNEMONIC_VPEXTRW)
            ? 8
            : 16 / lane;
        Val sel = op_load(cpu, d, n - 1);
        unsigned k = (unsigned)sel.v % count;
        int dsti = -1, dstw = 0;
        if (insert) {
            reg_to_vec(d.ops[0].reg.value, dsti, dstw);
            if ((is_vex(d) || is_evex(d)) && n >= 4) {
                // VPINSR{B,W,D,Q} xmm1, xmm2, r32/m*, imm8: the unchanged lanes
                // come from op1 (not the old dst) and the inserted value is op2.
                // The VEX and EVEX forms are 128-bit only and apply the
                // VEX/EVEX zeroing rule: the dest's upper YMM (bytes 16..) is
                // ZEROED -- the old code left stale lanes there
                // (hardware-verified via the ymm0-scratch check in
                // tests/insn_forms.c).
                VecVal base;
                vec_load_bytes(cpu, d, 1, base, 16);
                Val s = op_load(cpu, d, 2);
                memcpy(cpu->xmm[dsti].bytes, base, 16);
                cpu->xmm[dsti].taint = base.taint | s.taint;
                memcpy(cpu->xmm[dsti].bytes + k * lane, &s.v, lane);
                memset(cpu->xmm[dsti].bytes + 16, 0, MAX_VEC_BYTES - 16);
            } else {
                Val s = op_load(cpu, d, 1);
                memcpy(cpu->xmm[dsti].bytes + k * lane, &s.v, lane);
            }
        } else {
            Val out;
            if (d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int vi = -1, vw = 0;
                if (!reg_to_vec(d.ops[1].reg.value, vi, vw))
                    guest_error(cpu, "bad pextr form");
                uint64_t v = 0;
                memcpy(&v, cpu->xmm[vi].bytes + k * lane, lane);
                out.v = v;
                // The vector sidecar is whole-register (no per-lane
                // granularity), so an extracted lane conservatively carries
                // the whole vector's taint.  The old code left out.taint
                // clean here, laundering vector poison into a GPR (djb's
                // supercop workload extracts cannot-index-poisoned key
                // material with pextrd and uses it as an index).
                out.taint = cpu->xmm[vi].taint;
                // op_store handles BOTH destinations: a GPR (the historical
                // form) and MEMORY -- PEXTR{B,W,D,Q} m8/m16/m32/m64, xmm, imm8
                // (gcc emits the memory form constantly; the old code errored
                // "bad pextr form" on it).  The memory path stores the lane
                // and folds the value's taint into the destination bytes via
                // note_store_op, so a poisoned extraction poisons the slot.
            } else {
                guest_error(cpu, "bad pextr form");
            }
            op_store(cpu, d, 0, out);
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pmovsx(CPU* cpu, const Dec& d, unsigned s_lane, unsigned d_lane, bool is_signed) {
        VecVal a, o;
        unsigned w = d.ops[1].size / 8; // source mem/xmm width (8 or 16)
        vec_load_bytes(cpu, d, 1, a, w);
        unsigned elems = w / s_lane;
        for (unsigned i = 0; i < elems; i++) {
            uint64_t v = 0;
            memcpy(&v, a + i * s_lane, s_lane);
            int64_t sv = 0;
            if (is_signed) {
                if (s_lane == 1)
                    sv = (int8_t)v;
                else if (s_lane == 2)
                    sv = (int16_t)v;
                else
                    sv = (int32_t)v;
            } else {
                sv = (int64_t)v;
            }
            memcpy(o + i * d_lane, &sv, d_lane);
        }
        unsigned ow = elems * d_lane;
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, ow, is_vex(d), ow);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pack(CPU* cpu, const Dec& d, bool is_ss, unsigned lane) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        unsigned half = (lane == 2) ? 1 : (lane == 4 ? 2 : 4);
        // SDM (e.g. VPACKUSWB ymm1, ymm2, ymm3/m256): each 128-bit lane packs
        // ITS OWN src1-lane and src2-lane halves -- the
        // concat(SRC1, SRC2)-then-pack restarts at EVERY 128-bit lane
        // boundary; there is no whole-register packing form on any x86
        // hardware (hardware-verified on Zen 5: the old whole-register loop
        // silently mispacked every VEX.256 vpack* -- djb's supercop
        // crypto_encode/653x3 family, both ref and avx).  For 128-bit
        // operands the whole register is one lane, so this loop is
        // bit-identical to the old behavior there, and a 512-bit (EVEX) form
        // would get its four lanes automatically.
        unsigned per_lane = 16 / lane; // elements per source per 128-bit lane
        unsigned oi = 0;
        for (unsigned lbase = 0; lbase < w; lbase += 16) {
            for (unsigned pass = 0; pass < 2; pass++) {
                const uint8_t* s = pass ? b : a;
                for (unsigned i = 0; i < per_lane; i++) {
                    unsigned off = lbase + i * lane;
                    int64_t v = 0;
                    if (lane == 2)
                        v = (int16_t)(s[off] | (s[off + 1] << 8));
                    else if (lane == 4) {
                        int32_t t;
                        memcpy(&t, s + off, 4);
                        v = t;
                    } else {
                        int64_t t;
                        memcpy(&t, s + off, 8);
                        v = t;
                    }
                    if (is_ss) {
                        // signed saturation to half width
                        int64_t lo = -(1LL << (half * 8 - 1)),
                               hi = (1LL << (half * 8 - 1)) - 1;
                        if (v < lo)
                            v = lo;
                        if (v > hi)
                            v = hi;
                    } else {
                        // unsigned saturation
                        uint64_t uhi = (half == 8) ? ~0ULL : ((1ULL << (half * 8)) - 1);
                        if (v < 0)
                            v = 0;
                        if ((uint64_t)v > uhi)
                            v = uhi;
                    }
                    memcpy(o + oi, &v, half);
                    oi += half;
                }
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_padds(CPU* cpu, const Dec& d, unsigned lane, bool is_signed, bool add) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += lane) {
            int64_t av = 0, bv = 0;
            memcpy(&av, a + i, lane);
            memcpy(&bv, b + i, lane);
            int64_t r;
            if (is_signed) {
                if (lane == 1) {
                    int t = (int8_t)av + (add ? (int8_t)bv : -(int8_t)bv);
                    r = t < -128 ? -128 : t > 127 ? 127 : t;
                } else {
                    int t = (int16_t)av + (add ? (int16_t)bv : -(int16_t)bv);
                    r = t < -32768 ? -32768 : t > 32767 ? 32767 : t;
                }
            } else {
                if (lane == 1) {
                    int t = (uint8_t)av + (add ? (uint8_t)bv : -(uint8_t)bv);
                    r = t < 0 ? 0 : t > 255 ? 255 : t;
                } else {
                    int t = (uint16_t)av + (add ? (uint16_t)bv : -(uint16_t)bv);
                    r = t < 0 ? 0 : t > 65535 ? 65535 : t;
                }
            }
            memcpy(o + i, &r, lane);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_palignr(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        unsigned cnt = (unsigned)op_load(cpu, d, n - 1).v;
        // Operands: dst, dst, src — concat = src:b || dst:a, shift right by cnt.
        for (unsigned L = 0; L < w; L += 16) {
            for (unsigned i = 0; i < 16; i++) {
                unsigned k = i + cnt;
                if (k < 16)
                    o[L + i] = b[L + k];
                else if (k < 32)
                    o[L + i] = a[L + k - 16];
                else
                    o[L + i] = 0;
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cvtdq2ps(CPU* cpu, const Dec& d, int kind) {
        // kind 0: DQ2PS, 1: TTPS2DQ, 2: TPS2DQ
        VecVal a, o;
        unsigned w = vec_width(d);
        vec_load_bytes(cpu, d, explicit_ops(d) - 1, a, w);
        for (unsigned i = 0; i < w; i += 4) {
            if (kind == 0) {
                int32_t t;
                memcpy(&t, a + i, 4);
                float f = (float)t;
                memcpy(o + i, &f, 4);
            } else {
                float f;
                memcpy(&f, a + i, 4);
                int32_t t;
                if (kind == 1)
                    t = (f != f || f > 2.1474836e9f || f < -2.1474836e9f) ? (int32_t)0x80000000
                        : (int32_t)f;
                else
                    t = (f != f) ? (int32_t)0x80000000 : (int32_t)__builtin_roundf(f);
                memcpy(o + i, &t, 4);
            }
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_cvtpd(CPU* cpu, const Dec& d, bool to_ps) {
        VecVal a, o;
        unsigned w = vec_width(d);
        if (to_ps) {
            // CVTPD2PS: w(src)=2*dwords... src width = 2x dst dwords.
            vec_load_bytes(cpu, d, explicit_ops(d) - 1, a, w * 2);
            for (unsigned i = 0; i < w / 4; i++) {
                double dd;
                memcpy(&dd, a + i * 8, 8);
                float f = (float)dd;
                memcpy(o + i * 4, &f, 4);
            }
        } else {
            // CVTPS2PD
            vec_load_bytes(cpu, d, explicit_ops(d) - 1, a, w / 2);
            for (unsigned i = 0; i < w / 8; i++) {
                float f;
                memcpy(&f, a + i * 4, 4);
                double dd = (double)f;
                memcpy(o + i * 8, &dd, 8);
            }
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        cpu->rip = next_rip(cpu, d);
    }

// CVTDQ2PD / VCVTDQ2PD: packed int32 -> double, a widening convert (dest lanes
// are twice the source lanes): 2/4/8 doubles from 8/16/32 source bytes.  The
// source width is half the destination width, like CVTPS2PD (exec_cvtpd) but
// with an integer source.
    static void exec_cvtdq2pd(CPU* cpu, const Dec& d) {
        VecVal a, o;
        unsigned w = vec_width(d);
        vec_load_bytes(cpu, d, explicit_ops(d) - 1, a, w / 2);
        for (unsigned i = 0; i < w / 8; i++) {
            int32_t t;
            memcpy(&t, a + i * 4, 4);
            double dd = (double)t;
            memcpy(o + i * 8, &dd, 8);
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        cpu->rip = next_rip(cpu, d);
    }

// CVTPD2DQ / VCVTPD2DQ (F2 0F E6) and CVTTPD2DQ / VCVTTPD2DQ (66 0F E6):
// packed double -> packed int32 narrowing.  The rounding form converts per
// MXCSR.RC (modeled here, like ROUNDS*); the truncating form rounds toward
// zero regardless of RC.  Hardware-verified on this host: round-to-nearest-
// even (RC=0) gives 0.5->0, 1.5->2, 2.5->2, -2.5->-2, 4.5->4; NaN, infinities
// and results outside the signed-int32 range give the integer-indefinite
// 0x80000000 (e.g. 2147483647.5 rounds to 2^31, overflows -> 0x80000000).
// Widths: legacy and VEX.128 convert the low TWO doubles; the legacy dest's
// upper 64 bits are zeroed (verified) and the VEX forms apply the usual VEX
// zeroing above the dest width; VEX.256 converts FOUR doubles into the low
// 128 bits with the upper 128 bits zeroed (verified).
    static void exec_cvtpd2dq(CPU* cpu, const Dec& d, bool trunc) {
        VecVal a, o;
        // The SOURCE width picks the lane count: legacy and VEX.128 read a
        // 128-bit source (2 doubles), VEX.256 reads a 256-bit source (4
        // doubles) -- the DEST is always xmm (vec_width would report 16 for
        // both and silently drop lanes 2/3 of the VEX.256 form).
        int n = explicit_ops(d);
        unsigned sw = d.ops[n - 1].size / 8;
        if (sw != 16 && sw != 32)
            sw = 16;
        vec_load_bytes(cpu, d, n - 1, a, sw);
        memset(o, 0, MAX_VEC_BYTES);
        unsigned rc = (cpu->mxcsr >> 13) & 3;
        for (unsigned i = 0; i < sw / 8; i++) {
            double dv;
            memcpy(&dv, a + i * 8, 8);
            double r;
            if (trunc) {
                r = __builtin_trunc(dv);
            } else {
                switch (rc) {
                case 1: r = __builtin_floor(dv); break;
                case 2: r = __builtin_ceil(dv); break;
                case 3: r = __builtin_trunc(dv); break;
                default: r = nearbyint(dv); // RC=0: round to nearest even
                }
            }
            int32_t out = (dv != dv || r >= 2147483648.0 || r < -2147483648.0)
                              ? (int32_t)0x80000000
                              : (int32_t)r;
            memcpy(o + i * 4, &out, 4);
        }
        // The dest (always an xmm) holds sw/8 dwords followed by zeros: the
        // legacy form's verified zeroed upper 64 bits and the VEX forms' zeroed
        // dest above the converted lanes all come from those zeros; the VEX
        // store then applies the usual zeroing above the dest width.
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, d.ops[0].size / 8, is_vex(d),
                        d.ops[0].size / 8);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_round(CPU* cpu, const Dec& d, bool is_pd, bool scalar) {
        int n = explicit_ops(d);
        unsigned w = scalar ? 16 : vec_width(d);
        VecVal a, o;
        vec_load_bytes(cpu, d, n - 2, a, w);
        unsigned mode = (unsigned)op_load(cpu, d, n - 1).v;
        unsigned elems = scalar ? 1 : w / (is_pd ? 8 : 4);
        unsigned lane = is_pd ? 8 : 4;
        unsigned rmode = mode & 3;
        bool exact = (mode & 8) == 0;
        (void)exact;
        for (unsigned i = 0; i < elems; i++) {
            if (is_pd) {
                double v;
                memcpy(&v, a + i * 8, 8);
                double r = v;
                unsigned m = (mode & 4) ? ((cpu->mxcsr >> 13) & 3) : rmode;
                switch (m) {
                case 0: r = __builtin_round(v); break;
                case 1: r = __builtin_floor(v); break;
                case 2: r = __builtin_ceil(v); break;
                default: r = __builtin_trunc(v); break;
                }
                memcpy(o + i * 8, &r, 8);
            } else {
                float v;
                memcpy(&v, a + i * 4, 4);
                float r = v;
                unsigned m = (mode & 4) ? ((cpu->mxcsr >> 13) & 3) : rmode;
                switch (m) {
                case 0: r = __builtin_roundf(v); break;
                case 1: r = __builtin_floorf(v); break;
                case 2: r = __builtin_ceilf(v); break;
                default: r = __builtin_truncf(v); break;
                }
                memcpy(o + i * 4, &r, 4);
            }
        }
        if (scalar) {
            int dsti = -1, dstw = 0;
            reg_to_vec(d.ops[0].reg.value, dsti, dstw);
            memcpy(cpu->xmm[dsti].bytes, o, lane);
            if (is_vex(d))
                memset(cpu->xmm[dsti].bytes + 16, 0, 48);
        } else {
            o.taint = a.taint;
            vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        }
        (void)lane;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vtest(CPU* cpu, const Dec& d) {
        unsigned w = vec_width(d);
        VecVal a, b;
        vec_load_bytes(cpu, d, 0, a, w);
        vec_load_bytes(cpu, d, 1, b, w);
        cpu->flags_taint = a.taint | b.taint;
        (void)d;
        // ZF = (a AND b)==0 over sign bits; CF = (NOT a AND b)==0 over sign bits.
        bool zf = true, cf = true;
        unsigned step = 4;
        for (unsigned i = 0; i < w; i += step) {
            bool abit = (a[i + step - 1] & 0x80) != 0;
            bool bbit = (b[i + step - 1] & 0x80) != 0;
            if (abit && bbit)
                zf = false;
            if (!abit && bbit)
                cf = false;
        }
        cpu->set_flag(FLAG_ZF, zf);
        cpu->set_flag(FLAG_CF, cf);
        cpu->set_flag(FLAG_OF, false);
        cpu->set_flag(FLAG_SF, false);
        cpu->set_flag(FLAG_AF, false);
        cpu->set_flag(FLAG_PF, false);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_blendv(CPU* cpu, const Dec& d, bool is_pd) {
        unsigned w = vec_width(d);
        unsigned lane = is_pd ? 8 : 4;
        VecVal a, b, m, o;
        if (is_vex(d) && explicit_ops(d) >= 4) {
            // VEX BLENDV* (VBLENDVPS/VBLENDVPD, 128- and 256-bit) takes the
            // mask as the 4th explicit operand (encoded in imm8[7:4] -- Zydis
            // surfaces it as a real register operand). Only the legacy SSE
            // encoding reads the mask from the implicit XMM0. Hardware-
            // verified via poly1305-avx: masks in ymm6/7/8/9/15 all blended
            // wrong while an XMM0-resident mask looked correct.
            vec_load_bytes(cpu, d, 1, a, w);
            vec_load_bytes(cpu, d, 2, b, w);
            vec_load_bytes(cpu, d, 3, m, w);
        } else {
            vec_sources(cpu, d, a, b);
            memcpy(m, cpu->xmm[0].bytes, w);
            m.taint = cpu->xmm[0].taint;
        }
        for (unsigned i = 0; i < w; i += lane) {
            bool take = (m[i + lane - 1] & 0x80) != 0;
            memcpy(o + i, take ? b + i : a + i, lane);
        }
        o.taint = a.taint | b.taint | m.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_movdup(CPU* cpu, const Dec& d, bool high) {
        VecVal a, o;
        unsigned w = vec_width(d);
        vec_load_bytes(cpu, d, explicit_ops(d) - 1, a, w);
        for (unsigned i = 0; i < w; i += 8) {
            memcpy(o + i, a + i + (high ? 4 : 0), 4);
            memcpy(o + i + 4, a + i + (high ? 4 : 0), 4);
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        cpu->rip = next_rip(cpu, d);
    }

// MOVDDUP / VMOVDDUP: each even 64-bit lane duplicates into the following odd
// lane per 128-bit half -- dest[2i] = dest[2i+1] = src[2i].  128-bit dest:
// [d0,d0]; 256-bit dest: [d0,d0,d2,d2].  The source width is what Zydis
// reports: the 128-bit forms take a m64 source (half the dest), but the
// 256-bit form takes ymm2/m256 (full width -- hardware-verified: the source
// supplies the even lane of EACH 128-bit half).
    static void exec_movddup(CPU* cpu, const Dec& d) {
        VecVal a, o;
        unsigned w = vec_width(d);
        int src = explicit_ops(d) - 1;
        unsigned sw = d.ops[src].size / 8;
        if (sw != 8 && sw != 16 && sw != 32)
            sw = w / 2;
        vec_load_bytes(cpu, d, src, a, sw);
        for (unsigned i = 0; i < w; i += 16) {
            for (unsigned j = 0; j < 16; j += 8)
                memcpy(o + i + j, a + i, 8);
        }
        o.taint = a.taint;
        vec_store_bytes(cpu, d, 0, o, w, is_vex(d), w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_vpternlog(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        unsigned w = vec_width(d);
        VecVal a, b, c, o;
        vec_load_bytes(cpu, d, 1, a, w);
        vec_load_bytes(cpu, d, 2, b, w);
        vec_load_bytes(cpu, d, 3, c, w);
        unsigned lut = (unsigned)op_load(cpu, d, n - 1).v & 0xff;
        // NOTE: VEX VPTERNLOGD takes (dst, src1, src2, imm) with dst doubling
        // as src3 (a); EVEX has 4 explicit operands. Handle both.
        for (unsigned i = 0; i < w; i++) {
            unsigned idx = ((a[i] & 1) ? 4 : 0) | ((b[i] & 1) ? 2 : 0) | ((c[i] & 1) ? 1 : 0);
            // Bitwise: result bit = LUT[(a,b,c)] — apply per bit.
            unsigned r = 0;
            for (int bit = 0; bit < 8; bit++) {
                unsigned k = (((a[i] >> bit) & 1) << 2) | (((b[i] >> bit) & 1) << 1) |
                    ((c[i] >> bit) & 1);
                if ((lut >> k) & 1)
                    r |= (1u << bit);
            }
            o[i] = (uint8_t)r;
            (void)idx;
        }
        o.taint = a.taint | b.taint | c.taint;
        vec_store_bytes(cpu, d, 0, o, w, true, w);
        cpu->rip = next_rip(cpu, d);
    }


// === phase 2: EVEX/AVX512 framework ========================================
// Helpers for masked ({k}{z}) vector execution. Opmask state lives in
// CPU::opmask[8]; k0 as a mask means "no masking".

    static bool reg_to_opmask(ZydisRegister r, int& k) {
        if (r >= ZYDIS_REGISTER_K0 && r <= ZYDIS_REGISTER_K7) {
            k = (int)(r - ZYDIS_REGISTER_K0);
            return true;
        }
        return false;
    }

// Destination width for an EVEX op in bytes (16/32/64).
    static unsigned evex_width(CPU* cpu, const Dec& d) {
        unsigned vl = d.insn.avx.vector_length; // bits (128/256/512)
        if (vl == 128 || vl == 256 || vl == 512)
            return vl / 8;
        unsigned w = d.ops[0].size / 8;
        if (w == 16 || w == 32 || w == 64)
            return w;
        guest_error(cpu, "bad EVEX width");
    }

// Mask bits + zeroing flag for an EVEX op with `lanes` elements.
    static uint64_t evex_mask(CPU* cpu, const Dec& d, unsigned lanes, bool& zeroing) {
        zeroing = false;
        uint64_t all = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
        if (d.insn.avx.mask.mode == ZYDIS_MASK_MODE_DISABLED)
            return all;
        if (d.insn.avx.mask.mode == ZYDIS_MASK_MODE_ZEROING)
            zeroing = true;
        int k = -1;
        if (!reg_to_opmask(d.insn.avx.mask.reg, k) || k == 0)
            return all; // k0 = unmasked
        return cpu->opmask[k] & all;
    }

// EVEX {1toN} embedded-broadcast element size in bytes (0 = the operand is
// not broadcasting). GOTCHA: the bundled Zydis 4.1 never sets
// ZYDIS_ATTRIB_HAS_EVEX_B while DECODING -- the decoder only sets HAS_EVEX
// (HAS_EVEX_B is set exclusively by the encoder, see the "TODO: rename"
// note at its definition in Zydis.h) -- so the attribute is useless as a
// detector and every {1toN} memory operand used to be read as a full-width
// sequential vector. The reliable decoder-side signal is
// insn.avx.broadcast.mode, which Zydis fills from raw EVEX.B plus the
// per-tuple-type broadcast tables (FV/HV/QUARTER).
//
// The ELEMENT SIZE is the decoded MEMORY OPERAND SIZE: for a broadcasting
// operand Zydis reports op.size as exactly ONE element in bits. Verified
// empirically against the vendored 4.1 by decoding the EVEX.b=1 encodings
// of every broadcastable family (mem operand size / count -> element):
//
//   vshufpd   m64{1to8}  zmm    64 bits / 8  ->  8 bytes  (FV qword)
//   vpshufd   m512{1to16}zmm    32 bits / 16 ->  4 bytes  (FV dword)
//   vaddpd    m512{1to8} zmm    64 bits / 8  ->  8 bytes  (FV qword)
//   vaddpd    m64{1to2}  xmm    64 bits / 2  ->  8 bytes  (FV qword)
//   vaddps    m128{1to8} ymm    32 bits / 8  ->  4 bytes  (FV dword)
//   vaddps    m64{1to4}  xmm    32 bits / 4  ->  4 bytes  (FV dword)
//   vpermilpd m64{1to8}  zmm    64 bits / 8  ->  8 bytes  (FV qword)
//   vpermilps m512{1to16}zmm    32 bits / 16 ->  4 bytes  (FV dword)
//   vpternlogd m512{1to16}zmm   32 bits / 16 ->  4 bytes  (FV dword: m32bcst
//                               is a REAL SDM form for VPTERNLOGD, not a
//                               Zydis fabrication -- see exec_evex_ternlog)
//   vpternlogq m512{1to8} zmm   64 bits / 8  ->  8 bytes  (FV qword: m64bcst,
//                               ditto; exec_evex_ternlog used to pass elem=4
//                               here and trip the tripwire below on it)
//   vcvtdq2pd m256{1to8} zmm    32 bits / 8  ->  4 bytes  (HV: SOURCE
//                               element 4 bytes -- the count 8 is defined
//                               against the DEST doubles, so the old
//                               vector_length/8/count formula gave 8 here,
//                               tripping the "impossible EVEX broadcast
//                               element size" tripwire on legal code)
//   vcvtps2pd m256{1to8} zmm    32 bits / 8  ->  4 bytes  (HV, ditto)
//   vcvtdq2pd m128{1to4} ymm    32 bits / 4  ->  4 bytes  (HV)
//   vcvtdq2pd m64{1to2}  xmm    32 bits / 2  ->  4 bytes  (HV)
//   vcvtpd2ps m512{1to8} ymm    64 bits / 8  ->  8 bytes  (narrowing HV:
//                               SOURCE element 8 bytes)
//
// (The earlier claim that op.size is element*count was wrong -- it picked
// the one family where the broken width/count formula coincidentally
// works. The broadcast MODE's count is a separate fact; it is used only as
// a sanity check below.) The multi-element group modes (2_TO_4 etc.) are
// KNC/MVEX-only and never appear on EVEX forms we execute. The EVEX
// instructions with Zydis "static broadcast" definitions (the BF16
// converts) are handled by their own exec (exec_cvtnebf16), which loads
// the float32 SOURCE with elem=4 -- a NONZERO elem (an earlier revision of
// this comment wrongly claimed they pass elem==0). That elem matches the
// 1_TO_16 static-broadcast element Zydis reports for their B=1 encodings
// (op.size=32 -> belem=4), so the generic replication path handles them
// (one float32 replicated across the full-width source) and the tripwire
// never fires.
    static unsigned evex_broadcast_count(const Dec& d) {
        switch (d.insn.avx.broadcast.mode) {
        case ZYDIS_BROADCAST_MODE_1_TO_2: return 2;
        case ZYDIS_BROADCAST_MODE_1_TO_4: return 4;
        case ZYDIS_BROADCAST_MODE_1_TO_8: return 8;
        case ZYDIS_BROADCAST_MODE_1_TO_16: return 16;
        case ZYDIS_BROADCAST_MODE_1_TO_32: return 32;
        case ZYDIS_BROADCAST_MODE_1_TO_64: return 64;
        default: return 0;
        }
    }

    static unsigned evex_broadcast_elem(const Dec& d, const ZydisDecodedOperand& op) {
        unsigned count = evex_broadcast_count(d);
        if (count == 0 || op.type != ZYDIS_OPERAND_TYPE_MEMORY)
            return 0;
        // One decoded element, in bits (see the table above).
        unsigned belem = op.size / 8;
        if (belem == 0 || belem > 8)
            return 0;
        // Sanity on the (mode, element) pair: the count's replication
        // (count * element) is the broadcast's logical source width and
        // must fit the vector, and the element must divide it. This keeps a
        // hypothetical future Zydis behavior change (e.g. op.size going
        // back to full-width) from silently mis-broadcasting: the check
        // fires instead. The FV forms replicate across the full vector,
        // the HV conversion sources across HALF of it, so only <= and
        // divisibility can be asserted.
        unsigned full = d.insn.avx.vector_length / 8;
        if (full % belem != 0 || count * belem > full)
            return 0;
        return belem;
    }

// Taint of the active EVEX write mask ({k1}-style), if any: masked-off
// result lanes merge with the old destination mask, so its taint flows into
// mask-producing results too. k0 (no masking) is clean.
    static Taint evex_write_mask_taint(CPU* cpu, const Dec& d) {
        if (d.insn.avx.mask.mode == ZYDIS_MASK_MODE_DISABLED ||
            d.insn.avx.mask.mode == ZYDIS_MASK_MODE_INVALID)
            return Taint();
        int k;
        if (!reg_to_opmask(d.insn.avx.mask.reg, k) || k == 0)
            return Taint();
        return cpu->opmask_taint[k];
    }

// §4.7: {k1}-masked memory loads/stores have data-dependent timing (the mask
// decides which lanes/pages are touched, including fault suppression). A
// tainted (cannot-var-time-op) value in the active mask register is therefore
// a var-time leak. Callers only invoke this on genuine MEMORY operations: a
// {k}-masked register-form op is value-independent.
    static void check_evex_mem_mask(CPU* cpu, const Dec& d) {
        if (d.insn.avx.mask.mode == ZYDIS_MASK_MODE_DISABLED ||
            d.insn.avx.mask.mode == ZYDIS_MASK_MODE_INVALID)
            return;
        int k;
        if (!reg_to_opmask(d.insn.avx.mask.reg, k) || k == 0)
            return;
        if (cpu->opmask_taint[k].cannot_var_time_op)
            guest_error(cpu,
                        "tainted (cannot-var-time-op) value in EVEX mask register "
                        "(masked memory op has data-dependent timing)",
                        0, poison_history_of(cpu->opmask_taint[k]));
    }

// Load an EVEX vector source with broadcast + taint handling. `elem` is the
// element size for embedded-broadcast detection (bytes); broadcasts replicate
// one element across the full width. Static-broadcast instructions
// (VBROADCAST*) are handled by their own exec and pass elem==0 (no ebroadcast).
// Store an EVEX vector result with masking. For register dests, masked-off
// elements merge (or zero with {z}); for memory dests (masked stores),
// masked-off elements are not written. Taint ORs into reg sidecars and
// mem_note_store for memory.
// VecVal overloads for EVEX helpers (preferred): per-byte/per-element precise.
// evex_load only touches enabled lanes for faults/taint; evex_store merges
// old taint for merging-masked reg dests and only stores enabled lanes.
//
// `whole` selects the MEMORY-ACCESS FAULT CLASS (hardware-probed on Zen 5,
// see the "masked memory-source fault classes" note near exec_evex_perm):
//   false (default): the element-wise compute class -- only the ENABLED
//     elements are read, so a fault on a masked-off element's address is
//     suppressed.  Two probed corners: with merging masking and an ALL-ZERO
//     mask the whole operand is read anyway (the guest faults), while with
//     {z} and an all-zero mask nothing is read.
//   true: the whole-load class (the permute/shuffle/unpack family and the
//     aligned moves) -- the FULL memory operand is accessed unconditionally,
//     mask-independent, so a fault anywhere in the operand fires.
    static void evex_load(CPU* cpu, const Dec& d, int oi, VecVal& out, unsigned w,
                          unsigned elem, bool whole = false) {
        out.taint.clear();
        memset(out.bytes, 0, w);
        const auto& op = d.ops[oi];
        uint64_t kbits = ~0ULL;
        bool dummy_z = false;
        if (elem)
            kbits = evex_mask(cpu, d, w / elem, dummy_z);
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (reg_to_opmask(op.reg.value, width))
                guest_error(cpu, "opmask used as vector source");
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported EVEX vector register");
            memcpy(out.bytes, cpu->xmm[idx].bytes, w);
            bool any_enabled = (elem == 0) ? true : (kbits != 0);
            if (any_enabled)
                out.taint = cpu->xmm[idx].taint;
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // §4.7: {k}-masked load from memory -- the mask is timing-relevant.
            check_evex_mem_mask(cpu, d);
            unsigned belem = evex_broadcast_elem(d, op);
            // The probed all-zero-mask corners: MERGING masking still performs
            // the (full) memory access; ZEROING with no enabled lanes touches
            // nothing. `whole` (the whole-load class) reads regardless.
            bool merging = (d.insn.avx.mask.mode == ZYDIS_MASK_MODE_MERGING);
            if (elem && belem) {
                // Cross-check the derived broadcast element size against the
                // caller's elem whenever this is a full-vector load (w == the
                // vector width, the FV case): a mismatch means the handler's
                // elem misstates the element granularity (which also governs
                // the write mask below), an SDM divergence. Half-width
                // sources (the HV conversion forms load sw < full, and the
                // widening kinds' masked source load uses the SOURCE lane
                // count) skip the check. With belem now derived from the
                // decoded memory operand this fires only on genuinely
                // impossible handler/decoder combinations.
                if (w == d.insn.avx.vector_length / 8 && belem != elem)
                    guest_error(cpu, "impossible EVEX broadcast element size");
                if (whole || kbits != 0 || merging) {
                    uint8_t one[8];
                    uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
                    // Read ONLY the broadcast element (Zydis already scaled a
                    // compressed disp8 by the element size), then replicate.
                    mem_load_bytes(cpu, addr, one, belem);
                    mem_get_taint(addr, belem, &out.taint);
                    for (unsigned i = 0; i < w; i += belem)
                        memcpy(out.bytes + i, one, belem);
                }
                return;
            }
            if (elem == 0) {
                uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
                mem_load_bytes(cpu, addr, out.bytes, w);
                mem_get_taint(addr, w, &out.taint);
                return;
            }
            if (whole) {
                // Whole-load class: the full operand is accessed (mask-independent).
                uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
                mem_load_bytes(cpu, addr, out.bytes, w);
                mem_get_taint(addr, w, &out.taint);
                return;
            }
            if (kbits == 0) {
                if (merging) {
                    // The probed merge-with-all-zero-mask corner: hardware still
                    // reads the operand (the guest faults on a bad address) even
                    // though no lane is written. The loaded bytes are discarded
                    // by evex_store (merge keeps the old destination), so only
                    // the fault/timing side is observable.
                    uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
                    mem_load_bytes(cpu, addr, out.bytes, w);
                    mem_get_taint(addr, w, &out.taint);
                }
                return;
            }
            uint64_t addr_base = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned lanes = w / elem;
            for (unsigned i = 0; i < lanes; i++) {
                if ((kbits >> i) & 1) {
                    uint64_t addr = addr_base + (uint64_t)i * elem;
                    mem_load_bytes(cpu, addr, out.bytes + i * elem, elem);
                    Taint t;
                    mem_get_taint(addr, elem, &t);
                    out.taint |= t;
                }
            }
            return;
        }
        guest_error(cpu, "unsupported EVEX source operand");
    }

    static void evex_store(CPU* cpu, const Dec& d, int oi, VecVal& res,
                           const VecVal& old, unsigned w, unsigned elem, uint64_t kbits,
                           bool zeroing) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported EVEX vector register");
            Taint oldt = cpu->xmm[idx].taint;
            VecVal merged;
            unsigned lanes = w / elem;
            uint64_t all = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
            bool fully_enabled = ((kbits & all) == all);
            bool any_enabled = ((kbits & all) != 0);
            for (unsigned i = 0; i < lanes; i++) {
                if ((kbits >> i) & 1)
                    memcpy(merged.bytes + i * elem, res.bytes + i * elem, elem);
                else if (zeroing)
                    memset(merged.bytes + i * elem, 0, elem);
                else
                    memcpy(merged.bytes + i * elem, old.bytes + i * elem, elem);
            }
            memcpy(cpu->xmm[idx].bytes, merged.bytes, w);
            if (w < MAX_VEC_BYTES)
                memset(cpu->xmm[idx].bytes + w, 0, MAX_VEC_BYTES - w);
            Taint out;
            if (fully_enabled)
                out = res.taint;
            else if (zeroing)
                out = any_enabled ? res.taint : Taint();
            else
                out = any_enabled ? (oldt | res.taint) : oldt;
            cpu->xmm[idx].taint = out;
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // §4.7: {k}-masked store to memory -- the mask is timing-relevant.
            check_evex_mem_mask(cpu, d);
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned lanes = w / elem;
            uint64_t all = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
            if ((kbits & all) == all) {
                mem_store_bytes(cpu, addr, res.bytes, w);
                note_store_op(cpu, addr, w, res.taint);
            } else {
                for (unsigned i = 0; i < lanes; i++) {
                    if ((kbits >> i) & 1) {
                        mem_store_bytes(cpu, addr + i * elem, res.bytes + i * elem, elem);
                        // Per-element precise: only enabled bytes gain taint.
                        // With whole-vector Taint, apply res taint only to
                        // enabled lanes (disabled untouched).
                        note_store_op(cpu, addr + i * elem, elem, res.taint);
                    }
                }
            }
            return;
        }
        guest_error(cpu, "cannot store EVEX result to operand");
    }

    static void evex_old(CPU* cpu, const Dec& d, int oi, VecVal& old, unsigned w) {
        old.taint.clear();
        memset(old.bytes, 0, MAX_VEC_BYTES);
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (!reg_to_vec(op.reg.value, idx, width))
                guest_error(cpu, "unsupported EVEX vector register");
            memcpy(old.bytes, cpu->xmm[idx].bytes, w);
            old.taint = cpu->xmm[idx].taint;
            return;
        }
    }

// Find explicit operands by position among explicit (non-hidden) operands.
// Returns decoded operand indices for dst, src1, src2, (+src3/imm).
//
// EVEX subtlety: Zydis exposes the write mask ({k}) as an explicit opmask
// operand right after the destination (even {k0} when unmasked), e.g.
// vpaddd decodes as [dst, k1, src1, src2]. The authoritative mask lives in
// d.insn.avx.mask, so skip non-destination explicit operands that equal the
// mask register. (True k-reg data sources, e.g. VPMOVM2B's source, differ
// from the mask register and are kept.)
    static int evex_explicit(const Dec& d, int list[5]) {
        int n = 0;
        bool evex = is_evex(d);
        for (int i = 0; i < d.insn.operand_count && n < 5; i++) {
            if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                continue;
            if (evex && n > 0 &&
                d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                d.ops[i].reg.value == d.insn.avx.mask.reg) {
                int dummy;
                if (reg_to_opmask(d.ops[i].reg.value, dummy))
                    continue;
            }
            list[n++] = i;
        }
        return n;
    }


// === XSAVE / FXSAVE =========================================================

    static uint64_t host_xcr0() {
        unsigned a = 0, d = 0;
        asm volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
        return ((uint64_t)d << 32) | a;
    }

    static void cpuid_d(uint32_t sub, uint32_t& eax, uint32_t& ebx, uint32_t& ecx,
                        uint32_t& edx) {
        __cpuid_count(0xd, sub, eax, ebx, ecx, edx);
    }

// Write the 512-byte legacy FXSAVE area at addr from CPU state.
    static void xsave_legacy_write(CPU* cpu, uint64_t addr) {
        uint8_t area[512];
        memset(area, 0, sizeof(area));
        *(uint16_t*)(area + 0) = cpu->fcw;
        *(uint16_t*)(area + 2) = cpu->fsw;
        // FTW abridged: assume all 8 regs valid.
        area[4] = 0xff;
        *(uint32_t*)(area + 24) = cpu->mxcsr;
        *(uint32_t*)(area + 28) = 0x0000ffbf; // MXCSR_MASK typical
        for (int i = 0; i < 8; i++) {
            uint8_t tmp[16] = {0};
            memcpy(tmp, &cpu->st[(cpu->fpu_top + i) & 7], 16);
            memcpy(area + 32 + i * 16, tmp, 16);
        }
        for (int i = 0; i < 16; i++)
            memcpy(area + 160 + i * 16, cpu->xmm[i].bytes, 16);
        mem_store_bytes(cpu, addr, area, 512);
    }

    static void xsave_legacy_read(CPU* cpu, uint64_t addr) {
        uint8_t area[512];
        mem_load_bytes(cpu, addr, area, 512);
        cpu->fcw = *(uint16_t*)(area + 0);
        cpu->fsw = *(uint16_t*)(area + 2);
        cpu->mxcsr = *(uint32_t*)(area + 24);
        for (int i = 0; i < 8; i++) {
            long double v = 0;
            memcpy(&v, area + 32 + i * 16, 16);
            cpu->st[(cpu->fpu_top + i) & 7] = v;
            // x87 taint is per-register and does not survive FXSAVE/XSAVE
            // snapshots: the restored area carries no sidecar, so it clears.
            cpu->st_taint[(cpu->fpu_top + i) & 7].clear();
        }
        for (int i = 0; i < 16; i++)
            memcpy(cpu->xmm[i].bytes, area + 160 + i * 16, 16);
    }

    static void exec_fxsave(CPU* cpu, const Dec& d, bool save) {
        uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
        if (addr & 15)
            guest_error(cpu, "guest SIGSEGV (unaligned fxsave)", addr);
        if (save)
            xsave_legacy_write(cpu, addr);
        else
            xsave_legacy_read(cpu, addr);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_xsave(CPU* cpu, const Dec& d, bool save, bool compacted) {
        uint64_t addr = resolve_mem(cpu, d.ops[0], cpu->rip + d.insn.length);
        if (addr & 63)
            guest_error(cpu, "guest SIGSEGV (unaligned xsave)", addr);
        uint64_t xcr0 = host_xcr0();
        if (save) {
            uint64_t req = cpu->gpr[ZG_RAX].val | (cpu->gpr[ZG_RDX].val << 32);
            uint64_t bv = req & xcr0;
            // Legacy area.
            xsave_legacy_write(cpu, addr);
            // Header.
            mem_store64(cpu, addr + 512, bv); // XSTATE_BV
            mem_store64(cpu, addr + 520, compacted ? 0x8000000000000000ULL : 0);
            // Extended states.
            if (compacted) {
                uint64_t off = 576;
                for (int i = 2; i < 63; i++) {
                    if (!(bv & (1ULL << i)))
                        continue;
                    uint32_t eax, ebx, ecx, edx;
                    cpuid_d(i, eax, ebx, ecx, edx);
                    uint32_t sz = eax;
                    off = (off + 63) & ~63ULL;
                    if (i == 2) {
                        // YMM_Hi128 for YMM0-15.
                        uint8_t buf[512];
                        memset(buf, 0, sizeof(buf));
                        for (int r = 0; r < 16; r++)
                            memcpy(buf + r * 16, cpu->xmm[r].bytes + 16, 16);
                        mem_store_bytes(cpu, addr + off, buf, sz < sizeof(buf) ? sz : sizeof(buf));
                        if (sz > 256) {
                            uint8_t z[512] = {0};
                            mem_store_bytes(cpu, addr + off + 256, z, sz - 256);
                        }
                    } else {
                        uint8_t z[4096];
                        uint32_t left = sz;
                        memset(z, 0, sizeof(z));
                        while (left) {
                            uint32_t n = left < sizeof(z) ? left : sizeof(z);
                            mem_store_bytes(cpu, addr + off + (sz - left), z, n);
                            left -= n;
                        }
                    }
                    off += sz;
                }
            } else {
                for (int i = 2; i < 63; i++) {
                    if (!(bv & (1ULL << i)))
                        continue;
                    uint32_t eax, ebx, ecx, edx;
                    cpuid_d(i, eax, ebx, ecx, edx);
                    uint32_t sz = eax, off = ebx;
                    if (!sz)
                        continue;
                    if (i == 2) {
                        uint8_t buf[512];
                        memset(buf, 0, sizeof(buf));
                        for (int r = 0; r < 16; r++)
                            memcpy(buf + r * 16, cpu->xmm[r].bytes + 16, 16);
                        mem_store_bytes(cpu, addr + off, buf, sz < sizeof(buf) ? sz : sizeof(buf));
                    } else {
                        uint8_t z[4096];
                        uint32_t left = sz;
                        memset(z, 0, sizeof(z));
                        while (left) {
                            uint32_t n = left < sizeof(z) ? left : sizeof(z);
                            mem_store_bytes(cpu, addr + off + (sz - left), z, n);
                            left -= n;
                        }
                    }
                }
            }
        } else {
            // XRSTOR: determine format from XCOMP_BV.
            uint64_t xcomp = mem_load64(cpu, addr + 520);
            bool comp = (xcomp >> 63) & 1;
            uint64_t bv = mem_load64(cpu, addr + 512);
            xsave_legacy_read(cpu, addr);
            if (comp) {
                uint64_t off = 576;
                for (int i = 2; i < 63; i++) {
                    if (!(bv & (1ULL << i)))
                        continue;
                    uint32_t eax, ebx, ecx, edx;
                    cpuid_d(i, eax, ebx, ecx, edx);
                    off = (off + 63) & ~63ULL;
                    if (i == 2 && eax) {
                        uint8_t buf[512];
                        mem_load_bytes(cpu, addr + off, buf, eax < sizeof(buf) ? eax : sizeof(buf));
                        for (int r = 0; r < 16; r++)
                            memcpy(cpu->xmm[r].bytes + 16, buf + r * 16, 16);
                    }
                    off += eax;
                }
            } else {
                for (int i = 2; i < 63; i++) {
                    if (!(bv & (1ULL << i)))
                        continue;
                    uint32_t eax, ebx, ecx, edx;
                    cpuid_d(i, eax, ebx, ecx, edx);
                    if (!eax)
                        continue;
                    if (i == 2) {
                        uint8_t buf[512];
                        mem_load_bytes(cpu, addr + ebx, buf, eax < sizeof(buf) ? eax : sizeof(buf));
                        for (int r = 0; r < 16; r++)
                            memcpy(cpu->xmm[r].bytes + 16, buf + r * 16, 16);
                    }
                }
            }
        }
        cpu->rip = next_rip(cpu, d);
    }

// === phase 2: EVEX op handlers ============================================


// --- opmask (K) instructions ----------------------------------------------

    static unsigned kmask_width(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_KADDB:
        case ZYDIS_MNEMONIC_KANDB:
        case ZYDIS_MNEMONIC_KANDNB:
        case ZYDIS_MNEMONIC_KMOVB:
        case ZYDIS_MNEMONIC_KNOTB:
        case ZYDIS_MNEMONIC_KORB:
        case ZYDIS_MNEMONIC_KORTESTB:
        case ZYDIS_MNEMONIC_KSHIFTLB:
        case ZYDIS_MNEMONIC_KSHIFTRB:
        case ZYDIS_MNEMONIC_KTESTB:
        case ZYDIS_MNEMONIC_KXNORB:
        case ZYDIS_MNEMONIC_KXORB: return 8;
        case ZYDIS_MNEMONIC_KADDW:
        case ZYDIS_MNEMONIC_KANDW:
        case ZYDIS_MNEMONIC_KANDNW:
        case ZYDIS_MNEMONIC_KMOVW:
        case ZYDIS_MNEMONIC_KNOTW:
        case ZYDIS_MNEMONIC_KORW:
        case ZYDIS_MNEMONIC_KORTESTW:
        case ZYDIS_MNEMONIC_KSHIFTLW:
        case ZYDIS_MNEMONIC_KSHIFTRW:
        case ZYDIS_MNEMONIC_KTESTW:
        case ZYDIS_MNEMONIC_KXNORW:
        case ZYDIS_MNEMONIC_KXORW: return 16;
        case ZYDIS_MNEMONIC_KADDD:
        case ZYDIS_MNEMONIC_KANDD:
        case ZYDIS_MNEMONIC_KANDND:
        case ZYDIS_MNEMONIC_KMOVD:
        case ZYDIS_MNEMONIC_KNOTD:
        case ZYDIS_MNEMONIC_KORD:
        case ZYDIS_MNEMONIC_KORTESTD:
        case ZYDIS_MNEMONIC_KSHIFTLD:
        case ZYDIS_MNEMONIC_KSHIFTRD:
        case ZYDIS_MNEMONIC_KTESTD:
        case ZYDIS_MNEMONIC_KXNORD:
        case ZYDIS_MNEMONIC_KXORD: return 32;
        default: return 64; // Q-suffixed and unsuffixed forms
        }
    }

    static uint64_t kmask(uint64_t v, unsigned bits) {
        if (bits >= 64)
            return v;
        return v & ((1ULL << bits) - 1);
    }

// Load a K operand (register k, GPR, or memory) as low `bits` bits.
    static uint64_t kload(CPU* cpu, const Dec& d, int oi, unsigned bits) {
        const auto& op = d.ops[oi];
        uint64_t v = 0;
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int k;
            if (reg_to_opmask(op.reg.value, k))
                return kmask(cpu->opmask[k], bits);
            Val g = op_load(cpu, d, oi);
            return kmask(g.v, bits);
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned bytes = (bits + 7) / 8;
            uint8_t buf[8] = {0};
            mem_load_bytes(cpu, addr, buf, bytes);
            memcpy(&v, buf, bytes);
            return kmask(v, bits);
        }
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            return kmask(op.imm.is_signed ? (uint64_t)op.imm.value.s : op.imm.value.u,
                         bits);
        guest_error(cpu, "unsupported K operand");
    }

// Taint sidecar of a K operand source (k register, GPR, or memory; clean for
// immediates). kload() above loads the value; this mirrors it taint-only so
// kstore can propagate the source taint into the destination sidecar.
    static Taint kload_taint(CPU* cpu, const Dec& d, int oi, unsigned bits) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int k;
            if (reg_to_opmask(op.reg.value, k))
                return cpu->opmask_taint[k];
            int idx, size, shift;
            if (reg_to_gpr(op.reg.value, idx, size, shift))
                return cpu->gpr[idx].taint;
            return Taint();
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned bytes = (bits + 7) / 8;
            Taint t;
            mem_get_taint(addr, bytes, &t);
            return t;
        }
        return Taint(); // immediate: clean
    }

// Store a K result (k register, GPR, or memory) as low `bits` bits. The
// source taint t (OR of the inputs' taints) lands in cpu->opmask_taint[k]
// for k-register destinations, in the GPR sidecar via op_store, or in the
// stored memory bytes via mem_note_store.
    static void kstore(CPU* cpu, const Dec& d, int oi, uint64_t v, unsigned bits,
                       Taint t = Taint()) {
        const auto& op = d.ops[oi];
        v = kmask(v, bits);
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int k;
            if (reg_to_opmask(op.reg.value, k)) {
                cpu->opmask[k] = v;
                cpu->opmask_taint[k] = t;
                return;
            }
            Val g;
            g.v = v;
            g.taint = t;
            op_store(cpu, d, oi, g);
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            unsigned bytes = (bits + 7) / 8;
            mem_store_bytes(cpu, addr, (uint8_t*)&v, bytes);
            note_store_op(cpu, addr, bytes, t);
            return;
        }
        guest_error(cpu, "cannot store K result to operand");
    }

    static bool is_kmov_mn(ZydisMnemonic m) {
        return m == ZYDIS_MNEMONIC_KMOVB || m == ZYDIS_MNEMONIC_KMOVW ||
            m == ZYDIS_MNEMONIC_KMOVD || m == ZYDIS_MNEMONIC_KMOVQ ||
            m == ZYDIS_MNEMONIC_KMOV;
    }

    static bool is_knot_mn(ZydisMnemonic m) {
        return m == ZYDIS_MNEMONIC_KNOTB || m == ZYDIS_MNEMONIC_KNOTW ||
            m == ZYDIS_MNEMONIC_KNOTD || m == ZYDIS_MNEMONIC_KNOTQ ||
            m == ZYDIS_MNEMONIC_KNOT;
    }

    static void exec_kop(CPU* cpu, const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        unsigned bits = kmask_width(m);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (is_kmov_mn(m)) {
            if (n < 2)
                guest_error(cpu, "kmov needs 2 operands");
            kstore(cpu, d, ex[0], kload(cpu, d, ex[1], bits), bits,
                   kload_taint(cpu, d, ex[1], bits));
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (is_knot_mn(m)) {
            if (n < 2)
                guest_error(cpu, "knot needs 2 operands");
            // Conservative: KNOT keeps the source's taint (OR, not negation).
            kstore(cpu, d, ex[0], ~kload(cpu, d, ex[1], bits), bits,
                   kload_taint(cpu, d, ex[1], bits));
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (n < 2)
            guest_error(cpu, "binary K op needs operands");
        // KORTEST / KTEST set flags, no destination write.
        if (m == ZYDIS_MNEMONIC_KORTESTB || m == ZYDIS_MNEMONIC_KORTESTW ||
            m == ZYDIS_MNEMONIC_KORTESTD || m == ZYDIS_MNEMONIC_KORTESTQ ||
            m == ZYDIS_MNEMONIC_KORTEST) {
            uint64_t a = kload(cpu, d, ex[0], bits);
            uint64_t b = kload(cpu, d, ex[1], bits);
            uint64_t o = kmask(a | b, bits);
            cpu->set_flag(FLAG_ZF, o == 0);
            cpu->set_flag(FLAG_CF, o == kmask(~0ULL, bits));
            cpu->set_flag(FLAG_SF, false);
            cpu->set_flag(FLAG_OF, false);
            cpu->set_flag(FLAG_AF, false);
            cpu->set_flag(FLAG_PF, false);
            // ZF/CF are derived from both (tainted) mask inputs: tag the flags
            // sidecar with the OR of their taints so a following Jcc cannot
            // leak (instead of flags_clear()).
            cpu->flags_taint =
                kload_taint(cpu, d, ex[0], bits) | kload_taint(cpu, d, ex[1], bits);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (m == ZYDIS_MNEMONIC_KTESTB || m == ZYDIS_MNEMONIC_KTESTW ||
            m == ZYDIS_MNEMONIC_KTESTD || m == ZYDIS_MNEMONIC_KTESTQ) {
            uint64_t a = kload(cpu, d, ex[0], bits);
            uint64_t b = kload(cpu, d, ex[1], bits);
            cpu->set_flag(FLAG_ZF, kmask(a & b, bits) == 0);
            cpu->set_flag(FLAG_CF, kmask(~b & a, bits) == 0);
            cpu->set_flag(FLAG_SF, false);
            cpu->set_flag(FLAG_OF, false);
            cpu->set_flag(FLAG_AF, false);
            cpu->set_flag(FLAG_PF, false);
            // ZF/CF are derived from both (tainted) mask inputs: tag the flags
            // sidecar with the OR of their taints so a following Jcc cannot
            // leak (instead of flags_clear()).
            cpu->flags_taint =
                kload_taint(cpu, d, ex[0], bits) | kload_taint(cpu, d, ex[1], bits);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        // KSHIFT: dst,src,imm8 -- the shifted VALUE is the source (ex[1]), both
        // for the result and for its taint (ex[0] is only the destination). The
        // imm8 count is architectural 0..255 with no 6-bit masking: counts
        // >= 64 shift out to zero (also keeps the C shifts defined).
        if (m == ZYDIS_MNEMONIC_KSHIFTLB || m == ZYDIS_MNEMONIC_KSHIFTLW ||
            m == ZYDIS_MNEMONIC_KSHIFTLD || m == ZYDIS_MNEMONIC_KSHIFTLQ ||
            m == ZYDIS_MNEMONIC_KSHIFTRB || m == ZYDIS_MNEMONIC_KSHIFTRW ||
            m == ZYDIS_MNEMONIC_KSHIFTRD || m == ZYDIS_MNEMONIC_KSHIFTRQ) {
            if (n < 3)
                guest_error(cpu, "kshift needs 3 operands");
            uint64_t a = kload(cpu, d, ex[1], bits);
            uint64_t cnt = kload(cpu, d, ex[2], 8);
            bool left = (m == ZYDIS_MNEMONIC_KSHIFTLB || m == ZYDIS_MNEMONIC_KSHIFTLW ||
                         m == ZYDIS_MNEMONIC_KSHIFTLD || m == ZYDIS_MNEMONIC_KSHIFTLQ);
            uint64_t r = cnt < 64 ? (left ? (a << cnt) : (a >> cnt)) : 0;
            kstore(cpu, d, ex[0], r, bits, kload_taint(cpu, d, ex[1], bits));
            cpu->rip = next_rip(cpu, d);
            return;
        }
        // KUNPCK: interleave the low chunks of the two sources -- architecturally
        // dst[chunk-1:0] = src2 (ex[2]) and dst[2*chunk-1:chunk] = src1 (ex[1]),
        // where chunk is half the instruction's mask width. (kmask_width() does
        // not model the KUNPCK widths: B=16, W=32, Q=64 -- derive from mnemonic.)
        if (m == ZYDIS_MNEMONIC_KUNPCKBW || m == ZYDIS_MNEMONIC_KUNPCKWD ||
            m == ZYDIS_MNEMONIC_KUNPCKDQ) {
            if (n < 3)
                guest_error(cpu, "kunpck needs 3 operands");
            unsigned w = (m == ZYDIS_MNEMONIC_KUNPCKBW) ? 16
                : (m == ZYDIS_MNEMONIC_KUNPCKWD) ? 32
                : 64;
            uint64_t a = kload(cpu, d, ex[1], w);
            uint64_t b = kload(cpu, d, ex[2], w);
            unsigned chunk = w / 2;
            uint64_t cm = (1ULL << chunk) - 1;
            uint64_t lo = (b & cm) | ((a & cm) << chunk);
            kstore(cpu, d, ex[0], lo, w,
                   kload_taint(cpu, d, ex[1], w) | kload_taint(cpu, d, ex[2], w));
            cpu->rip = next_rip(cpu, d);
            return;
        }
        uint64_t a = kload(cpu, d, ex[n == 2 ? 0 : 1], bits);
        uint64_t b = kload(cpu, d, ex[n == 2 ? 1 : 2], bits);
        uint64_t r = 0;
        switch (m) {
        case ZYDIS_MNEMONIC_KORB:
        case ZYDIS_MNEMONIC_KORW:
        case ZYDIS_MNEMONIC_KORD:
        case ZYDIS_MNEMONIC_KORQ:
        case ZYDIS_MNEMONIC_KOR: r = a | b; break;
        case ZYDIS_MNEMONIC_KADDB:
        case ZYDIS_MNEMONIC_KADDW:
        case ZYDIS_MNEMONIC_KADDD:
        case ZYDIS_MNEMONIC_KADDQ: r = a + b; break;
        case ZYDIS_MNEMONIC_KANDB:
        case ZYDIS_MNEMONIC_KANDW:
        case ZYDIS_MNEMONIC_KANDD:
        case ZYDIS_MNEMONIC_KANDQ:
        case ZYDIS_MNEMONIC_KAND: r = a & b; break;
        case ZYDIS_MNEMONIC_KXORB:
        case ZYDIS_MNEMONIC_KXORW:
        case ZYDIS_MNEMONIC_KXORD:
        case ZYDIS_MNEMONIC_KXORQ:
        case ZYDIS_MNEMONIC_KXOR: r = a ^ b; break;
        case ZYDIS_MNEMONIC_KXNORB:
        case ZYDIS_MNEMONIC_KXNORW:
        case ZYDIS_MNEMONIC_KXNORD:
        case ZYDIS_MNEMONIC_KXNORQ:
        case ZYDIS_MNEMONIC_KXNOR: r = ~(a ^ b); break;
        case ZYDIS_MNEMONIC_KANDNB:
        case ZYDIS_MNEMONIC_KANDNW:
        case ZYDIS_MNEMONIC_KANDND:
        case ZYDIS_MNEMONIC_KANDNQ:
        case ZYDIS_MNEMONIC_KANDN:
        case ZYDIS_MNEMONIC_KANDNR: r = (~a) & b; break;
        default: guest_error(cpu, "unsupported K operation");
        }
        kstore(cpu, d, ex[0], r, bits,
               kload_taint(cpu, d, ex[n == 2 ? 0 : 1], bits) |
               kload_taint(cpu, d, ex[n == 2 ? 1 : 2], bits));
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX masked moves / logic --------------------------------------------

    static unsigned evex_move_elem(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_VMOVDQU64:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVUPD:
        case ZYDIS_MNEMONIC_VMOVNTPD: return 8;
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQU32:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVUPS:
        case ZYDIS_MNEMONIC_VMOVNTPS: return 4;
        case ZYDIS_MNEMONIC_VMOVDQU16: return 2;
        default: return 1; // VMOVDQU8, VMOVDQA/DQU, MOVNTDQ/DQA
        }
    }

// The masked-move fault classes (hardware-probed on Zen 5): the ALIGNED
// moves (VMOVDQA32/64, VMOVAPS/APD and the NT stores) access the whole
// memory operand unconditionally -- a masked-off element's address still
// faults -- while the UNALIGNED moves (VMOVDQU8/16/32/64, VMOVUPS/UPD) are
// the classic per-element suppressed masked loads (k1=0x0F on an operand
// whose disabled upper half is an unmapped page: DQA faults, DQU does not).
    static bool evex_move_whole_load(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVNTDQ:
        case ZYDIS_MNEMONIC_VMOVNTPS:
        case ZYDIS_MNEMONIC_VMOVNTPD:
        case ZYDIS_MNEMONIC_VMOVNTDQA: return true;
        default: return false; // VMOVDQU8/16/32/64, VMOVDQU, VMOVUPS/UPD
        }
    }

    static void exec_evex_move(CPU* cpu, const Dec& d) {
        unsigned w = evex_width(cpu, d);
        unsigned elem = evex_move_elem(d.insn.mnemonic);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex move needs 2 operands");
        VecVal tmp, old;
        evex_old(cpu, d, ex[0], old, w);
        evex_load(cpu, d, ex[1], tmp, w, elem,
                  evex_move_whole_load(d.insn.mnemonic));
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        evex_store(cpu, d, ex[0], tmp, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_logic(CPU* cpu, const Dec& d, int kind) {
        // kind: 0=AND 1=OR 2=XOR 3=ANDN. Covers VPANDD/Q, VPORD/Q, VPXORD/Q,
        // VPANDND/Q and unsuffixed EVEX VPAND/VPOR/VPXOR/VPANDN.  The write-mask
        // granularity is per ELEMENT: qword for the Q-suffixed forms (and for
        // W1 unsuffixed/double forms), dword for the D-suffixed and W0
        // unsuffixed forms.
        unsigned w = evex_width(cpu, d);
        unsigned elem;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPANDQ:
        case ZYDIS_MNEMONIC_VPORQ:
        case ZYDIS_MNEMONIC_VPXORQ:
        case ZYDIS_MNEMONIC_VPANDNQ:
        case ZYDIS_MNEMONIC_VANDPD:
        case ZYDIS_MNEMONIC_VORPD:
        case ZYDIS_MNEMONIC_VXORPD:
        case ZYDIS_MNEMONIC_VANDNPD: elem = 8; break;
        default: elem = d.insn.raw.evex.W ? 8 : 4; break;
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex logic needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        // Self-xor clears taint.
        if (kind == 2) {
            const auto& o0 = d.ops[ex[0]];
            const auto& o1 = d.ops[ex[1]];
            const auto& o2 = d.ops[ex[2]];
            if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                o1.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                o2.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                o0.reg.value == o1.reg.value && o0.reg.value == o2.reg.value) {
                memset(o, 0, w);
                evex_old(cpu, d, ex[0], old, w);
                bool zeroing = false;
                uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
                o.taint.clear();
                evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
                cpu->rip = next_rip(cpu, d);
                return;
            }
        }
        for (unsigned i = 0; i < w; i++) {
            if (kind == 0)
                o[i] = a[i] & b[i];
            else if (kind == 1)
                o[i] = a[i] | b[i];
            else if (kind == 2)
                o[i] = a[i] ^ b[i];
            else
                o[i] = (~a[i]) & b[i];
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_ternlog(CPU* cpu, const Dec& d) {
        unsigned w = evex_width(cpu, d);
        // The element granularity is PER-MNEMONIC: VPTERNLOGD dwords,
        // VPTERNLOGQ qwords.  It governs the write-mask/{z} lanes (a masked
        // VPTERNLOGQ merge/{z} writes whole QWORDS per the SDM -- k1 bit j
        // controls dest qword j) AND the {1toN} embedded broadcast of the
        // memory source, whose forms are real: the SDM lists m32bcst for
        // VPTERNLOGD and m64bcst for VPTERNLOGQ, and binutils assembles both
        // (62 f3 7d 58 25 07 80 / 62 f3 fd 58 25 07 80).  The old code
        // hardcoded elem=4 for both, so (1) the legal
        // `vpternlogq ..., m512{1to8}, ...` form died on the
        // "impossible EVEX broadcast element size" tripwire (belem=8 vs
        // elem=4), and (2) a {k1}-masked VPTERNLOGQ merged DWORDS where
        // hardware keeps whole qwords (k1=0x0002 wrote only dest dword 1
        // emulator-side while hardware writes qword 1).
        unsigned elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPTERNLOGQ) ? 8 : 4;
        int ex[5];
        int n = evex_explicit(d, ex);
        // Both encodings decode to the same explicit shape [dst, src1,
        // src2, imm8] (EVEX's write-mask operand is skipped by
        // evex_explicit): dst doubles as the truth table's HIGH input.
        VecVal a, b, c, o, old;
        unsigned lut = 0;
        if (n == 4) {
            evex_load(cpu, d, ex[1], a, w, elem);
            evex_load(cpu, d, ex[2], b, w, elem);
            // The DEST register doubles as the truth table's HIGH input:
            // the SDM's per-bit index is (DEST << 2) | (SRC1 << 1) | SRC2
            // (the ternary inputs are the old DEST, the EVEX.vvvv source,
            // and the ModRM.rm source, in that bit order).  The old code
            // put the DEST in the LOW bit and SRC1 in the high bit, which
            // silently permutes every LUT that is not symmetric under that
            // role swap (hardware-pinned on Zen 5 with vpternlogq $0xf8 =
            // DEST | (SRC1 AND SRC2) on non-uniform operands).
            evex_load(cpu, d, ex[0], c, w, elem);
            lut = (unsigned)kload(cpu, d, ex[3], 8);
        } else {
            guest_error(cpu, "bad vpternlog operands");
        }
        for (unsigned i = 0; i < w; i++) {
            unsigned r = 0;
            for (int bit = 0; bit < 8; bit++) {
                unsigned k = (((c[i] >> bit) & 1) << 2) | (((a[i] >> bit) & 1) << 1) |
                    ((b[i] >> bit) & 1);
                if ((lut >> k) & 1)
                    r |= (1u << bit);
            }
            o[i] = (uint8_t)r;
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint | c.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX compares ----------------------------------------------------------
// VPCMPB/W/D/Q + unsigned variants: imm8 predicate, k-reg destination.

    static unsigned evex_cmp_elem(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_VPCMPB:
        case ZYDIS_MNEMONIC_VPCMPUB: return 1;
        case ZYDIS_MNEMONIC_VPCMPW:
        case ZYDIS_MNEMONIC_VPCMPUW: return 2;
        case ZYDIS_MNEMONIC_VPCMPD:
        case ZYDIS_MNEMONIC_VPCMPUD: return 4;
        default: return 8;
        }
    }

    static bool evex_cmp_unsigned(ZydisMnemonic m) {
        return m == ZYDIS_MNEMONIC_VPCMPUB || m == ZYDIS_MNEMONIC_VPCMPUW ||
            m == ZYDIS_MNEMONIC_VPCMPUD || m == ZYDIS_MNEMONIC_VPCMPUQ;
    }

    static void exec_evex_vpcmp_core(CPU* cpu, const Dec& d, unsigned elem, bool us,
                                     unsigned pred) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (pred == 0xffffffffu) {
            if (n < 4)
                guest_error(cpu, "vpcmp needs 4 operands");
            pred = (unsigned)kload(cpu, d, ex[3], 8) & 7;
        } else {
            if (n < 3)
                guest_error(cpu, "evex mask-compare needs 3 operands");
        }
        VecVal a, b;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        unsigned lanes = w / elem;
        uint64_t res = 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i * elem, elem);
            memcpy(&bv, b + i * elem, elem);
            bool hit = false;
            if (!us) {
                int64_t sa = 0, sb = 0;
                if (elem == 1) {
                    sa = (int8_t)av;
                    sb = (int8_t)bv;
                } else if (elem == 2) {
                    sa = (int16_t)av;
                    sb = (int16_t)bv;
                } else if (elem == 4) {
                    sa = (int32_t)av;
                    sb = (int32_t)bv;
                } else {
                    sa = (int64_t)av;
                    sb = (int64_t)bv;
                }
                switch (pred) {
                case 0: hit = (sa == sb); break;
                case 1: hit = (sa < sb); break;
                case 2: hit = (sa <= sb); break;
                case 3: hit = false; break;
                case 4: hit = (sa != sb); break;
                case 5: hit = (sa >= sb); break;
                case 6: hit = (sa > sb); break;
                default: hit = true; break;
                }
            } else {
                switch (pred) {
                case 0: hit = (av == bv); break;
                case 1: hit = (av < bv); break;
                case 2: hit = (av <= bv); break;
                case 3: hit = false; break;
                case 4: hit = (av != bv); break;
                case 5: hit = (av >= bv); break;
                case 6: hit = (av > bv); break;
                default: hit = true; break;
                }
            }
            if (hit)
                res |= (1ULL << i);
        }
        // Merge with old dest mask under the write mask (or zero).
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        int dk;
        uint64_t old = 0;
        if (d.ops[ex[0]].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            reg_to_opmask(d.ops[ex[0]].reg.value, dk))
            old = cpu->opmask[dk];
        uint64_t out = 0;
        for (unsigned i = 0; i < lanes; i++) {
            bool take = (res >> i) & 1;
            if ((kbits >> i) & 1)
                out |= (take ? (1ULL << i) : 0);
            else if (!zeroing)
                out |= (old & (1ULL << i));
        }
        // The produced mask derives from the compared vectors plus the merged
        // old destination mask (under the write mask): OR all of their taints
        // into the destination k-register sidecar.
        kstore(cpu, d, ex[0], out, 64, a.taint | b.taint | evex_write_mask_taint(cpu, d));
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_vpcmp(CPU* cpu, const Dec& d) {
        unsigned elem = evex_cmp_elem(d.insn.mnemonic);
        bool us = evex_cmp_unsigned(d.insn.mnemonic);
        exec_evex_vpcmp_core(cpu, d, elem, us, 0xffffffffu);
    }

// EVEX VPCMPEQB/W/D/Q and VPCMPGTB/W/D/Q have two forms: a mask-producing
// form (k destination, like VPCMPB with EQ/GT) and the legacy vector form.
// Dispatch on the destination register kind.
    static void exec_evex_pcmpeq_auto(CPU* cpu, const Dec& d, unsigned elem, bool gt) {
        int ex[5];
        int n = evex_explicit(d, ex);
        int dk = -1;
        if (n >= 1 && d.ops[ex[0]].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            reg_to_opmask(d.ops[ex[0]].reg.value, dk)) {
            exec_evex_vpcmp_core(cpu, d, elem, false, gt ? 6 : 0);
            return;
        }
        exec_evex_pcmpeq(cpu, d, elem, gt);
    }

// EVEX-encoded VPCMPEQB/W/D/Q and VPCMPGTB/W/D/Q: vector destination.
    static void exec_evex_pcmpeq(CPU* cpu, const Dec& d, unsigned elem, bool gt) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex pcmpeq needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        memset(o, 0, w);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, elem);
            memcpy(&bv, b + i, elem);
            bool hit;
            if (!gt) {
                hit = (av == bv);
            } else if (elem == 1) {
                hit = ((int8_t)av > (int8_t)bv);
            } else if (elem == 2) {
                hit = ((int16_t)av > (int16_t)bv);
            } else if (elem == 4) {
                hit = ((int32_t)av > (int32_t)bv);
            } else {
                hit = ((int64_t)av > (int64_t)bv);
            }
            if (hit)
                memset(o + i, 0xff, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPTESTMB/W/D/Q and VPTESTNMB/...: k destination.
    static void exec_evex_vptestm(CPU* cpu, const Dec& d, bool is_n) {
        unsigned elem = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPTESTMW:
        case ZYDIS_MNEMONIC_VPTESTNMW: elem = 2; break;
        case ZYDIS_MNEMONIC_VPTESTMD:
        case ZYDIS_MNEMONIC_VPTESTNMD: elem = 4; break;
        case ZYDIS_MNEMONIC_VPTESTMQ:
        case ZYDIS_MNEMONIC_VPTESTNMQ: elem = 8; break;
        default: elem = 1; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "vptestm needs 3 operands");
        VecVal a, b;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        unsigned lanes = w / elem;
        uint64_t res = 0;
        uint64_t em = (elem >= 8) ? ~0ULL : ((1ULL << (elem * 8)) - 1);
        // Verified against hardware: VPTESTM sets the bit when (a AND b) != 0;
        // VPTESTNM sets it when (a AND b) == 0 (exact inverses).
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i * elem, elem);
            memcpy(&bv, b + i * elem, elem);
            bool any = ((av & bv) & em) != 0;
            bool hit = is_n ? !any : any;
            if (hit)
                res |= (1ULL << i);
        }
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        int dk;
        uint64_t old = 0;
        if (d.ops[ex[0]].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            reg_to_opmask(d.ops[ex[0]].reg.value, dk))
            old = cpu->opmask[dk];
        uint64_t out = 0;
        for (unsigned i = 0; i < lanes; i++) {
            if ((kbits >> i) & 1)
                out |= (res & (1ULL << i));
            else if (!zeroing)
                out |= (old & (1ULL << i));
        }
        // The produced mask derives from the tested vectors plus the merged old
        // destination mask (under the write mask): OR all of their taints into
        // the destination k-register sidecar.
        kstore(cpu, d, ex[0], out, 64, a.taint | b.taint | evex_write_mask_taint(cpu, d));
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX integer arithmetic -----------------------------------------------

    static void exec_evex_padd(CPU* cpu, const Dec& d, unsigned elem, bool sub) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex padd needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, elem);
            memcpy(&bv, b + i, elem);
            uint64_t r = sub ? av - bv : av + bv;
            memcpy(o + i, &r, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_pmull(CPU* cpu, const Dec& d, unsigned elem) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex pmull needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            if (elem == 8) {
                uint64_t av, bv;
                memcpy(&av, a + i, 8);
                memcpy(&bv, b + i, 8);
                uint64_t r = av * bv;
                memcpy(o + i, &r, 8);
            } else {
                uint64_t av = 0, bv = 0;
                memcpy(&av, a + i, elem);
                memcpy(&bv, b + i, elem);
                uint64_t r = 0;
                if (elem == 2)
                    r = (uint16_t)((uint16_t)av * (uint16_t)bv);
                else
                    r = (uint32_t)((uint32_t)av * (uint32_t)bv);
                memcpy(o + i, &r, elem);
            }
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// EVEX VPMULHW/VPMULHUW: the packed 16-bit multiply-high family's EVEX
// encodings (EVEX.NDS.128/256/512.66.0F.W0 F5 /r for VPMULHW, same shape on
// 0F38 40 for VPMULHUW), wired through the same semantics as exec_pmulh's
// kind 0/1 with the standard EVEX masking.  Reached by gcc -march=native
// builds that upgrade _mm256_mulhi_epi16/_mm256_mullo_epi16 intrinsics to
// EVEX (djb's supercop mult3sntrup653/multsntrup653 avx kernels).
    static void exec_evex_pmulh(CPU* cpu, const Dec& d, int kind) {
        // kind 0=PMULHUW 1=PMULHW, per 16-bit lane.
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex pmulh needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, 2);
        evex_load(cpu, d, ex[2], b, w, 2);
        for (unsigned i = 0; i < w; i += 2) {
            uint16_t av = a[i] | (a[i + 1] << 8), bv = b[i] | (b[i + 1] << 8);
            uint32_t p = (uint32_t)av * bv;
            uint16_t r;
            if (kind == 0)
                r = (uint16_t)(p >> 16);
            else
                r = (uint16_t)(((uint32_t)(int32_t)(int16_t)av * (int16_t)bv) >> 16);
            memcpy(o + i, &r, 2);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / 2, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, 2, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// EVEX VPMULHRSW: the rounded PMULHRSW variant's EVEX encodings
// (EVEX.NDS.128/256/512.66.0F38.W0 0B /r), wired through exec_pmulhrsw's
// rounding semantics with the standard EVEX masking (gcc -march=native
// upgrades the _mm256_mulhrs_epi16 intrinsics to EVEX).
    static void exec_evex_pmulhrsw(CPU* cpu, const Dec& d) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex pmulhrsw needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, 2);
        evex_load(cpu, d, ex[2], b, w, 2);
        for (unsigned i = 0; i < w; i += 2) {
            int16_t av, bv;
            memcpy(&av, a + i, 2);
            memcpy(&bv, b + i, 2);
            int32_t prod = (int32_t)av * (int32_t)bv;
            int32_t r = ((prod >> 14) + 1) >> 1;
            memcpy(o + i, &r, 2);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / 2, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, 2, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_pminmax(CPU* cpu, const Dec& d, unsigned elem, bool is_signed,
                                  bool is_max) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex minmax needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, elem);
            memcpy(&bv, b + i, elem);
            bool take;
            if (is_signed) {
                int64_t sa = 0, sb = 0;
                if (elem == 1) {
                    sa = (int8_t)av;
                    sb = (int8_t)bv;
                } else if (elem == 2) {
                    sa = (int16_t)av;
                    sb = (int16_t)bv;
                } else if (elem == 4) {
                    sa = (int32_t)av;
                    sb = (int32_t)bv;
                } else {
                    sa = (int64_t)av;
                    sb = (int64_t)bv;
                }
                take = is_max ? (sa > sb) : (sa < sb);
            } else {
                take = is_max ? (av > bv) : (av < bv);
            }
            memcpy(o + i, take ? a + i : b + i, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_pavg_psad(CPU* cpu, const Dec& d, bool is_sad, unsigned elem) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex avg/sad needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        memset(o, 0, w);
        if (!is_sad) {
            for (unsigned i = 0; i < w; i += elem) {
                uint64_t av = 0, bv = 0;
                memcpy(&av, a + i, elem);
                memcpy(&bv, b + i, elem);
                uint64_t r = (av + bv + 1) >> 1;
                memcpy(o + i, &r, elem);
            }
        } else {
            // VPSADBW: per 8-byte block, sum of abs differences -> 64-bit.
            for (unsigned blk = 0; blk < w; blk += 8) {
                uint64_t sum = 0;
                for (unsigned i = 0; i < 8; i++)
                    sum += (uint64_t)(a[blk + i] > b[blk + i] ? a[blk + i] - b[blk + i]
                                      : b[blk + i] - a[blk + i]);
                memcpy(o + blk, &sum, 8);
            }
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        unsigned melem = is_sad ? 8 : elem;
        uint64_t kbits = evex_mask(cpu, d, w / melem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, melem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// EVEX shifts: immediate (VPSLLW/D/Q, VPSRLW/D/Q, VPSRAW/D/Q, VPSLLDQ/SRLDQ)
// and variable (VPSLLVW/D/Q, VPSRLVW/D/Q, VPSRAVW/D/Q).
    static void exec_evex_shift(CPU* cpu, const Dec& d, unsigned elem, int kind,
                                bool variable) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, o, old;
        if (!variable && (d.insn.mnemonic == ZYDIS_MNEMONIC_VPSLLDQ ||
                          d.insn.mnemonic == ZYDIS_MNEMONIC_VPSRLDQ)) {
            if (n < 3)
                guest_error(cpu, "evex dq-shift needs 3 operands");
            evex_load(cpu, d, ex[1], a, w, 1);
            unsigned cnt = (unsigned)kload(cpu, d, ex[2], 8);
            bool left = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPSLLDQ);
            memset(o, 0, w);
            if (cnt < 16) {
                // Shift within each 128-bit lane (VPSLLDQ/VPSRLDQ are always
                // lane-wise on 16-byte lanes, at every vector width).
                for (unsigned lane = 0; lane < w; lane += 16) {
                    for (unsigned i = 0; i < 16; i++) {
                        int src = left ? (int)i - (int)cnt : (int)i + (int)cnt;
                        if (src >= 0 && src < 16)
                            o[lane + i] = a[lane + src];
                    }
                }
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, w, zeroing);
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, 1, kbits, zeroing);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (n < (variable ? 3 : 3))
            guest_error(cpu, "evex shift needs 3 operands");
        evex_load(cpu, d, ex[1], a, w, elem);
        VecVal cntv;
        cntv.clear();
        if (variable)
            evex_load(cpu, d, ex[2], cntv, w, elem);
        else {
            unsigned cnt = (unsigned)kload(cpu, d, ex[2], 8);
            memset(cntv, (int)(cnt & 0xff), 8);
            for (unsigned i = 0; i < w; i++)
                cntv[i] = (uint8_t)cnt;
        }
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t v = 0;
            memcpy(&v, a + i, elem);
            uint64_t cv = 0;
            memcpy(&cv, cntv + i, elem < 8 ? elem : 8);
            // Neither the variable forms (VPSLLVW/D/Q, VPSRLVW/D/Q, VPSRAVW/D/Q)
            // nor the immediate forms (VPSLLW/D/Q, VPSRLW/D/Q, VPSRA* imm8) mask
            // the shift count: a count >= the element width yields 0
            // (sign-fill for the arithmetic forms), which the generic >=-width
            // branch below implements.  Hardware-verified: vpsrlq/vpsllq $64 and
            // $255 -> 0, vpsraq $64/$255 -> sign-fill, vpsrld $32/$33 -> 0,
            // vpsrad $32 -> sign-fill, vpsrlw/vpsllw $16/$17 -> 0, vpsraw $16 ->
            // sign-fill, and the byte-shift forms (handled above) zero the lane
            // for counts >= 16.  Masking the variable count to 6 bits first made
            // a count of exactly 64 a shift by 0, passing the source through
            // unchanged -- silently corrupting glibc's vectorized poly1305 limb
            // reduction (and anything else shifting by a full element width);
            // masking the immediate qword count had the same effect (vpsrlq $64
            // became a no-op, vpsrlq $255 a shift by 63).  The imm8 cut below
            // only strips the replicated count byte out of cntv for the wide
            // elements; it never reduces a count below what hardware uses
            // (imm8 arrives as one byte, so counts span 0..255).
            uint64_t c = variable ? cv : (uint64_t)(cv & 0xff);
            uint64_t r = 0;
            if (c >= elem * 8) {
                r = (kind == 2 && elem < 8 && (v >> (elem * 8 - 1))) ? ~0ULL : 0;
                if (elem == 8 && kind == 2)
                    r = ((int64_t)v < 0) ? ~0ULL : 0;
            } else if (kind == 0) {
                r = v << c;
            } else if (kind == 1) {
                r = v >> c;
            } else {
                if (elem == 2)
                    r = (uint16_t)((int16_t)v >> c);
                else if (elem == 4)
                    r = (uint32_t)((int32_t)v >> c);
                else if (elem == 8)
                    r = (uint64_t)((int64_t)v >> c);
                else
                    r = (uint64_t)(((int8_t)v >> (c & 7)) & 0xff);
            }
            memcpy(o + i, &r, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | cntv.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPERMT2B/W/D/Q and VPERMI2B/W/D/Q (AVX512_VBMI/BW/DQ + VL; EVEX-only).
// Both are "full permute from two tables" ternary permutes sharing one
// index scheme and differing ONLY in which operand supplies the indexes and
// which is table 1.  The ModRM.rm operand (SRC2) is always table 2: a
// register or a full-width memory operand; D/Q also have {1toN} embedded
// broadcast SRC2 forms, which evex_load already replicates.  The index
// element's low log2(KL) bits pick the element offset inside ONE KL-entry
// table and bit log2(KL) picks the table (0 = table 1, 1 = SRC2); remaining
// high bits are ignored.
//   VPERMT2* ("overwriting a table"): the INDEX elements are SRC1's
//   (EVEX.vvvv) and table 1 is the DEST register's OLD value (in place).
//   SDM VPERMT2B:
//     off := 8*SRC1[j*8 + id : j*8]                  (id = log2(KL) - 1)
//     DEST[j*8+7 : j*8] := SRC1[j*8+id+1] ? SRC2[off+7:off]
//                                        : TMP_DEST[off+7:off]
//   VPERMI2*: the INDEX elements are the OLD DEST's (the compiler preloads
//   the DEST with the intrinsic's idx argument) and table 1 is SRC1.
//   Hardware-pinned on Zen 5 (the felixcloutier rendering of the I2 pages
//   garbles this: it shows the index in SRC1 and the select bit in
//   TMP_DEST; the real rule, verified with a DEST whose bytes are NOT the
//   index vector, is index+select from TMP_DEST with tables [SRC1 | SRC2]
//   -- gcc maps _mm512_permutex2var_epi8(a, idx, b) to dst=idx, vvvv=a,
//   rm=b and indexes 0..KL-1 read the vvvv table).
// The write mask ({k1}, merging or zeroing) controls the result ELEMENTS
// like every other EVEX op; masked memory reads of SRC2 honor it per
// element too (fault suppression), which evex_load already implements.
// Both variants hardware-verified on Zen 5 with full index sweeps at
// 128/256/512 bits plus {k1} merge/{k1}{z} and memory sources.
    static void exec_evex_permt2(CPU* cpu, const Dec& d, unsigned elem,
                                 bool t2) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex permt2 needs 3 operands");
        unsigned lanes = w / elem;
        unsigned L = 0;
        while ((1u << L) < lanes)
            L++; // log2(KL): 4/5/6 for B, 3/4/5 for W, 3/4/5 for D, 2/3/4 for Q
        VecVal t1v, src2, old, o;
        evex_load(cpu, d, ex[1], t1v, w, elem, true);  // SRC1 (vvvv)
        evex_load(cpu, d, ex[2], src2, w, elem, true); // SRC2 (rm): table 2
        evex_old(cpu, d, ex[0], old, w);         // old DEST
        // T2: the indexes are SRC1's elements and table 1 is the old DEST.
        // I2: the indexes are the old DEST's elements and table 1 is SRC1.
        const uint8_t* idxsrc = t2 ? t1v.bytes : old.bytes;
        const uint8_t* t1 = t2 ? old.bytes : t1v.bytes;
        memcpy(o, old.bytes, w);                 // merging keeps old DEST lanes
        for (unsigned j = 0; j < lanes; j++) {
            unsigned i = j * elem;
            uint64_t idx = 0;
            memcpy(&idx, idxsrc + i, elem);
            // The index element's low L bits give the byte offset inside
            // ONE KL-entry table and bit L selects: 0 = table 1, 1 = SRC2.
            unsigned select = (unsigned)((idx >> L) & 1);
            unsigned off = (unsigned)(idx & ((1u << L) - 1)) * elem;
            const uint8_t* tbl = select ? src2.bytes : t1;
            memcpy(o.bytes + i, tbl + off, elem);
        }
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        // The result data can come from SRC1, SRC2, and (for T2) the old
        // DEST, with which lane lands where decided by the index source, so
        // all three inputs taint.
        o.taint = t1v.taint | src2.taint | old.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX broadcast / permute / blend ---------------------------------------


    static void exec_evex_broadcast(CPU* cpu, const Dec& d) {
        unsigned w = evex_width(cpu, d);
        ZydisMnemonic m = d.insn.mnemonic;
        unsigned srcn = 4, elem = 4;
        bool from_mask = false;
        switch (m) {
        case ZYDIS_MNEMONIC_VPBROADCASTB: srcn = 1; elem = 1; break;
        case ZYDIS_MNEMONIC_VPBROADCASTW: srcn = 2; elem = 2; break;
        case ZYDIS_MNEMONIC_VPBROADCASTD:
        case ZYDIS_MNEMONIC_VBROADCASTSS: srcn = 4; elem = 4; break;
        case ZYDIS_MNEMONIC_VPBROADCASTQ:
        case ZYDIS_MNEMONIC_VBROADCASTSD: srcn = 8; elem = 8; break;
        case ZYDIS_MNEMONIC_VBROADCASTF32X2:
        case ZYDIS_MNEMONIC_VBROADCASTI32X2: srcn = 8; elem = 4; break;
        case ZYDIS_MNEMONIC_VBROADCASTF32X4:
        case ZYDIS_MNEMONIC_VBROADCASTI32X4:
        case ZYDIS_MNEMONIC_VBROADCASTF64X2:
        case ZYDIS_MNEMONIC_VBROADCASTI64X2:
        case ZYDIS_MNEMONIC_VBROADCASTI128: srcn = 16; elem = srcn; break;
        case ZYDIS_MNEMONIC_VBROADCASTF32X8:
        case ZYDIS_MNEMONIC_VBROADCASTI32X8:
        case ZYDIS_MNEMONIC_VBROADCASTF64X4:
        case ZYDIS_MNEMONIC_VBROADCASTI64X4: srcn = 32; elem = srcn; break;
        case ZYDIS_MNEMONIC_VPBROADCASTMW2D:
            srcn = 2;
            elem = 4;
            from_mask = true;
            break;
        case ZYDIS_MNEMONIC_VPBROADCASTMB2Q:
            srcn = 1;
            elem = 8;
            from_mask = true;
            break;
        default: guest_error(cpu, "bad evex broadcast");
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "broadcast needs 2 operands");
        VecVal src, out, old;
        src.clear();
        const auto& sop = d.ops[ex[1]];
        if (from_mask) {
            // Mask source: the last explicit k-reg (the write mask itself is
            // skipped by evex_explicit, so rescan when it went missing).
            int k = -1;
            for (int i = 0; i < d.insn.operand_count; i++) {
                if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                    continue;
                if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    int kk;
                    if (reg_to_opmask(d.ops[i].reg.value, kk))
                        k = kk;
                }
            }
            if (k < 0)
                k = 0;
            memcpy(src, &cpu->opmask[k], srcn);
            // The broadcast value derives from the k register: propagate its
            // taint into the produced vector.
            src.taint = cpu->opmask_taint[k];
        } else if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, width;
            if (reg_to_vec(sop.reg.value, idx, width)) {
                memcpy(src, cpu->xmm[idx].bytes, srcn);
                src.taint = cpu->xmm[idx].taint;
            } else {
                // GPR source (e.g. vpbroadcastb zmm, esi): low bytes.
                Val g = op_load(cpu, d, ex[1]);
                memcpy(src, &g.v, srcn);
                src.taint = g.taint;
            }
        } else if (sop.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t addr = resolve_mem(cpu, sop, cpu->rip + d.insn.length);
            mem_load_bytes(cpu, addr, src, srcn);
            mem_get_taint(addr, srcn, &src.taint);
        } else {
            guest_error(cpu, "bad broadcast source");
        }
        for (unsigned i = 0; i < w; i += srcn)
            memcpy(out + i, src, srcn);
        out.taint = src.taint;
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        evex_store(cpu, d, ex[0], out, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPERMB/W/D/Q + VPERMILPS/PD (EVEX) + VPERMPD/Q + VPSHUFD + VSHUFPS/PD.
    static void exec_evex_perm(CPU* cpu, const Dec& d, int kind) {
        // kind 0=VPERMB 1=VPERMW 2=VPERMD/Q(idx vec) 3=VPERMIL 4=VPERMPD/Q(imm)
        // 5=VPSHUFD 6=VSHUF
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, b, o, old;
        b.clear();
        if (kind == 4 || kind == 5) {
            if (n < 3)
                guest_error(cpu, "perm needs 3 operands");
            // The elem is the write-mask/{z}/broadcast granularity, and it is
            // PER-MNEMONIC here: kind 4 (VPERMQ/VPERMPD) permutes qwords,
            // but kind 5 (VPSHUFD) has DWORD elements -- k1 bit j controls
            // dest dword j (what _mm512_mask_shuffle_epi32 and
            // _mm512_maskz_shuffle_epi32 emit).  The shared tail below used
            // to hardcode 8 for both kinds, so a {k1}-masked VPSHUFD merged
            // (or zeroed) whole QWORDS: with k1=0x0005 hardware writes dwords
            // 0 and 2 and keeps/zeroes dwords 1 and 3 of each lane, while the
            // emulator took qwords 0 and 2 whole from the result -- a silent
            // SDM divergence.
            unsigned elem = (kind == 4) ? 8 : 4;
            // VPERMQ/VPERMPD share one opcode between TWO encodings: the
            // imm8-control form (third operand = imm8; ex[1] = the data) and
            // the vector-control form (third operand = the data vector;
            // ex[1] = the index vector).  Dispatch on the third operand
            // exactly like kind 3 does for its imm vs vector-control forms.
            bool variable =
                (kind == 4 && d.ops[ex[2]].type != ZYDIS_OPERAND_TYPE_IMMEDIATE);
            if (variable) {
                // Vector-control VPERMQ/VPERMPD (SDM "EVEX - vector control
                // forms"): "Copies quadwords from the second source operand
                // (the third operand) to the destination operand (the first
                // operand) according to the indices in the first source
                // operand (the second operand)."  So the INDEX vector is the
                // EVEX.vvvv operand (ex[1]; register-only by encoding) and
                // the DATA is the ModRM.rm operand (ex[2]: zmm, m512, or an
                // m64bcst -- Zydis reports {1to8} on the rm operand with
                // op.size=64, which evex_load replicates at elem=8; the SDM
                // lists m64bcst for the THIRD operand only).  The low 3 bits
                // of each index qword select GLOBALLY across the whole
                // 512-bit source:
                //   TMP_DEST[63:0] := (TMP_SRC2[511:0] >> (SRC1[2:0] * 64))[63:0]
                // (VL=512 pseudo-code; SRC1 = vvvv = index, SRC2 = rm = data)
                // -- the same global mod-lanes rule kind 2 implements for
                // VPERMD (hardware-verified).  DO NOT re-introduce per-half
                // ("per-lane") indexing here: the SDM pseudo-code shifts the
                // FULL 512-bit source, so an index element >= 4 in lane 1
                // reaches across the half boundary; the per-half select
                // restart belongs to the imm8 form below, whose 2-bit fields
                // apply to BOTH halves.
                // GOTCHA: the operand ROLES are the reverse of the imm8
                // form's (there ex[1] is the data and ex[2] is the imm8), and
                // there is NO memory-index form: EVEX.vvvv is register-only,
                // so a memory third operand is always the DATA.  The
                // pre-fix emulator unconditionally took kload(ex[2]) here,
                // which on the register form died with "unsupported register
                // operand" (exit 132, kload->op_load cannot load vector
                // registers) and on the memory form silently used the first
                // qword of the 64-byte data vector as the imm8 selects.
                evex_load(cpu, d, ex[1], a, w, elem, true);
                evex_load(cpu, d, ex[2], b, w, elem, true);
                unsigned lanes = w / elem;
                for (unsigned i = 0; i < lanes; i++) {
                    uint64_t ix = 0;
                    memcpy(&ix, a + i * elem, elem);
                    uint64_t sel = ix % lanes;
                    memcpy(o + i * elem, b + sel * elem, elem);
                }
            } else {
                evex_load(cpu, d, ex[1], a, w, elem, true);
                unsigned order = (unsigned)kload(cpu, d, ex[2], 8);
                if (kind == 5) {
                    for (unsigned lane = 0; lane < w; lane += 16)
                        for (unsigned i = 0; i < 4; i++) {
                            unsigned sel = (order >> (i * 2)) & 3;
                            memcpy(o + lane + i * 4, a + lane + sel * 4, 4);
                        }
                } else {
                    for (unsigned i = 0; i < w; i += 8) {
                        // VPERMQ/VPERMPD (imm8): the four 2-bit selects index qwords
                        // WITHIN each 256-bit half, and the same selects apply to
                        // both halves: dest.q[4H + j] = src.q[4H + ((imm >> 2j) & 3)]
                        // (hardware-verified; on zmm the old code indexed imm by the
                        // global qword number, so the upper half read imm bits 8-15
                        // -- always zero -- instead of reusing the low selects).
                        unsigned sel = (order >> (((i % 32) / 8) * 2)) & 3;
                        unsigned lane = (i / 32) * 32;
                        memcpy(o + i, a + lane + sel * 8, 8);
                    }
                }
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
            o.taint = variable ? (a.taint | b.taint) : a.taint;
            evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (n < 3)
            guest_error(cpu, "perm needs 3 operands");
        unsigned elem = (kind == 0) ? 1 : (kind == 1 ? 2 : 4);
        if (kind == 2)
            elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPERMQ) ? 8 : 4;
        // The elem is the write-mask/{z}/broadcast granularity: the PD forms
        // permute QWORDS (VSHUFPD even/odd output qwords, VPERMILPD per-qword
        // control bits), the PS forms dwords. The old code used dword
        // granularity for both, so a {k1}-masked VSHUFPD/VPERMILPD merged
        // (or zeroed, or broadcast-loaded) DWORDS where hardware keeps whole
        // qwords, and a {1to8} broadcast read 16 dwords sequentially instead
        // of replicating one qword (see evex_broadcast_elem above).
        if (kind == 3)
            elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPERMILPD) ? 8 : 4;
        if (kind == 6)
            elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VSHUFPD) ? 8 : 4;
        evex_load(cpu, d, ex[1], a, w, elem, true);
        // Kind 3's second source is a CONTROL VECTOR (register/memory) in the
        // variable form, but the imm form has no second vector source: ex[2]
        // is the imm8 itself, so loading it would die with "unsupported EVEX
        // source operand". Only load it for the vector-control forms.
        if (!(kind == 3 && d.ops[ex[2]].type == ZYDIS_OPERAND_TYPE_IMMEDIATE))
            evex_load(cpu, d, ex[2], b, w, elem, true);
        if (kind == 0 || kind == 1 || kind == 2) {
            // Variable permutes (VPERMB/W/D/Q): the INDEX vector is the first
            // source, data the second: dst[i] = data[idx[i]] (verified on HW).
            unsigned idxelem = (kind == 0) ? 1 : (kind == 1 ? 2 : elem);
            unsigned lanes = w / elem;
            for (unsigned i = 0; i < lanes; i++) {
                uint64_t ix = 0;
                memcpy(&ix, a + i * idxelem, idxelem);
                uint64_t sel = ix % lanes;
                memcpy(o + i * elem, b + sel * elem, elem);
            }
        } else if (kind == 3) {
            bool is_pd = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPERMILPD);
            unsigned lane = is_pd ? 8 : 4;
            if (d.ops[ex[2]].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                // EVEX imm form (vpermilpd/ps zmm{k}{z}, m512/zmm/m64bcst,
                // imm8): what _mm512_permute_pd/ps emits. The imm bits are
                // the same rule as the VEX.256 imm form (see exec_vpermil):
                // PD consumes ONE imm bit per dest qword GLOBALLY (dest
                // qword j selects within its pair by bit j), PS restarts
                // its 2-bit pairs per 128-bit lane. The old code fell
                // through to evex_load on the immediate operand and died
                // with "unsupported EVEX source operand" (exit 132) on
                // these legal forms.
                unsigned order = (unsigned)kload(cpu, d, ex[2], 8);
                for (unsigned L = 0; L < w; L += 16) {
                    unsigned elems = 16 / lane;
                    for (unsigned i = 0; i < elems; i++) {
                        unsigned sel = is_pd ? ((order >> ((L / 8) + i)) & 1)
                                             : ((order >> (i * 2)) & 3);
                        memcpy(o + L + i * lane, a + L + sel * lane, lane);
                    }
                }
            } else {
                for (unsigned L = 0; L < w; L += 16) {
                    unsigned elems = 16 / lane;
                    for (unsigned i = 0; i < elems; i++) {
                        uint64_t cv = 0;
                        memcpy(&cv, b + L + i * lane, lane);
                        // Variable-form controls: VPERMILPS takes bits [1:0] of
                        // each control DWORD, but VPERMILPD takes BIT 1 of each
                        // control QWORD (hardware-verified on VEX.256 ymm: with
                        // src=[a0,a1,a2,a3], setting bit 1 of control q0 flips
                        // ONLY dest.q0 to a1 while dest.q1 stays a0; bit 0 and
                        // bit 2 do nothing). The imm form is different -- its
                        // bits are consecutive per dest qword (see exec_vpermil).
                        unsigned sel = (unsigned)((cv >> (is_pd ? 1 : 0)) & (elems - 1));
                        memcpy(o + L + i * lane, a + L + sel * lane, lane);
                    }
                }
            }
        } else {
            // VSHUFPS/PD EVEX: dst,src1,src2,imm.
            if (n < 4)
                guest_error(cpu, "vshuf needs 4 operands");
            VecVal c;
            evex_load(cpu, d, ex[2], c, w, elem, true);
            unsigned order = (unsigned)kload(cpu, d, ex[3], 8);
            bool is_ps = (d.insn.mnemonic == ZYDIS_MNEMONIC_VSHUFPS);
            unsigned lane = is_ps ? 4 : 8;
            for (unsigned L = 0; L < w; L += 16) {
                unsigned le = 16 / lane;
                for (unsigned i = 0; i < le; i++) {
                    if (is_ps) {
                        unsigned sel = (order >> (i * 2)) & 3;
                        const uint8_t* src = (i < 2) ? a : c;
                        memcpy(o + L + i * lane, src + L + sel * lane, lane);
                    } else {
                        // VSHUFPD dst,src1,src2,imm: same within-source rule
                        // as legacy SHUFPD (hardware-verified on VEX.256):
                        // even output qwords select within src1, odd output
                        // qwords within src2, and the imm bits index GLOBAL
                        // qword positions (upper 128-bit lane uses imm bits
                        // 2/3 at 256-bit, bits 4-7 at 512-bit -- unlike
                        // VSHUFPS which restarts its bit pairs per lane).
                        // Selecting the SOURCE by the bit instead swapped
                        // halves on imm=1/3.
                        unsigned sel = (order >> ((L / 8) + i)) & 1;
                        const uint8_t* src = (i == 0) ? a : c;
                        memcpy(o + L + i * lane, src + L + sel * lane, lane);
                    }
                }
            }
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPBLENDMB/W/D/Q + VBLENDMPS/MPD.
    static void exec_evex_blend(CPU* cpu, const Dec& d) {
        unsigned w = evex_width(cpu, d);
        unsigned elem = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPBLENDMW: elem = 2; break;
        case ZYDIS_MNEMONIC_VPBLENDMD:
        case ZYDIS_MNEMONIC_VBLENDMPS: elem = 4; break;
        case ZYDIS_MNEMONIC_VPBLENDMQ:
        case ZYDIS_MNEMONIC_VBLENDMPD: elem = 8; break;
        default: elem = 1; break;
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "blend needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        // Blend selects per the write mask itself (no separate dest merge):
        // k[i]=1 takes b, else a. {z} zeroes the a side.
        for (unsigned i = 0; i < w / elem; i++) {
            if ((kbits >> i) & 1)
                memcpy(o + i * elem, b + i * elem, elem);
            else if (zeroing)
                memset(o + i * elem, 0, elem);
            else
                memcpy(o + i * elem, a + i * elem, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, ~0ULL, false);
        cpu->rip = next_rip(cpu, d);
    }

// --- EVEX converts / misc ----------------------------------------------------

    static void exec_evex_pmovsx(CPU* cpu, const Dec& d, unsigned s_lane, unsigned d_lane,
                                 bool is_signed) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex pmovsx needs 2 operands");
        VecVal a, o, old;
        // Source occupies w*d_lane/s_lane... actually source width = w*s_lane/d_lane.
        unsigned sw = w * s_lane / d_lane;
        evex_load(cpu, d, ex[1], a, sw > MAX_VEC_BYTES ? MAX_VEC_BYTES : sw, s_lane);
        memset(o, 0, w);
        for (unsigned i = 0; i < w / d_lane; i++) {
            uint64_t v = 0;
            memcpy(&v, a + i * s_lane, s_lane);
            uint64_t r = 0;
            if (is_signed) {
                if (s_lane == 1)
                    r = (uint64_t)(int64_t)(int8_t)v;
                else if (s_lane == 2)
                    r = (uint64_t)(int64_t)(int16_t)v;
                else
                    r = (uint64_t)(int64_t)(int32_t)v;
            } else {
                r = v;
            }
            memcpy(o + i * d_lane, &r, d_lane);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / d_lane, zeroing);
        o.taint = a.taint;
        evex_store(cpu, d, ex[0], o, old, w, d_lane, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// Down-convert with truncation (VPMOVDB/DW/QB/QD/QW) or saturation
// (VPMOVSDB/SDW/SQB/SQD/SQW signed, VPMOVUSDB/... unsigned). Zen 5-probed
// ground truth (projects/zegarmistrz probes, 2026-11-28):
//
//   - The SOURCE is the full EVEX vector (sw = vector length). The result is
//     sw/s_lane elements of d_lane bytes: dw = lanes*d_lane bytes -- HALF the
//     source for the 2:1 converts, quarter for the 4:1, eighth for the 8:1.
//     MEMORY dests store EXACTLY dw bytes (vpmovdw %ymm,mem stores 16 bytes,
//     not 32; the old code stored 2x the architectural extent, trailing
//     zeros/garbage from the register image). REGISTER dests get dw bytes
//     and every bit above them is zeroed (the converted result is a smaller
//     vector class; e.g. VPMOVDW ymm1, zmm2 writes all 32 bytes of ymm1 and
//     zeroes zmm1[511:256], while the EVEX.128 form writes 8 bytes of xmm1
//     and zeroes xmm1[127:8] and the views above).
//   - Truncation (sat == 0, incl. VPMOVWB despite its WB naming): r = low
//     bits of the source (vpmovwb %ymm of words 00ff,0100,7fff,8000 stores
//     ff,00,ff,00).
//   - Signed saturation (sat > 0): source lanes are SIGNED, clamped to the
//     SIGNED range of the narrow type (negative overflow -> 0x80/0x8000/
//     0x80000000, positive overflow -> 0x7f/0x7fff/0x7fffffff).
//   - Unsigned saturation (sat < 0): source lanes are UNSIGNED, clamped to
//     [0, 2^(8*d_lane)-1] (vpmovuswb of word 0x8000 stores 0xff, vpmovusdb
//     of dword 0xffffffff stores 0xff -- there is NO negative->0 rule; the
//     old code sign-tested the source and zeroed those lanes).
    static void exec_evex_pmov_down(CPU* cpu, const Dec& d, unsigned s_lane,
                                    unsigned d_lane, int sat) {
        unsigned sw = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex pmov-down needs 2 operands");
        unsigned lanes = sw / s_lane;
        unsigned dw = lanes * d_lane;
        VecVal a, o, old;
        evex_load(cpu, d, ex[1], a, sw, s_lane);
        memset(o, 0, dw);
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t v = 0;
            memcpy(&v, a + i * s_lane, s_lane);
            uint64_t r = v;
            if (sat > 0) {
                // Signed saturation: clamp to the narrow type's signed range.
                int64_t sv = 0;
                if (s_lane == 1)
                    sv = (int8_t)v;
                else if (s_lane == 2)
                    sv = (int16_t)v;
                else if (s_lane == 4)
                    sv = (int32_t)v;
                else
                    sv = (int64_t)v;
                int64_t lo = 0, hi = 0;
                if (d_lane == 1) {
                    lo = -128;
                    hi = 127;
                } else if (d_lane == 2) {
                    lo = -32768;
                    hi = 32767;
                } else {
                    // GOTCHA: 0x80000000LL is POSITIVE 2^31 as an int64; the
                    // low bound must be -2^31 (the old code wrote the sign
                    // wrong, making lo > hi, and then every value clamped to
                    // +0x7fffffff -- negative overflow included).
                    lo = INT64_C(-2147483648);
                    hi = INT64_C(2147483647);
                }
                if (sv < lo)
                    sv = lo;
                if (sv > hi)
                    sv = hi;
                r = (uint64_t)sv;
            } else if (sat < 0) {
                // Unsigned saturation: the source is unsigned; only clamp UP
                // to the narrow type's maximum.
                uint64_t hi = (d_lane == 1) ? 0xff
                              : (d_lane == 2) ? 0xffff
                              : (d_lane == 4) ? 0xffffffff
                                              : 0xffffffffffffffffULL;
                if (v > hi)
                    r = hi;
            }
            memcpy(o + i * d_lane, &r, d_lane);
        }
        evex_old(cpu, d, ex[0], old, dw);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        o.taint = a.taint;
        evex_store(cpu, d, ex[0], o, old, dw, d_lane, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPMOVM2B/W/D/Q (mask -> vector) and VPMOVB2M/W2M/D2M/Q2M (vector -> mask).
    static void exec_evex_movm(CPU* cpu, const Dec& d, bool to_vec) {
        unsigned elem = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPMOVM2W:
        case ZYDIS_MNEMONIC_VPMOVW2M: elem = 2; break;
        case ZYDIS_MNEMONIC_VPMOVM2D:
        case ZYDIS_MNEMONIC_VPMOVD2M: elem = 4; break;
        case ZYDIS_MNEMONIC_VPMOVM2Q:
        case ZYDIS_MNEMONIC_VPMOVQ2M: elem = 8; break;
        default: elem = 1; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "movm needs 2 operands");
        unsigned lanes = w / elem;
        if (to_vec) {
            // Mask source: last explicit k-reg (rescan; evex_explicit may have
            // skipped it when it equals the write mask).
            int k = -1;
            for (int i = 0; i < d.insn.operand_count; i++) {
                if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                    continue;
                if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    int kk;
                    if (reg_to_opmask(d.ops[i].reg.value, kk))
                        k = kk;
                }
            }
            uint64_t bits = (k >= 0) ? cpu->opmask[k] : 0;
            if (k < 0) {
                const auto& sop = d.ops[ex[1]];
                int kk;
                if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    reg_to_opmask(sop.reg.value, kk))
                    bits = cpu->opmask[kk];
                else
                    bits = kload(cpu, d, ex[1], 64);
            }
            VecVal o, old;
            for (unsigned i = 0; i < lanes; i++)
                memset(o + i * elem, ((bits >> i) & 1) ? 0xff : 0, elem);
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
            // The materialized vector derives from the k register: propagate the
            // k-register's taint (clean for k0/absent mask).
            o.taint.clear();
            if (k >= 0)
                o.taint = cpu->opmask_taint[k];
            else {
                const auto& sop = d.ops[ex[1]];
                int kk;
                if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    reg_to_opmask(sop.reg.value, kk))
                    o.taint = cpu->opmask_taint[kk];
            }
            evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        VecVal a;
        evex_load(cpu, d, ex[1], a, w, elem);
        uint64_t res = 0;
        // Zen 5-probed (2026-11-28): the vector->mask converts extract each
        // element's MOST SIGNIFICANT BIT (a sign test), not an != 0 test:
        // vpmovb2m of bytes {12,00,00,00,ff,...} yields exactly the bytes
        // with bit7 set (bits 4,12,...), vpmovw2m the words with bit15,
        // vpmovd2m the dwords with bit31, vpmovq2m the qwords with bit63.
        uint64_t msb = (elem >= 64) ? (1ULL << 63) : (1ULL << (elem * 8 - 1));
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t v = 0;
            memcpy(&v, a + i * elem, elem);
            if (v & msb)
                res |= (1ULL << i);
        }
        // Vector -> mask: the source vector's taint (plus the merged old
        // destination mask's taint under the write mask) lands in the k register.
        kstore(cpu, d, ex[0], res, 64, a.taint | evex_write_mask_taint(cpu, d));
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_popcnt_lzcnt(CPU* cpu, const Dec& d, bool is_lzcnt) {
        unsigned elem = 4;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPOPCNTB: elem = 1; break;
        case ZYDIS_MNEMONIC_VPOPCNTW: elem = 2; break;
        case ZYDIS_MNEMONIC_VPOPCNTQ:
        case ZYDIS_MNEMONIC_VPLZCNTQ: elem = 8; break;
        default: elem = 4; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "popcnt needs 2 operands");
        VecVal a, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t v = 0;
            memcpy(&v, a + i, elem);
            uint64_t r = 0;
            if (!is_lzcnt) {
                r = (uint64_t)__builtin_popcountll(v & (elem >= 8 ? ~0ULL : ((1ULL << (elem * 8)) - 1)));
            } else {
                if (v == 0)
                    r = elem * 8;
                else if (elem == 8)
                    r = (uint64_t)__builtin_clzll(v);
                else if (elem == 4)
                    r = (uint64_t)__builtin_clz((unsigned)v);
                else
                    r = (uint64_t)(elem * 8 - 1 - (63 - __builtin_clzll(v)));
            }
            memcpy(o + i, &r, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_vpabs(CPU* cpu, const Dec& d) {
        unsigned elem = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPABSW: elem = 2; break;
        case ZYDIS_MNEMONIC_VPABSD: elem = 4; break;
        case ZYDIS_MNEMONIC_VPABSQ: elem = 8; break;
        default: elem = 1; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "vpabs needs 2 operands");
        VecVal a, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t v = 0;
            memcpy(&v, a + i, elem);
            uint64_t r = v;
            if (elem == 1 && (int8_t)v < 0)
                r = (uint8_t)(-(int8_t)v);
            else if (elem == 2 && (int16_t)v < 0)
                r = (uint16_t)(-(int16_t)v);
            else if (elem == 4 && (int32_t)v < 0)
                r = (uint32_t)(-(int32_t)v);
            else if (elem == 8 && (int64_t)v < 0)
                r = (uint64_t)(-(int64_t)v);
            memcpy(o + i, &r, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VP2INTERSECTD/Q: second result goes to the write-mask register (the {k}
// operand, k0 = discard). Explicit ops are [k-dst, src1, src2].
    static void exec_evex_p2intersect(CPU* cpu, const Dec& d) {
        unsigned elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VP2INTERSECTQ) ? 8 : 4;
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "vp2intersect needs 3 operands");
        VecVal a, b;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        unsigned lanes = w / elem;
        uint64_t k1 = 0, k2 = 0;
        for (unsigned i = 0; i < lanes; i++) {
            for (unsigned j = 0; j < lanes; j++) {
                if (memcmp(a + i * elem, b + j * elem, elem) == 0) {
                    k1 |= (1ULL << i);
                    k2 |= (1ULL << j);
                }
            }
        }
        // Both produced masks derive from the compared vectors: their taint
        // lands in the k-register sidecars (write-mask result included).
        kstore(cpu, d, ex[0], k1, 64, a.taint | b.taint);
        int dk = -1;
        if (reg_to_opmask(d.insn.avx.mask.reg, dk) && dk != 0) {
            cpu->opmask[dk] = k2;
            cpu->opmask_taint[dk] = a.taint | b.taint;
        }
        cpu->rip = next_rip(cpu, d);
    }

// EVEX punpck/pshufb/palignr/pblendvb forms (element-wise, masked).
    static void exec_evex_unpack(CPU* cpu, const Dec& d, int kind) {
        // kind 0=punpckl/h (elem from mnemonic) 1=pshufb 2=palignr 3=pblendvb
        // The elem is the write-mask/{z}/broadcast granularity AND the
        // interleave element: the PS unpacks permute DWORDS (elem 4) -- the
        // old default 8 conflated them with the QDQ/PD unpacks, so EVEX
        // vunpcklps/hps interleaved qwords (dest = [a.d0,a.d1,b.d0,b.d1]
        // instead of [a.d0,b.d0,a.d1,b.d1]) and a {1to16} broadcast tripped
        // the "impossible EVEX broadcast element size" check on legal code.
        // The byte forms (pshufb/palignr/pblendvb) are byte-granular for the
        // same reason (their masks merge bytes).
        unsigned elem = 1;
        bool high = false;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPUNPCKLBW:
        case ZYDIS_MNEMONIC_VPUNPCKHBW: elem = 1; break;
        case ZYDIS_MNEMONIC_VPUNPCKLWD:
        case ZYDIS_MNEMONIC_VPUNPCKHWD: elem = 2; break;
        case ZYDIS_MNEMONIC_VPUNPCKLDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHDQ:
        case ZYDIS_MNEMONIC_VUNPCKLPS:
        case ZYDIS_MNEMONIC_VUNPCKHPS: elem = 4; break;
        case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        case ZYDIS_MNEMONIC_VUNPCKLPD:
        case ZYDIS_MNEMONIC_VUNPCKHPD: elem = 8; break;
        default:
            if (kind == 0)
                guest_error(cpu, "evex unpack: unknown element granularity");
            elem = 1;
            break;
        }
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPUNPCKHBW:
        case ZYDIS_MNEMONIC_VPUNPCKHWD:
        case ZYDIS_MNEMONIC_VPUNPCKHDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        case ZYDIS_MNEMONIC_VUNPCKHPS:
        case ZYDIS_MNEMONIC_VUNPCKHPD: high = true; break;
        default: break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex unpack needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem, true);
        evex_load(cpu, d, ex[2], b, w, elem, true);
        if (kind == 0) {
            for (unsigned lane = 0; lane < w; lane += 16) {
                unsigned half = 8 / elem;
                for (unsigned i = 0; i < half; i++) {
                    memcpy(o + lane + 2 * i * elem, a + lane + (high ? 8 : 0) + i * elem, elem);
                    memcpy(o + lane + (2 * i + 1) * elem, b + lane + (high ? 8 : 0) + i * elem, elem);
                }
            }
        } else if (kind == 1) {
            for (unsigned i = 0; i < w; i++) {
                uint8_t sel = b[i];
                o[i] = (sel & 0x80) ? 0 : a[(i & ~15) | (sel & 15)];
            }
        } else if (kind == 2) {
            unsigned cnt = (unsigned)kload(cpu, d, ex[3], 8);
            for (unsigned lane = 0; lane < w; lane += 16) {
                for (unsigned i = 0; i < 16; i++) {
                    unsigned src = i + cnt;
                    o[lane + i] = (src < 32) ? (src < 16 ? b[lane + src] : a[lane + src - 16]) : 0;
                }
            }
        } else {
            // pblendvb EVEX: mask from implicit XMM0.
            for (unsigned i = 0; i < w; i++)
                o[i] = (cpu->xmm[0].bytes[i] & 0x80) ? b[i] : a[i];
            o.taint = a.taint | b.taint | cpu->xmm[0].taint;
        }
        unsigned melem = 1;
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / melem, zeroing);
        if (kind != 3)
            o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, melem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// --- gathers / scatters / maskmov --------------------------------------------

    static bool mn_starts_with(ZydisMnemonic m, const char* prefix) {
        const char* s = ZydisMnemonicGetString(m);
        if (!s)
            return false;
        while (*prefix) {
            char a = *prefix++, b = *s++;
            if (a >= 'A' && a <= 'Z')
                a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z')
                b = (char)(b + 32);
            if (a != b)
                return false;
        }
        return true;
    }

// Shared VSIB address computation. Returns base; fills index vector id.
    static uint64_t vsib_base(CPU* cpu, const ZydisDecodedOperand& mop, int& vidx) {
        if (mop.mem.index == ZYDIS_REGISTER_NONE)
            guest_error(cpu, "gather/scatter needs a vector index");
        int vw;
        if (!reg_to_vec(mop.mem.index, vidx, vw))
            guest_error(cpu, "bad gather/scatter index register");
        if (cpu->xmm[vidx].taint.cannot_index)
            guest_error(cpu, "tainted (cannot-index) gather/scatter index",
                        0, poison_history_of(cpu->xmm[vidx].taint));
        uint64_t base = 0;
        if (mop.mem.base != ZYDIS_REGISTER_NONE) {
            int idx, size, shift;
            if (!reg_to_gpr(mop.mem.base, idx, size, shift))
                guest_error(cpu, "bad gather/scatter base register");
            if (cpu->gpr[idx].taint.cannot_index)
                guest_error(cpu, "tainted (cannot-index) gather/scatter base",
                            0, poison_history_of(cpu->gpr[idx].taint));
            base = cpu->gpr[idx].val;
        }
        return base;
    }

    static void exec_evex_gather(CPU* cpu, const Dec& d, unsigned idx_elem,
                                 unsigned data_elem) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        // Explicit ops: [dst-reg, vsib-mem].
        int dsti = -1, memi = -1;
        for (int i = 0; i < n; i++) {
            if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_REGISTER && dsti < 0)
                dsti = ex[i];
            else if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_MEMORY)
                memi = ex[i];
        }
        if (dsti < 0 || memi < 0)
            guest_error(cpu, "bad gather operands");
        // §4.7: the EVEX gather mask (k register) decides which lanes are
        // touched, so a tainted mask is a var-time leak (KNOWN, all modes).
        check_evex_mem_mask(cpu, d);
        unsigned lanes = w / data_elem;
        VecVal o, old;
        evex_old(cpu, d, dsti, old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        uint64_t all_g = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
        if ((kbits & all_g) == 0) {
            // Fully masked: no lanes enabled, no faults (including index/base
            // taint) and no mem taint. Dest merges old (or zeroes).
            VecVal tmp;
            if (zeroing)
                tmp.clear();
            else
                tmp = old;
            // evex_store with empty mask preserves old/clears correctly for taint.
            evex_store(cpu, d, dsti, tmp, old, w, data_elem, kbits, zeroing);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        const auto& mop = d.ops[memi];
        int vidx = 0;
        uint64_t base = vsib_base(cpu, mop, vidx);
        int64_t disp = mop.mem.disp.has_displacement ? mop.mem.disp.value : 0;
        uint64_t scale = mop.mem.scale ? mop.mem.scale : 1;
        VecVal idxb;
        memcpy(idxb, cpu->xmm[vidx].bytes, MAX_VEC_BYTES);
        // Per-element precise: only enabled lanes fault/taint. Index taint
        // contributes only if some lane enabled; mem taint ORed per enabled lane.
        uint64_t all = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
        bool any_enabled = ((kbits & all) != 0);
        Taint idx_taint;
        if (any_enabled)
            idx_taint = cpu->xmm[vidx].taint;
        Taint mem_taint;
        for (unsigned i = 0; i < lanes; i++) {
            if ((kbits >> i) & 1) {
                uint64_t ix = 0;
                memcpy(&ix, idxb + i * idx_elem, idx_elem);
                if (idx_elem == 4)
                    ix = (uint64_t)(int32_t)ix; // sign-extend dword indices
                else
                    ix = (uint64_t)(int64_t)ix;
                uint64_t addr = base + ix * scale + (uint64_t)disp;
                uint8_t tmp[8];
                mem_load_bytes(cpu, addr, tmp, data_elem);
                Taint t;
                mem_get_taint(addr, data_elem, &t);
                mem_taint |= t;
                memcpy(o + i * data_elem, tmp, data_elem);
            } else if (zeroing) {
                memset(o + i * data_elem, 0, data_elem);
            } else {
                memcpy(o + i * data_elem, old + i * data_elem, data_elem);
            }
        }
        Taint src_taint = idx_taint | mem_taint;
        if (zeroing)
            o.taint = any_enabled ? src_taint : Taint();
        else
            o.taint = any_enabled ? (old.taint | src_taint) : old.taint;
        evex_store(cpu, d, dsti, o, old, w, data_elem, ~0ULL, false);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_evex_scatter(CPU* cpu, const Dec& d, unsigned idx_elem,
                                  unsigned data_elem) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        // Explicit ops: [vsib-mem, src-reg].
        int dsti = -1, srci = -1;
        for (int i = 0; i < n; i++) {
            if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_MEMORY && dsti < 0)
                dsti = ex[i];
            else if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_REGISTER)
                srci = ex[i];
        }
        if (dsti < 0 || srci < 0)
            guest_error(cpu, "bad scatter operands");
        // §4.7: the scatter mask (k register) decides which lanes are written,
        // so a tainted mask is a var-time leak (KNOWN, all modes).
        check_evex_mem_mask(cpu, d);
        unsigned lanes = w / data_elem;
        bool zeroing_s = false;
        uint64_t kbits_s = evex_mask(cpu, d, lanes, zeroing_s);
        uint64_t all_s = (lanes >= 64) ? ~0ULL : ((lanes == 0) ? 0 : ((1ULL << lanes) - 1));
        if ((kbits_s & all_s) == 0) {
            // Fully masked scatter: no stores, no faults (including index/base).
            cpu->rip = next_rip(cpu, d);
            return;
        }
        const auto& mop = d.ops[dsti];
        int vidx = 0;
        uint64_t base = vsib_base(cpu, mop, vidx);
        int64_t disp = mop.mem.disp.has_displacement ? mop.mem.disp.value : 0;
        uint64_t scale = mop.mem.scale ? mop.mem.scale : 1;
        VecVal src;
        evex_load(cpu, d, srci, src, w, data_elem);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        (void)zeroing;
        VecVal idxb;
        memcpy(idxb, cpu->xmm[vidx].bytes, MAX_VEC_BYTES);
        for (unsigned i = 0; i < lanes; i++) {
            if ((kbits >> i) & 1) {
                uint64_t ix = 0;
                memcpy(&ix, idxb + i * idx_elem, idx_elem);
                if (idx_elem == 4)
                    ix = (uint64_t)(int32_t)ix;
                else
                    ix = (uint64_t)(int64_t)ix;
                uint64_t addr = base + ix * scale + (uint64_t)disp;
                mem_store_bytes(cpu, addr, src + i * data_elem, data_elem);
                note_store_op(cpu, addr, data_elem, src.taint);
            }
        }
        cpu->rip = next_rip(cpu, d);
    }

// VEX legacy gathers: VGATHERDPS/DPD/QPS/QPD (mask in a vector register,
// MSB per mask element; completed elements clear their mask bit).
    static void exec_vex_gather(CPU* cpu, const Dec& d, unsigned idx_elem,
                                unsigned data_elem) {
        int ex[5];
        int n = evex_explicit(d, ex);
        // ops: [dst, vsib-mem, mask-vec].
        int dsti = -1, memi = -1, maski = -1;
        for (int i = 0; i < n; i++) {
            if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_REGISTER && dsti < 0)
                dsti = ex[i];
            else if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_MEMORY)
                memi = ex[i];
            else if (d.ops[ex[i]].type == ZYDIS_OPERAND_TYPE_REGISTER)
                maski = ex[i];
        }
        if (dsti < 0 || memi < 0 || maski < 0)
            guest_error(cpu, "bad vex gather operands");
        unsigned w = d.ops[dsti].size / 8;
        if (w != 16 && w != 32)
            guest_error(cpu, "bad vex gather width");
        const auto& mop = d.ops[memi];
        int vidx = 0;
        uint64_t base = vsib_base(cpu, mop, vidx);
        int64_t disp = mop.mem.disp.has_displacement ? mop.mem.disp.value : 0;
        uint64_t scale = mop.mem.scale ? mop.mem.scale : 1;
        int didx, dw, midx, mw;
        if (!reg_to_vec(d.ops[dsti].reg.value, didx, dw) ||
            !reg_to_vec(d.ops[maski].reg.value, midx, mw))
            guest_error(cpu, "bad vex gather registers");
        unsigned lanes = w / data_elem;
        unsigned step = data_elem; // mask elements match data width
        // Per-element precise: only enabled lanes fault/taint.
        Taint dest_taint = cpu->xmm[didx].taint;
        Taint mask_taint = cpu->xmm[midx].taint;
        Taint idx_taint = cpu->xmm[vidx].taint;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t mb = 0;
            memcpy(&mb, cpu->xmm[midx].bytes + i * step, step);
            bool enabled = (mb >> (step * 8 - 1)) & 1;
            if (!enabled)
                continue;
            uint64_t ix = 0;
            memcpy(&ix, cpu->xmm[vidx].bytes + i * idx_elem, idx_elem);
            if (idx_elem == 4)
                ix = (uint64_t)(int32_t)ix;
            else
                ix = (uint64_t)(int64_t)ix;
            uint64_t addr = base + ix * scale + (uint64_t)disp;
            uint8_t tmp[8];
            mem_load_bytes(cpu, addr, tmp, data_elem);
            Taint t;
            mem_get_taint(addr, data_elem, &t);
            dest_taint |= mask_taint | idx_taint | t;
            memcpy(cpu->xmm[didx].bytes + i * data_elem, tmp, data_elem);
            memset(cpu->xmm[midx].bytes + i * step, 0, step);
        }
        // Mask register taint: completed elements cleared, but overall mask
        // taint persists? Completed lanes cleared to zero (clean for those lanes),
        // but with whole-vector Taint, preserve mask taint if any lane remains?
        // Conservative: keep original mask taint (clearing is per-lane zeroing,
        // but taint whole). Dest gains OR above.
        cpu->xmm[didx].taint = dest_taint;
        cpu->rip = next_rip(cpu, d);
    }

// VMASKMOVPS/PD + VPMASKMOVD/Q (VEX). Masked element MSB decides;
// faults only on enabled elements; no fault for disabled ones.
    static void exec_maskmov(CPU* cpu, const Dec& d) {
        unsigned elem = 4;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VMASKMOVPD:
        case ZYDIS_MNEMONIC_VPMASKMOVQ: elem = 8; break;
        default: elem = 4; break;
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "maskmov needs 3 operands");
        bool is_store = (d.ops[ex[0]].type == ZYDIS_OPERAND_TYPE_MEMORY);
        uint64_t addr = 0;
        VecVal data, mask;
        unsigned w = 0;
        if (is_store) {
            // [mem, mask, src]. Per-element precise: only enabled elements
            // fault (mem_check via mem_store_bytes) and gain taint.
            addr = resolve_mem(cpu, d.ops[ex[0]], cpu->rip + d.insn.length);
            w = d.ops[ex[2]].size / 8;
            if (w != 16 && w != 32)
                guest_error(cpu, "bad maskmov width");
            vec_load_bytes(cpu, d, ex[1], mask, w);
            vec_load_bytes(cpu, d, ex[2], data, w);
            Taint src_taint = mask.taint | data.taint;
            for (unsigned i = 0; i < w; i += elem) {
                uint64_t mv = 0;
                memcpy(&mv, mask + i, elem);
                if ((mv >> (elem * 8 - 1)) & 1) {
                    mem_store_bytes(cpu, addr + i, data + i, elem);
                    note_store_op(cpu, addr + i, elem, src_taint);
                }
            }
        } else {
            // [dst, mask, mem]. Only enabled elements fault/taint.
            addr = resolve_mem(cpu, d.ops[ex[2]], cpu->rip + d.insn.length);
            w = d.ops[ex[0]].size / 8;
            if (w != 16 && w != 32)
                guest_error(cpu, "bad maskmov width");
            vec_load_bytes(cpu, d, ex[1], mask, w);
            VecVal old;
            vec_load_bytes(cpu, d, ex[0], old, w);
            // Preserve old dest taint where known: re-read below.
            VecVal out;
            memcpy(out.bytes, old.bytes, w);
            out.taint = old.taint;
            // Fetch current dest taint via register lookup.
            int didx = 0, dw = 0;
            Taint dest_taint;
            if (d.ops[ex[0]].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                reg_to_vec(d.ops[ex[0]].reg.value, didx, dw)) {
                dest_taint = cpu->xmm[didx].taint;
                out.taint = dest_taint;
            } else {
                dest_taint = old.taint;
            }
            for (unsigned i = 0; i < w; i += elem) {
                uint64_t mv = 0;
                memcpy(&mv, mask + i, elem);
                if ((mv >> (elem * 8 - 1)) & 1) {
                    mem_load_bytes(cpu, addr + i, out + i, elem);
                    Taint t;
                    mem_get_taint(addr + i, elem, &t);
                    dest_taint |= mask.taint | t;
                }
            }
            out.taint = dest_taint;
            vec_store_bytes(cpu, d, ex[0], out, w, true, w);
        }
        cpu->rip = next_rip(cpu, d);
    }

// --- AES / PCLMULQDQ / GFNI / SHA --------------------------------------------
// Implemented with host AES-NI/SHA-NI intrinsics (inline machine
// instructions, per-function target attributes so the base build stays
// portable). 128-bit lanes are processed independently for the 256/512-bit
// VAES/VPCLMULQDQ forms.

    __attribute__((target("sse4.1,aes"))) static inline __m128i aes_keygenassist_lane(
        __m128i state, unsigned imm) {
        switch (imm & 0xff) {
        case 0: return _mm_aeskeygenassist_si128(state, 0);
        case 1: return _mm_aeskeygenassist_si128(state, 1);
        case 2: return _mm_aeskeygenassist_si128(state, 2);
        case 3: return _mm_aeskeygenassist_si128(state, 3);
        case 4: return _mm_aeskeygenassist_si128(state, 4);
        case 5: return _mm_aeskeygenassist_si128(state, 5);
        case 6: return _mm_aeskeygenassist_si128(state, 6);
        case 7: return _mm_aeskeygenassist_si128(state, 7);
        case 8: return _mm_aeskeygenassist_si128(state, 8);
        case 9: return _mm_aeskeygenassist_si128(state, 9);
        case 10: return _mm_aeskeygenassist_si128(state, 10);
        case 11: return _mm_aeskeygenassist_si128(state, 11);
        case 12: return _mm_aeskeygenassist_si128(state, 12);
        case 13: return _mm_aeskeygenassist_si128(state, 13);
        case 14: return _mm_aeskeygenassist_si128(state, 14);
        case 15: return _mm_aeskeygenassist_si128(state, 15);
        case 16: return _mm_aeskeygenassist_si128(state, 16);
        case 17: return _mm_aeskeygenassist_si128(state, 17);
        case 18: return _mm_aeskeygenassist_si128(state, 18);
        case 19: return _mm_aeskeygenassist_si128(state, 19);
        case 20: return _mm_aeskeygenassist_si128(state, 20);
        case 21: return _mm_aeskeygenassist_si128(state, 21);
        case 22: return _mm_aeskeygenassist_si128(state, 22);
        case 23: return _mm_aeskeygenassist_si128(state, 23);
        case 24: return _mm_aeskeygenassist_si128(state, 24);
        case 25: return _mm_aeskeygenassist_si128(state, 25);
        case 26: return _mm_aeskeygenassist_si128(state, 26);
        case 27: return _mm_aeskeygenassist_si128(state, 27);
        case 28: return _mm_aeskeygenassist_si128(state, 28);
        case 29: return _mm_aeskeygenassist_si128(state, 29);
        case 30: return _mm_aeskeygenassist_si128(state, 30);
        case 31: return _mm_aeskeygenassist_si128(state, 31);
        case 32: return _mm_aeskeygenassist_si128(state, 32);
        case 33: return _mm_aeskeygenassist_si128(state, 33);
        case 34: return _mm_aeskeygenassist_si128(state, 34);
        case 35: return _mm_aeskeygenassist_si128(state, 35);
        case 36: return _mm_aeskeygenassist_si128(state, 36);
        case 37: return _mm_aeskeygenassist_si128(state, 37);
        case 38: return _mm_aeskeygenassist_si128(state, 38);
        case 39: return _mm_aeskeygenassist_si128(state, 39);
        case 40: return _mm_aeskeygenassist_si128(state, 40);
        case 41: return _mm_aeskeygenassist_si128(state, 41);
        case 42: return _mm_aeskeygenassist_si128(state, 42);
        case 43: return _mm_aeskeygenassist_si128(state, 43);
        case 44: return _mm_aeskeygenassist_si128(state, 44);
        case 45: return _mm_aeskeygenassist_si128(state, 45);
        case 46: return _mm_aeskeygenassist_si128(state, 46);
        case 47: return _mm_aeskeygenassist_si128(state, 47);
        case 48: return _mm_aeskeygenassist_si128(state, 48);
        case 49: return _mm_aeskeygenassist_si128(state, 49);
        case 50: return _mm_aeskeygenassist_si128(state, 50);
        case 51: return _mm_aeskeygenassist_si128(state, 51);
        case 52: return _mm_aeskeygenassist_si128(state, 52);
        case 53: return _mm_aeskeygenassist_si128(state, 53);
        case 54: return _mm_aeskeygenassist_si128(state, 54);
        case 55: return _mm_aeskeygenassist_si128(state, 55);
        case 56: return _mm_aeskeygenassist_si128(state, 56);
        case 57: return _mm_aeskeygenassist_si128(state, 57);
        case 58: return _mm_aeskeygenassist_si128(state, 58);
        case 59: return _mm_aeskeygenassist_si128(state, 59);
        case 60: return _mm_aeskeygenassist_si128(state, 60);
        case 61: return _mm_aeskeygenassist_si128(state, 61);
        case 62: return _mm_aeskeygenassist_si128(state, 62);
        case 63: return _mm_aeskeygenassist_si128(state, 63);
        case 64: return _mm_aeskeygenassist_si128(state, 64);
        case 65: return _mm_aeskeygenassist_si128(state, 65);
        case 66: return _mm_aeskeygenassist_si128(state, 66);
        case 67: return _mm_aeskeygenassist_si128(state, 67);
        case 68: return _mm_aeskeygenassist_si128(state, 68);
        case 69: return _mm_aeskeygenassist_si128(state, 69);
        case 70: return _mm_aeskeygenassist_si128(state, 70);
        case 71: return _mm_aeskeygenassist_si128(state, 71);
        case 72: return _mm_aeskeygenassist_si128(state, 72);
        case 73: return _mm_aeskeygenassist_si128(state, 73);
        case 74: return _mm_aeskeygenassist_si128(state, 74);
        case 75: return _mm_aeskeygenassist_si128(state, 75);
        case 76: return _mm_aeskeygenassist_si128(state, 76);
        case 77: return _mm_aeskeygenassist_si128(state, 77);
        case 78: return _mm_aeskeygenassist_si128(state, 78);
        case 79: return _mm_aeskeygenassist_si128(state, 79);
        case 80: return _mm_aeskeygenassist_si128(state, 80);
        case 81: return _mm_aeskeygenassist_si128(state, 81);
        case 82: return _mm_aeskeygenassist_si128(state, 82);
        case 83: return _mm_aeskeygenassist_si128(state, 83);
        case 84: return _mm_aeskeygenassist_si128(state, 84);
        case 85: return _mm_aeskeygenassist_si128(state, 85);
        case 86: return _mm_aeskeygenassist_si128(state, 86);
        case 87: return _mm_aeskeygenassist_si128(state, 87);
        case 88: return _mm_aeskeygenassist_si128(state, 88);
        case 89: return _mm_aeskeygenassist_si128(state, 89);
        case 90: return _mm_aeskeygenassist_si128(state, 90);
        case 91: return _mm_aeskeygenassist_si128(state, 91);
        case 92: return _mm_aeskeygenassist_si128(state, 92);
        case 93: return _mm_aeskeygenassist_si128(state, 93);
        case 94: return _mm_aeskeygenassist_si128(state, 94);
        case 95: return _mm_aeskeygenassist_si128(state, 95);
        case 96: return _mm_aeskeygenassist_si128(state, 96);
        case 97: return _mm_aeskeygenassist_si128(state, 97);
        case 98: return _mm_aeskeygenassist_si128(state, 98);
        case 99: return _mm_aeskeygenassist_si128(state, 99);
        case 100: return _mm_aeskeygenassist_si128(state, 100);
        case 101: return _mm_aeskeygenassist_si128(state, 101);
        case 102: return _mm_aeskeygenassist_si128(state, 102);
        case 103: return _mm_aeskeygenassist_si128(state, 103);
        case 104: return _mm_aeskeygenassist_si128(state, 104);
        case 105: return _mm_aeskeygenassist_si128(state, 105);
        case 106: return _mm_aeskeygenassist_si128(state, 106);
        case 107: return _mm_aeskeygenassist_si128(state, 107);
        case 108: return _mm_aeskeygenassist_si128(state, 108);
        case 109: return _mm_aeskeygenassist_si128(state, 109);
        case 110: return _mm_aeskeygenassist_si128(state, 110);
        case 111: return _mm_aeskeygenassist_si128(state, 111);
        case 112: return _mm_aeskeygenassist_si128(state, 112);
        case 113: return _mm_aeskeygenassist_si128(state, 113);
        case 114: return _mm_aeskeygenassist_si128(state, 114);
        case 115: return _mm_aeskeygenassist_si128(state, 115);
        case 116: return _mm_aeskeygenassist_si128(state, 116);
        case 117: return _mm_aeskeygenassist_si128(state, 117);
        case 118: return _mm_aeskeygenassist_si128(state, 118);
        case 119: return _mm_aeskeygenassist_si128(state, 119);
        case 120: return _mm_aeskeygenassist_si128(state, 120);
        case 121: return _mm_aeskeygenassist_si128(state, 121);
        case 122: return _mm_aeskeygenassist_si128(state, 122);
        case 123: return _mm_aeskeygenassist_si128(state, 123);
        case 124: return _mm_aeskeygenassist_si128(state, 124);
        case 125: return _mm_aeskeygenassist_si128(state, 125);
        case 126: return _mm_aeskeygenassist_si128(state, 126);
        case 127: return _mm_aeskeygenassist_si128(state, 127);
        case 128: return _mm_aeskeygenassist_si128(state, 128);
        case 129: return _mm_aeskeygenassist_si128(state, 129);
        case 130: return _mm_aeskeygenassist_si128(state, 130);
        case 131: return _mm_aeskeygenassist_si128(state, 131);
        case 132: return _mm_aeskeygenassist_si128(state, 132);
        case 133: return _mm_aeskeygenassist_si128(state, 133);
        case 134: return _mm_aeskeygenassist_si128(state, 134);
        case 135: return _mm_aeskeygenassist_si128(state, 135);
        case 136: return _mm_aeskeygenassist_si128(state, 136);
        case 137: return _mm_aeskeygenassist_si128(state, 137);
        case 138: return _mm_aeskeygenassist_si128(state, 138);
        case 139: return _mm_aeskeygenassist_si128(state, 139);
        case 140: return _mm_aeskeygenassist_si128(state, 140);
        case 141: return _mm_aeskeygenassist_si128(state, 141);
        case 142: return _mm_aeskeygenassist_si128(state, 142);
        case 143: return _mm_aeskeygenassist_si128(state, 143);
        case 144: return _mm_aeskeygenassist_si128(state, 144);
        case 145: return _mm_aeskeygenassist_si128(state, 145);
        case 146: return _mm_aeskeygenassist_si128(state, 146);
        case 147: return _mm_aeskeygenassist_si128(state, 147);
        case 148: return _mm_aeskeygenassist_si128(state, 148);
        case 149: return _mm_aeskeygenassist_si128(state, 149);
        case 150: return _mm_aeskeygenassist_si128(state, 150);
        case 151: return _mm_aeskeygenassist_si128(state, 151);
        case 152: return _mm_aeskeygenassist_si128(state, 152);
        case 153: return _mm_aeskeygenassist_si128(state, 153);
        case 154: return _mm_aeskeygenassist_si128(state, 154);
        case 155: return _mm_aeskeygenassist_si128(state, 155);
        case 156: return _mm_aeskeygenassist_si128(state, 156);
        case 157: return _mm_aeskeygenassist_si128(state, 157);
        case 158: return _mm_aeskeygenassist_si128(state, 158);
        case 159: return _mm_aeskeygenassist_si128(state, 159);
        case 160: return _mm_aeskeygenassist_si128(state, 160);
        case 161: return _mm_aeskeygenassist_si128(state, 161);
        case 162: return _mm_aeskeygenassist_si128(state, 162);
        case 163: return _mm_aeskeygenassist_si128(state, 163);
        case 164: return _mm_aeskeygenassist_si128(state, 164);
        case 165: return _mm_aeskeygenassist_si128(state, 165);
        case 166: return _mm_aeskeygenassist_si128(state, 166);
        case 167: return _mm_aeskeygenassist_si128(state, 167);
        case 168: return _mm_aeskeygenassist_si128(state, 168);
        case 169: return _mm_aeskeygenassist_si128(state, 169);
        case 170: return _mm_aeskeygenassist_si128(state, 170);
        case 171: return _mm_aeskeygenassist_si128(state, 171);
        case 172: return _mm_aeskeygenassist_si128(state, 172);
        case 173: return _mm_aeskeygenassist_si128(state, 173);
        case 174: return _mm_aeskeygenassist_si128(state, 174);
        case 175: return _mm_aeskeygenassist_si128(state, 175);
        case 176: return _mm_aeskeygenassist_si128(state, 176);
        case 177: return _mm_aeskeygenassist_si128(state, 177);
        case 178: return _mm_aeskeygenassist_si128(state, 178);
        case 179: return _mm_aeskeygenassist_si128(state, 179);
        case 180: return _mm_aeskeygenassist_si128(state, 180);
        case 181: return _mm_aeskeygenassist_si128(state, 181);
        case 182: return _mm_aeskeygenassist_si128(state, 182);
        case 183: return _mm_aeskeygenassist_si128(state, 183);
        case 184: return _mm_aeskeygenassist_si128(state, 184);
        case 185: return _mm_aeskeygenassist_si128(state, 185);
        case 186: return _mm_aeskeygenassist_si128(state, 186);
        case 187: return _mm_aeskeygenassist_si128(state, 187);
        case 188: return _mm_aeskeygenassist_si128(state, 188);
        case 189: return _mm_aeskeygenassist_si128(state, 189);
        case 190: return _mm_aeskeygenassist_si128(state, 190);
        case 191: return _mm_aeskeygenassist_si128(state, 191);
        case 192: return _mm_aeskeygenassist_si128(state, 192);
        case 193: return _mm_aeskeygenassist_si128(state, 193);
        case 194: return _mm_aeskeygenassist_si128(state, 194);
        case 195: return _mm_aeskeygenassist_si128(state, 195);
        case 196: return _mm_aeskeygenassist_si128(state, 196);
        case 197: return _mm_aeskeygenassist_si128(state, 197);
        case 198: return _mm_aeskeygenassist_si128(state, 198);
        case 199: return _mm_aeskeygenassist_si128(state, 199);
        case 200: return _mm_aeskeygenassist_si128(state, 200);
        case 201: return _mm_aeskeygenassist_si128(state, 201);
        case 202: return _mm_aeskeygenassist_si128(state, 202);
        case 203: return _mm_aeskeygenassist_si128(state, 203);
        case 204: return _mm_aeskeygenassist_si128(state, 204);
        case 205: return _mm_aeskeygenassist_si128(state, 205);
        case 206: return _mm_aeskeygenassist_si128(state, 206);
        case 207: return _mm_aeskeygenassist_si128(state, 207);
        case 208: return _mm_aeskeygenassist_si128(state, 208);
        case 209: return _mm_aeskeygenassist_si128(state, 209);
        case 210: return _mm_aeskeygenassist_si128(state, 210);
        case 211: return _mm_aeskeygenassist_si128(state, 211);
        case 212: return _mm_aeskeygenassist_si128(state, 212);
        case 213: return _mm_aeskeygenassist_si128(state, 213);
        case 214: return _mm_aeskeygenassist_si128(state, 214);
        case 215: return _mm_aeskeygenassist_si128(state, 215);
        case 216: return _mm_aeskeygenassist_si128(state, 216);
        case 217: return _mm_aeskeygenassist_si128(state, 217);
        case 218: return _mm_aeskeygenassist_si128(state, 218);
        case 219: return _mm_aeskeygenassist_si128(state, 219);
        case 220: return _mm_aeskeygenassist_si128(state, 220);
        case 221: return _mm_aeskeygenassist_si128(state, 221);
        case 222: return _mm_aeskeygenassist_si128(state, 222);
        case 223: return _mm_aeskeygenassist_si128(state, 223);
        case 224: return _mm_aeskeygenassist_si128(state, 224);
        case 225: return _mm_aeskeygenassist_si128(state, 225);
        case 226: return _mm_aeskeygenassist_si128(state, 226);
        case 227: return _mm_aeskeygenassist_si128(state, 227);
        case 228: return _mm_aeskeygenassist_si128(state, 228);
        case 229: return _mm_aeskeygenassist_si128(state, 229);
        case 230: return _mm_aeskeygenassist_si128(state, 230);
        case 231: return _mm_aeskeygenassist_si128(state, 231);
        case 232: return _mm_aeskeygenassist_si128(state, 232);
        case 233: return _mm_aeskeygenassist_si128(state, 233);
        case 234: return _mm_aeskeygenassist_si128(state, 234);
        case 235: return _mm_aeskeygenassist_si128(state, 235);
        case 236: return _mm_aeskeygenassist_si128(state, 236);
        case 237: return _mm_aeskeygenassist_si128(state, 237);
        case 238: return _mm_aeskeygenassist_si128(state, 238);
        case 239: return _mm_aeskeygenassist_si128(state, 239);
        case 240: return _mm_aeskeygenassist_si128(state, 240);
        case 241: return _mm_aeskeygenassist_si128(state, 241);
        case 242: return _mm_aeskeygenassist_si128(state, 242);
        case 243: return _mm_aeskeygenassist_si128(state, 243);
        case 244: return _mm_aeskeygenassist_si128(state, 244);
        case 245: return _mm_aeskeygenassist_si128(state, 245);
        case 246: return _mm_aeskeygenassist_si128(state, 246);
        case 247: return _mm_aeskeygenassist_si128(state, 247);
        case 248: return _mm_aeskeygenassist_si128(state, 248);
        case 249: return _mm_aeskeygenassist_si128(state, 249);
        case 250: return _mm_aeskeygenassist_si128(state, 250);
        case 251: return _mm_aeskeygenassist_si128(state, 251);
        case 252: return _mm_aeskeygenassist_si128(state, 252);
        case 253: return _mm_aeskeygenassist_si128(state, 253);
        case 254: return _mm_aeskeygenassist_si128(state, 254);
        case 255: return _mm_aeskeygenassist_si128(state, 255);
        default: return _mm_aeskeygenassist_si128(state, 0);
        }
    }

    __attribute__((target("sse4.1,aes"))) static inline __m128i aes_lane(
        ZydisMnemonic m, __m128i state, __m128i key, unsigned imm) {
        switch (m) {
        case ZYDIS_MNEMONIC_AESDEC:
        case ZYDIS_MNEMONIC_VAESDEC: return _mm_aesdec_si128(state, key);
        case ZYDIS_MNEMONIC_AESDECLAST:
        case ZYDIS_MNEMONIC_VAESDECLAST: return _mm_aesdeclast_si128(state, key);
        case ZYDIS_MNEMONIC_AESENC:
        case ZYDIS_MNEMONIC_VAESENC: return _mm_aesenc_si128(state, key);
        case ZYDIS_MNEMONIC_AESENCLAST:
        case ZYDIS_MNEMONIC_VAESENCLAST: return _mm_aesenclast_si128(state, key);
        case ZYDIS_MNEMONIC_AESIMC:
        case ZYDIS_MNEMONIC_VAESIMC: return _mm_aesimc_si128(state);
        case ZYDIS_MNEMONIC_AESKEYGENASSIST:
        case ZYDIS_MNEMONIC_VAESKEYGENASSIST:
            return aes_keygenassist_lane(state, imm);
        default: break;
        }
        return state;
    }

    static bool is_aes_mn(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_AESDEC:
        case ZYDIS_MNEMONIC_AESDECLAST:
        case ZYDIS_MNEMONIC_AESENC:
        case ZYDIS_MNEMONIC_AESENCLAST:
        case ZYDIS_MNEMONIC_AESIMC:
        case ZYDIS_MNEMONIC_AESKEYGENASSIST:
        case ZYDIS_MNEMONIC_VAESDEC:
        case ZYDIS_MNEMONIC_VAESDECLAST:
        case ZYDIS_MNEMONIC_VAESENC:
        case ZYDIS_MNEMONIC_VAESENCLAST:
        case ZYDIS_MNEMONIC_VAESIMC:
        case ZYDIS_MNEMONIC_VAESKEYGENASSIST: return true;
        default: return false;
        }
    }

// Legacy 128-bit AES (2 operands: dst/state, key) and VAES (VEX/EVEX,
// 3 operands: dst,state,key; EVEX supports 512-bit + masking).
    static __attribute__((target("sse4.1,aes,avx2"))) void exec_aes(CPU* cpu,
                                                                    const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        bool is_vaes = m == ZYDIS_MNEMONIC_VAESDEC ||
            m == ZYDIS_MNEMONIC_VAESDECLAST ||
            m == ZYDIS_MNEMONIC_VAESENC ||
            m == ZYDIS_MNEMONIC_VAESENCLAST ||
            m == ZYDIS_MNEMONIC_VAESIMC ||
            m == ZYDIS_MNEMONIC_VAESKEYGENASSIST;
        unsigned w = 16;
        if (is_vaes) {
            if (is_evex(d))
                w = evex_width(cpu, d);
            else {
                w = d.ops[0].size / 8;
                if (w != 16 && w != 32)
                    guest_error(cpu, "bad vaes width");
            }
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal st, ky, o, old;
        unsigned imm = 0;
        if (!is_vaes) {
            if (n < 2)
                guest_error(cpu, "aes needs 2 operands");
            // AESKEYGENASSIST uses only src+imm (dst is not a source).
            int sti = (m == ZYDIS_MNEMONIC_AESKEYGENASSIST) ? ex[1] : ex[0];
            vec_load_bytes(cpu, d, sti, st, 16);
            vec_load_bytes(cpu, d, ex[1], ky, 16);
            if (m == ZYDIS_MNEMONIC_AESKEYGENASSIST)
                imm = (unsigned)op_load(cpu, d, ex[2]).v;
            __m128i r = aes_lane(m, ((__m128i*)st.bytes)[0], ((__m128i*)ky.bytes)[0], imm);
            memcpy(o, &r, 16);
            bool vex = is_vex(d);
            o.taint = st.taint | ky.taint;
            vec_store_bytes(cpu, d, ex[0], o, 16, vex, 16);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (n < 3 && m != ZYDIS_MNEMONIC_VAESIMC)
            guest_error(cpu, "vaes needs 3 operands");
        evex_load(cpu, d, ex[1], st, w, 16);
        if (m == ZYDIS_MNEMONIC_VAESIMC) {
            // 2-operand form: key schedule assist on the state alone.
            for (unsigned lane = 0; lane < w; lane += 16) {
                __m128i r = aes_lane(m, ((__m128i*)(st + lane))[0],
                                     _mm_setzero_si128(), 0);
                memcpy(o + lane, &r, 16);
            }
        } else if (m == ZYDIS_MNEMONIC_VAESKEYGENASSIST) {
            // [dst, src, imm8]: no separate key; imm selects the round constant.
            imm = (unsigned)kload(cpu, d, ex[n - 1], 8);
            for (unsigned lane = 0; lane < w; lane += 16) {
                __m128i r = aes_lane(m, ((__m128i*)(st + lane))[0],
                                     _mm_setzero_si128(), imm);
                memcpy(o + lane, &r, 16);
            }
        } else {
            evex_load(cpu, d, ex[2], ky, w, 16);
            for (unsigned lane = 0; lane < w; lane += 16) {
                __m128i r = aes_lane(m, ((__m128i*)(st + lane))[0],
                                     ((__m128i*)(ky + lane))[0], 0);
                memcpy(o + lane, &r, 16);
            }
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, w / 16, zeroing) : ~0ULL;
        o.taint = st.taint | ky.taint;
        evex_store(cpu, d, ex[0], o, old, w, 16, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

    __attribute__((target("sse4.1,pclmul"))) static inline __m128i pclmul_lane(
        __m128i a, __m128i b, unsigned imm) {
        switch (imm & 0x11) {
        case 0x00: return _mm_clmulepi64_si128(a, b, 0x00);
        case 0x01: return _mm_clmulepi64_si128(a, b, 0x01);
        case 0x10: return _mm_clmulepi64_si128(a, b, 0x10);
        default: return _mm_clmulepi64_si128(a, b, 0x11);
        }
    }

    static __attribute__((target("sse4.1,pclmul,avx2"))) void exec_pclmul(CPU* cpu,
                                                                          const Dec& d) {
        bool is_v = (d.insn.mnemonic == ZYDIS_MNEMONIC_VPCLMULQDQ);
        unsigned w = 16;
        if (is_v) {
            if (is_evex(d))
                w = evex_width(cpu, d);
            else {
                w = d.ops[0].size / 8;
                if (w != 16 && w != 32)
                    guest_error(cpu, "bad vpclmul width");
            }
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        // imm8 selects halves: bit0 -> a-hi/lo? _mm_clmulepi64_si128(a,b,imm):
        // imm 0x00=a[63:0]*b[63:0] 0x01=a[63:0]*b[127:64] 0x10=a[127:64]*b[63:0]
        // 0x11=a[127:64]*b[127:64].  The pseudo-instructions binutils prints as
        // VPCLMULLQLQDQ etc. are plain VPCLMULQDQ with a fixed imm8, so Zydis
        // decodes them here with the imm operand present.
        VecVal a, b, o, old;
        unsigned imm = 0;
        if (!is_v) {
            if (n < 3)
                guest_error(cpu, "pclmulqdq needs 3 operands");
            vec_load_bytes(cpu, d, ex[0], a, 16);
            vec_load_bytes(cpu, d, ex[1], b, 16);
            imm = (unsigned)op_load(cpu, d, ex[2]).v & 0xff;
            __m128i r = pclmul_lane(((__m128i*)a.bytes)[0], ((__m128i*)b.bytes)[0], imm);
            memcpy(o, &r, 16);
            o.taint = a.taint | b.taint;
            vec_store_bytes(cpu, d, ex[0], o, 16, false, 16);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (n < 4)
            guest_error(cpu, "vpclmulqdq needs 4 operands");
        evex_load(cpu, d, ex[1], a, w, 16);
        evex_load(cpu, d, ex[2], b, w, 16);
        imm = (unsigned)kload(cpu, d, ex[3], 8) & 0x11;
        for (unsigned lane = 0; lane < w; lane += 16) {
            __m128i r = pclmul_lane(((__m128i*)(a + lane))[0],
                                    ((__m128i*)(b + lane))[0], imm);
            memcpy(o + lane, &r, 16);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, w / 16, zeroing) : ~0ULL;
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, 16, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// Bit-reverse a byte (GFNI affine output is bit-reversed, verified on HW).
    static uint8_t brev8(uint8_t x) {
        x = (uint8_t)(((x & 0x55) << 1) | ((x & 0xAA) >> 1));
        x = (uint8_t)(((x & 0x33) << 2) | ((x & 0xCC) >> 2));
        return (uint8_t)((x << 4) | (x >> 4));
    }

// GF(2^8) multiply with the AES polynomial (x^8+x^4+x^3+x+1).
    static uint8_t gf_mul(uint8_t a, uint8_t b) {    uint8_t r = 0;
        while (b) {
            if (b & 1)
                r ^= a;
            bool hi = (a & 0x80) != 0;
            a <<= 1;
            if (hi)
                a ^= 0x1b;
            b >>= 1;
        }
        return r;
    }

    static uint8_t gf_inv(uint8_t x) {
        if (!x)
            return 0;
        // x^254 by square-and-multiply (254 = 11111110b).
        uint8_t r = 1, y = x;
        for (int i = 1; i < 8; i++) {
            y = gf_mul(y, y);
            if ((254 >> i) & 1)
                r = gf_mul(r, y);
        }
        return r;
    }

// GF2P8AFFINEQB/INVQB (+VEX/EVEX V forms) and GF2P8MULB (+V form).
// y = A*x+b (b = imm8 broadcast); INV applies the GF inverse to x first.
    static void exec_gfni(CPU* cpu, const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        bool is_mul = (m == ZYDIS_MNEMONIC_GF2P8MULB || m == ZYDIS_MNEMONIC_VGF2P8MULB);
        bool is_inv = (m == ZYDIS_MNEMONIC_GF2P8AFFINEINVQB ||
                       m == ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB);
        unsigned w = 16;
        if (m == ZYDIS_MNEMONIC_VGF2P8AFFINEQB || m == ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB ||
            m == ZYDIS_MNEMONIC_VGF2P8MULB) {
            if (is_evex(d))
                w = evex_width(cpu, d);
            else {
                w = d.ops[0].size / 8;
                if (w != 16 && w != 32)
                    guest_error(cpu, "bad vgfni width");
            }
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, x, o, old;
        unsigned imm = 0;
        bool is_vex = (m == ZYDIS_MNEMONIC_VGF2P8AFFINEQB ||
                       m == ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB ||
                       m == ZYDIS_MNEMONIC_VGF2P8MULB);
        if (!is_mul) {
            // Affine: y = A*x+b. Legacy (2-op + imm): matrix from src (ex[1]),
            // bytes from dst (ex[0], read before write), output bit-reversed.
            // VEX/EVEX: matrix from src1 (ex[1]), bytes from src2 (ex[2]),
            // no reversal. Both verified against hardware.
            bool legacy = !is_vex;
            if ((!legacy && n < 4) || (legacy && n < 3))
                guest_error(cpu, "gfni affine needs operands");
            int ai = ex[1];
            int xi = legacy ? ex[0] : ex[2];
            int imi = legacy ? ex[2] : ex[3];
            // Legacy: matrix from src (ex[1]), bytes from dst (ex[0]).
            // VEX/EVEX: matrix from second source (ex[2]), bytes from first
            // (ex[1]); verified against hardware (intrinsic arg order maps
            // first-arg to src2/dst, second-arg to src1).
            if (!legacy) {
                ai = ex[2];
                xi = ex[1];
            }
            // Legacy: matrix from src (ex[1]), bytes from dst (ex[0]).
            // VEX/EVEX: matrix from first source (ex[1]), bytes from second
            // (ex[2]); verified against hardware.
            // Matrix source holds one 64-bit matrix per 64-bit lane.
            unsigned aw = w > MAX_VEC_BYTES ? MAX_VEC_BYTES : w;
            if (aw < 16)
                aw = 16;
            evex_load(cpu, d, ai, a, aw, 1);
            evex_load(cpu, d, xi, x, w, 1);
            imm = (unsigned)kload(cpu, d, imi, 8);
            uint64_t A = 0;
            memcpy(&A, a, 8);
            for (unsigned i = 0; i < w; i++) {
                // "epi64": each 64-bit lane uses its own 64-bit matrix from the
                // matrix source (bytes 8*(i/8)..+8). Verified against hardware.
                uint64_t Al = 0;
                if (i + 8 <= (unsigned)(legacy ? 16 : 64))
                    memcpy(&Al, a + 8 * (i / 8), 8);
                else
                    Al = A;
                uint8_t xv = x[i];
                if (is_inv)
                    xv = gf_inv(xv);
                uint8_t y = 0;
                for (int bit = 0; bit < 8; bit++) {
                    uint8_t row = (uint8_t)(Al >> (bit * 8));
                    if (__builtin_parity(row & xv))
                        y |= (uint8_t)(1u << bit);
                }
                // The affine output is bit-reversed (verified on HW for both
                // legacy and VEX/EVEX forms).
                o[i] = brev8(y) ^ (uint8_t)imm;
            }
        } else {
            if (n < (is_vex ? 3 : 2))
                guest_error(cpu, "gfni mul needs operands");
            // Legacy MULB is 2-operand (dst/src combined): a from dst (ex[0]),
            // x from src (ex[1]). VEX has separate dst/src1/src2.
            int ai = is_vex ? ex[1] : ex[0];
            int xi = is_vex ? ex[2] : ex[1];
            evex_load(cpu, d, ai, a, w, 1);
            evex_load(cpu, d, xi, x, w, 1);
            for (unsigned i = 0; i < w; i++)
                o[i] = gf_mul(a[i], x[i]);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, w, zeroing) : ~0ULL;
        o.taint = a.taint | x.taint;
        evex_store(cpu, d, ex[0], o, old, w, 1, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// SHA1/SHA256 via host SHA-NI intrinsics.
    static __attribute__((target("sse4.1,sha"))) void exec_sha(CPU* cpu, const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        int ex[5];
        int n = evex_explicit(d, ex);
        uint8_t a[16], b[16], c[16];
        Taint cb, t1, t3;
        auto load16 = [&](int oi, uint8_t* out, Taint* pt) {
            const auto& op = d.ops[oi];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, width;
                if (!reg_to_vec(op.reg.value, idx, width))
                    guest_error(cpu, "bad sha register");
                memcpy(out, cpu->xmm[idx].bytes, 16);
                if (pt)
                    *pt = cpu->xmm[idx].taint;
                return;
            }
            uint64_t addr = resolve_mem(cpu, op, cpu->rip + d.insn.length);
            mem_load_bytes(cpu, addr, out, 16);
            mem_get_taint(addr, 16, pt);
        };
        __m128i r;
        switch (m) {
        case ZYDIS_MNEMONIC_SHA1RNDS4: {
            if (n < 3)
                guest_error(cpu, "sha1rnds4 needs 3 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            unsigned f = (unsigned)kload(cpu, d, ex[2], 8) & 3;
            // func is a compile-time constant for the intrinsic: dispatch.
            __m128i aa = ((__m128i*)a)[0], bb = ((__m128i*)b)[0];
            if (f == 0)
                r = _mm_sha1rnds4_epu32(aa, bb, 0);
            else if (f == 1)
                r = _mm_sha1rnds4_epu32(aa, bb, 1);
            else if (f == 2)
                r = _mm_sha1rnds4_epu32(aa, bb, 2);
            else
                r = _mm_sha1rnds4_epu32(aa, bb, 3);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        case ZYDIS_MNEMONIC_SHA1NEXTE: {
            if (n < 2)
                guest_error(cpu, "sha1nexte needs 2 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            r = _mm_sha1nexte_epu32(((__m128i*)a)[0], ((__m128i*)b)[0]);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        case ZYDIS_MNEMONIC_SHA1MSG1: {
            if (n < 2)
                guest_error(cpu, "sha1msg1 needs 2 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            r = _mm_sha1msg1_epu32(((__m128i*)a)[0], ((__m128i*)b)[0]);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        case ZYDIS_MNEMONIC_SHA1MSG2: {
            if (n < 2)
                guest_error(cpu, "sha1msg2 needs 2 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            r = _mm_sha1msg2_epu32(((__m128i*)a)[0], ((__m128i*)b)[0]);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        case ZYDIS_MNEMONIC_SHA256RNDS2: {
            // Operands: [dst(explicit, =a), b(explicit), k(HIDDEN)].
            // Intrinsic: _mm_sha256rnds2_epu32(a=dst, b=mem, k=hidden), verified
            // against GCC's emission (b/k swapped vs Intel operand order).
            if (n < 2)
                guest_error(cpu, "sha256rnds2 needs operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            bool found = false;
            for (int i = 0; i < d.insn.operand_count; i++) {
                if (d.ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN &&
                    d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    int idx, width;
                    if (reg_to_vec(d.ops[i].reg.value, idx, width)) {
                        memcpy(c, cpu->xmm[idx].bytes, 16);
                        t3 = cpu->xmm[idx].taint;
                        found = true;
                        break;
                    }
                }
            }
            if (!found)
                guest_error(cpu, "sha256rnds2 missing hidden source");
            r = _mm_sha256rnds2_epu32(((__m128i*)a)[0], ((__m128i*)b)[0],
                                      ((__m128i*)c)[0]);
            uint8_t o[16];
            memcpy(o, &r, 16);
            vec_store_bytes(cpu, d, ex[0], o, 16, false, 16, cb | t1 | t3);
            break;
        }
        case ZYDIS_MNEMONIC_SHA256MSG1: {
            if (n < 2)
                guest_error(cpu, "sha256msg1 needs 2 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            r = _mm_sha256msg1_epu32(((__m128i*)a)[0], ((__m128i*)b)[0]);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        case ZYDIS_MNEMONIC_SHA256MSG2: {
            if (n < 2)
                guest_error(cpu, "sha256msg2 needs 2 operands");
            load16(ex[0], a, &cb);
            load16(ex[1], b, &t1);
            r = _mm_sha256msg2_epu32(((__m128i*)a)[0], ((__m128i*)b)[0]);
            memcpy(c, &r, 16);
            vec_store_bytes(cpu, d, ex[0], c, 16, false, 16, cb | t1);
            break;
        }
        default: guest_error(cpu, "unsupported SHA operation");
        }
        cpu->rip = next_rip(cpu, d);
    }

// --- VEX classic gaps (phase 1 omissions) --------------------------------------
// All use vec_sources/vec_store_dst, so legacy + VEX forms share one path.

    static void exec_pmadd(CPU* cpu, const Dec& d, bool is_ubsw) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        if (!is_ubsw) {
            // PMADDWD: 4 signed words -> 2 signed dwords.
            for (unsigned i = 0; i < w; i += 4) {
                int32_t p0 = (int16_t)(a[i] | (a[i + 1] << 8)) * (int16_t)(b[i] | (b[i + 1] << 8));
                int32_t p1 = (int16_t)(a[i + 2] | (a[i + 3] << 8)) * (int16_t)(b[i + 2] | (b[i + 3] << 8));
                int32_t r = p0 + p1;
                memcpy(o + i, &r, 4);
            }
        } else {
            // PMADDUBSW: unsigned bytes * signed bytes -> saturated signed words.
            for (unsigned i = 0; i < w; i += 2) {
                int t = (int)a[i] * (int)(int8_t)b[i] + (int)a[i + 1] * (int)(int8_t)b[i + 1];
                if (t > 32767)
                    t = 32767;
                if (t < -32768)
                    t = -32768;
                o[i] = (uint8_t)(t & 0xff);
                o[i + 1] = (uint8_t)((t >> 8) & 0xff);
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pavg(CPU* cpu, const Dec& d, unsigned elem) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t av = 0, bv = 0;
            memcpy(&av, a + i, elem);
            memcpy(&bv, b + i, elem);
            uint64_t r = (av + bv + 1) >> 1;
            memcpy(o + i, &r, elem);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_psadbw(CPU* cpu, const Dec& d) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        memset(o, 0, w);
        for (unsigned blk = 0; blk < w; blk += 8) {
            uint64_t sum = 0;
            for (unsigned i = 0; i < 8; i++)
                sum += (uint64_t)(a[blk + i] > b[blk + i] ? a[blk + i] - b[blk + i]
                                  : b[blk + i] - a[blk + i]);
            memcpy(o + blk, &sum, 8);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_pmulh(CPU* cpu, const Dec& d, int kind) {
        // kind 0=PMULHUW 1=PMULHW 2=PMULUDQ 3=PMULDQ
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        if (kind <= 1) {
            for (unsigned i = 0; i < w; i += 2) {
                uint16_t av = a[i] | (a[i + 1] << 8), bv = b[i] | (b[i + 1] << 8);
                uint32_t p = (uint32_t)av * bv;
                uint16_t r;
                if (kind == 0)
                    r = (uint16_t)(p >> 16);
                else
                    r = (uint16_t)(((uint32_t)(int32_t)(int16_t)av * (int16_t)bv) >> 16);
                memcpy(o + i, &r, 2);
            }
        } else {
            for (unsigned i = 0; i < w; i += 8) {
                uint32_t av = 0, bv = 0;
                memcpy(&av, a + i, 4);
                memcpy(&bv, b + i, 4);
                uint64_t r;
                if (kind == 2)
                    r = (uint64_t)av * bv;
                else
                    r = (uint64_t)((int64_t)(int32_t)av * (int32_t)bv);
                memcpy(o + i, &r, 8);
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

// PMULHRSW / VPMULHRSW (SSSE3): packed multiply high with round and scale.
// Per 16-bit lane: signed 16x16 -> 32-bit product, take the bits-14-and-above
// half, then round positive: DEST = (int16_t)(((prod >> 14) + 1) >> 1) -- the
// SDM's RoundPositiveIntermediate over the [31:14] half-product.  (Verified on
// hardware against this formula on the rounding corners 0x3FFF/0x4000/-1/
// -0x4001 before wiring it in.)
    static void exec_pmulhrsw(CPU* cpu, const Dec& d) {
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        for (unsigned i = 0; i < w; i += 2) {
            int16_t av, bv;
            memcpy(&av, a + i, 2);
            memcpy(&bv, b + i, 2);
            int32_t prod = (int32_t)av * (int32_t)bv;
            int32_t r = ((prod >> 14) + 1) >> 1;
            memcpy(o + i, &r, 2);
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_phadd(CPU* cpu, const Dec& d, int kind) {
        // kind 0=PHADDW 1=PHADDD 2=PHSUBW 3=PHSUBD 4=PHADDSW 5=PHSUBSW
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        unsigned elem = (kind == 1) ? 4 : 2;
        bool sub = (kind == 2 || kind == 3 || kind == 5);
        bool sat = (kind == 4 || kind == 5);
        // VEX256 keeps 128-bit lanes independent.
        for (unsigned lane = 0; lane < w; lane += 16) {
            unsigned pairs = 16 / (2 * elem);
            for (unsigned i = 0; i < pairs; i++) {
                int64_t x = 0, y = 0;
                if (elem == 2) {
                    uint16_t x0 = a[lane + 2 * i * 2] | (a[lane + 2 * i * 2 + 1] << 8);
                    uint16_t x1 = a[lane + (2 * i + 1) * 2] | (a[lane + (2 * i + 1) * 2 + 1] << 8);
                    uint16_t y0 = b[lane + 2 * i * 2] | (b[lane + 2 * i * 2 + 1] << 8);
                    uint16_t y1 = b[lane + (2 * i + 1) * 2] | (b[lane + (2 * i + 1) * 2 + 1] << 8);
                    x = (int16_t)x0;
                    y = (int16_t)x1;
                    int64_t z0 = sub ? x - y : x + y;
                    x = (int16_t)y0;
                    y = (int16_t)y1;
                    int64_t z1 = sub ? x - y : x + y;
                    if (sat) {
                        if (z0 > 32767)
                            z0 = 32767;
                        if (z0 < -32768)
                            z0 = -32768;
                        if (z1 > 32767)
                            z1 = 32767;
                        if (z1 < -32768)
                            z1 = -32768;
                    }
                    o[lane + i * 2] = (uint8_t)(z0 & 0xff);
                    o[lane + i * 2 + 1] = (uint8_t)((z0 >> 8) & 0xff);
                    o[lane + 8 + i * 2] = (uint8_t)(z1 & 0xff);
                    o[lane + 8 + i * 2 + 1] = (uint8_t)((z1 >> 8) & 0xff);
                } else {
                    int32_t x0, x1, y0, y1;
                    memcpy(&x0, a + lane + i * 8, 4);
                    memcpy(&x1, a + lane + i * 8 + 4, 4);
                    memcpy(&y0, b + lane + i * 8, 4);
                    memcpy(&y1, b + lane + i * 8 + 4, 4);
                    int64_t z0 = sub ? (int64_t)x0 - x1 : (int64_t)x0 + x1;
                    int64_t z1 = sub ? (int64_t)y0 - y1 : (int64_t)y0 + y1;
                    int32_t r0 = (int32_t)z0, r1 = (int32_t)z1;
                    memcpy(o + lane + i * 4, &r0, 4);
                    memcpy(o + lane + 8 + i * 4, &r1, 4);
                }
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_mpsadbw(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        if (w != 16 && w != 32)
            guest_error(cpu, "bad mpsadbw width");
        unsigned imm = (unsigned)op_load(cpu, d, n - 1).v;
        // Hardware-verified (native sweep over all 8 imm8 values at 128-bit
        // and 11 imm8 values at 256-bit, distinct byte patterns): per 128-bit
        // lane, word j (j=0..7) is the summed absolute difference of 4 byte
        // pairs:
        //   word j = SAD(SRC1[lane + doff + j .. doff + j + 3],
        //                SRC2[lane + soff .. soff + 3])
        // i.e. the FIRST source (old dest / VEX src1) supplies the SLIDING
        // window (one byte per word, 8 words) at block offset doff, and the
        // SECOND source supplies the fixed 4-byte block at soff. The imm
        // selects per lane: lower lane doff = imm[2]*4, soff = imm[1:0]*4;
        // the 256-bit upper lane reuses the same 3-bit selection shifted up:
        // doff = imm[5]*4, soff = imm[4:3]*4. (The old code used imm[3:2] for
        // the dest block, an unshifted imm[1:0] byte offset for the src
        // block, and switched the src block at word 4 -- all wrong.)
        for (unsigned lane = 0; lane < w; lane += 16) {
            unsigned bit = (lane != 0) ? 3 : 0; // upper lane: imm bits 5 / 4:3
            unsigned doff = ((imm >> (bit + 2)) & 1) * 4;
            unsigned soff = ((imm >> bit) & 3) * 4;
            for (unsigned i = 0; i < 8; i++) {
                unsigned sum = 0;
                for (unsigned j = 0; j < 4; j++) {
                    uint8_t x = a[lane + doff + i + j];
                    uint8_t y = b[lane + soff + j];
                    sum += x > y ? x - y : y - x;
                }
                o[lane + i * 2] = (uint8_t)(sum & 0xff);
                o[lane + i * 2 + 1] = (uint8_t)((sum >> 8) & 0xff);
            }
        }
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_extractps(CPU* cpu, const Dec& d, bool insert) {
        int n = explicit_ops(d);
        if (!insert) {
            VecVal a;
            vec_load_bytes(cpu, d, 1, a, 16);
            unsigned sel = (unsigned)op_load(cpu, d, 2).v & 3;
            Val out;
            memcpy(&out.v, a + sel * 4, 4);
            out.taint = a.taint;
            op_store(cpu, d, 0, out);
        } else {
            VecVal a, o, sb;
            // Legacy INSERTPS xmm1, xmm2/m32, imm8 keeps dst's other lanes;
            // VINSERTPS xmm1, xmm2, xmm3/m32, imm8 takes them from op1 instead
            // (op0 is write-only) and inserts from op2.  The EVEX form
            // (EVEX.NDS.LIG.66.0F3A.W0 21 /r ib) has the same three-operand
            // shape; Zydis reports NO write-mask operand for it (VINSERTPS
            // has no {k} masking), so the explicit list is [dst, src1, src2,
            // imm] exactly like the VEX form.
            bool vex4 = (is_vex(d) || is_evex(d)) && n >= 4;
            vec_load_bytes(cpu, d, vex4 ? 1 : 0, a, 16);
            memcpy(o, a, 16);
            o.taint = a.taint;
            unsigned imm = (unsigned)op_load(cpu, d, n - 1).v;
            // INSERTPS imm8: COUNT_S=bits[7:6], COUNT_D=bits[5:4], ZMASK=bits[3:0].
            unsigned cnt_s = (imm >> 6) & 3, cnt_d = (imm >> 4) & 3, zmask = imm & 0xf;
            if (d.ops[vex4 ? 2 : 1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                vec_load_bytes(cpu, d, vex4 ? 2 : 1, sb, 16);
                o.taint |= sb.taint;
            } else {
                uint64_t addr = resolve_mem(cpu, d.ops[vex4 ? 2 : 1],
                                            cpu->rip + d.insn.length);
                mem_load_bytes(cpu, addr, sb, 4);
                Taint t;
                mem_get_taint(addr, 4, &t);
                o.taint |= t;
            }
            memcpy(o + cnt_d * 4, sb + cnt_s * 4, 4);
            for (unsigned i = 0; i < 4; i++) {
                if ((zmask >> i) & 1)
                    memset(o + i * 4, 0, 4);
            }
            // VEX/EVEX zeroing rule: the 3-operand (VINSERTPS) forms zero
            // DEST[MAXVL-1:128] on a register destination (hardware-verified
            // on Zen 5: an EVEX.128 vinsertps into a register holding dirty
            // upper bits zeroes bytes 16..63; the legacy 66 0F3A 21 form
            // keeps them, as does the VEX/EVEX memory-destination form).
            bool zup = (is_vex(d) || is_evex(d));
            vec_store_bytes(cpu, d, 0, o, 16, zup, 16);
        }
        cpu->rip = next_rip(cpu, d);
    }

// HADDPS/PD, HSUBPS/PD, ADDSUBPS/PD (legacy + VEX).
    static void exec_hadd_fp(CPU* cpu, const Dec& d, int kind) {
        // kind 0=haddps 1=haddpd 2=hsubps 3=hsubpd 4=addsubps 5=addsubpd
        VecVal a, b, o;
        unsigned w = vec_sources(cpu, d, a, b);
        bool is_pd = (kind == 1 || kind == 3 || kind == 5);
        unsigned elem = is_pd ? 8 : 4;
        for (unsigned lane = 0; lane < w; lane += 16) {
            unsigned elems = 16 / elem;
            if (kind <= 3) {
                bool sub = (kind == 2 || kind == 3);
                for (unsigned i = 0; i < elems / 2; i++) {
                    if (!is_pd) {
                        uint32_t x0b, x1b, y0b, y1b;
                        memcpy(&x0b, a + lane + i * 8, 4);
                        memcpy(&x1b, a + lane + i * 8 + 4, 4);
                        memcpy(&y0b, b + lane + i * 8, 4);
                        memcpy(&y1b, b + lane + i * 8 + 4, 4);
                        float x0, x1, y0, y1;
                        memcpy(&x0, &x0b, 4);
                        memcpy(&x1, &x1b, 4);
                        memcpy(&y0, &y0b, 4);
                        memcpy(&y1, &y1b, 4);
                        // The horizontal pair's FIRST (lower) element's NaN
                        // wins, quieted -- this is the exact lane gcc's
                        // fused-addpd placement used to get backwards (see
                        // quiet_nan_bits32: the x86sem vadd corpus's record
                        // 993 vhaddpd divergence).
                        float r0 = is_nan_bits32(x0b) ? quiet_nan_bits32(x0b)
                                  : is_nan_bits32(x1b) ? quiet_nan_bits32(x1b)
                                  : (sub ? x0 - x1 : x0 + x1);
                        float r1 = is_nan_bits32(y0b) ? quiet_nan_bits32(y0b)
                                  : is_nan_bits32(y1b) ? quiet_nan_bits32(y1b)
                                  : (sub ? y0 - y1 : y0 + y1);
                        memcpy(o + lane + i * 4, &r0, 4);
                        memcpy(o + lane + 8 + i * 4, &r1, 4);
                    } else {
                        uint64_t x0b, x1b, y0b, y1b;
                        memcpy(&x0b, a + lane + i * 16, 8);
                        memcpy(&x1b, a + lane + i * 16 + 8, 8);
                        memcpy(&y0b, b + lane + i * 16, 8);
                        memcpy(&y1b, b + lane + i * 16 + 8, 8);
                        double x0, x1, y0, y1;
                        memcpy(&x0, &x0b, 8);
                        memcpy(&x1, &x1b, 8);
                        memcpy(&y0, &y0b, 8);
                        memcpy(&y1, &y1b, 8);
                        double r0 = is_nan_bits64(x0b) ? quiet_nan_bits64(x0b)
                                  : is_nan_bits64(x1b) ? quiet_nan_bits64(x1b)
                                  : (sub ? x0 - x1 : x0 + x1);
                        double r1 = is_nan_bits64(y0b) ? quiet_nan_bits64(y0b)
                                  : is_nan_bits64(y1b) ? quiet_nan_bits64(y1b)
                                  : (sub ? y0 - y1 : y0 + y1);
                        memcpy(o + lane + i * 8, &r0, 8);
                        memcpy(o + lane + 8 + i * 8, &r1, 8);
                    }
                }
            } else {
                for (unsigned i = 0; i < elems; i++) {
                    if (!is_pd) {
                        uint32_t xb, yb;
                        memcpy(&xb, a + lane + i * 4, 4);
                        memcpy(&yb, b + lane + i * 4, 4);
                        float x, y;
                        memcpy(&x, &xb, 4);
                        memcpy(&y, &yb, 4);
                        // ADDSUBPS: the FIRST operand (x, from src1) owns
                        // the NaN delivery (see quiet_nan_bits32).
                        float r = is_nan_bits32(xb) ? quiet_nan_bits32(xb)
                                : is_nan_bits32(yb) ? quiet_nan_bits32(yb)
                                : ((i & 1) ? x + y : x - y);
                        memcpy(o + lane + i * 4, &r, 4);
                    } else {
                        uint64_t xb, yb;
                        memcpy(&xb, a + lane + i * 8, 8);
                        memcpy(&yb, b + lane + i * 8, 8);
                        double x, y;
                        memcpy(&x, &xb, 8);
                        memcpy(&y, &yb, 8);
                        double r = is_nan_bits64(xb) ? quiet_nan_bits64(xb)
                                 : is_nan_bits64(yb) ? quiet_nan_bits64(yb)
                                 : ((i & 1) ? x + y : x - y);
                        memcpy(o + lane + i * 8, &r, 8);
                    }
                }
            }
        }
        (void)elem;
        o.taint = a.taint | b.taint;
        vec_store_dst(cpu, d, o, w);
        cpu->rip = next_rip(cpu, d);
    }

// BEXTR (BMI1): dst = (src >> start) & ((1<<len)-1).
    static void exec_bextr(CPU* cpu, const Dec& d) {
        int n = explicit_ops(d);
        if (n < 3)
            guest_error(cpu, "bextr needs 3 operands");
        Val src = op_load(cpu, d, 1);
        Val ctl = op_load(cpu, d, 2);
        int w = common_int_width(d);
        unsigned bits = w * 8;
        unsigned start = (unsigned)ctl.v & 0xff;
        unsigned len = ((unsigned)ctl.v >> 8) & 0xff;
        Val out;
        out.taint = src.taint | ctl.taint;
        if (start >= bits) {
            out.v = 0;
            cpu->set_flag(FLAG_ZF, true);
        } else {
            if (len > bits - start)
                len = bits - start;
            uint64_t mm = (len >= 64) ? ~0ULL : ((len == 0) ? 0 : ((1ULL << len) - 1));
            out.v = (src.v >> start) & mm;
            cpu->set_flag(FLAG_ZF, out.v == 0);
        }
        cpu->set_flag(FLAG_CF, false);
        cpu->set_flag(FLAG_OF, false);
        flags_taint2(cpu, src, ctl);
        op_store(cpu, d, 0, out);
        cpu->rip = next_rip(cpu, d);
    }

// PCMPESTRI/PCMPESTRM/PCMPISTRI/PCMPISTRM (+VEX V forms): SSE4.2 string
// scan. Fully emulated in C++: element extraction per imm[1:0] (ub,uw,sb,sw),
// aggregation per imm[3:2] (equal-any, ranges, equal-each, equal-ordered),
// polarity per imm[5:4], output per imm[6] (index vs mask), index edge per
// imm[7] (lsb vs msb). Widths 16 (and 32 for VEX256 forms, per 128-bit lane
// with OR-ed masks / first-lane index, documented approximation).
    // PCMPxSTRx: the SSE4.2 implicit/explicit string instructions. The
    // semantics here follow the hardware bit for bit (validated against the
    // x86sem corpus's 4x128-record imm8 sweeps AND nonzero-length probes;
    // the algorithm matches qemu's pcmpxstrx helper):
    //   imm[1:0]: 00=ub 01=uw 10=sb 11=sw; imm[3:2]: equal-any/ranges/
    //   equal-each/equal-ordered; imm[5:4]: polarity (0:+, 1:-, 2:+, 3:-);
    //   imm[6]: the ITRI index direction (0=LSB, 1=MSB) AND the STRM mask
    //   format (0=IntRes2 bit-packed in the low bytes, 1=byte/word-expanded).
    // SRC = the second operand (the string being scanned, length in EDX for
    // the explicit forms); DEST = the first operand (the character set /
    // ranges / needle, length in EAX). IntRes1 bit j concerns SRC element j.
    // Equal-each sets the bits past BOTH lengths (i >= max(len_s, len_d)),
    // mixed validity gives 0; equal-ordered with an empty DEST matches every
    // position; polarity - flips all bits (imm[5:4]=1) or only bits under
    // the SRC length (imm[5:4]=3). ZF = SRC length <= register width, SF =
    // DEST length <= register width, CF = IntRes2 != 0, OF = IntRes2[0];
    // AF/PF are UNDEFINED on hardware (the comparator skips them).
    static int pcmp_ilen(const uint8_t* r, unsigned ctrl) {
        if (ctrl & 1) {
            for (int v = 0; v < 8; v++) {
                uint16_t w;
                memcpy(&w, r + 2 * v, 2);
                if (!w)
                    return v;
            }
            return 8;
        }
        for (int v = 0; v < 16; v++) {
            if (!r[v])
                return v;
        }
        return 16;
    }

    static int pcmp_elen(uint64_t regval, unsigned ctrl) {
        int32_t val = (int32_t)regval;
        int limit = (ctrl & 1) ? 8 : 16;
        if (val > limit || val < -limit)
            return limit;
        return val < 0 ? -val : val;
    }

    static void exec_pcmpestri(CPU* cpu, const Dec& d, bool want_index) {
        int n = explicit_ops(d);
        if (n < 3)
            guest_error(cpu, "bad pcmpxstr operands");
        VecVal dv, sv; // DEST = op0 (the charset/needle), SRC = op1 (the string)
        vec_load_bytes(cpu, d, 0, dv, 16);
        vec_load_bytes(cpu, d, 1, sv, 16);
        unsigned ctrl = (unsigned)op_load(cpu, d, n - 1).v & 0x7f;
        ZydisMnemonic m = d.insn.mnemonic;
        // The I* forms derive the string lengths implicitly (the index of the
        // first null element); the E* forms take them from EDX (SRC) / EAX
        // (DEST).
        bool is_implicit = (m == ZYDIS_MNEMONIC_PCMPISTRI ||
                            m == ZYDIS_MNEMONIC_PCMPISTRM ||
                            m == ZYDIS_MNEMONIC_VPCMPISTRI ||
                            m == ZYDIS_MNEMONIC_VPCMPISTRM);
        int len_s, len_d;
        if (is_implicit) {
            len_s = pcmp_ilen(sv.bytes, ctrl);
            len_d = pcmp_ilen(dv.bytes, ctrl);
        } else {
            len_s = pcmp_elen(cpu->gpr[ZG_RDX].val, ctrl);
            len_d = pcmp_elen(cpu->gpr[ZG_RAX].val, ctrl);
        }
        int upper = (ctrl & 1) ? 7 : 15;
        int valids = len_s - 1, validd = len_d - 1;
        unsigned res = 0;
        int agg = (ctrl >> 2) & 3;
        auto eq = [&](const uint8_t* a, int ia, const uint8_t* b, int ib) {
            // element equality under ctrl[1:0]: a[ia] vs b[ib]
            if (ctrl & 1) {
                uint16_t x, y;
                memcpy(&x, a + 2 * ia, 2);
                memcpy(&y, b + 2 * ib, 2);
                if ((ctrl >> 1) & 1)
                    return (int16_t)x == (int16_t)y;
                return x == y;
            }
            if ((ctrl >> 1) & 1)
                return (int8_t)a[ia] == (int8_t)b[ib];
            return a[ia] == b[ib];
        };
        if (agg == 0) { // equal any: bit j = SRC[j] in DEST
            for (int j = valids; j >= 0; j--) {
                res <<= 1;
                for (int i = validd; i >= 0; i--)
                    res |= eq(sv.bytes, j, dv.bytes, i) ? 1u : 0u;
            }
        } else if (agg == 1) { // ranges: DEST holds [lo,hi] pairs
            for (int j = valids; j >= 0; j--) {
                res <<= 1;
                int i = (validd - 1) | 1;
                for (; i >= 0; i -= 2) {
                    bool in;
                    if (ctrl & 1) {
                        uint16_t lo, hi2, v;
                        memcpy(&lo, dv.bytes + 2 * (i - 1), 2);
                        memcpy(&hi2, dv.bytes + 2 * i, 2);
                        memcpy(&v, sv.bytes + 2 * j, 2);
                        if ((ctrl >> 1) & 1)
                            in = (int16_t)lo <= (int16_t)v && (int16_t)v <= (int16_t)hi2;
                        else
                            in = lo <= v && v <= hi2;
                    } else {
                        uint8_t lo = dv.bytes[i - 1], hi2 = dv.bytes[i], v = sv.bytes[j];
                        if ((ctrl >> 1) & 1)
                            in = (int8_t)lo <= (int8_t)v && (int8_t)v <= (int8_t)hi2;
                        else
                            in = lo <= v && v <= hi2;
                    }
                    res |= in ? 1u : 0u;
                }
            }
        } else if (agg == 2) { // equal each
            int hi = valids > validd ? valids : validd;
            int lo = valids < validd ? valids : validd;
            res = (1u << (upper - hi)) - 1;
            res <<= hi - lo;
            for (int i = lo; i >= 0; i--) {
                res <<= 1;
                res |= eq(sv.bytes, i, dv.bytes, i) ? 1u : 0u;
            }
        } else { // equal ordered (substring)
            if (validd == -1) {
                res = (2u << upper) - 1;
            } else {
                int jstart = (valids == upper) ? valids : valids - validd;
                for (int j = jstart; j >= 0; j--) {
                    res <<= 1;
                    unsigned v = 1;
                    int imax = valids - j < validd ? valids - j : validd;
                    for (int i = imax; i >= 0; i--)
                        v &= eq(sv.bytes, i + j, dv.bytes, i) ? 1u : 0u;
                    res |= v;
                }
            }
        }
        unsigned pol = (ctrl >> 4) & 3;
        if (pol == 1)
            res ^= (2u << upper) - 1;
        else if (pol == 3)
            res ^= (1u << (valids + 1)) - 1;
        // flags (AF/PF undefined on hardware -- left alone)
        cpu->set_flag(FLAG_ZF, valids < upper);
        cpu->set_flag(FLAG_SF, validd < upper);
        cpu->set_flag(FLAG_CF, res != 0);
        cpu->set_flag(FLAG_OF, (res & 1) != 0);
        Taint t = dv.taint | sv.taint;
        cpu->flags_taint = t;
        if (want_index) {
            Val out;
            if (res)
                out.v = (ctrl & (1 << 6)) ? (unsigned)(31 - __builtin_clz(res))
                                          : (unsigned)__builtin_ctz(res);
            else
                out.v = (unsigned)(16 >> (ctrl & 1));
            out.taint = t;
            cpu->gpr[ZG_RCX].val = out.v;
            cpu->gpr[ZG_RCX].taint = out.taint;
        } else {
            // XMM0: imm[6]=1 -> byte/word-expanded mask; else the bit-packed
            // IntRes2 in the low bytes (upper bytes zeroed, VEX.128 style).
            memset(cpu->xmm[0].bytes, 0, MAX_VEC_BYTES);
            if (ctrl & (1 << 6)) {
                if (ctrl & 1) {
                    for (int i = 0; i < 8; i++) {
                        uint16_t w = ((res >> i) & 1) ? 0xffff : 0;
                        memcpy(cpu->xmm[0].bytes + 2 * i, &w, 2);
                    }
                } else {
                    for (int i = 0; i < 16; i++)
                        cpu->xmm[0].bytes[i] = ((res >> i) & 1) ? 0xff : 0;
                }
            } else {
                uint64_t q = res;
                memcpy(cpu->xmm[0].bytes, &q, 8);
            }
            cpu->xmm[0].taint = t;
        }
        cpu->rip = next_rip(cpu, d);
    }

// --- FMA (VEX + EVEX), single-rounding via the host's fused FMA ------------

    // The host is x86-64 with FMA hardware: __builtin_fma under
    // target("fma") compiles to vfmadd*, giving bit-exact fused semantics
    // (single rounding, the same invalid-operation QNaN indefinite for
    // inf*0 / inf-inf as the guest's FMA would produce).
    __attribute__((target("fma")))
    static float fma_fused_f(float x, float y, float z) {
        return __builtin_fmaf(x, y, z);
    }
    __attribute__((target("fma")))
    static double fma_fused_d(double x, double y, double z) {
        return __builtin_fma(x, y, z);
    }
    // IEEE quieting: a NaN operand consumed by an arithmetic op has its
    // quiet bit forced (the payload's other bits and the sign stay).
    static float quiet_nan(float v) {
        uint32_t u;
        memcpy(&u, &v, 4);
        u |= 1u << 22;
        memcpy(&v, &u, 4);
        return v;
    }
    static double quiet_nan(double v) {
        uint64_t u;
        memcpy(&u, &v, 8);
        u |= 1ULL << 51;
        memcpy(&v, &u, 8);
        return v;
    }
    // Bit-level twins for the packed/scalar/horizontal arithmetic handlers
    // (exec_packed_fp / exec_sse_scalar / exec_hadd_fp).  Those handlers
    // MUST resolve NaN operands explicitly instead of trusting the host
    // instruction that implements the arithmetic: WHICH NaN the hardware
    // delivers is decided by the INTEL operand order of the emitted
    // instruction, and gcc places whichever C operand it likes first --
    // observed (i9-14900HX probe, this repo's -O2 build) as exec_hadd_fp's
    // `x0 + x1` horizontal pair being compiled into ONE fused
    // `addpd %xmm1,%xmm0` whose Intel-first lane held x1, so the host FPU
    // delivered x1's NaN while real hardware VHADDPD delivers x0's (the
    // LOWER element of the pair; the x86sem vadd corpus diverged exactly
    // there, x86sem record 993).  Delegating a NaN-carrying add therefore
    // lets the compiler build decide which NaN propagates -- a
    // gcc-version-dependent wrong-answer landmine (the same C source
    // delivers different bits under a different gcc).  The rule these
    // implement (hardware-probed on this i9-14900HX, and the mbrock rule
    // the FMA path already pins): the FIRST source operand's NaN wins,
    // delivered with sign+payload preserved and the quiet bit forced
    // (SNaN quieted); otherwise the SECOND operand's NaN quieted; only a
    // non-NaN pair reaches the host arithmetic, whose finite/denormal/inf
    // and invalid-indefinite results are the same bits on any x86 host.
    static bool is_nan_bits64(uint64_t u) {
        return ((u >> 52) & 0x7ffULL) == 0x7ffULL &&
               (u & 0xfffffffffffffULL) != 0;
    }
    static bool is_nan_bits32(uint32_t u) {
        return ((u >> 23) & 0xffu) == 0xffu && (u & 0x7fffffu) != 0;
    }
    static double quiet_nan_bits64(uint64_t u) {
        u |= 1ULL << 51;
        double v;
        memcpy(&v, &u, 8);
        return v;
    }
    static float quiet_nan_bits32(uint32_t u) {
        u |= 1u << 22;
        float v;
        memcpy(&v, &u, 4);
        return v;
    }

    static bool fma_info(ZydisMnemonic m, bool& is_pd, bool& scalar, bool& negate,
                         bool& sub, bool& addsub, bool& addsub_flip, int& form) {
        // form: 132/213/231, or 0 for legacy (231 semantics).
        // addsub: the VFMADDSUB/VFMSUBADD interleaved forms; addsub_flip
        // selects which lanes subtract (see exec_fma).
        is_pd = false;
        scalar = false;
        negate = false;
        sub = false;
        addsub = false;
        addsub_flip = false;
        form = 0;
        // NOTE: ZydisMnemonicGetString returns lowercase ("vfmadd132ps").
        const char* s = ZydisMnemonicGetString(m);
        if (!s || s[0] != 'v')
            return false;
        // Skip the vfmadd/vfmsub/vfnmadd/vfnmsub/vfmaddsub/vfmsubadd prefix.
        const char* p = s + 1; // "fmadd..."/"fmsub..."/"fnmadd..."/"fnmsub..."
        if (p[0] != 'f')
            return false;
        p += 1; // "madd..."/"msub..."/"nmadd..."/"nmsub..."
        if (p[0] == 'n') {
            negate = true;
            p += 1; // "madd..."/"msub..."
        }
        bool is_msub = false;
        if (p[0] == 'm' && p[1] == 's' && p[2] == 'u' && p[3] == 'b') {
            is_msub = true;
            p += 4; // 132pd / add132pd (VFMSUBADD) / ps / ...
        } else if (p[0] == 'm' && p[1] == 'a' && p[2] == 'd' && p[3] == 'd') {
            p += 4;
        } else {
            return false;
        }
        if (p[0] == 's' && p[1] == 'u' && p[2] == 'b') {
            // VFMADDSUB: even lanes subtract, odd lanes add.
            addsub = true;
            addsub_flip = false;
            p += 3;
        } else if (is_msub && p[0] == 'a' && p[1] == 'd' && p[2] == 'd') {
            // VFMSUBADD: even lanes add, odd lanes subtract (the mirror).
            addsub = true;
            addsub_flip = true;
            p += 3;
        }
        if (p[0] == '1' || p[0] == '2') {
            form = (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
            p += 3;
        }
        if (p[0] == 'p' && p[1] == 'd') {
            is_pd = true;
        } else if (p[0] == 'p' && p[1] == 's') {
            is_pd = false;
        } else if (p[0] == 's' && p[1] == 'd') {
            is_pd = true;
            scalar = true;
        } else if (p[0] == 's' && p[1] == 's') {
            is_pd = false;
            scalar = true;
        } else {
            return false;
        }
        sub = is_msub;
        if (addsub)
            sub = false; // the interleave decides per lane
        if (form == 0)
            form = 231;
        return true;
    }

    static void exec_fma(CPU* cpu, const Dec& d) {
        bool is_pd, scalar, negate, sub, addsub, addsub_flip;
        int form;
        if (!fma_info(d.insn.mnemonic, is_pd, scalar, negate, sub, addsub,
                      addsub_flip, form))
            guest_error(cpu, "bad fma mnemonic");
        unsigned elem = is_pd ? 8 : 4;
        unsigned w = 16;
        if (is_evex(d))
            w = evex_width(cpu, d);
        else {
            w = d.ops[0].size / 8;
            if (scalar) {
                if (w != 16 && w != 32)
                    guest_error(cpu, "bad scalar fma width");
            } else if (w != 16 && w != 32) {
                guest_error(cpu, "bad fma width");
            }
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "fma needs 3 operands");
        VecVal ab, bb, cb2, o, old;
        evex_load(cpu, d, ex[0], ab, w, elem); // dst doubles as an operand
        evex_load(cpu, d, ex[1], bb, w, elem);
        evex_load(cpu, d, ex[2], cb2, w, elem);
        // Map 132/213/231 to (x,y,z) with r = +/-x*y +/- z. Hardware-
        // verified with distinct dst/src2/src3 values: 132 multiplies DST by
        // SRC3 and adds SRC2; 213 multiplies DST by SRC2 and adds SRC3; 231
        // multiplies SRC2 by SRC3 and adds DST.
        uint8_t *x = ab, *y = bb, *z = cb2;
        if (form == 132) {
            x = ab;
            y = cb2;
            z = bb;
        } else if (form == 213) {
            x = bb;
            y = ab;
            z = cb2;
        } else { // 231
            x = bb;
            y = cb2;
            z = ab;
        }
        memcpy(o, z, w); // scalar upper lanes passthrough (overwritten below for lane 0)
        unsigned lanes = scalar ? 1 : w / elem;
        for (unsigned i = 0; i < lanes; i++) {
            bool do_sub = sub;
            if (addsub) {
                // VFMADDSUB: even lanes subtract, odd lanes add;
                // VFMSUBADD: mirrored. Hardware-verified: vfmaddsub132 with
                // dst=1, src2=3, src3=2 (product 3, addend 2) gives lanes
                // [1,5,1,5] = [3-2, 3+2, ...]; vfmsubadd gives [5,1,5,1].
                do_sub = ((i & 1) == 0) != addsub_flip;
            }
            // NaN rule (hardware-verified over NaN-in-each-operand probes
            // for all 12 form-family combinations, quieted-SNaN probes
            // included): a NaN operand propagates with its sign and payload
            // preserved EXCEPT that an SNaN is quieted (bit 51 / bit 22
            // set); no family negation ever flips a NaN sign; a NaN on the
            // product side (first multiplicand, then second) wins over a NaN
            // addend. The +/- pattern applies only to finite values (the
            // +/-inf path through the fused hardware instruction matches,
            // including the -QNaN indefinite for inf-inf / 0*inf).
            if (!is_pd) {
                float xf, yf, zf;
                memcpy(&xf, x + i * 4, 4);
                memcpy(&yf, y + i * 4, 4);
                memcpy(&zf, z + i * 4, 4);
                float r;
                if (std::isnan(xf))
                    r = quiet_nan(xf);
                else if (std::isnan(yf))
                    r = quiet_nan(yf);
                else if (std::isnan(zf))
                    r = quiet_nan(zf);
                else
                    r = fma_fused_f(negate ? -xf : xf, yf, do_sub ? -zf : zf);
                memcpy(o + i * 4, &r, 4);
            } else {
                double xd, yd, zd;
                memcpy(&xd, x + i * 8, 8);
                memcpy(&yd, y + i * 8, 8);
                memcpy(&zd, z + i * 8, 8);
                double r;
                if (std::isnan(xd))
                    r = quiet_nan(xd);
                else if (std::isnan(yd))
                    r = quiet_nan(yd);
                else if (std::isnan(zd))
                    r = quiet_nan(zd);
                else
                    r = fma_fused_d(negate ? -xd : xd, yd, do_sub ? -zd : zd);
                memcpy(o + i * 8, &r, 8);
            }
        }
        if (scalar && !is_evex(d)) {
            // VEX scalar: upper bits of dest preserved from old dst (already in o via memcpy from z? No: z for 231 is ab=old dst. For 132/213, z=bb/cb2... fix: upper lanes must come from OLD DEST (ab)).
            if (form != 231)
                memcpy(o + elem, ab + elem, w - elem);
            o.taint = ab.taint | bb.taint | cb2.taint;
            vec_store_bytes(cpu, d, ex[0], o, w, true, w);
        } else {
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, scalar ? 1 : w / elem, zeroing) : ~0ULL;
            if (scalar && is_evex(d)) {
                // EVEX scalar: only lane 0 masked; upper lanes from old dest.
                VecVal merged;
                memcpy(merged, old, w);
                if ((kbits & 1) || true) {
                    if ((kbits & 1))
                        memcpy(merged, o, elem);
                    else if (zeroing)
                        memset(merged, 0, elem);
                }
                merged.taint = ab.taint | bb.taint | cb2.taint;
                evex_store(cpu, d, ex[0], merged, old, w, w, ~0ULL, false);
            } else {
                o.taint = ab.taint | bb.taint | cb2.taint;
                evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
            }
        }
        cpu->rip = next_rip(cpu, d);
    }

// --- F16C: VCVTPH2PS / VCVTPS2PH (VEX + EVEX) -----------------------------------

    static __attribute__((target("avx,f16c"))) void exec_cvtph(CPU* cpu, const Dec& d) {
        bool to_ps = (d.insn.mnemonic == ZYDIS_MNEMONIC_VCVTPH2PS);
        unsigned w = 16;
        if (is_evex(d)) {
            w = evex_width(cpu, d);
        } else if (to_ps) {
            w = d.ops[0].size / 8;
            if (w != 16 && w != 32)
                guest_error(cpu, "bad cvtph width");
        } else {
            // VCVTPS2PH: dest holds half as many bytes as the float source.
            w = d.ops[1].size / 8;
            if (w != 16 && w != 32)
                guest_error(cpu, "bad cvtph width");
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, o, old;
        if (to_ps) {
            // src half-words: w/2 bytes (128-bit mem for 256-bit dst etc.).
            if (n < 2)
                guest_error(cpu, "cvtph2ps needs 2 operands");
            unsigned sw = w / 2;
            evex_load(cpu, d, ex[1], a, sw > MAX_VEC_BYTES ? MAX_VEC_BYTES : sw, 2);
            for (unsigned i = 0; i < w / 4; i++) {
                uint16_t h = 0;
                memcpy(&h, a + i * 2, 2);
                __m128 f = _mm_cvtph_ps(_mm_set1_epi16((short)h));
                memcpy(o + i * 4, &f, 4);
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, w / 4, zeroing) : ~0ULL;
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, 4, kbits, zeroing);
        } else {
            if (n < 3)
                guest_error(cpu, "cvtps2ph needs 3 operands");
            evex_load(cpu, d, ex[1], a, w, 4);
            unsigned imm = (unsigned)kload(cpu, d, ex[2], 8);
            // VCVTPS2PH rounding: imm[2]=1 -> use MXCSR.RC; imm[1:0] selects
            // RNE/RD/RU/RZ -- exactly the _mm_cvtps_ph rounding encoding.
            unsigned rnd = (imm & 4) ? 4 : (imm & 3);
            for (unsigned i = 0; i < w / 4; i++) {
                __m128 v = _mm_load_ss((float*)(a + i * 4));
                // _mm_cvtps_ph needs a compile-time immediate: dispatch on
                // the five reachable rounding values.
                __m128i h;
                switch (rnd) {
                case 0: h = _mm_cvtps_ph(v, 0x00); break;
                case 1: h = _mm_cvtps_ph(v, 0x01); break;
                case 2: h = _mm_cvtps_ph(v, 0x02); break;
                case 3: h = _mm_cvtps_ph(v, 0x03); break;
                default: h = _mm_cvtps_ph(v, 0x04); break;
                }
                uint16_t hv = (uint16_t)_mm_extract_epi16(h, 0);
                memcpy(o + i * 2, &hv, 2);
            }
            evex_old(cpu, d, ex[0], old, w / 2);
            bool zeroing = false;
            uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, w / 4, zeroing) : ~0ULL;
            // Dest is half-width; store via evex_store with elem=2 over w/2 bytes.
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w / 2, 2, kbits, zeroing);
        }
        cpu->rip = next_rip(cpu, d);
    }

// BF16: VCVTNE2PS2BF16 / VCVTNEPS2BF16 (RNE float32 -> bf16).
    static void exec_cvtnebf16(CPU* cpu, const Dec& d) {
        bool pair = (d.insn.mnemonic == ZYDIS_MNEMONIC_VCVTNE2PS2BF16);
        unsigned w = 16;
        if (is_evex(d))
            w = evex_width(cpu, d);
        else {
            w = d.ops[0].size / 8;
            if (w != 16 && w != 32)
                guest_error(cpu, "bad cvtnebf16 width");
        }
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, b, o, old;
        unsigned lanes = 0; // bf16 outputs
        if (!pair) {
            if (n < 2)
                guest_error(cpu, "cvtneps2bf16 needs 2 operands");
            evex_load(cpu, d, ex[1], a, w * 2 > MAX_VEC_BYTES ? MAX_VEC_BYTES : w * 2, 4);
            lanes = w / 2;
            for (unsigned i = 0; i < lanes; i++) {
                uint32_t x = 0;
                memcpy(&x, a + i * 4, 4);
                // RNE: add 0x7FFF + LSB, then truncate; keep NaN quiet.
                uint32_t lsb = (x >> 16) & 1;
                uint32_t r;
                if ((x & 0x7fffffff) > 0x7f800000)
                    r = (x >> 16) | 0x40; // quiet NaN
                else
                    r = (x + 0x7fff + lsb) >> 16;
                uint16_t h = (uint16_t)r;
                memcpy(o + i * 2, &h, 2);
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, lanes, zeroing) : ~0ULL;
            o.taint = a.taint | b.taint;
            evex_store(cpu, d, ex[0], o, old, w, 2, kbits, zeroing);
        } else {
            if (n < 3)
                guest_error(cpu, "cvtne2ps2bf16 needs 3 operands");
            evex_load(cpu, d, ex[1], a, w, 4);
            evex_load(cpu, d, ex[2], b, w, 4);
            lanes = w / 2;
            for (unsigned i = 0; i < lanes / 2; i++) {
                for (unsigned j = 0; j < 2; j++) {
                    uint32_t x = 0;
                    memcpy(&x, (j ? b : a) + i * 4, 4);
                    uint32_t lsb = (x >> 16) & 1;
                    uint32_t r;
                    if ((x & 0x7fffffff) > 0x7f800000)
                        r = (x >> 16) | 0x40;
                    else
                        r = (x + 0x7fff + lsb) >> 16;
                    uint16_t h = (uint16_t)r;
                    memcpy(o + i * 4 + j * 2, &h, 2);
                }
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = is_evex(d) ? evex_mask(cpu, d, lanes, zeroing) : ~0ULL;
            o.taint = a.taint | b.taint;
            evex_store(cpu, d, ex[0], o, old, w, 2, kbits, zeroing);
        }
        cpu->rip = next_rip(cpu, d);
    }

// VPCOMPRESSB/W/D/Q + VPEXPANDB/W/D/Q.
    static void exec_evex_compress(CPU* cpu, const Dec& d, bool expand) {
        unsigned elem = 1;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VPCOMPRESSW:
        case ZYDIS_MNEMONIC_VPEXPANDW: elem = 2; break;
        case ZYDIS_MNEMONIC_VPCOMPRESSD:
        case ZYDIS_MNEMONIC_VPEXPANDD: elem = 4; break;
        case ZYDIS_MNEMONIC_VPCOMPRESSQ:
        case ZYDIS_MNEMONIC_VPEXPANDQ: elem = 8; break;
        default: elem = 1; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "compress needs 2 operands");
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        VecVal a, o, old;
        if (!expand) {
            // Compress: enabled elements packed to low (reg) or contiguous (mem).
            // Per-element precise: evex_load only faults/taints enabled lanes.
            evex_load(cpu, d, ex[1], a, w, elem);
            memset(o, 0, w);
            o.taint = a.taint;
            unsigned out = 0;
            for (unsigned i = 0; i < w / elem; i++) {
                if ((kbits >> i) & 1) {
                    memcpy(o + out * elem, a + i * elem, elem);
                    out++;
                }
            }
            const auto& dop = d.ops[ex[0]];
            if (dop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                // Upper lanes: zero (or merge? compress to reg zeroes upper).
                evex_old(cpu, d, ex[0], old, w);
                o.taint = a.taint;
                evex_store(cpu, d, ex[0], o, old, w, w, ~0ULL, false);
            } else {
                // §4.7: compress-to-memory writes a popcount(k)-dependent number
                // of bytes -- a tainted mask is a KNOWN var-time leak (all modes).
                // (Compress/expand classify GUARANTEED so the generic operand
                // scan does not double-fire; this is the form-aware check.)
                check_evex_mem_mask(cpu, d);
                uint64_t addr = resolve_mem(cpu, dop, cpu->rip + d.insn.length);
                mem_store_bytes(cpu, addr, o, out * elem);
                // Only bytes actually written gain taint (enabled lanes only).
                note_store_op(cpu, addr, out * elem, o.taint);
            }
        } else {
            // Expand: contiguous (reg low / mem) loaded into enabled lanes.
            // Only bytes/elements actually read participate in taint.
            const auto& sop = d.ops[ex[1]];
            unsigned in = 0;
            for (unsigned i = 0; i < w / elem; i++)
                if ((kbits >> i) & 1)
                    in++;
            if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, width;
                if (!reg_to_vec(sop.reg.value, idx, width))
                    guest_error(cpu, "bad expand source");
                memcpy(a, cpu->xmm[idx].bytes, w);
                // Only low in*elem bytes are read; disabled high bytes ignored.
                // With whole-vector Taint, propagate only if something read.
                if (in > 0)
                    a.taint = cpu->xmm[idx].taint;
                else
                    a.taint.clear();
            } else {
                // §5: expand-from-memory reads a mask-dependent number of bytes
                // (mirror image of compress-store). Only a suspect, so this is
                // gated to --var-time-op=plausible and above.
                if (cpu->emu->var_time_op >= Emulator::ZG_VAR_TIME_PLAUSIBLE)
                    check_evex_mem_mask(cpu, d);
                uint64_t addr = resolve_mem(cpu, sop, cpu->rip + d.insn.length);
                memset(a, 0, w);
                if (in > 0) {
                    mem_load_bytes(cpu, addr, a, in * elem);
                    mem_get_taint(addr, in * elem, &a.taint);
                } else {
                    a.taint.clear();
                }
            }
            evex_old(cpu, d, ex[0], old, w);
            memcpy(o, old, w);
            o.taint = a.taint;
            unsigned inp = 0;
            for (unsigned i = 0; i < w / elem; i++) {
                if ((kbits >> i) & 1)
                    memcpy(o + i * elem, a + inp++ * elem, elem);
                else if (zeroing)
                    memset(o + i * elem, 0, elem);
            }
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        }
        cpu->rip = next_rip(cpu, d);
    }

// VALIGND/Q: double-shift of concatenated (a:b) by imm elements.
    static void exec_evex_align(CPU* cpu, const Dec& d) {
        unsigned elem = (d.insn.mnemonic == ZYDIS_MNEMONIC_VALIGNQ) ? 8 : 4;
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 4)
            guest_error(cpu, "valign needs 4 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        evex_load(cpu, d, ex[2], b, w, elem);
        unsigned lanes = w / elem;
        unsigned sh = (unsigned)kload(cpu, d, ex[3], 8) % (lanes + 1);
        for (unsigned i = 0; i < lanes; i++) {
            unsigned src = i + sh;
            if (src < lanes)
                memcpy(o + i * elem, b + src * elem, elem);
            else
                memcpy(o + i * elem, a + (src - lanes) * elem, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// Masked packed-float converts (EVEX forms of the phase-1 CVT handlers).
    static void exec_evex_cvt(CPU* cpu, const Dec& d, int kind) {
        // kind 0=dq2ps 1=tt_ps2dq 2=ps2dq 3=pd2ps 4=ps2pd 5=dq2pd
        // ELEMENT GRANULARITY RULE (the converts are the canonical
        // source-vs-dest conflation): evex_width() is the DEST width for the
        // widening kinds (4/5) and the SOURCE width for the narrowing kind
        // (3). The SOURCE element is 4 bytes (int32/float) except the
        // narrowing double source (8 bytes), and the SOURCE load's mask and
        // broadcast granularity follow the SOURCE element and SOURCE lane
        // count -- NOT the dest element:
        //   * vcvtps2pd zmm{k1}{z}, m256: the source is 8 dwords; mask bit j
        //     feeds dest double j. The old code passed the dest element 8,
        //     so the mask computed 4 lanes, k1=0xF0 loaded NOTHING and the
        //     dest came out all zeros (hardware loads source dwords 4-7).
        //   * vcvtps2pd zmm, m256{1to8}: the broadcast element is the 4-byte
        //     source float replicated over the 32-byte source. The old code
        //     read 8 bytes as one element, converted 16 lanes (the source
        //     width fell back to the dest width) and wrote 128 bytes into
        //     the 64-byte VecVal -- a real stack OOB -- while vcvtdq2pd
        //     m256{1to8} died on the broadcast-element tripwire (the old
        //     width/count formula derived the DEST element 8 for these HV
        //     forms, whose broadcast element is the SOURCE element 4).
        // The narrowing kind (3) masks over the DEST dwords with a
        // full-width source read, which is exactly lanes = w/8 over sw = w,
        // so its load granularity is unchanged by this fix.
        unsigned selem = (kind == 3) ? 8 : 4;
        unsigned w = evex_width(cpu, d);
        unsigned sw = (kind >= 4) ? (w / 2) : w;
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex cvt needs 2 operands");
        VecVal a, o, old;
        evex_load(cpu, d, ex[1], a, sw, selem);
        memset(o, 0, MAX_VEC_BYTES);
        if (kind <= 2) {
            unsigned lanes = w / 4;
            for (unsigned i = 0; i < lanes; i++) {
                int32_t iv = 0;
                float fv = 0;
                memcpy(&iv, a + i * 4, 4);
                if (kind == 0) {
                    fv = (float)iv;
                    memcpy(o + i * 4, &fv, 4);
                } else {
                    memcpy(&fv, a + i * 4, 4);
                    int32_t r;
                    if (kind == 1)
                        r = (fv > 2147483647.0f || fv < -2147483648.0f || fv != fv)
                            ? (int32_t)0x80000000
                            : (int32_t)fv;
                    else
                        r = (int32_t)nearbyintf(fv);
                    memcpy(o + i * 4, &r, 4);
                }
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, 4, kbits, zeroing);
        } else if (kind == 3) {
            // pd2ps: w/2 bytes of floats from w bytes of doubles.
            unsigned lanes = w / 8;
            for (unsigned i = 0; i < lanes; i++) {
                double dv = 0;
                memcpy(&dv, a + i * 8, 8);
                float fv = (float)dv;
                memcpy(o + i * 4, &fv, 4);
            }
            evex_old(cpu, d, ex[0], old, w / 2);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w / 2, 4, kbits, zeroing);
        } else if (kind == 4) {
            // ps2pd: sw bytes of floats -> w bytes of doubles (sw = w/2, so
            // the dest lane count is sw/4 == w/8 and dw == w).
            unsigned lanes = sw / 4;
            for (unsigned i = 0; i < lanes; i++) {
                float fv = 0;
                memcpy(&fv, a + i * 4, 4);
                double dv = (double)fv;
                memcpy(o + i * 8, &dv, 8);
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, 8, kbits, zeroing);
        } else if (kind == 5) {
            // dq2pd: int32 -> double, widening like ps2pd but with an integer
            // source (VCVTDQ2PD): sw bytes of dwords -> w bytes of doubles.
            unsigned lanes = sw / 4;
            for (unsigned i = 0; i < lanes; i++) {
                int32_t iv = 0;
                memcpy(&iv, a + i * 4, 4);
                double dv = (double)iv;
                memcpy(o + i * 8, &dv, 8);
            }
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, lanes, zeroing);
            o.taint = a.taint;
            evex_store(cpu, d, ex[0], o, old, w, 8, kbits, zeroing);
        }
        cpu->rip = next_rip(cpu, d);
    }

// VINSERTF32X4/F64X2/I32X4/I64X2/F32X8/F64X4 + VEXTRACTF32X4/... (EVEX).
    static void exec_evex_ins_extract(CPU* cpu, const Dec& d, bool insert) {
        unsigned sub = 16;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VINSERTF32X8:
        case ZYDIS_MNEMONIC_VINSERTF64X4:
        case ZYDIS_MNEMONIC_VINSERTI32X8:
        case ZYDIS_MNEMONIC_VINSERTI64X4:
        case ZYDIS_MNEMONIC_VEXTRACTF32X8:
        case ZYDIS_MNEMONIC_VEXTRACTF64X4:
        case ZYDIS_MNEMONIC_VEXTRACTI32X8:
        case ZYDIS_MNEMONIC_VEXTRACTI64X4: sub = 32; break;
        default: sub = 16; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        VecVal a, b, o, old;
        if (!insert) {
            if (n < 3)
                guest_error(cpu, "vextract needs 3 operands");
            evex_load(cpu, d, ex[1], a, w, sub);
            unsigned sel = (unsigned)kload(cpu, d, ex[2], 8);
            unsigned off = (sel * sub) % w;
            memcpy(o, a + off, sub);
            evex_old(cpu, d, ex[0], old, sub);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, 1, zeroing);
            // Single sub-vector: mask bit 0 decides all-or-merge.
            if ((kbits & 1) || zeroing) {
                VecVal full;
                memcpy(full, (kbits & 1) ? o : old, sub);
                if (zeroing && !(kbits & 1))
                    memset(full, 0, sub);
                full.taint = a.taint | b.taint;
                evex_store(cpu, d, ex[0], full, old, sub, sub, ~0ULL, false);
            } else {
                old.taint = a.taint | b.taint;
                evex_store(cpu, d, ex[0], old, old, sub, sub, ~0ULL, false);
            }
        } else {
            if (n < 4)
                guest_error(cpu, "vinsert needs 4 operands");
            evex_load(cpu, d, ex[1], a, w, sub);
            evex_load(cpu, d, ex[2], b, sub, sub);
            unsigned sel = (unsigned)kload(cpu, d, ex[3], 8);
            unsigned off = (sel * sub) % w;
            memcpy(o, a, w);
            memcpy(o + off, b, sub);
            evex_old(cpu, d, ex[0], old, w);
            bool zeroing = false;
            uint64_t kbits = evex_mask(cpu, d, w / sub, zeroing);
            o.taint = a.taint | b.taint;
            evex_store(cpu, d, ex[0], o, old, w, sub, kbits, zeroing);
        }
        cpu->rip = next_rip(cpu, d);
    }

// VPMADD52LUQ/VPMADD52HUQ (AVX512-IFMA): per 64-bit lane the low 52 bits of
// the two source elements multiply; the low (LUQ) or high (HUQ) 52 bits of
// the product add into the accumulator's low 52 bits; the result's bits
// 63:52 are zero.  Scalar implementation: no host IFMA dependency.
    static void exec_vpmadd52(CPU* cpu, const Dec& d, bool high) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "vpmadd52 needs 3 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, 8);
        evex_load(cpu, d, ex[2], b, w, 8);
        evex_old(cpu, d, ex[0], old, w);
        const uint64_t m52 = (1ULL << 52) - 1;
        static const bool dbg52 = getenv("ZEG_DEBUG_52") != nullptr;
        for (unsigned lane = 0; lane < w; lane += 8) {
            uint64_t acc, x, y;
            memcpy(&acc, old + lane, 8);
            memcpy(&x, a + lane, 8);
            memcpy(&y, b + lane, 8);
            unsigned __int128 prod = (unsigned __int128)(x & m52) * (y & m52);
            // Hardware (verified): dst = acc + (the low (LUQ) or high (HUQ) 52
            // bits of the product), as a full 64-bit add -- the accumulator's
            // bits 63:52 pass through unmasked and are not zeroed.  (dst is its
            // own accumulator: only three explicit operands.)
            uint64_t add = high ? (uint64_t)(prod >> 52) : (uint64_t)prod & m52;
            uint64_t r = acc + add;
            if (dbg52)
                fprintf(stderr, "[ifma] %s lane%u acc=%016lx x=%016lx y=%016lx r=%016lx\n",
                        high ? "HUQ" : "LUQ", lane / 8, acc, x, y, r);
            memcpy(o + lane, &r, 8);
        }
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / 8, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, 8, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VPROLD/VPRORD/VPROLQ/VPRORQ (AVX512F imm8 rotates): rotate each element
// left/right by imm8 & (elem*8 - 1); masked-off lanes merge with the old
// destination (or zero with {z}); embedded 32/64-bit broadcast sources are
// handled by evex_load.
    static void exec_evex_rol(CPU* cpu, const Dec& d, unsigned elem, bool left) {
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 3)
            guest_error(cpu, "evex rotate needs 3 operands");
        VecVal a, o, old;
        evex_load(cpu, d, ex[1], a, w, elem);
        unsigned cnt = (unsigned)kload(cpu, d, ex[2], 8) & (elem * 8 - 1);
        for (unsigned i = 0; i < w; i += elem) {
            uint64_t v = 0;
            memcpy(&v, a + i, elem);
            uint64_t r;
            if (cnt == 0)
                r = v;
            else if (left)
                r = (v << cnt) | (v >> (elem * 8 - cnt));
            else
                r = (v >> cnt) | (v << (elem * 8 - cnt));
            memcpy(o + i, &r, elem);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// VSHUFF32X4/64X2/I32X4/I64X2 (EVEX lane shuffle by imm pairs).
    static void exec_evex_shufx(CPU* cpu, const Dec& d) {
        // VSHUFF64X2/VSHUFI64X2/VSHUFF32X4/VSHUFI32X4 shuffle 128-bit lanes
        // between the two sources (verified against hardware):
        //   EVEX.512: dst[0:256]   lanes come from SRC1's four 128-bit lanes,
        //             selected by imm8[1:0] (dst lane 0) and imm8[3:2] (lane 1);
        //             dst[256:512] lanes come from SRC2's four lanes, selected
        //             by imm8[5:4] (lane 2) and imm8[7:6] (lane 3).
        //   EVEX.256: dst lane 0 comes from SRC1's lane selected by imm8[0]
        //             and dst lane 1 from SRC2's lane selected by imm8[1]
        //             (each source has only two lanes here).
        // The write mask applies per element (qword for *64X2, dword for *32X4).
        unsigned elem;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_VSHUFF64X2:
        case ZYDIS_MNEMONIC_VSHUFI64X2: elem = 8; break;
        default: elem = 4; break;
        }
        unsigned w = evex_width(cpu, d);
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 4)
            guest_error(cpu, "vshufx needs 4 operands");
        VecVal a, b, o, old;
        evex_load(cpu, d, ex[1], a, w, 16, true);
        evex_load(cpu, d, ex[2], b, w, 16, true);
        unsigned order = (unsigned)kload(cpu, d, ex[3], 8);
        if (w == 64) {
            static const unsigned lane_sel[4] = {0, 2, 4, 6};
            for (unsigned j = 0; j < 4; j++) {
                const uint8_t* src = (j < 2) ? a : b;
                unsigned sel = (order >> lane_sel[j]) & 3;
                memcpy(o + j * 16, src + sel * 16, 16);
            }
        } else {
            memcpy(o, a + (order & 1) * 16, 16);
            memcpy(o + 16, b + ((order >> 1) & 1) * 16, 16);
        }
        evex_old(cpu, d, ex[0], old, w);
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, w / elem, zeroing);
        o.taint = a.taint | b.taint;
        evex_store(cpu, d, ex[0], o, old, w, elem, kbits, zeroing);
        cpu->rip = next_rip(cpu, d);
    }

// Master EVEX entry: handles every EVEX-encoded instruction we support.
// Also serves VEX-encoded VAES/VPCLMULQDQ/VGFNI (via their exec_* which
// accept both encodings) and VEX legacy gathers.
    static void exec_evex(CPU* cpu, const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        // Gather/scatter prefetch hints: architecturally NOP.
        if (mn_starts_with(m, "VGATHERPF") || mn_starts_with(m, "VSCATTERPF")) {
            cpu->rip = next_rip(cpu, d);
            return;
        }
        // Crypto (accept VEX + EVEX).
        if (is_aes_mn(m)) {
            exec_aes(cpu, d);
            return;
        }
        if (m == ZYDIS_MNEMONIC_VPCLMULQDQ) {
            exec_pclmul(cpu, d);
            return;
        }
        if (m == ZYDIS_MNEMONIC_VGF2P8AFFINEQB ||
            m == ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB ||
            m == ZYDIS_MNEMONIC_VGF2P8MULB) {
            exec_gfni(cpu, d);
            return;
        }
        // FMA / F16C / BF16 (accept VEX + EVEX).
        {
            bool is_pd, scalar, negate, sub, addsub, addsub_flip;
            int form;
            if (fma_info(m, is_pd, scalar, negate, sub, addsub, addsub_flip,
                         form)) {
                // FP16 (PH/SH) forms are unsupported; clean error below.
                const char* s = ZydisMnemonicGetString(m);
                size_t L = s ? strlen(s) : 0;
                if (L >= 2 && s[L - 2] == 'p' && s[L - 1] == 'h')
                    guest_error(cpu, "unsupported AVX512-FP16 operation");
                if (L >= 2 && s[L - 2] == 's' && s[L - 1] == 'h')
                    guest_error(cpu, "unsupported AVX512-FP16 operation");
                exec_fma(cpu, d);
                return;
            }
        }
        if (m == ZYDIS_MNEMONIC_VCVTPH2PS || m == ZYDIS_MNEMONIC_VCVTPS2PH) {
            exec_cvtph(cpu, d);
            return;
        }
        // EVEX packed + scalar float add/sub/mul (the FV/T1S FP arithmetic
        // family).  {k1}/{k1}{z}, {1toN} broadcast memory sources, and the
        // {er} static rounding control are all handled in exec_evex_fp.
        switch (m) {
        case ZYDIS_MNEMONIC_VADDPS: exec_evex_fp(cpu, d, 0, false, false); return;
        case ZYDIS_MNEMONIC_VADDPD: exec_evex_fp(cpu, d, 0, true, false); return;
        case ZYDIS_MNEMONIC_VSUBPS: exec_evex_fp(cpu, d, 2, false, false); return;
        case ZYDIS_MNEMONIC_VSUBPD: exec_evex_fp(cpu, d, 2, true, false); return;
        case ZYDIS_MNEMONIC_VMULPS: exec_evex_fp(cpu, d, 1, false, false); return;
        case ZYDIS_MNEMONIC_VMULPD: exec_evex_fp(cpu, d, 1, true, false); return;
        case ZYDIS_MNEMONIC_VADDSS: exec_evex_fp(cpu, d, 0, false, true); return;
        case ZYDIS_MNEMONIC_VADDSD: exec_evex_fp(cpu, d, 0, true, true); return;
        case ZYDIS_MNEMONIC_VSUBSS: exec_evex_fp(cpu, d, 2, false, true); return;
        case ZYDIS_MNEMONIC_VSUBSD: exec_evex_fp(cpu, d, 2, true, true); return;
        case ZYDIS_MNEMONIC_VMULSS: exec_evex_fp(cpu, d, 1, false, true); return;
        case ZYDIS_MNEMONIC_VMULSD: exec_evex_fp(cpu, d, 1, true, true); return;
        default: break;
        }
        if (m == ZYDIS_MNEMONIC_VCVTNE2PS2BF16 ||
            m == ZYDIS_MNEMONIC_VCVTNEPS2BF16) {
            exec_cvtnebf16(cpu, d);
            return;
        }
        // Opmask instructions.
        switch (m) {
        case ZYDIS_MNEMONIC_KMOVB:
        case ZYDIS_MNEMONIC_KMOVW:
        case ZYDIS_MNEMONIC_KMOVD:
        case ZYDIS_MNEMONIC_KMOVQ:
        case ZYDIS_MNEMONIC_KMOV:
        case ZYDIS_MNEMONIC_KNOTB:
        case ZYDIS_MNEMONIC_KNOTW:
        case ZYDIS_MNEMONIC_KNOTD:
        case ZYDIS_MNEMONIC_KNOTQ:
        case ZYDIS_MNEMONIC_KNOT:
        case ZYDIS_MNEMONIC_KORB:
        case ZYDIS_MNEMONIC_KORW:
        case ZYDIS_MNEMONIC_KORD:
        case ZYDIS_MNEMONIC_KORQ:
        case ZYDIS_MNEMONIC_KOR:
        case ZYDIS_MNEMONIC_KADDB:
        case ZYDIS_MNEMONIC_KADDW:
        case ZYDIS_MNEMONIC_KADDD:
        case ZYDIS_MNEMONIC_KADDQ:
        case ZYDIS_MNEMONIC_KANDB:
        case ZYDIS_MNEMONIC_KANDW:
        case ZYDIS_MNEMONIC_KANDD:
        case ZYDIS_MNEMONIC_KANDQ:
        case ZYDIS_MNEMONIC_KAND:
        case ZYDIS_MNEMONIC_KXORB:
        case ZYDIS_MNEMONIC_KXORW:
        case ZYDIS_MNEMONIC_KXORD:
        case ZYDIS_MNEMONIC_KXORQ:
        case ZYDIS_MNEMONIC_KXOR:
        case ZYDIS_MNEMONIC_KXNORB:
        case ZYDIS_MNEMONIC_KXNORW:
        case ZYDIS_MNEMONIC_KXNORD:
        case ZYDIS_MNEMONIC_KXNORQ:
        case ZYDIS_MNEMONIC_KXNOR:
        case ZYDIS_MNEMONIC_KANDNB:
        case ZYDIS_MNEMONIC_KANDNW:
        case ZYDIS_MNEMONIC_KANDND:
        case ZYDIS_MNEMONIC_KANDNQ:
        case ZYDIS_MNEMONIC_KANDN:
        case ZYDIS_MNEMONIC_KANDNR:
        case ZYDIS_MNEMONIC_KORTESTB:
        case ZYDIS_MNEMONIC_KORTESTW:
        case ZYDIS_MNEMONIC_KORTESTD:
        case ZYDIS_MNEMONIC_KORTESTQ:
        case ZYDIS_MNEMONIC_KORTEST:
        case ZYDIS_MNEMONIC_KTESTB:
        case ZYDIS_MNEMONIC_KTESTW:
        case ZYDIS_MNEMONIC_KTESTD:
        case ZYDIS_MNEMONIC_KTESTQ:
        case ZYDIS_MNEMONIC_KSHIFTLB:
        case ZYDIS_MNEMONIC_KSHIFTLW:
        case ZYDIS_MNEMONIC_KSHIFTLD:
        case ZYDIS_MNEMONIC_KSHIFTLQ:
        case ZYDIS_MNEMONIC_KSHIFTRB:
        case ZYDIS_MNEMONIC_KSHIFTRW:
        case ZYDIS_MNEMONIC_KSHIFTRD:
        case ZYDIS_MNEMONIC_KSHIFTRQ:
        case ZYDIS_MNEMONIC_KUNPCKBW:
        case ZYDIS_MNEMONIC_KUNPCKWD:
        case ZYDIS_MNEMONIC_KUNPCKDQ: exec_kop(cpu, d); return;
        default: break;
        }
        // Masked moves.
        switch (m) {
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_VMOVDQU8:
        case ZYDIS_MNEMONIC_VMOVDQU16:
        case ZYDIS_MNEMONIC_VMOVDQU32:
        case ZYDIS_MNEMONIC_VMOVDQU64:
        case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVDQU:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVUPS:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVUPD:
        case ZYDIS_MNEMONIC_VMOVNTDQ:
        case ZYDIS_MNEMONIC_VMOVNTPS:
        case ZYDIS_MNEMONIC_VMOVNTPD:
        case ZYDIS_MNEMONIC_VMOVNTDQA: exec_evex_move(cpu, d); return;
        default: break;
        }
        // Logic + ternlog.
        switch (m) {
        case ZYDIS_MNEMONIC_VPANDD:
        case ZYDIS_MNEMONIC_VPANDQ:
        case ZYDIS_MNEMONIC_VPAND: exec_evex_logic(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_VPORD:
        case ZYDIS_MNEMONIC_VPORQ:
        case ZYDIS_MNEMONIC_VPOR: exec_evex_logic(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_VPXORD:
        case ZYDIS_MNEMONIC_VPXORQ:
        case ZYDIS_MNEMONIC_VPXOR: exec_evex_logic(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VPANDND:
        case ZYDIS_MNEMONIC_VPANDNQ:
        case ZYDIS_MNEMONIC_VPANDN: exec_evex_logic(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_VPTERNLOGD:
        case ZYDIS_MNEMONIC_VPTERNLOGQ: exec_evex_ternlog(cpu, d); return;
        default: break;
        }
        // Compares.
        switch (m) {
        case ZYDIS_MNEMONIC_VPCMPB:
        case ZYDIS_MNEMONIC_VPCMPW:
        case ZYDIS_MNEMONIC_VPCMPD:
        case ZYDIS_MNEMONIC_VPCMPQ:
        case ZYDIS_MNEMONIC_VPCMPUB:
        case ZYDIS_MNEMONIC_VPCMPUW:
        case ZYDIS_MNEMONIC_VPCMPUD:
        case ZYDIS_MNEMONIC_VPCMPUQ: exec_evex_vpcmp(cpu, d); return;
        case ZYDIS_MNEMONIC_VPCMPEQB: exec_evex_pcmpeq_auto(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_VPCMPEQW: exec_evex_pcmpeq_auto(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_VPCMPEQD: exec_evex_pcmpeq_auto(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_VPCMPEQQ: exec_evex_pcmpeq_auto(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_VPCMPGTB: exec_evex_pcmpeq_auto(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_VPCMPGTW: exec_evex_pcmpeq_auto(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_VPCMPGTD: exec_evex_pcmpeq_auto(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_VPCMPGTQ: exec_evex_pcmpeq_auto(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_VPTESTMB:
        case ZYDIS_MNEMONIC_VPTESTMW:
        case ZYDIS_MNEMONIC_VPTESTMD:
        case ZYDIS_MNEMONIC_VPTESTMQ: exec_evex_vptestm(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPTESTNMB:
        case ZYDIS_MNEMONIC_VPTESTNMW:
        case ZYDIS_MNEMONIC_VPTESTNMD:
        case ZYDIS_MNEMONIC_VPTESTNMQ: exec_evex_vptestm(cpu, d, true); return;
        default: break;
        }
        // Integer arithmetic.
        switch (m) {
        case ZYDIS_MNEMONIC_VPADDB: exec_evex_padd(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_VPADDW: exec_evex_padd(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_VPADDD: exec_evex_padd(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_VPADDQ: exec_evex_padd(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_VPSUBB: exec_evex_padd(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_VPSUBW: exec_evex_padd(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_VPSUBD: exec_evex_padd(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_VPSUBQ: exec_evex_padd(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_VPMULLW: exec_evex_pmull(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VPMULLD: exec_evex_pmull(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_VPMULLQ: exec_evex_pmull(cpu, d, 8); return;
        case ZYDIS_MNEMONIC_VPMULHUW: exec_evex_pmulh(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_VPMULHW: exec_evex_pmulh(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_VPMULHRSW: exec_evex_pmulhrsw(cpu, d); return;
        case ZYDIS_MNEMONIC_VPMINUB: exec_evex_pminmax(cpu, d, 1, false, false); return;
        case ZYDIS_MNEMONIC_VPMINSB: exec_evex_pminmax(cpu, d, 1, true, false); return;
        case ZYDIS_MNEMONIC_VPMINUW: exec_evex_pminmax(cpu, d, 2, false, false); return;
        case ZYDIS_MNEMONIC_VPMINSW: exec_evex_pminmax(cpu, d, 2, true, false); return;
        case ZYDIS_MNEMONIC_VPMINUD: exec_evex_pminmax(cpu, d, 4, false, false); return;
        case ZYDIS_MNEMONIC_VPMINSD: exec_evex_pminmax(cpu, d, 4, true, false); return;
        case ZYDIS_MNEMONIC_VPMINUQ: exec_evex_pminmax(cpu, d, 8, false, false); return;
        case ZYDIS_MNEMONIC_VPMINSQ: exec_evex_pminmax(cpu, d, 8, true, false); return;
        case ZYDIS_MNEMONIC_VPMAXUB: exec_evex_pminmax(cpu, d, 1, false, true); return;
        case ZYDIS_MNEMONIC_VPMAXSB: exec_evex_pminmax(cpu, d, 1, true, true); return;
        case ZYDIS_MNEMONIC_VPMAXUW: exec_evex_pminmax(cpu, d, 2, false, true); return;
        case ZYDIS_MNEMONIC_VPMAXSW: exec_evex_pminmax(cpu, d, 2, true, true); return;
        case ZYDIS_MNEMONIC_VPMAXUD: exec_evex_pminmax(cpu, d, 4, false, true); return;
        case ZYDIS_MNEMONIC_VPMAXSD: exec_evex_pminmax(cpu, d, 4, true, true); return;
        case ZYDIS_MNEMONIC_VPMAXUQ: exec_evex_pminmax(cpu, d, 8, false, true); return;
        case ZYDIS_MNEMONIC_VPMAXSQ: exec_evex_pminmax(cpu, d, 8, true, true); return;
        case ZYDIS_MNEMONIC_VPAVGB: exec_evex_pavg_psad(cpu, d, false, 1); return;
        case ZYDIS_MNEMONIC_VPAVGW: exec_evex_pavg_psad(cpu, d, false, 2); return;
        case ZYDIS_MNEMONIC_VPSADBW: exec_evex_pavg_psad(cpu, d, true, 1); return;
        case ZYDIS_MNEMONIC_VPABSB: exec_evex_vpabs(cpu, d); return;
        case ZYDIS_MNEMONIC_VPABSW: exec_evex_vpabs(cpu, d); return;
        case ZYDIS_MNEMONIC_VPABSD: exec_evex_vpabs(cpu, d); return;
        case ZYDIS_MNEMONIC_VPABSQ: exec_evex_vpabs(cpu, d); return;
        default: break;
        }
        // Shifts.
        switch (m) {
        case ZYDIS_MNEMONIC_VPSLLW: exec_evex_shift(cpu, d, 2, 0, false); return;
        case ZYDIS_MNEMONIC_VPSLLD: exec_evex_shift(cpu, d, 4, 0, false); return;
        case ZYDIS_MNEMONIC_VPSLLQ: exec_evex_shift(cpu, d, 8, 0, false); return;
        case ZYDIS_MNEMONIC_VPSRLW: exec_evex_shift(cpu, d, 2, 1, false); return;
        case ZYDIS_MNEMONIC_VPSRLD: exec_evex_shift(cpu, d, 4, 1, false); return;
        case ZYDIS_MNEMONIC_VPSRLQ: exec_evex_shift(cpu, d, 8, 1, false); return;
        case ZYDIS_MNEMONIC_VPSRAW: exec_evex_shift(cpu, d, 2, 2, false); return;
        case ZYDIS_MNEMONIC_VPSRAD: exec_evex_shift(cpu, d, 4, 2, false); return;
        case ZYDIS_MNEMONIC_VPSRAQ: exec_evex_shift(cpu, d, 8, 2, false); return;
        case ZYDIS_MNEMONIC_VPSLLDQ:
        case ZYDIS_MNEMONIC_VPSRLDQ: exec_evex_shift(cpu, d, 1, 0, false); return;
        case ZYDIS_MNEMONIC_VPSLLVW: exec_evex_shift(cpu, d, 2, 0, true); return;
        case ZYDIS_MNEMONIC_VPSLLVD: exec_evex_shift(cpu, d, 4, 0, true); return;
        case ZYDIS_MNEMONIC_VPSLLVQ: exec_evex_shift(cpu, d, 8, 0, true); return;
        case ZYDIS_MNEMONIC_VPSRLVW: exec_evex_shift(cpu, d, 2, 1, true); return;
        case ZYDIS_MNEMONIC_VPSRLVD: exec_evex_shift(cpu, d, 4, 1, true); return;
        case ZYDIS_MNEMONIC_VPSRLVQ: exec_evex_shift(cpu, d, 8, 1, true); return;
        case ZYDIS_MNEMONIC_VPSRAVW: exec_evex_shift(cpu, d, 2, 2, true); return;
        case ZYDIS_MNEMONIC_VPSRAVD: exec_evex_shift(cpu, d, 4, 2, true); return;
        case ZYDIS_MNEMONIC_VPSRAVQ: exec_evex_shift(cpu, d, 8, 2, true); return;
        default: break;
        }
        // Broadcast.
        switch (m) {
        case ZYDIS_MNEMONIC_VPBROADCASTB:
        case ZYDIS_MNEMONIC_VPBROADCASTW:
        case ZYDIS_MNEMONIC_VPBROADCASTD:
        case ZYDIS_MNEMONIC_VPBROADCASTQ:
        case ZYDIS_MNEMONIC_VBROADCASTSS:
        case ZYDIS_MNEMONIC_VBROADCASTSD:
        case ZYDIS_MNEMONIC_VBROADCASTF32X2:
        case ZYDIS_MNEMONIC_VBROADCASTF32X4:
        case ZYDIS_MNEMONIC_VBROADCASTF32X8:
        case ZYDIS_MNEMONIC_VBROADCASTF64X2:
        case ZYDIS_MNEMONIC_VBROADCASTF64X4:
        case ZYDIS_MNEMONIC_VBROADCASTI32X2:
        case ZYDIS_MNEMONIC_VBROADCASTI32X4:
        case ZYDIS_MNEMONIC_VBROADCASTI32X8:
        case ZYDIS_MNEMONIC_VBROADCASTI64X2:
        case ZYDIS_MNEMONIC_VBROADCASTI64X4:
        case ZYDIS_MNEMONIC_VBROADCASTI128:
        case ZYDIS_MNEMONIC_VPBROADCASTMW2D:
        case ZYDIS_MNEMONIC_VPBROADCASTMB2Q: exec_evex_broadcast(cpu, d); return;
        default: break;
        }
        // Permutes.
        switch (m) {
        case ZYDIS_MNEMONIC_VPERMB: exec_evex_perm(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_VPERMW: exec_evex_perm(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_VPERMD: exec_evex_perm(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VPERMI2B: exec_evex_permt2(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_VPERMI2W: exec_evex_permt2(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_VPERMI2D: exec_evex_permt2(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_VPERMI2Q: exec_evex_permt2(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_VPERMT2B: exec_evex_permt2(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_VPERMT2W: exec_evex_permt2(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_VPERMT2D: exec_evex_permt2(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_VPERMT2Q: exec_evex_permt2(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_VMOVD: exec_evex_movd(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VMOVQ: exec_evex_movd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VMOVSD: // scalar FP moves with EVEX masking
        case ZYDIS_MNEMONIC_VMOVSS: exec_evex_movs_scalar(cpu, d); return;
        case ZYDIS_MNEMONIC_VPERMILPS:
        case ZYDIS_MNEMONIC_VPERMILPD: exec_evex_perm(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_VPERMPD:
        case ZYDIS_MNEMONIC_VPERMQ: exec_evex_perm(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_VPSHUFD: exec_evex_perm(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_VSHUFPS:
        case ZYDIS_MNEMONIC_VSHUFPD: exec_evex_perm(cpu, d, 6); return;
        default: break;
        }
        // Blends.
        switch (m) {
        case ZYDIS_MNEMONIC_VPBLENDMB:
        case ZYDIS_MNEMONIC_VPBLENDMW:
        case ZYDIS_MNEMONIC_VPBLENDMD:
        case ZYDIS_MNEMONIC_VPBLENDMQ:
        case ZYDIS_MNEMONIC_VBLENDMPS:
        case ZYDIS_MNEMONIC_VBLENDMPD: exec_evex_blend(cpu, d); return;
        default: break;
        }
        // Converts.
        switch (m) {
        case ZYDIS_MNEMONIC_VPMOVSXBW: exec_evex_pmovsx(cpu, d, 1, 2, true); return;
        case ZYDIS_MNEMONIC_VPMOVSXBD: exec_evex_pmovsx(cpu, d, 1, 4, true); return;
        case ZYDIS_MNEMONIC_VPMOVSXBQ: exec_evex_pmovsx(cpu, d, 1, 8, true); return;
        case ZYDIS_MNEMONIC_VPMOVSXWD: exec_evex_pmovsx(cpu, d, 2, 4, true); return;
        case ZYDIS_MNEMONIC_VPMOVSXWQ: exec_evex_pmovsx(cpu, d, 2, 8, true); return;
        case ZYDIS_MNEMONIC_VPMOVSXDQ: exec_evex_pmovsx(cpu, d, 4, 8, true); return;
        case ZYDIS_MNEMONIC_VPMOVZXBW: exec_evex_pmovsx(cpu, d, 1, 2, false); return;
        case ZYDIS_MNEMONIC_VPMOVZXBD: exec_evex_pmovsx(cpu, d, 1, 4, false); return;
        case ZYDIS_MNEMONIC_VPMOVZXBQ: exec_evex_pmovsx(cpu, d, 1, 8, false); return;
        case ZYDIS_MNEMONIC_VPMOVZXWD: exec_evex_pmovsx(cpu, d, 2, 4, false); return;
        case ZYDIS_MNEMONIC_VPMOVZXWQ: exec_evex_pmovsx(cpu, d, 2, 8, false); return;
        case ZYDIS_MNEMONIC_VPMOVZXDQ: exec_evex_pmovsx(cpu, d, 4, 8, false); return;
        case ZYDIS_MNEMONIC_VPMOVDB: exec_evex_pmov_down(cpu, d, 4, 1, 0); return;
        case ZYDIS_MNEMONIC_VPMOVDW: exec_evex_pmov_down(cpu, d, 4, 2, 0); return;
        case ZYDIS_MNEMONIC_VPMOVQB: exec_evex_pmov_down(cpu, d, 8, 1, 0); return;
        case ZYDIS_MNEMONIC_VPMOVQD: exec_evex_pmov_down(cpu, d, 8, 4, 0); return;
        case ZYDIS_MNEMONIC_VPMOVQW: exec_evex_pmov_down(cpu, d, 8, 2, 0); return;
        case ZYDIS_MNEMONIC_VPMOVWB: exec_evex_pmov_down(cpu, d, 2, 1, 0); return;
        case ZYDIS_MNEMONIC_VPMOVSDB: exec_evex_pmov_down(cpu, d, 4, 1, 1); return;
        case ZYDIS_MNEMONIC_VPMOVSDW: exec_evex_pmov_down(cpu, d, 4, 2, 1); return;
        case ZYDIS_MNEMONIC_VPMOVSQB: exec_evex_pmov_down(cpu, d, 8, 1, 1); return;
        case ZYDIS_MNEMONIC_VPMOVSQD: exec_evex_pmov_down(cpu, d, 8, 4, 1); return;
        case ZYDIS_MNEMONIC_VPMOVSQW: exec_evex_pmov_down(cpu, d, 8, 2, 1); return;
        case ZYDIS_MNEMONIC_VPMOVSWB: exec_evex_pmov_down(cpu, d, 2, 1, 1); return;
        case ZYDIS_MNEMONIC_VPMOVUSDB: exec_evex_pmov_down(cpu, d, 4, 1, -1); return;
        case ZYDIS_MNEMONIC_VPMOVUSDW: exec_evex_pmov_down(cpu, d, 4, 2, -1); return;
        case ZYDIS_MNEMONIC_VPMOVUSQB: exec_evex_pmov_down(cpu, d, 8, 1, -1); return;
        case ZYDIS_MNEMONIC_VPMOVUSQD: exec_evex_pmov_down(cpu, d, 8, 4, -1); return;
        case ZYDIS_MNEMONIC_VPMOVUSQW: exec_evex_pmov_down(cpu, d, 8, 2, -1); return;
        case ZYDIS_MNEMONIC_VPMOVUSWB: exec_evex_pmov_down(cpu, d, 2, 1, -1); return;
        case ZYDIS_MNEMONIC_VPMOVM2B:
        case ZYDIS_MNEMONIC_VPMOVM2W:
        case ZYDIS_MNEMONIC_VPMOVM2D:
        case ZYDIS_MNEMONIC_VPMOVM2Q: exec_evex_movm(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPMOVB2M:
        case ZYDIS_MNEMONIC_VPMOVW2M:
        case ZYDIS_MNEMONIC_VPMOVD2M:
        case ZYDIS_MNEMONIC_VPMOVQ2M: exec_evex_movm(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VCVTDQ2PS: exec_evex_cvt(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_VCVTDQ2PD: exec_evex_cvt(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_VCVTTPS2DQ: exec_evex_cvt(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_VCVTPS2DQ: exec_evex_cvt(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VCVTPD2PS: exec_evex_cvt(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_VCVTPS2PD: exec_evex_cvt(cpu, d, 4); return;
        default: break;
        }
        // Misc integer.
        switch (m) {
        case ZYDIS_MNEMONIC_VPOPCNTB:
        case ZYDIS_MNEMONIC_VPOPCNTW:
        case ZYDIS_MNEMONIC_VPOPCNTD:
        case ZYDIS_MNEMONIC_VPOPCNTQ: exec_evex_popcnt_lzcnt(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPLZCNTD:
        case ZYDIS_MNEMONIC_VPLZCNTQ: exec_evex_popcnt_lzcnt(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VP2INTERSECTD:
        case ZYDIS_MNEMONIC_VP2INTERSECTQ: exec_evex_p2intersect(cpu, d); return;
        // EVEX insert/extract forms wired through the existing VEX
        // semantics handlers.  VPEXTRW's EVEX encoding (EVEX.128.66.0F.W0 C5
        // /r ib) is [r32/m16, xmm, imm8] and VPINSR{B,W,D,Q}'s EVEX
        // encodings are [xmm, xmm, r32/m*, imm8] -- both with NO write-mask
        // operand, so exec_pinsr's operand indexing is unchanged;
        // VINSERTPS's EVEX encoding (EVEX.NDS.LIG.66.0F3A.W0 21 /r ib) is
        // the same three-operand shape as its VEX form.  Reached by gcc
        // -march=native builds (djb's supercop crypto_decode/653x3 ref,
        // mult3sntrup653 ref).
        case ZYDIS_MNEMONIC_VINSERTPS: exec_extractps(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPEXTRW: exec_pinsr(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPINSRB: exec_pinsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPINSRW: exec_pinsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPINSRD: exec_pinsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPINSRQ: exec_pinsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPUNPCKLBW:
        case ZYDIS_MNEMONIC_VPUNPCKHBW:
        case ZYDIS_MNEMONIC_VPUNPCKLWD:
        case ZYDIS_MNEMONIC_VPUNPCKHWD:
        case ZYDIS_MNEMONIC_VPUNPCKLDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHDQ:
        case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        case ZYDIS_MNEMONIC_VUNPCKLPS:
        case ZYDIS_MNEMONIC_VUNPCKHPS:
        case ZYDIS_MNEMONIC_VUNPCKLPD:
        case ZYDIS_MNEMONIC_VUNPCKHPD: exec_evex_unpack(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_VPSHUFB: exec_evex_unpack(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_VPALIGNR: exec_evex_unpack(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VPBLENDVB: exec_evex_unpack(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_VPCOMPRESSB:
        case ZYDIS_MNEMONIC_VPCOMPRESSW:
        case ZYDIS_MNEMONIC_VPCOMPRESSD:
        case ZYDIS_MNEMONIC_VPCOMPRESSQ: exec_evex_compress(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPEXPANDB:
        case ZYDIS_MNEMONIC_VPEXPANDW:
        case ZYDIS_MNEMONIC_VPEXPANDD:
        case ZYDIS_MNEMONIC_VPEXPANDQ: exec_evex_compress(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VALIGND:
        case ZYDIS_MNEMONIC_VALIGNQ: exec_evex_align(cpu, d); return;
        case ZYDIS_MNEMONIC_VINSERTF32X4:
        case ZYDIS_MNEMONIC_VINSERTF64X2:
        case ZYDIS_MNEMONIC_VINSERTI32X4:
        case ZYDIS_MNEMONIC_VINSERTI64X2:
        case ZYDIS_MNEMONIC_VINSERTF32X8:
        case ZYDIS_MNEMONIC_VINSERTF64X4:
        case ZYDIS_MNEMONIC_VINSERTI32X8:
        case ZYDIS_MNEMONIC_VINSERTI64X4:
        case ZYDIS_MNEMONIC_VEXTRACTF32X4:
        case ZYDIS_MNEMONIC_VEXTRACTF64X2:
        case ZYDIS_MNEMONIC_VEXTRACTI32X4:
        case ZYDIS_MNEMONIC_VEXTRACTI64X2:
        case ZYDIS_MNEMONIC_VEXTRACTF32X8:
        case ZYDIS_MNEMONIC_VEXTRACTF64X4:
        case ZYDIS_MNEMONIC_VEXTRACTI32X8:
        case ZYDIS_MNEMONIC_VEXTRACTI64X4: {
            bool ins = (m == ZYDIS_MNEMONIC_VINSERTF32X4 || m == ZYDIS_MNEMONIC_VINSERTF64X2 ||
                        m == ZYDIS_MNEMONIC_VINSERTI32X4 || m == ZYDIS_MNEMONIC_VINSERTI64X2 ||
                        m == ZYDIS_MNEMONIC_VINSERTF32X8 || m == ZYDIS_MNEMONIC_VINSERTF64X4 ||
                        m == ZYDIS_MNEMONIC_VINSERTI32X8 || m == ZYDIS_MNEMONIC_VINSERTI64X4);
            exec_evex_ins_extract(cpu, d, ins);
            return;
        }
        case ZYDIS_MNEMONIC_VSHUFF32X4:
        case ZYDIS_MNEMONIC_VSHUFF64X2:
        case ZYDIS_MNEMONIC_VSHUFI32X4:
        case ZYDIS_MNEMONIC_VSHUFI64X2: exec_evex_shufx(cpu, d); return;
        case ZYDIS_MNEMONIC_VPMADD52LUQ: exec_vpmadd52(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPMADD52HUQ: exec_vpmadd52(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPROLD: exec_evex_rol(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_VPRORD: exec_evex_rol(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_VPROLQ: exec_evex_rol(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_VPRORQ: exec_evex_rol(cpu, d, 8, false); return;
        default: break;
        }
        // Gathers / scatters.
        switch (m) {
        case ZYDIS_MNEMONIC_VPGATHERDD: exec_evex_gather(cpu, d, 4, 4); return;
        case ZYDIS_MNEMONIC_VPGATHERDQ: exec_evex_gather(cpu, d, 4, 8); return;
        case ZYDIS_MNEMONIC_VPGATHERQD: exec_evex_gather(cpu, d, 8, 4); return;
        case ZYDIS_MNEMONIC_VPGATHERQQ: exec_evex_gather(cpu, d, 8, 8); return;
        case ZYDIS_MNEMONIC_VPSCATTERDD: exec_evex_scatter(cpu, d, 4, 4); return;
        case ZYDIS_MNEMONIC_VPSCATTERDQ: exec_evex_scatter(cpu, d, 4, 8); return;
        case ZYDIS_MNEMONIC_VPSCATTERQD: exec_evex_scatter(cpu, d, 8, 4); return;
        case ZYDIS_MNEMONIC_VPSCATTERQQ: exec_evex_scatter(cpu, d, 8, 8); return;
        default: break;
        }
        unimplemented(cpu, d, "EVEX (phase 2: unsupported EVEX form)");
    }


// EVEX VMOVD/VMOVQ: low-element moves between GPR, vector, and memory.
    static void exec_evex_movd(CPU* cpu, const Dec& d, bool is_q) {
        unsigned elem = is_q ? 8 : 4;
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex movd needs 2 operands");
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, 1, zeroing);
        bool enabled = (kbits & 1) != 0;
        const auto& dop = d.ops[ex[0]];
        const auto& sop = d.ops[ex[1]];
        int gidx, gsize, gshift;
        bool dst_is_gpr = (dop.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                           reg_to_gpr(dop.reg.value, gidx, gsize, gshift));
        if (dst_is_gpr) {
            // GPR <- xmm/mem. Per-element precise: disabled lanes (masked-off)
            // do not fault and do not taint; merging preserves old GPR taint.
            uint8_t tmp[8] = {0};
            Taint t;
            if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, width;
                if (!reg_to_vec(sop.reg.value, idx, width))
                    guest_error(cpu, "bad evex movd source");
                // Register source always readable; taint only if enabled.
                memcpy(tmp, cpu->xmm[idx].bytes, elem);
                if (enabled)
                    t = cpu->xmm[idx].taint;
            } else if (sop.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                // §4.7: {k}-masked load -- the mask decides whether the line is
                // touched at all.
                check_evex_mem_mask(cpu, d);
                uint64_t addr = resolve_mem(cpu, sop, cpu->rip + d.insn.length);
                if (enabled) {
                    mem_load_bytes(cpu, addr, tmp, elem);
                    mem_get_taint(addr, elem, &t);
                } else {
                    // Disabled: no fault, no mem taint.
                    if (zeroing)
                        memset(tmp, 0, elem);
                    else {
                        // Merge: keep old GPR value.
                        Val old = op_load(cpu, d, ex[0]);
                        memcpy(tmp, &old.v, elem);
                        t = old.taint;
                    }
                }
            } else {
                guest_error(cpu, "bad evex movd source");
            }
            Val out;
            memcpy(&out.v, tmp, elem);
            out.taint = t;
            op_store(cpu, d, ex[0], out);
        } else {
            // xmm/mem <- GPR or xmm/mem (low element). Precise for masking.
            uint8_t tmp[8] = {0};
            Taint t;
            if (sop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, width;
                if (reg_to_vec(sop.reg.value, idx, width)) {
                    memcpy(tmp, cpu->xmm[idx].bytes, elem);
                    t = cpu->xmm[idx].taint;
                } else {
                    Val g = op_load(cpu, d, ex[1]);
                    memcpy(tmp, &g.v, elem);
                    t = g.taint;
                }
            } else if (sop.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                uint64_t addr = resolve_mem(cpu, sop, cpu->rip + d.insn.length);
                mem_load_bytes(cpu, addr, tmp, elem);
                mem_get_taint(addr, elem, &t);
            } else {
                guest_error(cpu, "bad evex movd source");
            }
            if (dop.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, width;
                if (!reg_to_vec(dop.reg.value, idx, width))
                    guest_error(cpu, "bad evex movd dest");
                Taint oldt = cpu->xmm[idx].taint;
                VecVal old;
                memcpy(old, cpu->xmm[idx].bytes, MAX_VEC_BYTES);
                VecVal merged;
                memcpy(merged, old, MAX_VEC_BYTES);
                if (enabled)
                    memcpy(merged, tmp, elem);
                else if (zeroing)
                    memset(merged, 0, elem);
                // AVX semantics: zero upper bits beyond elem? VMOVQ zeroes
                // bits above 64; VMOVD zeroes above 32.
                memset(merged + elem, 0, MAX_VEC_BYTES - elem);
                memcpy(cpu->xmm[idx].bytes, merged, MAX_VEC_BYTES);
                if (!enabled && !zeroing)
                    cpu->xmm[idx].taint = oldt;
                else if (zeroing && !enabled)
                    cpu->xmm[idx].taint.clear();
                else if (enabled && !zeroing)
                    cpu->xmm[idx].taint = oldt | t;
                else
                    cpu->xmm[idx].taint = t;
            } else if (dop.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                // §4.7: {k}-masked store -- the mask decides whether the line is
                // touched at all.
                check_evex_mem_mask(cpu, d);
                uint64_t addr = resolve_mem(cpu, dop, cpu->rip + d.insn.length);
                if (enabled) {
                    mem_store_bytes(cpu, addr, tmp, elem);
                    note_store_op(cpu, addr, elem, t);
                }
            } else {
                guest_error(cpu, "bad evex movd dest");
            }
        }
        cpu->rip = next_rip(cpu, d);
    }


// EVEX VMOVSD/VMOVSS: the scalar FP moves with EVEX write-masking. Zen
// 5-probed ground truth (2026-11-28 probes; elem = 8 for VMOVSD, 4 for
// VMOVSS; all three shapes had NO EVEX implementation before and panicked
// "unimplemented vmovsd" under -march=native guests using high xmm16-31):
//
//   LOAD  VMOVSD xmm1{k1}{z}, xmm2, m64   (10/r, mem rm):
//       DEST[elem*8-1:0]  = m64            when k1[0]=1; when k1[0]=0 the
//                                          low element merges (old value
//                                          survives) or zeroes under {z}.
//       DEST[MAXVL-1:elem*8] = 0           UNCONDITIONALLY -- merging
//                                          masking does NOT preserve the
//                                          old upper half (the dest is a
//                                          scalar entity, unlike the packed
//                                          ops). A {z} all-zero mask leaves
//                                          the whole register zeroed.
//   STORE VMOVSD m64{k1}, xmm1, xmm2      (11/r, mem rm; what gas's plain
//       mem[elem*8-1:0] = SRC1 low elem    2-op "vmovsd %xmm, mem" emits):
//                                          when k1[0]=0 there is NO memory
//                                          access at all (no fault, no
//                                          taint).
//   REG   VMOVSD xmm1{k1}{z}, xmm2, xmm3  (10/r, reg rm):
//       DEST[elem*8-1:0]  = SRC2 (rm;      k1[0] controlled, {z} zeroes)
//                          the FIRST AT&T operand -- hardware-verified
//                          which-source probe).
//       DEST[127:elem*8]  = SRC1[127:elem*8] (vvvv; UNMASKED -- written
//                          even when k1[0]=0).
//       DEST[MAXVL-1:128] = 0.
    static void exec_evex_movs_scalar(CPU* cpu, const Dec& d) {
        unsigned elem =
            (d.insn.mnemonic == ZYDIS_MNEMONIC_VMOVSS) ? 4 : 8;
        int ex[5];
        int n = evex_explicit(d, ex);
        if (n < 2)
            guest_error(cpu, "evex vmovs needs 2 operands");
        bool zeroing = false;
        uint64_t kbits = evex_mask(cpu, d, 1, zeroing);
        bool enabled = (kbits & 1) != 0;
        const auto& dop = d.ops[ex[0]];
        int dsti = -1, dstw = 0;
        if (dop.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // Store form: DEST is memory; the stored value is the first
            // register source's low element (Zydis ops[1], the vvvv slot
            // -- same convention the VEX path in exec_movsd_sse uses).
            check_evex_mem_mask(cpu, d);
            int srci = -1, srcw = 0;
            if (d.ops[ex[1]].type != ZYDIS_OPERAND_TYPE_REGISTER ||
                !reg_to_vec(d.ops[ex[1]].reg.value, srci, srcw))
                guest_error(cpu, "bad evex vmovs store source");
            uint64_t addr = resolve_mem(cpu, dop, cpu->rip + d.insn.length);
            if (enabled) {
                mem_store_bytes(cpu, addr, cpu->xmm[srci].bytes, elem);
                note_store_op(cpu, addr, elem, cpu->xmm[srci].taint);
            }
            cpu->rip = next_rip(cpu, d);
            return;
        }
        if (!reg_to_vec(dop.reg.value, dsti, dstw))
            guest_error(cpu, "unsupported EVEX vector dest");
        Taint oldt = cpu->xmm[dsti].taint;
        VecVal o;
        memset(o, 0, MAX_VEC_BYTES);
        if (n >= 3 && d.ops[ex[2]].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            // 3-op reg-reg-reg merge form.
            int s1i = -1, s1w = 0, s2i = -1, s2w = 0;
            if (!reg_to_vec(d.ops[ex[1]].reg.value, s1i, s1w) ||
                !reg_to_vec(d.ops[ex[2]].reg.value, s2i, s2w))
                guest_error(cpu, "bad evex vmovs sources");
            if (enabled)
                memcpy(o, cpu->xmm[s2i].bytes, elem);
            else if (zeroing)
                memset(o, 0, elem); // already zeroed above
            else
                memcpy(o, cpu->xmm[dsti].bytes, elem);
            // SRC1's upper half merges in UNMASKED.
            memcpy(o + elem, cpu->xmm[s1i].bytes + elem, 16 - elem);
            Taint out;
            if (enabled)
                out = cpu->xmm[s2i].taint;
            else if (zeroing)
                out.clear();
            else
                out = oldt;
            out = out | cpu->xmm[s1i].taint;
            memcpy(cpu->xmm[dsti].bytes, o, MAX_VEC_BYTES);
            cpu->xmm[dsti].taint = out;
            cpu->rip = next_rip(cpu, d);
            return;
        }
        // Load form (memory source; a 2-op reg source behaves the same but
        // never faults).
        Taint t;
        if (d.ops[ex[1]].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // Gating a scalar load: k1[0]=0 means no memory access at all.
            check_evex_mem_mask(cpu, d);
            uint64_t addr =
                resolve_mem(cpu, d.ops[ex[1]], cpu->rip + d.insn.length);
            if (enabled) {
                mem_load_bytes(cpu, addr, o, elem);
                mem_get_taint(addr, elem, &t);
            } else if (!zeroing) {
                // Merge: the old low element survives (its taint flows).
                memcpy(o, cpu->xmm[dsti].bytes, elem);
                t = oldt;
            }
        } else {
            int s2i = -1, s2w = 0;
            if (!reg_to_vec(d.ops[ex[1]].reg.value, s2i, s2w))
                guest_error(cpu, "bad evex vmovs source");
            if (enabled)
                memcpy(o, cpu->xmm[s2i].bytes, elem);
            else if (!zeroing)
                memcpy(o, cpu->xmm[dsti].bytes, elem);
            if (enabled)
                t = cpu->xmm[s2i].taint;
            else if (!zeroing)
                t = oldt;
        }
        // Everything above the scalar element zeroes unconditionally.
        memcpy(cpu->xmm[dsti].bytes, o, MAX_VEC_BYTES);
        cpu->xmm[dsti].taint = t;
        cpu->rip = next_rip(cpu, d);
    }


// RDPKRU/WRPKRU: user-mode PKRU access via host instructions.
    static void exec_pkru(CPU* cpu, const Dec& d, bool write) {
        if (write) {
            unsigned lo = (unsigned)cpu->gpr[ZG_RAX].val;
            unsigned hi = (unsigned)cpu->gpr[ZG_RDX].val;
            unsigned cx = (unsigned)cpu->gpr[ZG_RCX].val;
            if (cx != 0)
                guest_error(cpu, "guest SIGSEGV (wrpkru with ECX!=0)", cpu->rip);
            asm volatile("wrpkru" :: "a"(lo), "d"(hi), "c"(0u) : "cc");
        } else {
            unsigned cx = (unsigned)cpu->gpr[ZG_RCX].val;
            if (cx != 0)
                guest_error(cpu, "guest SIGSEGV (rdpkru with ECX!=0)", cpu->rip);
            unsigned lo = 0, hi = 0;
            asm volatile("rdpkru" : "=a"(lo), "=d"(hi) : "c"(0u));
            cpu->gpr[ZG_RAX].val = lo;
            cpu->gpr[ZG_RDX].val = hi;
            cpu->gpr[ZG_RAX].taint.clear();
            cpu->gpr[ZG_RDX].taint.clear();
        }
        cpu->rip = next_rip(cpu, d);
    }

    static bool has_vec_reg_operand(const Dec& d) {
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT)
                continue;
            if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                int idx, w;
                if (reg_to_vec(d.ops[i].reg.value, idx, w))
                    return true;
            }
        }
        return false;
    }

    static bool is_seg_reg(ZydisRegister r) {
        return r == ZYDIS_REGISTER_ES || r == ZYDIS_REGISTER_CS ||
            r == ZYDIS_REGISTER_SS || r == ZYDIS_REGISTER_DS ||
            r == ZYDIS_REGISTER_FS || r == ZYDIS_REGISTER_GS;
    }

    static bool touches_seg_or_sysreg(const Dec& d) {
        for (int i = 0; i < d.insn.operand_count; i++) {
            if (d.ops[i].visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT)
                continue;
            if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                ZydisRegister r = d.ops[i].reg.value;
                if (is_seg_reg(r))
                    return true;
                if ((r >= ZYDIS_REGISTER_CR0 && r <= ZYDIS_REGISTER_CR15) ||
                    (r >= ZYDIS_REGISTER_DR0 && r <= ZYDIS_REGISTER_DR15) ||
                    (r >= ZYDIS_REGISTER_TR0 && r <= ZYDIS_REGISTER_TR7) ||
                    r == ZYDIS_REGISTER_GDTR || r == ZYDIS_REGISTER_LDTR ||
                    r == ZYDIS_REGISTER_IDTR || r == ZYDIS_REGISTER_TR)
                    return true;
            }
        }
        return false;
    }

    static void exec_xlat(CPU* cpu, const Dec& d) {
        // XLAT's address is RBX + zero-extended AL: both are address components
        // (doc 3.1), so they are cannot-index (not cannot-var-time-op) values.
        if (cpu->gpr[ZG_RBX].taint.cannot_index ||
            cpu->gpr[ZG_RAX].taint.cannot_index)
            guest_error(cpu, "tainted (cannot-index) value used as XLAT table index/base",
                        0,
                        poison_history_of(cpu->gpr[ZG_RBX].taint.cannot_index
                                          ? cpu->gpr[ZG_RBX].taint
                                          : cpu->gpr[ZG_RAX].taint));
        uint64_t addr = cpu->gpr[ZG_RBX].val + (cpu->gpr[ZG_RAX].val & 0xff);
        uint8_t v = mem_load8(cpu, addr);
        cpu->gpr[ZG_RAX].val = (cpu->gpr[ZG_RAX].val & ~0xffULL) | v;
        // The loaded byte lands in AL: propagate its memory taint.
        Taint t;
        mem_get_taint(addr, 1, &t);
        cpu->gpr[ZG_RAX].taint |= t;
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_fsbase(CPU* cpu, const Dec& d) {
        bool is_fs = (d.insn.mnemonic == ZYDIS_MNEMONIC_RDFSBASE ||
                      d.insn.mnemonic == ZYDIS_MNEMONIC_WRFSBASE);
        bool is_read = (d.insn.mnemonic == ZYDIS_MNEMONIC_RDFSBASE ||
                        d.insn.mnemonic == ZYDIS_MNEMONIC_RDGSBASE);
        uint64_t& base = is_fs ? cpu->fs_base : cpu->gs_base;
        if (is_read) {
            Val out;
            out.v = base;
            op_store(cpu, d, 0, out);
        } else {
            Val v = op_load(cpu, d, 0);
            base = v.v;
        }
        cpu->rip = next_rip(cpu, d);
    }

    static void exec_nop_like(CPU* cpu, const Dec& d) {
        // Cache-control / prefetch hints perform no data access, but their
        // effective address is an ADDR timing dependency (doc 3.1), so it must
        // go through resolve_mem for the cannot-index base/index checks even
        // though nothing else happens. Keep them GUARANTEED for var-time (their
        // classification is untouched -- no data-dependent time in the datapath
        // itself). Everything else here never touches memory either:
        // PAUSE/fences/SERIALIZE/CLAC/STAC/FNOP/FWAIT have no memory operand at
        // all, and NOP's multi-byte encodings (0f 1f /0 and friends) use an
        // address encoding purely as padding -- the decorative operand must NOT
        // fault on tainted registers. So only the list below resolves its
        // address.
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_CLFLUSH:
        case ZYDIS_MNEMONIC_CLFLUSHOPT:
        case ZYDIS_MNEMONIC_CLWB:
        case ZYDIS_MNEMONIC_PREFETCH:
        case ZYDIS_MNEMONIC_PREFETCHW:
        case ZYDIS_MNEMONIC_PREFETCHNTA:
        case ZYDIS_MNEMONIC_PREFETCHT0:
        case ZYDIS_MNEMONIC_PREFETCHT1:
        case ZYDIS_MNEMONIC_PREFETCHT2:
            for (int i = 0; i < d.insn.operand_count; i++)
                if (d.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY)
                    (void)resolve_mem(cpu, d.ops[i], next_rip(cpu, d));
            break;
        default: break;
        }
        cpu->rip = next_rip(cpu, d);
    }


// FMA family via mnemonic-string prefix (precedent: fma_info): every
// VFMADD*/VFNMADD*/VFMSUB*/VFNMSUB* form (132/213/231 and the 4-operand
// forms, PS/PD/SS/SD, plus VFMADDSUB*/VFMSUBADD*) can hit subnormal
// assists (§4.5a) => KNOWN.
    static bool mn_is_fma(ZydisMnemonic m) {
        return mn_starts_with(m, "VFMADD") || mn_starts_with(m, "VFNMADD") ||
            mn_starts_with(m, "VFMSUB") || mn_starts_with(m, "VFNMSUB");
    }

// All implemented opmask instructions: every x86-64 mnemonic starting with
// "K" operates on k registers (doc 7.1 "all K* operations") => GUARANTEED.
    static bool mn_is_kop(ZydisMnemonic m) {
        const char* s = ZydisMnemonicGetString(m);
        return s && s[0] == 'K';
    }

    static VarTimeClass var_time_class(ZydisMnemonic m) {
        if (mn_is_fma(m))
            return VarTimeClass::KNOWN;
        if (mn_is_kop(m))
            return VarTimeClass::GUARANTEED;
        switch (m) {
            // ---- §4.1 integer division ------------------------------------------
        case ZYDIS_MNEMONIC_DIV:
        case ZYDIS_MNEMONIC_IDIV:
            // ---- §4.2 PDEP/PEXT (mask operand; AMD Zen 1/2 microcode) ------------
        case ZYDIS_MNEMONIC_PDEP:
        case ZYDIS_MNEMONIC_PEXT:
            // ---- §4.9 CPUID / XSAVE family ---------------------------------------
        case ZYDIS_MNEMONIC_CPUID:
        case ZYDIS_MNEMONIC_XSAVE:
        case ZYDIS_MNEMONIC_XSAVE64:
        case ZYDIS_MNEMONIC_XSAVEOPT:
        case ZYDIS_MNEMONIC_XSAVEOPT64:
        case ZYDIS_MNEMONIC_XSAVEC:
        case ZYDIS_MNEMONIC_XSAVEC64:
        case ZYDIS_MNEMONIC_XSAVES:
        case ZYDIS_MNEMONIC_XSAVES64:
        case ZYDIS_MNEMONIC_XRSTOR:
        case ZYDIS_MNEMONIC_XRSTOR64:
        case ZYDIS_MNEMONIC_XRSTORS:
        case ZYDIS_MNEMONIC_XRSTORS64:
            return VarTimeClass::KNOWN;

            // ---- §4.5a FP add/sub/mul + denormal assists --------------------------
        case ZYDIS_MNEMONIC_ADDSS:
        case ZYDIS_MNEMONIC_VADDSS:
        case ZYDIS_MNEMONIC_ADDSD:
        case ZYDIS_MNEMONIC_VADDSD:
        case ZYDIS_MNEMONIC_ADDPS:
        case ZYDIS_MNEMONIC_VADDPS:
        case ZYDIS_MNEMONIC_ADDPD:
        case ZYDIS_MNEMONIC_VADDPD:
        case ZYDIS_MNEMONIC_SUBSS:
        case ZYDIS_MNEMONIC_VSUBSS:
        case ZYDIS_MNEMONIC_SUBSD:
        case ZYDIS_MNEMONIC_VSUBSD:
        case ZYDIS_MNEMONIC_SUBPS:
        case ZYDIS_MNEMONIC_VSUBPS:
        case ZYDIS_MNEMONIC_SUBPD:
        case ZYDIS_MNEMONIC_VSUBPD:
        case ZYDIS_MNEMONIC_MULSS:
        case ZYDIS_MNEMONIC_VMULSS:
        case ZYDIS_MNEMONIC_MULSD:
        case ZYDIS_MNEMONIC_VMULSD:
        case ZYDIS_MNEMONIC_MULPS:
        case ZYDIS_MNEMONIC_VMULPS:
        case ZYDIS_MNEMONIC_MULPD:
        case ZYDIS_MNEMONIC_VMULPD:
        case ZYDIS_MNEMONIC_ADDSUBPS:
        case ZYDIS_MNEMONIC_VADDSUBPS:
        case ZYDIS_MNEMONIC_ADDSUBPD:
        case ZYDIS_MNEMONIC_VADDSUBPD:
        case ZYDIS_MNEMONIC_HADDPS:
        case ZYDIS_MNEMONIC_VHADDPS:
        case ZYDIS_MNEMONIC_HADDPD:
        case ZYDIS_MNEMONIC_VHADDPD:
        case ZYDIS_MNEMONIC_HSUBPS:
        case ZYDIS_MNEMONIC_VHSUBPS:
        case ZYDIS_MNEMONIC_HSUBPD:
        case ZYDIS_MNEMONIC_VHSUBPD:
            // ---- §4.5a FP->FP and FP->int conversions (subnormal in/out) ----------
        case ZYDIS_MNEMONIC_CVTSS2SD:
        case ZYDIS_MNEMONIC_VCVTSS2SD:
        case ZYDIS_MNEMONIC_CVTSD2SS:
        case ZYDIS_MNEMONIC_VCVTSD2SS:
        case ZYDIS_MNEMONIC_CVTPS2PD:
        case ZYDIS_MNEMONIC_VCVTPS2PD:
        case ZYDIS_MNEMONIC_CVTPD2PS:
        case ZYDIS_MNEMONIC_VCVTPD2PS:
        case ZYDIS_MNEMONIC_VCVTPH2PS:
        case ZYDIS_MNEMONIC_VCVTPS2PH: // narrowing (doc 4.5a conversions group)
        case ZYDIS_MNEMONIC_CVTTSD2SI:
        case ZYDIS_MNEMONIC_VCVTTSD2SI:
        case ZYDIS_MNEMONIC_CVTTSS2SI:
        case ZYDIS_MNEMONIC_VCVTTSS2SI:
        case ZYDIS_MNEMONIC_CVTPS2DQ:
        case ZYDIS_MNEMONIC_VCVTPS2DQ:
        case ZYDIS_MNEMONIC_CVTTPS2DQ:
        case ZYDIS_MNEMONIC_VCVTTPS2DQ: // the FP->int CVT* forms (doc 4.5a
            // "FP->int CVT*/CVTT*": subnormal
            // source)
        case ZYDIS_MNEMONIC_CVTPD2DQ:
        case ZYDIS_MNEMONIC_VCVTPD2DQ:
        case ZYDIS_MNEMONIC_CVTTPD2DQ:
        case ZYDIS_MNEMONIC_VCVTTPD2DQ: // the packed double->int CVT* family
            // (doc 4.5a "FP->int CVT*/CVTT*":
            // subnormal source)
            // ---- §4.5b FP divide and square root ----------------------------------
        case ZYDIS_MNEMONIC_DIVSS:
        case ZYDIS_MNEMONIC_VDIVSS:
        case ZYDIS_MNEMONIC_DIVSD:
        case ZYDIS_MNEMONIC_VDIVSD:
        case ZYDIS_MNEMONIC_DIVPS:
        case ZYDIS_MNEMONIC_VDIVPS:
        case ZYDIS_MNEMONIC_DIVPD:
        case ZYDIS_MNEMONIC_VDIVPD:
        case ZYDIS_MNEMONIC_SQRTSS:
        case ZYDIS_MNEMONIC_VSQRTSS:
        case ZYDIS_MNEMONIC_SQRTSD:
        case ZYDIS_MNEMONIC_VSQRTSD:
        case ZYDIS_MNEMONIC_SQRTPS:
        case ZYDIS_MNEMONIC_VSQRTPS:
        case ZYDIS_MNEMONIC_SQRTPD:
        case ZYDIS_MNEMONIC_VSQRTPD:
            // ---- §4.6 MCDT SIMD integer multiplies --------------------------------
        case ZYDIS_MNEMONIC_PMADDUBSW:
        case ZYDIS_MNEMONIC_VPMADDUBSW:
        case ZYDIS_MNEMONIC_PMADDWD:
        case ZYDIS_MNEMONIC_VPMADDWD:
        case ZYDIS_MNEMONIC_PMULDQ:
        case ZYDIS_MNEMONIC_VPMULDQ:
        case ZYDIS_MNEMONIC_PMULHUW:
        case ZYDIS_MNEMONIC_VPMULHUW:
        case ZYDIS_MNEMONIC_PMULHW:
        case ZYDIS_MNEMONIC_VPMULHW:
        case ZYDIS_MNEMONIC_PMULHRSW: // SSSE3 rounded-high multiply: same
        case ZYDIS_MNEMONIC_VPMULHRSW: // MCDT multiply datapath as PMULHW
        case ZYDIS_MNEMONIC_PMULLD:
        case ZYDIS_MNEMONIC_VPMULLD:
        case ZYDIS_MNEMONIC_PMULLW:
        case ZYDIS_MNEMONIC_VPMULLW:
        case ZYDIS_MNEMONIC_PMULUDQ:
        case ZYDIS_MNEMONIC_VPMULUDQ:
        case ZYDIS_MNEMONIC_VPMULLQ:
        case ZYDIS_MNEMONIC_VPLZCNTD:
        case ZYDIS_MNEMONIC_VPLZCNTQ:
            // ---- §4.7 masked memory ops / gathers / scatters ----------------------
        case ZYDIS_MNEMONIC_VMASKMOVPS:
        case ZYDIS_MNEMONIC_VMASKMOVPD:
        case ZYDIS_MNEMONIC_VPMASKMOVD:
        case ZYDIS_MNEMONIC_VPMASKMOVQ:
        case ZYDIS_MNEMONIC_VGATHERDPS:
        case ZYDIS_MNEMONIC_VGATHERDPD:
        case ZYDIS_MNEMONIC_VGATHERQPS:
        case ZYDIS_MNEMONIC_VGATHERQPD:
        case ZYDIS_MNEMONIC_VPGATHERDD:
        case ZYDIS_MNEMONIC_VPGATHERDQ:
        case ZYDIS_MNEMONIC_VPGATHERQD:
        case ZYDIS_MNEMONIC_VPGATHERQQ:
        case ZYDIS_MNEMONIC_VPSCATTERDD: // (the VSCATTERDPS-family FP scatter
        case ZYDIS_MNEMONIC_VPSCATTERDQ: //  forms are unimplemented)
        case ZYDIS_MNEMONIC_VPSCATTERQD:
        case ZYDIS_MNEMONIC_VPSCATTERQQ:
            // ---- §4.8 x87 arithmetic ----------------------------------------------
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FIADD:
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FISUB:
        case ZYDIS_MNEMONIC_FIMUL:
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FIDIV:
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FSQRT:
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1:
        case ZYDIS_MNEMONIC_FSIN:
        case ZYDIS_MNEMONIC_FCOS:
        case ZYDIS_MNEMONIC_FSINCOS:
        case ZYDIS_MNEMONIC_FPTAN:
        case ZYDIS_MNEMONIC_FPATAN:
        case ZYDIS_MNEMONIC_F2XM1:
        case ZYDIS_MNEMONIC_FYL2X:
        case ZYDIS_MNEMONIC_FSCALE:
        case ZYDIS_MNEMONIC_FRNDINT:
        case ZYDIS_MNEMONIC_FBLD:
        case ZYDIS_MNEMONIC_FBSTP:
            return VarTimeClass::KNOWN;

            // ---- §5 RCL/RCR (microcoded; the only shifts missing from DOIT) -------
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR:
            // ---- §5 ROUND* (special-value handling) -------------------------------
        case ZYDIS_MNEMONIC_ROUNDPS:
        case ZYDIS_MNEMONIC_VROUNDPS:
        case ZYDIS_MNEMONIC_ROUNDPD:
        case ZYDIS_MNEMONIC_VROUNDPD:
        case ZYDIS_MNEMONIC_ROUNDSS:
        case ZYDIS_MNEMONIC_VROUNDSS:
        case ZYDIS_MNEMONIC_ROUNDSD:
        case ZYDIS_MNEMONIC_VROUNDSD:
            // ---- §5 MIN/MAX/COMIS with DAZ clear ----------------------------------
        case ZYDIS_MNEMONIC_MINSS:
        case ZYDIS_MNEMONIC_VMINSS:
        case ZYDIS_MNEMONIC_MINSD:
        case ZYDIS_MNEMONIC_VMINSD:
        case ZYDIS_MNEMONIC_MINPS:
        case ZYDIS_MNEMONIC_VMINPS:
        case ZYDIS_MNEMONIC_MINPD:
        case ZYDIS_MNEMONIC_VMINPD:
        case ZYDIS_MNEMONIC_MAXSS:
        case ZYDIS_MNEMONIC_VMAXSS:
        case ZYDIS_MNEMONIC_MAXSD:
        case ZYDIS_MNEMONIC_VMAXSD:
        case ZYDIS_MNEMONIC_MAXPS:
        case ZYDIS_MNEMONIC_VMAXPS:
        case ZYDIS_MNEMONIC_MAXPD:
        case ZYDIS_MNEMONIC_VMAXPD:
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_VCOMISS:
        case ZYDIS_MNEMONIC_COMISD:
        case ZYDIS_MNEMONIC_VCOMISD:
        case ZYDIS_MNEMONIC_UCOMISS:
        case ZYDIS_MNEMONIC_VUCOMISS:
        case ZYDIS_MNEMONIC_UCOMISD:
        case ZYDIS_MNEMONIC_VUCOMISD:
            // ---- §5 scalar FP compares (the packed CMPPS/CMPPD forms are not
            //      implemented; the scalar forms are) -------------------------------
        case ZYDIS_MNEMONIC_CMPSS:
        case ZYDIS_MNEMONIC_VCMPSS:
        case ZYDIS_MNEMONIC_CMPSD:
        case ZYDIS_MNEMONIC_VCMPSD:
            // ---- §5 x87 compares / class tests ------------------------------------
        case ZYDIS_MNEMONIC_FCOM:
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FUCOM:
        case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FICOM:
        case ZYDIS_MNEMONIC_FICOMP:
        case ZYDIS_MNEMONIC_FCOMPP: // doc 5 "FCOM*"
        case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FCOMI:
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMI:
        case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FTST:
        case ZYDIS_MNEMONIC_FXAM:
            // ---- §5 LDMXCSR (partially serializing; VLDMXCSR is unimplemented) ----
        case ZYDIS_MNEMONIC_LDMXCSR:
            // ---- §5 XGETBV (ECX selects the XCR) ----------------------------------
        case ZYDIS_MNEMONIC_XGETBV:
            // ---- §5 INCSSP (CET: the SDM says only the first/last entries are
            //      touched, but the count is a suspect input) ------------------------
        case ZYDIS_MNEMONIC_INCSSPD:
        case ZYDIS_MNEMONIC_INCSSPQ:
            // ---- §5 FLD from memory (a subnormal/SNaN load may need normalization
            //      assists; the register form is doc-7.2 data movement and stays
            //      guaranteed -- carved out in check_var_time) ----------------------
        case ZYDIS_MNEMONIC_FLD:
            // ---- §5 CMPXCHG (form-aware: memory form only, see check_var_time) ----
        case ZYDIS_MNEMONIC_CMPXCHG:
            // ---- §5 CMPXCHG8B/16B (implicit comparand) ----------------------------
        case ZYDIS_MNEMONIC_CMPXCHG8B:
        case ZYDIS_MNEMONIC_CMPXCHG16B:
            return VarTimeClass::PLAUSIBLE;

            // ---- §6+§7 guaranteed constant-time ------------------------------------
            // Integer ALU / shifts / bit ops / data movement.
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_ADC:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_OR:
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_CMP:
        case ZYDIS_MNEMONIC_TEST:
        case ZYDIS_MNEMONIC_INC:
        case ZYDIS_MNEMONIC_DEC:
        case ZYDIS_MNEMONIC_NEG:
        case ZYDIS_MNEMONIC_NOT:
        case ZYDIS_MNEMONIC_ADCX:
        case ZYDIS_MNEMONIC_ADOX:
        case ZYDIS_MNEMONIC_ANDN:
        case ZYDIS_MNEMONIC_MUL:
        case ZYDIS_MNEMONIC_IMUL:
        case ZYDIS_MNEMONIC_MULX:
        case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR:
        case ZYDIS_MNEMONIC_SAR:
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR:
        case ZYDIS_MNEMONIC_SHLD:
        case ZYDIS_MNEMONIC_SHRD:
        case ZYDIS_MNEMONIC_SHLX:
        case ZYDIS_MNEMONIC_SHRX:
        case ZYDIS_MNEMONIC_SARX:
        case ZYDIS_MNEMONIC_RORX:
        case ZYDIS_MNEMONIC_BT:
        case ZYDIS_MNEMONIC_BTS:
        case ZYDIS_MNEMONIC_BTR:
        case ZYDIS_MNEMONIC_BTC:
        case ZYDIS_MNEMONIC_BSWAP:
        case ZYDIS_MNEMONIC_CBW:
        case ZYDIS_MNEMONIC_CWDE:
        case ZYDIS_MNEMONIC_CDQE:
        case ZYDIS_MNEMONIC_CWD:
        case ZYDIS_MNEMONIC_CDQ:
        case ZYDIS_MNEMONIC_CQO:
        case ZYDIS_MNEMONIC_MOVBE:
        case ZYDIS_MNEMONIC_CRC32:
        case ZYDIS_MNEMONIC_LAHF:
        case ZYDIS_MNEMONIC_SAHF:
        case ZYDIS_MNEMONIC_CLC:
        case ZYDIS_MNEMONIC_STC:
        case ZYDIS_MNEMONIC_CMC:
        case ZYDIS_MNEMONIC_CLD:
        case ZYDIS_MNEMONIC_STD:
        case ZYDIS_MNEMONIC_MOV:
        case ZYDIS_MNEMONIC_MOVZX:
        case ZYDIS_MNEMONIC_MOVSX:
        case ZYDIS_MNEMONIC_MOVSXD:
        case ZYDIS_MNEMONIC_LEA:
        case ZYDIS_MNEMONIC_PUSH:
        case ZYDIS_MNEMONIC_POP:
        case ZYDIS_MNEMONIC_MOVSB:
        case ZYDIS_MNEMONIC_MOVSW:
        case ZYDIS_MNEMONIC_MOVSD: // string form and the SSE scalar move
        case ZYDIS_MNEMONIC_MOVSQ:
        case ZYDIS_MNEMONIC_XCHG: // register form guaranteed; memory form LOCKed
        case ZYDIS_MNEMONIC_XADD: // (doc 6: LOCK-prefixed is not value-dependent)
            // Bit counts / scans / BMI.
        case ZYDIS_MNEMONIC_LZCNT:
        case ZYDIS_MNEMONIC_TZCNT:
        case ZYDIS_MNEMONIC_POPCNT:
        case ZYDIS_MNEMONIC_BSF:
        case ZYDIS_MNEMONIC_BSR:
        case ZYDIS_MNEMONIC_BEXTR:
        case ZYDIS_MNEMONIC_BLSI:
        case ZYDIS_MNEMONIC_BLSMSK:
        case ZYDIS_MNEMONIC_BLSR:
        case ZYDIS_MNEMONIC_BZHI:
            // Conditional.
            // (SETcc/CMOVcc families handled via is_setcc/is_cmovcc below.)
            // Crypto.
        case ZYDIS_MNEMONIC_AESDEC:
        case ZYDIS_MNEMONIC_AESDECLAST:
        case ZYDIS_MNEMONIC_AESENC:
        case ZYDIS_MNEMONIC_AESENCLAST:
        case ZYDIS_MNEMONIC_AESIMC:
        case ZYDIS_MNEMONIC_AESKEYGENASSIST:
        case ZYDIS_MNEMONIC_VAESDEC:
        case ZYDIS_MNEMONIC_VAESDECLAST:
        case ZYDIS_MNEMONIC_VAESENC:
        case ZYDIS_MNEMONIC_VAESENCLAST:
        case ZYDIS_MNEMONIC_VAESIMC:
        case ZYDIS_MNEMONIC_VAESKEYGENASSIST:
        case ZYDIS_MNEMONIC_PCLMULQDQ:
        case ZYDIS_MNEMONIC_VPCLMULQDQ:
        case ZYDIS_MNEMONIC_GF2P8AFFINEQB:
        case ZYDIS_MNEMONIC_GF2P8AFFINEINVQB:
        case ZYDIS_MNEMONIC_GF2P8MULB:
        case ZYDIS_MNEMONIC_VGF2P8AFFINEQB:
        case ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB:
        case ZYDIS_MNEMONIC_VGF2P8MULB:
        case ZYDIS_MNEMONIC_SHA1RNDS4:
        case ZYDIS_MNEMONIC_SHA1NEXTE:
        case ZYDIS_MNEMONIC_SHA1MSG1:
        case ZYDIS_MNEMONIC_SHA1MSG2:
        case ZYDIS_MNEMONIC_SHA256RNDS2:
        case ZYDIS_MNEMONIC_SHA256MSG1:
        case ZYDIS_MNEMONIC_SHA256MSG2:
            // SIMD integer: add/sub (incl. saturating), compare, min/max, logic.
        case ZYDIS_MNEMONIC_PADDB:
        case ZYDIS_MNEMONIC_VPADDB:
        case ZYDIS_MNEMONIC_PADDW:
        case ZYDIS_MNEMONIC_VPADDW:
        case ZYDIS_MNEMONIC_PADDD:
        case ZYDIS_MNEMONIC_VPADDD:
        case ZYDIS_MNEMONIC_PADDQ:
        case ZYDIS_MNEMONIC_VPADDQ:
        case ZYDIS_MNEMONIC_PSUBB:
        case ZYDIS_MNEMONIC_VPSUBB:
        case ZYDIS_MNEMONIC_PSUBW:
        case ZYDIS_MNEMONIC_VPSUBW:
        case ZYDIS_MNEMONIC_PSUBD:
        case ZYDIS_MNEMONIC_VPSUBD:
        case ZYDIS_MNEMONIC_PSUBQ:
        case ZYDIS_MNEMONIC_VPSUBQ:
        case ZYDIS_MNEMONIC_PADDSB:
        case ZYDIS_MNEMONIC_VPADDSB:
        case ZYDIS_MNEMONIC_PADDSW:
        case ZYDIS_MNEMONIC_VPADDSW:
        case ZYDIS_MNEMONIC_PADDUSB:
        case ZYDIS_MNEMONIC_VPADDUSB:
        case ZYDIS_MNEMONIC_PADDUSW:
        case ZYDIS_MNEMONIC_VPADDUSW:
        case ZYDIS_MNEMONIC_PSUBSB:
        case ZYDIS_MNEMONIC_VPSUBSB:
        case ZYDIS_MNEMONIC_PSUBSW:
        case ZYDIS_MNEMONIC_VPSUBSW:
        case ZYDIS_MNEMONIC_PSUBUSB:
        case ZYDIS_MNEMONIC_VPSUBUSB:
        case ZYDIS_MNEMONIC_PSUBUSW:
        case ZYDIS_MNEMONIC_VPSUBUSW:
        case ZYDIS_MNEMONIC_PCMPEQB:
        case ZYDIS_MNEMONIC_VPCMPEQB:
        case ZYDIS_MNEMONIC_PCMPEQW:
        case ZYDIS_MNEMONIC_VPCMPEQW:
        case ZYDIS_MNEMONIC_PCMPEQD:
        case ZYDIS_MNEMONIC_VPCMPEQD:
        case ZYDIS_MNEMONIC_PCMPEQQ:
        case ZYDIS_MNEMONIC_VPCMPEQQ:
        case ZYDIS_MNEMONIC_PCMPGTB:
        case ZYDIS_MNEMONIC_VPCMPGTB:
        case ZYDIS_MNEMONIC_PCMPGTW:
        case ZYDIS_MNEMONIC_VPCMPGTW:
        case ZYDIS_MNEMONIC_PCMPGTD:
        case ZYDIS_MNEMONIC_VPCMPGTD:
        case ZYDIS_MNEMONIC_PCMPGTQ:
        case ZYDIS_MNEMONIC_VPCMPGTQ:
        case ZYDIS_MNEMONIC_VPCMPB:
        case ZYDIS_MNEMONIC_VPCMPW:
        case ZYDIS_MNEMONIC_VPCMPD:
        case ZYDIS_MNEMONIC_VPCMPQ:
        case ZYDIS_MNEMONIC_VPCMPUB:
        case ZYDIS_MNEMONIC_VPCMPUW:
        case ZYDIS_MNEMONIC_VPCMPUD:
        case ZYDIS_MNEMONIC_VPCMPUQ:
        case ZYDIS_MNEMONIC_VPTESTMB:
        case ZYDIS_MNEMONIC_VPTESTMW:
        case ZYDIS_MNEMONIC_VPTESTMD:
        case ZYDIS_MNEMONIC_VPTESTMQ:
        case ZYDIS_MNEMONIC_VPTESTNMB:
        case ZYDIS_MNEMONIC_VPTESTNMW:
        case ZYDIS_MNEMONIC_VPTESTNMD:
        case ZYDIS_MNEMONIC_VPTESTNMQ:
        case ZYDIS_MNEMONIC_PMAXUB:
        case ZYDIS_MNEMONIC_VPMAXUB:
        case ZYDIS_MNEMONIC_PMAXSB:
        case ZYDIS_MNEMONIC_VPMAXSB:
        case ZYDIS_MNEMONIC_PMAXUW:
        case ZYDIS_MNEMONIC_VPMAXUW:
        case ZYDIS_MNEMONIC_PMAXSW:
        case ZYDIS_MNEMONIC_VPMAXSW:
        case ZYDIS_MNEMONIC_PMAXUD:
        case ZYDIS_MNEMONIC_VPMAXUD:
        case ZYDIS_MNEMONIC_PMAXSD:
        case ZYDIS_MNEMONIC_VPMAXSD:
        case ZYDIS_MNEMONIC_VPMAXUQ:
        case ZYDIS_MNEMONIC_VPMAXSQ:
        case ZYDIS_MNEMONIC_PMINUB:
        case ZYDIS_MNEMONIC_VPMINUB:
        case ZYDIS_MNEMONIC_PMINSB:
        case ZYDIS_MNEMONIC_VPMINSB:
        case ZYDIS_MNEMONIC_PMINUW:
        case ZYDIS_MNEMONIC_VPMINUW:
        case ZYDIS_MNEMONIC_PMINSW:
        case ZYDIS_MNEMONIC_VPMINSW:
        case ZYDIS_MNEMONIC_PMINUD:
        case ZYDIS_MNEMONIC_VPMINUD:
        case ZYDIS_MNEMONIC_PMINSD:
        case ZYDIS_MNEMONIC_VPMINSD:
        case ZYDIS_MNEMONIC_VPMINUQ:
        case ZYDIS_MNEMONIC_VPMINSQ:
        case ZYDIS_MNEMONIC_PXOR:
        case ZYDIS_MNEMONIC_VPXOR:
        case ZYDIS_MNEMONIC_VPXORD:
        case ZYDIS_MNEMONIC_VPXORQ:
        case ZYDIS_MNEMONIC_PAND:
        case ZYDIS_MNEMONIC_VPAND:
        case ZYDIS_MNEMONIC_VPANDD:
        case ZYDIS_MNEMONIC_VPANDQ:
        case ZYDIS_MNEMONIC_POR:
        case ZYDIS_MNEMONIC_VPOR:
        case ZYDIS_MNEMONIC_VPORD:
        case ZYDIS_MNEMONIC_VPORQ:
        case ZYDIS_MNEMONIC_PANDN:
        case ZYDIS_MNEMONIC_VPANDN:
        case ZYDIS_MNEMONIC_VPANDND:
        case ZYDIS_MNEMONIC_VPANDNQ:
        case ZYDIS_MNEMONIC_VPTERNLOGD:
        case ZYDIS_MNEMONIC_VPTERNLOGQ:
        case ZYDIS_MNEMONIC_PAVGB: // integer average: plain add+shift datapath
        case ZYDIS_MNEMONIC_VPAVGB:
        case ZYDIS_MNEMONIC_PAVGW:
        case ZYDIS_MNEMONIC_VPAVGW:
        case ZYDIS_MNEMONIC_PHADDW: // SSSE3 horizontal adds/subs (integer add)
        case ZYDIS_MNEMONIC_VPHADDW:
        case ZYDIS_MNEMONIC_PHADDD:
        case ZYDIS_MNEMONIC_VPHADDD:
        case ZYDIS_MNEMONIC_PHSUBW:
        case ZYDIS_MNEMONIC_VPHSUBW:
        case ZYDIS_MNEMONIC_PHSUBD:
        case ZYDIS_MNEMONIC_VPHSUBD:
        case ZYDIS_MNEMONIC_PHADDSW:
        case ZYDIS_MNEMONIC_VPHADDSW:
        case ZYDIS_MNEMONIC_PHSUBSW:
        case ZYDIS_MNEMONIC_VPHSUBSW:
        case ZYDIS_MNEMONIC_PSADBW:
        case ZYDIS_MNEMONIC_VPSADBW:
        case ZYDIS_MNEMONIC_MPSADBW:
        case ZYDIS_MNEMONIC_VMPSADBW:
        case ZYDIS_MNEMONIC_VPOPCNTB:
        case ZYDIS_MNEMONIC_VPOPCNTW:
        case ZYDIS_MNEMONIC_VPOPCNTD:
        case ZYDIS_MNEMONIC_VPOPCNTQ:
        case ZYDIS_MNEMONIC_VP2INTERSECTD: // compare -> mask regs (constant time)
        case ZYDIS_MNEMONIC_VP2INTERSECTQ:
            // SIMD integer: shifts (incl. variable).
        case ZYDIS_MNEMONIC_PSLLW:
        case ZYDIS_MNEMONIC_VPSLLW:
        case ZYDIS_MNEMONIC_PSLLD:
        case ZYDIS_MNEMONIC_VPSLLD:
        case ZYDIS_MNEMONIC_PSLLQ:
        case ZYDIS_MNEMONIC_VPSLLQ:
        case ZYDIS_MNEMONIC_PSRLW:
        case ZYDIS_MNEMONIC_VPSRLW:
        case ZYDIS_MNEMONIC_PSRLD:
        case ZYDIS_MNEMONIC_VPSRLD:
        case ZYDIS_MNEMONIC_PSRLQ:
        case ZYDIS_MNEMONIC_VPSRLQ:
        case ZYDIS_MNEMONIC_PSRAW:
        case ZYDIS_MNEMONIC_VPSRAW:
        case ZYDIS_MNEMONIC_PSRAD:
        case ZYDIS_MNEMONIC_VPSRAD:
        case ZYDIS_MNEMONIC_VPSRAQ:
        case ZYDIS_MNEMONIC_PSLLDQ:
        case ZYDIS_MNEMONIC_VPSLLDQ:
        case ZYDIS_MNEMONIC_PSRLDQ:
        case ZYDIS_MNEMONIC_VPSRLDQ:
        case ZYDIS_MNEMONIC_VPSLLVW:
        case ZYDIS_MNEMONIC_VPSLLVD:
        case ZYDIS_MNEMONIC_VPSLLVQ:
        case ZYDIS_MNEMONIC_VPSRLVW:
        case ZYDIS_MNEMONIC_VPSRLVD:
        case ZYDIS_MNEMONIC_VPSRLVQ:
        case ZYDIS_MNEMONIC_VPSRAVW:
        case ZYDIS_MNEMONIC_VPSRAVD:
        case ZYDIS_MNEMONIC_VPSRAVQ:
        case ZYDIS_MNEMONIC_VPROLD:
        case ZYDIS_MNEMONIC_VPRORD:
        case ZYDIS_MNEMONIC_VPROLQ:
        case ZYDIS_MNEMONIC_VPRORQ:
            // SIMD integer: shuffles / permutes / blends / packs / unpacks /
            // broadcasts / inserts+extracts / width converts.
        case ZYDIS_MNEMONIC_PSHUFB:
        case ZYDIS_MNEMONIC_VPSHUFB:
        case ZYDIS_MNEMONIC_PSHUFD: // immediate-controlled shuffles
        case ZYDIS_MNEMONIC_VPSHUFD:
        case ZYDIS_MNEMONIC_PSHUFLW:
        case ZYDIS_MNEMONIC_VPSHUFLW:
        case ZYDIS_MNEMONIC_PSHUFHW:
        case ZYDIS_MNEMONIC_VPSHUFHW:
        case ZYDIS_MNEMONIC_SHUFPS:
        case ZYDIS_MNEMONIC_VSHUFPS:
        case ZYDIS_MNEMONIC_SHUFPD:
        case ZYDIS_MNEMONIC_VSHUFPD:
        case ZYDIS_MNEMONIC_VSHUFF32X4:
        case ZYDIS_MNEMONIC_VSHUFF64X2:
        case ZYDIS_MNEMONIC_VSHUFI32X4:
        case ZYDIS_MNEMONIC_VSHUFI64X2:
        case ZYDIS_MNEMONIC_VPERMB:
        case ZYDIS_MNEMONIC_VPERMW:
        case ZYDIS_MNEMONIC_VPERMD:
        case ZYDIS_MNEMONIC_VPERMQ:
        case ZYDIS_MNEMONIC_VPERMPD:
        case ZYDIS_MNEMONIC_VPERM2F128:
        case ZYDIS_MNEMONIC_VPERM2I128:
        case ZYDIS_MNEMONIC_VALIGND:
        case ZYDIS_MNEMONIC_VALIGNQ:
        case ZYDIS_MNEMONIC_PALIGNR:
        case ZYDIS_MNEMONIC_VPALIGNR:
        case ZYDIS_MNEMONIC_PBLENDVB:
        case ZYDIS_MNEMONIC_VPBLENDVB:
        case ZYDIS_MNEMONIC_BLENDVPS:
        case ZYDIS_MNEMONIC_VBLENDVPS:
        case ZYDIS_MNEMONIC_BLENDVPD:
        case ZYDIS_MNEMONIC_VBLENDVPD:
        case ZYDIS_MNEMONIC_PBLENDW:
        case ZYDIS_MNEMONIC_VPBLENDW:
        case ZYDIS_MNEMONIC_BLENDPS:
        case ZYDIS_MNEMONIC_VBLENDPS:
        case ZYDIS_MNEMONIC_BLENDPD:
        case ZYDIS_MNEMONIC_VBLENDPD:
        case ZYDIS_MNEMONIC_VPBLENDD:
        case ZYDIS_MNEMONIC_VPBLENDMB:
        case ZYDIS_MNEMONIC_VPBLENDMW:
        case ZYDIS_MNEMONIC_VPBLENDMD:
        case ZYDIS_MNEMONIC_VPBLENDMQ:
        case ZYDIS_MNEMONIC_VBLENDMPS:
        case ZYDIS_MNEMONIC_VBLENDMPD:
        case ZYDIS_MNEMONIC_PACKSSWB:
        case ZYDIS_MNEMONIC_VPACKSSWB:
        case ZYDIS_MNEMONIC_PACKSSDW:
        case ZYDIS_MNEMONIC_VPACKSSDW:
        case ZYDIS_MNEMONIC_PACKUSWB:
        case ZYDIS_MNEMONIC_VPACKUSWB:
        case ZYDIS_MNEMONIC_PACKUSDW:
        case ZYDIS_MNEMONIC_VPACKUSDW:
        case ZYDIS_MNEMONIC_PUNPCKLBW:
        case ZYDIS_MNEMONIC_VPUNPCKLBW:
        case ZYDIS_MNEMONIC_PUNPCKHBW:
        case ZYDIS_MNEMONIC_VPUNPCKHBW:
        case ZYDIS_MNEMONIC_PUNPCKLWD:
        case ZYDIS_MNEMONIC_VPUNPCKLWD:
        case ZYDIS_MNEMONIC_PUNPCKHWD:
        case ZYDIS_MNEMONIC_VPUNPCKHWD:
        case ZYDIS_MNEMONIC_PUNPCKLDQ:
        case ZYDIS_MNEMONIC_VPUNPCKLDQ:
        case ZYDIS_MNEMONIC_PUNPCKHDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHDQ:
        case ZYDIS_MNEMONIC_PUNPCKLQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
        case ZYDIS_MNEMONIC_PUNPCKHQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        case ZYDIS_MNEMONIC_UNPCKLPS:
        case ZYDIS_MNEMONIC_VUNPCKLPS:
        case ZYDIS_MNEMONIC_UNPCKHPS:
        case ZYDIS_MNEMONIC_VUNPCKHPS:
        case ZYDIS_MNEMONIC_UNPCKLPD:
        case ZYDIS_MNEMONIC_VUNPCKLPD:
        case ZYDIS_MNEMONIC_UNPCKHPD:
        case ZYDIS_MNEMONIC_VUNPCKHPD:
        case ZYDIS_MNEMONIC_VBROADCASTSS:
        case ZYDIS_MNEMONIC_VBROADCASTSD:
        case ZYDIS_MNEMONIC_VBROADCASTF128:
        case ZYDIS_MNEMONIC_VBROADCASTF32X2:
        case ZYDIS_MNEMONIC_VBROADCASTF32X4:
        case ZYDIS_MNEMONIC_VBROADCASTF32X8:
        case ZYDIS_MNEMONIC_VBROADCASTF64X2:
        case ZYDIS_MNEMONIC_VBROADCASTF64X4:
        case ZYDIS_MNEMONIC_VBROADCASTI128:
        case ZYDIS_MNEMONIC_VPBROADCASTB:
        case ZYDIS_MNEMONIC_VPBROADCASTW:
        case ZYDIS_MNEMONIC_VPBROADCASTD:
        case ZYDIS_MNEMONIC_VPBROADCASTQ:
        case ZYDIS_MNEMONIC_VBROADCASTI32X2:
        case ZYDIS_MNEMONIC_VBROADCASTI32X4:
        case ZYDIS_MNEMONIC_VBROADCASTI32X8:
        case ZYDIS_MNEMONIC_VBROADCASTI64X2:
        case ZYDIS_MNEMONIC_VBROADCASTI64X4:
        case ZYDIS_MNEMONIC_VPBROADCASTMW2D:
        case ZYDIS_MNEMONIC_VPBROADCASTMB2Q:
        case ZYDIS_MNEMONIC_PINSRB:
        case ZYDIS_MNEMONIC_VPINSRB:
        case ZYDIS_MNEMONIC_PINSRW:
        case ZYDIS_MNEMONIC_VPINSRW:
        case ZYDIS_MNEMONIC_PINSRD:
        case ZYDIS_MNEMONIC_VPINSRD:
        case ZYDIS_MNEMONIC_PINSRQ:
        case ZYDIS_MNEMONIC_VPINSRQ:
        case ZYDIS_MNEMONIC_PEXTRB:
        case ZYDIS_MNEMONIC_VPEXTRB:
        case ZYDIS_MNEMONIC_PEXTRW:
        case ZYDIS_MNEMONIC_VPEXTRW:
        case ZYDIS_MNEMONIC_PEXTRD:
        case ZYDIS_MNEMONIC_VPEXTRD:
        case ZYDIS_MNEMONIC_PEXTRQ:
        case ZYDIS_MNEMONIC_VPEXTRQ:
        case ZYDIS_MNEMONIC_INSERTPS:
        case ZYDIS_MNEMONIC_VINSERTPS:
        case ZYDIS_MNEMONIC_EXTRACTPS:
        case ZYDIS_MNEMONIC_VEXTRACTPS:
        case ZYDIS_MNEMONIC_VEXTRACTF128:
        case ZYDIS_MNEMONIC_VEXTRACTI128:
        case ZYDIS_MNEMONIC_VINSERTF128:
        case ZYDIS_MNEMONIC_VINSERTI128:
        case ZYDIS_MNEMONIC_VINSERTF32X4:
        case ZYDIS_MNEMONIC_VINSERTF64X2:
        case ZYDIS_MNEMONIC_VINSERTI32X4:
        case ZYDIS_MNEMONIC_VINSERTI64X2:
        case ZYDIS_MNEMONIC_VINSERTF32X8:
        case ZYDIS_MNEMONIC_VINSERTF64X4:
        case ZYDIS_MNEMONIC_VINSERTI32X8:
        case ZYDIS_MNEMONIC_VINSERTI64X4:
        case ZYDIS_MNEMONIC_VEXTRACTF32X4:
        case ZYDIS_MNEMONIC_VEXTRACTF64X2:
        case ZYDIS_MNEMONIC_VEXTRACTI32X4:
        case ZYDIS_MNEMONIC_VEXTRACTI64X2:
        case ZYDIS_MNEMONIC_VEXTRACTF32X8:
        case ZYDIS_MNEMONIC_VEXTRACTF64X4:
        case ZYDIS_MNEMONIC_VEXTRACTI32X8:
        case ZYDIS_MNEMONIC_VEXTRACTI64X4:
        case ZYDIS_MNEMONIC_PMOVSXBW:
        case ZYDIS_MNEMONIC_VPMOVSXBW:
        case ZYDIS_MNEMONIC_PMOVSXBD:
        case ZYDIS_MNEMONIC_VPMOVSXBD:
        case ZYDIS_MNEMONIC_PMOVSXBQ:
        case ZYDIS_MNEMONIC_VPMOVSXBQ:
        case ZYDIS_MNEMONIC_PMOVSXWD:
        case ZYDIS_MNEMONIC_VPMOVSXWD:
        case ZYDIS_MNEMONIC_PMOVSXWQ:
        case ZYDIS_MNEMONIC_VPMOVSXWQ:
        case ZYDIS_MNEMONIC_PMOVSXDQ:
        case ZYDIS_MNEMONIC_VPMOVSXDQ:
        case ZYDIS_MNEMONIC_PMOVZXBW:
        case ZYDIS_MNEMONIC_VPMOVZXBW:
        case ZYDIS_MNEMONIC_PMOVZXBD:
        case ZYDIS_MNEMONIC_VPMOVZXBD:
        case ZYDIS_MNEMONIC_PMOVZXBQ:
        case ZYDIS_MNEMONIC_VPMOVZXBQ:
        case ZYDIS_MNEMONIC_PMOVZXWD:
        case ZYDIS_MNEMONIC_VPMOVZXWD:
        case ZYDIS_MNEMONIC_PMOVZXWQ:
        case ZYDIS_MNEMONIC_VPMOVZXWQ:
        case ZYDIS_MNEMONIC_PMOVZXDQ:
        case ZYDIS_MNEMONIC_VPMOVZXDQ:
        case ZYDIS_MNEMONIC_VPMOVDB:
        case ZYDIS_MNEMONIC_VPMOVDW:
        case ZYDIS_MNEMONIC_VPMOVQB:
        case ZYDIS_MNEMONIC_VPMOVQD:
        case ZYDIS_MNEMONIC_VPMOVQW:
        case ZYDIS_MNEMONIC_VPMOVWB:
        case ZYDIS_MNEMONIC_VPMOVSDB:
        case ZYDIS_MNEMONIC_VPMOVSDW:
        case ZYDIS_MNEMONIC_VPMOVSQB:
        case ZYDIS_MNEMONIC_VPMOVSQD:
        case ZYDIS_MNEMONIC_VPMOVSQW:
        case ZYDIS_MNEMONIC_VPMOVSWB:
        case ZYDIS_MNEMONIC_VPMOVUSDB:
        case ZYDIS_MNEMONIC_VPMOVUSDW:
        case ZYDIS_MNEMONIC_VPMOVUSQB:
        case ZYDIS_MNEMONIC_VPMOVUSQD:
        case ZYDIS_MNEMONIC_VPMOVUSQW:
        case ZYDIS_MNEMONIC_VPMOVUSWB:
        case ZYDIS_MNEMONIC_VPMOVM2B:
        case ZYDIS_MNEMONIC_VPMOVM2W:
        case ZYDIS_MNEMONIC_VPMOVM2D:
        case ZYDIS_MNEMONIC_VPMOVM2Q:
        case ZYDIS_MNEMONIC_VPMOVB2M:
        case ZYDIS_MNEMONIC_VPMOVW2M:
        case ZYDIS_MNEMONIC_VPMOVD2M:
        case ZYDIS_MNEMONIC_VPMOVQ2M:
        case ZYDIS_MNEMONIC_VPABSB: // plain integer absolute value
        case ZYDIS_MNEMONIC_VPABSW:
        case ZYDIS_MNEMONIC_VPABSD:
        case ZYDIS_MNEMONIC_VPABSQ:
        case ZYDIS_MNEMONIC_PCMPESTRI: // SSE4.2 string compares (task list)
        case ZYDIS_MNEMONIC_VPCMPESTRI:
        case ZYDIS_MNEMONIC_PCMPESTRM:
        case ZYDIS_MNEMONIC_VPCMPESTRM:
        case ZYDIS_MNEMONIC_PCMPISTRI:
        case ZYDIS_MNEMONIC_VPCMPISTRI:
        case ZYDIS_MNEMONIC_PCMPISTRM:
        case ZYDIS_MNEMONIC_VPCMPISTRM:
        case ZYDIS_MNEMONIC_VMOVSD: // scalar FP data movement (VEX/EVEX)
        case ZYDIS_MNEMONIC_PMOVMSKB: // mask move (integer MOVMSK analog)
        case ZYDIS_MNEMONIC_VPMOVMSKB:
        case ZYDIS_MNEMONIC_PTEST:
        case ZYDIS_MNEMONIC_VPTEST:
        case ZYDIS_MNEMONIC_VTESTPS: // sign-bit test -> flags (constant time)
        case ZYDIS_MNEMONIC_VTESTPD:
        case ZYDIS_MNEMONIC_PHMINPOSUW: // listed in the task's guaranteed set,
            // but not implemented (never dispatches)
            // VCOMPRESS*/VPEXPAND* classify GUARANTEED: the memory-form mask checks
            // live in exec_evex_compress (compress=KNOWN, expand=PLAUSIBLE) and the
            // generic scan must not double-fire.
        case ZYDIS_MNEMONIC_VPCOMPRESSB:
        case ZYDIS_MNEMONIC_VPCOMPRESSW:
        case ZYDIS_MNEMONIC_VPCOMPRESSD:
        case ZYDIS_MNEMONIC_VPCOMPRESSQ:
        case ZYDIS_MNEMONIC_VPEXPANDB:
        case ZYDIS_MNEMONIC_VPEXPANDW:
        case ZYDIS_MNEMONIC_VPEXPANDD:
        case ZYDIS_MNEMONIC_VPEXPANDQ:
            // FP data movement / logic / misc.
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVAPD:
        case ZYDIS_MNEMONIC_MOVUPD:
        case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_MOVDQU:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVUPS:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVUPD:
        case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVDQU:
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_VMOVDQU8:
        case ZYDIS_MNEMONIC_VMOVDQU16:
        case ZYDIS_MNEMONIC_VMOVDQU32:
        case ZYDIS_MNEMONIC_VMOVDQU64:
        // LDDQU/VLDDQU: pure unaligned data-movement load (MOVDQU-class).
        case ZYDIS_MNEMONIC_LDDQU:
        case ZYDIS_MNEMONIC_VLDDQU:
        case ZYDIS_MNEMONIC_MOVSS:
        case ZYDIS_MNEMONIC_VMOVSS:
        case ZYDIS_MNEMONIC_MOVLPS:
        case ZYDIS_MNEMONIC_MOVLPD:
        case ZYDIS_MNEMONIC_MOVHPS:
        case ZYDIS_MNEMONIC_MOVHPD:
        case ZYDIS_MNEMONIC_MOVHLPS:
        case ZYDIS_MNEMONIC_MOVLHPS:
        case ZYDIS_MNEMONIC_VMOVHLPS:
        case ZYDIS_MNEMONIC_VMOVLHPS:
        case ZYDIS_MNEMONIC_VMOVLPS:
        case ZYDIS_MNEMONIC_VMOVLPD:
        case ZYDIS_MNEMONIC_VMOVHPS:
        case ZYDIS_MNEMONIC_VMOVHPD:
        case ZYDIS_MNEMONIC_MOVSLDUP: // pure data movement
        case ZYDIS_MNEMONIC_VMOVSLDUP:
        case ZYDIS_MNEMONIC_MOVSHDUP:
        case ZYDIS_MNEMONIC_VMOVSHDUP:
        case ZYDIS_MNEMONIC_MOVDDUP: // same lane-duplication movement class
        case ZYDIS_MNEMONIC_VMOVDDUP:
        case ZYDIS_MNEMONIC_MOVD:
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_VMOVD:
        case ZYDIS_MNEMONIC_VMOVQ:
        case ZYDIS_MNEMONIC_MOVNTI:
        case ZYDIS_MNEMONIC_MOVNTPS:
        case ZYDIS_MNEMONIC_MOVNTPD:
        case ZYDIS_MNEMONIC_MOVNTDQ:
        case ZYDIS_MNEMONIC_MOVNTDQA:
        case ZYDIS_MNEMONIC_VMOVNTPS:
        case ZYDIS_MNEMONIC_VMOVNTPD:
        case ZYDIS_MNEMONIC_VMOVNTDQ:
        case ZYDIS_MNEMONIC_VMOVNTDQA:
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_XORPD:
        case ZYDIS_MNEMONIC_VXORPS:
        case ZYDIS_MNEMONIC_VXORPD:
        case ZYDIS_MNEMONIC_ANDPS:
        case ZYDIS_MNEMONIC_VANDPS:
        case ZYDIS_MNEMONIC_ANDPD:
        case ZYDIS_MNEMONIC_VANDPD:
        case ZYDIS_MNEMONIC_ORPS:
        case ZYDIS_MNEMONIC_VORPS:
        case ZYDIS_MNEMONIC_ORPD:
        case ZYDIS_MNEMONIC_VORPD:
        case ZYDIS_MNEMONIC_ANDNPS:
        case ZYDIS_MNEMONIC_VANDNPS:
        case ZYDIS_MNEMONIC_ANDNPD:
        case ZYDIS_MNEMONIC_VANDNPD:
        case ZYDIS_MNEMONIC_MOVMSKPS:
        case ZYDIS_MNEMONIC_VMOVMSKPS:
        case ZYDIS_MNEMONIC_MOVMSKPD:
        case ZYDIS_MNEMONIC_VMOVMSKPD:
        case ZYDIS_MNEMONIC_CVTDQ2PS: // int -> FP: ints cannot be subnormal
        case ZYDIS_MNEMONIC_VCVTDQ2PS:
        case ZYDIS_MNEMONIC_CVTDQ2PD: // same int-source convert family
        case ZYDIS_MNEMONIC_VCVTDQ2PD:
        case ZYDIS_MNEMONIC_CVTSI2SS:
        case ZYDIS_MNEMONIC_VCVTSI2SS:
        case ZYDIS_MNEMONIC_CVTSI2SD:
        case ZYDIS_MNEMONIC_VCVTSI2SD:
        case ZYDIS_MNEMONIC_VCVTNE2PS2BF16: // BF16 flushes denormals
        case ZYDIS_MNEMONIC_VCVTNEPS2BF16:
        case ZYDIS_MNEMONIC_VZEROUPPER:
        case ZYDIS_MNEMONIC_VZEROALL:
            // Gather/scatter prefetch hints (implemented as architecturally-NOP).
            // (Reached via exec_evex; classified GUARANTEED so they never trap.)
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_PAUSE:
        case ZYDIS_MNEMONIC_LFENCE:
        case ZYDIS_MNEMONIC_MFENCE:
        case ZYDIS_MNEMONIC_SFENCE:
        case ZYDIS_MNEMONIC_SERIALIZE:
        case ZYDIS_MNEMONIC_CLFLUSH:
        case ZYDIS_MNEMONIC_CLFLUSHOPT:
        case ZYDIS_MNEMONIC_CLWB:
        case ZYDIS_MNEMONIC_PREFETCH:
        case ZYDIS_MNEMONIC_PREFETCHW:
        case ZYDIS_MNEMONIC_PREFETCHNTA:
        case ZYDIS_MNEMONIC_PREFETCHT0:
        case ZYDIS_MNEMONIC_PREFETCHT1:
        case ZYDIS_MNEMONIC_PREFETCHT2:
        case ZYDIS_MNEMONIC_CLAC: // no value inputs (AC-flag management)
        case ZYDIS_MNEMONIC_STAC:
            // System / no-value-input instructions.
        case ZYDIS_MNEMONIC_SYSCALL: // explicitly exempt (kernel-side cost)
        case ZYDIS_MNEMONIC_INT:
        case ZYDIS_MNEMONIC_INT3:
        case ZYDIS_MNEMONIC_UD2:
        case ZYDIS_MNEMONIC_HLT:
        case ZYDIS_MNEMONIC_RDTSC:
        case ZYDIS_MNEMONIC_RDTSCP:
        case ZYDIS_MNEMONIC_RDPID:
        case ZYDIS_MNEMONIC_RDRAND:
        case ZYDIS_MNEMONIC_RDSEED:
        case ZYDIS_MNEMONIC_RDSSPD:
        case ZYDIS_MNEMONIC_RDSSPQ:
        case ZYDIS_MNEMONIC_ENDBR32:
        case ZYDIS_MNEMONIC_ENDBR64:
        case ZYDIS_MNEMONIC_STMXCSR:
            // x87 non-arithmetic (doc 7.2) + state/control ops with no value inputs.
            // (FLD is classified per form: the memory form is a doc-5 suspect and is
            // carved out to PLAUSIBLE in check_var_time; only the register form --
            // doc 7.2 -- remains here. FST/FSTP of any form stay guaranteed: a store
            // performs no normalization.)
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP:
        case ZYDIS_MNEMONIC_FILD:
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP:
        case ZYDIS_MNEMONIC_FXCH:
        case ZYDIS_MNEMONIC_FCHS:
        case ZYDIS_MNEMONIC_FABS:
        case ZYDIS_MNEMONIC_FLDZ:
        case ZYDIS_MNEMONIC_FLD1:
        case ZYDIS_MNEMONIC_FLDPI:
        case ZYDIS_MNEMONIC_FLDL2T:
        case ZYDIS_MNEMONIC_FLDL2E:
        case ZYDIS_MNEMONIC_FLDLG2:
        case ZYDIS_MNEMONIC_FLDLN2:
        case ZYDIS_MNEMONIC_FLDCW:
        case ZYDIS_MNEMONIC_FNSTSW:
        case ZYDIS_MNEMONIC_FNSTCW:
        case ZYDIS_MNEMONIC_FCMOVB: // conditional data movement (CMOVcc analog)
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVNU:
        case ZYDIS_MNEMONIC_FFREE:
        case ZYDIS_MNEMONIC_FNOP:
        case ZYDIS_MNEMONIC_FWAIT:
        case ZYDIS_MNEMONIC_FINCSTP:
        case ZYDIS_MNEMONIC_FDECSTP:
        case ZYDIS_MNEMONIC_FNINIT:
        case ZYDIS_MNEMONIC_FNCLEX:
            return VarTimeClass::GUARANTEED;

        default: break;
        }
        // SETcc/CMOVcc families (16 mnemonics each).
        if (is_setcc(m) || is_cmovcc(m))
            return VarTimeClass::GUARANTEED;
        return VarTimeClass::OTHER;
    }

// Operand taint probe: true when the operand carries cannot_var_time_op.
// Taint-only: no value loads (register sidecars / memory poison bits).
// When `offender` is non-null it receives the sidecar the probe read (the
// register sidecar, or the memory poison read via mem_get_taint, whose
// HistoryTaint trail already carries the load PC) so check_var_time can
// attach the offending value's --history trail to its report.
    static bool var_time_operand_tainted(CPU* cpu, const Dec& d, int oi,
                                         Taint* offender = nullptr) {
        const auto& op = d.ops[oi];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int idx, size, shift;
            if (reg_to_gpr(op.reg.value, idx, size, shift)) {
                bool tainted = cpu->gpr[idx].taint.cannot_var_time_op;
                if (tainted && offender)
                    *offender = cpu->gpr[idx].taint;
                return tainted;
            }
            int vidx, width;
            if (reg_to_vec(op.reg.value, vidx, width)) {
                bool tainted = cpu->xmm[vidx].taint.cannot_var_time_op;
                if (tainted && offender)
                    *offender = cpu->xmm[vidx].taint;
                return tainted;
            }
            int k;
            if (reg_to_opmask(op.reg.value, k)) {
                bool tainted = cpu->opmask_taint[k].cannot_var_time_op;
                if (tainted && offender)
                    *offender = cpu->opmask_taint[k];
                return tainted;
            }
            if (op.reg.value >= ZYDIS_REGISTER_ST0 &&
                op.reg.value <= ZYDIS_REGISTER_ST7) {
                // Same index math as fpu_st(): the register denotes a TOP-relative
                // slot.
                const Taint& st =
                    cpu->st_taint[(cpu->fpu_top +
                                   (op.reg.value - ZYDIS_REGISTER_ST0)) & 7];
                if (st.cannot_var_time_op && offender)
                    *offender = st;
                return st.cannot_var_time_op;
            }
            return false;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // resolve_mem's existing cannot-index checks firing first is correct:
            // INDEX wins for address issues.
            uint64_t ea = resolve_mem(cpu, op, next_rip(cpu, d));
            size_t bytes = op.size / 8;
            Taint t;
            mem_get_taint(ea, bytes ? bytes : 1, &t);
            if (offender)
                *offender = t;
            return t.cannot_var_time_op;
        }
        return false; // immediates are clean
    }

    static void check_var_time(CPU* cpu, const Dec& d) {
        ZydisMnemonic m = d.insn.mnemonic;
        // 1. Branch family: CTRL dependencies are the existing cannot-branch
        //    checks (flags_taint on Jcc/JCXZ/LOOP, branch_target on indirect
        //    JMP/CALL/RET).
        if (is_jcc(m) || m == ZYDIS_MNEMONIC_JMP || m == ZYDIS_MNEMONIC_CALL ||
            m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_JCXZ ||
            m == ZYDIS_MNEMONIC_JECXZ || m == ZYDIS_MNEMONIC_JRCXZ ||
            m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE ||
            m == ZYDIS_MNEMONIC_LOOPNE)
            return;
        // 2. Classify (with form-aware carve-outs: the CMPXCHG register form is
        //    guaranteed per doc 7.2, the memory form is a §5 suspect; likewise
        //    FLD's register form is doc-7.2 data movement while FLD from memory
        //    is a §5 suspect).
        if (m == ZYDIS_MNEMONIC_CMPXCHG &&
            d.ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY)
            return;
        if (m == ZYDIS_MNEMONIC_FLD &&
            d.ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY)
            return;
        VarTimeClass cls = var_time_class(m);
        if (cls == VarTimeClass::GUARANTEED)
            return;
        // 3. Mode gate: KNOWN traps in all modes; PLAUSIBLE needs >= plausible;
        //    OTHER only in "everything" mode.
        int mode = cpu->emu->var_time_op;
        if (cls == VarTimeClass::PLAUSIBLE &&
            mode < Emulator::ZG_VAR_TIME_PLAUSIBLE)
            return;
        if (cls == VarTimeClass::OTHER && mode < Emulator::ZG_VAR_TIME_EVERYTHING)
            return;
        // 4. Collect tainted operands. vt_off accumulates the first offending
        // operand's sidecar for the --history trail.
        bool tainted = false;
        Taint vt_off;
        // First offending operand's taint, for the --history trail.
        auto found = [&vt_off](const Taint& t) {
            if (!t.cannot_var_time_op)
                return false;
            vt_off = t;
            return true;
        };
        if (m == ZYDIS_MNEMONIC_PDEP || m == ZYDIS_MNEMONIC_PEXT) {
            // §4.2: only the mask (operand 2) is timing-relevant; the value
            // operand is not (doc 4.2).
            if (d.insn.operand_count > 2 &&
                d.ops[2].visibility != ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                tainted = var_time_operand_tainted(cpu, d, 2, &vt_off);
        } else {
            // Generic read-operand scan (same visibility filter the handlers
            // use; write-only operands skipped; the VSIB memory operand of
            // gathers/scatters skipped -- resolve_mem cannot handle a vector
            // index, index/base are INDEX-checked in vsib_base, and masks are
            // covered by the EVEX mask checks / explicit vector mask operand).
            bool is_vsib = mn_starts_with(m, "VGATHER") ||
                mn_starts_with(m, "VPGATHER") ||
                mn_starts_with(m, "VSCATTER") ||
                mn_starts_with(m, "VPSCATTER");
            // The XSAVE-side family (XSAVE/XSAVEOPT/XSAVEC/XSAVES) only WRITES
            // its memory image: the 576-byte operand (legacy area + header) is
            // an OUTPUT, and the doc scopes the memory-header VAL dependency
            // "for XRSTOR" (the XSAVE address is ADDR, covered by the
            // cannot-index checks). Zydis still tags the operand READ|WRITE, so
            // skip it here or a poisoned image in guest memory would fault the
            // clean save.
            bool xsave_side =
                (m == ZYDIS_MNEMONIC_XSAVE || m == ZYDIS_MNEMONIC_XSAVE64 ||
                 m == ZYDIS_MNEMONIC_XSAVEOPT || m == ZYDIS_MNEMONIC_XSAVEOPT64 ||
                 m == ZYDIS_MNEMONIC_XSAVEC || m == ZYDIS_MNEMONIC_XSAVEC64 ||
                 m == ZYDIS_MNEMONIC_XSAVES || m == ZYDIS_MNEMONIC_XSAVES64);
            for (int i = 0; i < d.insn.operand_count && !tainted; i++) {
                const auto& op = d.ops[i];
                if (op.visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN)
                    continue;
                if (!(op.actions & (ZYDIS_OPERAND_ACTION_READ |
                                    ZYDIS_OPERAND_ACTION_CONDREAD)))
                    continue; // write-only (no read of any kind)
                if (is_vsib && op.type == ZYDIS_OPERAND_TYPE_MEMORY)
                    continue;
                if (xsave_side && op.type == ZYDIS_OPERAND_TYPE_MEMORY)
                    continue;
                tainted = var_time_operand_tainted(cpu, d, i, &vt_off);
            }
        }
        // 4c. Implicit extra GPR operands not visible in the operand list.
        if (!tainted) {
            switch (m) {
            case ZYDIS_MNEMONIC_DIV:
            case ZYDIS_MNEMONIC_IDIV: // dividend in RDX:RAX (§4.1)
                tainted = found(cpu->gpr[ZG_RAX].taint) ||
                    found(cpu->gpr[ZG_RDX].taint);
                break;
            case ZYDIS_MNEMONIC_CPUID: // leaf/subleaf select the output (§4.9)
                tainted = found(cpu->gpr[ZG_RAX].taint) ||
                    found(cpu->gpr[ZG_RCX].taint);
                break;
            case ZYDIS_MNEMONIC_XGETBV: // XCR index in ECX (§5)
                tainted = found(cpu->gpr[ZG_RCX].taint);
                break;
            case ZYDIS_MNEMONIC_XSAVE:
            case ZYDIS_MNEMONIC_XSAVE64:
            case ZYDIS_MNEMONIC_XSAVEOPT:
            case ZYDIS_MNEMONIC_XSAVEOPT64:
            case ZYDIS_MNEMONIC_XSAVEC:
            case ZYDIS_MNEMONIC_XSAVEC64:
            case ZYDIS_MNEMONIC_XSAVES:
            case ZYDIS_MNEMONIC_XSAVES64:
            case ZYDIS_MNEMONIC_XRSTOR:
            case ZYDIS_MNEMONIC_XRSTOR64:
            case ZYDIS_MNEMONIC_XRSTORS:
            case ZYDIS_MNEMONIC_XRSTORS64: {
                // Request bitmap in EDX:EAX (§4.9) -- read by the whole family
                // (XSAVE consults it to decide which components to save).
                tainted = found(cpu->gpr[ZG_RAX].taint) ||
                    found(cpu->gpr[ZG_RDX].taint);
                if (!tainted &&
                    (m == ZYDIS_MNEMONIC_XRSTOR || m == ZYDIS_MNEMONIC_XRSTOR64 ||
                     m == ZYDIS_MNEMONIC_XRSTORS || m == ZYDIS_MNEMONIC_XRSTORS64)) {
                    // XRSTOR only: XSTATE_BV/XCOMP_BV in the memory header
                    // select which state components are restored (init
                    // optimization). For XSAVE the header is an OUTPUT, so a
                    // poisoned header must not fault (doc 4.9 scopes the
                    // header dependency "for XRSTOR").
                    uint64_t ea = resolve_mem(cpu, d.ops[0], next_rip(cpu, d));
                    Taint t;
                    mem_get_taint(ea + 512, 16, &t);
                    tainted = found(t);
                }
                break;
            }
            case ZYDIS_MNEMONIC_CMPXCHG: // implicit comparand RAX (§5; only the
                // memory form reaches classification)
                tainted = found(cpu->gpr[ZG_RAX].taint);
                break;
            case ZYDIS_MNEMONIC_CMPXCHG8B: // implicit comparand RDX:RAX (§5)
                tainted = found(cpu->gpr[ZG_RAX].taint) ||
                    found(cpu->gpr[ZG_RDX].taint);
                break;
            case ZYDIS_MNEMONIC_CMPXCHG16B: // comparand RCX:RBX vs RDX:RAX (§5)
                tainted = found(cpu->gpr[ZG_RAX].taint) ||
                    found(cpu->gpr[ZG_RDX].taint) ||
                    found(cpu->gpr[ZG_RCX].taint) ||
                    found(cpu->gpr[ZG_RBX].taint);
                break;
            default: break;
            }
        }
        // 4d. x87: ST(0) is implicit (the scan only sees operands Zydis lists as
        // EXPLICIT/IMPLICIT; HIDDEN ones -- including the stack operands of the
        // no-operand encodings -- are invisible to it). KNOWN arithmetic always
        // checks the hidden ST(0) (plus the hidden ST(1) of the forms that have
        // no explicit-operand encoding at all, via the same index math as
        // fpu_st()/fpu_st_taint()); the PLAUSIBLE compare set checks the hidden
        // ST(0) (plus the hidden ST(1) of the compare-everything encodings) --
        // it only reaches here under --var-time-op=plausible and above. Each
        // assignment also records the offending sidecar in vt_off (ST(0)
        // preferred, matching the bool logic).
        if (!tainted) {
            bool st0 = cpu->st_taint[cpu->fpu_top].cannot_var_time_op;
            bool st1 = cpu->st_taint[(cpu->fpu_top + 1) & 7].cannot_var_time_op;
            switch (m) {
                // KNOWN, only encodable as no-operand forms: FPREM/FPREM1/FSCALE/
                // FPATAN/FYL2X always compute ST(0) (op) ST(1) and Zydis keeps both
                // stack operands hidden, so read both sidecars here.
            case ZYDIS_MNEMONIC_FPREM:
            case ZYDIS_MNEMONIC_FPREM1:
            case ZYDIS_MNEMONIC_FSCALE:
            case ZYDIS_MNEMONIC_FPATAN:
            case ZYDIS_MNEMONIC_FYL2X:
                tainted = st0 || st1;
                if (tainted)
                    vt_off = cpu->st_taint[(cpu->fpu_top + (st0 ? 0 : 1)) & 7];
                break;
                // KNOWN, two-operand forms with mem/explicit-register encodings
                // (FADDP's no-operand encoding names ST(1) explicitly): the value
                // operand is visible to the scan; only ST(0) is hidden.
            case ZYDIS_MNEMONIC_FADD:
            case ZYDIS_MNEMONIC_FADDP:
            case ZYDIS_MNEMONIC_FSUB:
            case ZYDIS_MNEMONIC_FSUBP:
            case ZYDIS_MNEMONIC_FSUBR:
            case ZYDIS_MNEMONIC_FSUBRP:
            case ZYDIS_MNEMONIC_FMUL:
            case ZYDIS_MNEMONIC_FMULP:
            case ZYDIS_MNEMONIC_FDIV:
            case ZYDIS_MNEMONIC_FDIVP:
            case ZYDIS_MNEMONIC_FDIVR:
            case ZYDIS_MNEMONIC_FDIVRP:
                tainted = st0;
                if (tainted)
                    vt_off = cpu->st_taint[cpu->fpu_top];
                break;
                // KNOWN, single-operand forms (ST(0) only; FBLD's input is memory
                // and is covered by the scan).
            case ZYDIS_MNEMONIC_FIADD:
            case ZYDIS_MNEMONIC_FISUB:
            case ZYDIS_MNEMONIC_FIMUL:
            case ZYDIS_MNEMONIC_FIDIV:
            case ZYDIS_MNEMONIC_FSQRT:
            case ZYDIS_MNEMONIC_FSIN:
            case ZYDIS_MNEMONIC_FCOS:
            case ZYDIS_MNEMONIC_FSINCOS:
            case ZYDIS_MNEMONIC_FPTAN:
            case ZYDIS_MNEMONIC_F2XM1:
            case ZYDIS_MNEMONIC_FRNDINT:
            case ZYDIS_MNEMONIC_FBSTP:
                tainted = st0;
                if (tainted)
                    vt_off = cpu->st_taint[cpu->fpu_top];
                break;
                // PLAUSIBLE compares / class tests (§5). FCOM/FCOMP/FUCOM/FUCOMP
                // always name their compared operand explicitly (the assembler's
                // no-operand form is fcom %st(1)); only ST(0) is hidden. The
                // compare-both-and-pop encodings FCOMPP/FUCOMPP have BOTH stack
                // operands hidden and always compare ST(0) with ST(1) (they are the
                // only compares with no explicit operand). FTST/FXAM test ST(0)
                // only -- they must not read ST(1).
            case ZYDIS_MNEMONIC_FCOM:
            case ZYDIS_MNEMONIC_FCOMP:
            case ZYDIS_MNEMONIC_FUCOM:
            case ZYDIS_MNEMONIC_FUCOMP:
            case ZYDIS_MNEMONIC_FCOMPP:
            case ZYDIS_MNEMONIC_FUCOMPP:
                tainted = st0 || (explicit_ops(d) == 0 && st1);
                if (tainted)
                    vt_off = cpu->st_taint[(cpu->fpu_top + (st0 ? 0 : 1)) & 7];
                break;
            case ZYDIS_MNEMONIC_FICOM:
            case ZYDIS_MNEMONIC_FICOMP: // memory operand is covered by the scan
            case ZYDIS_MNEMONIC_FCOMI:
            case ZYDIS_MNEMONIC_FCOMIP:
            case ZYDIS_MNEMONIC_FUCOMI:
            case ZYDIS_MNEMONIC_FUCOMIP:
            case ZYDIS_MNEMONIC_FTST:
            case ZYDIS_MNEMONIC_FXAM:
                tainted = st0;
                if (tainted)
                    vt_off = cpu->st_taint[cpu->fpu_top];
                break;
            default: break;
            }
        }
        if (!tainted)
            return;
        // 5. Report.
        static thread_local char msg[256];
        const char* mn = ZydisMnemonicGetString(m);
        snprintf(msg, sizeof(msg),
                 "tainted (cannot-var-time-op) value in variable-time operand of "
                 "%s (data-dependent timing)",
                 mn ? mn : "?");
        // --history: the trail is the first offending operand's (its own
        // provenance chain; for memory operands the load PC via mem_get_taint).
        guest_error(cpu, msg, cpu->rip, poison_history_of(vt_off));
    }

    static void dbg_check() {
        if (!dbg_init) {
            dbg_init = true;
            const char* e = getenv("ZEG_DEBUG_OFF");
            if (e) {
                unsigned long long a = 0, b = 0;
                if (sscanf(e, "%llx-%llx", &a, &b) == 2) {
                    dbg_lo = a;
                    dbg_hi = b;
                }
            }
            // ZEG_DEBUG_MOD=base:lo-hi uses an explicit base instead of interp.
            // ZEG_DEBUG_MOD=name/needle:lo-hi resolves base via /proc/self/maps.
            // Optional second range.
            const char* m2 = getenv("ZEG_DEBUG_MOD2");
            if (m2) {
                unsigned long long bs = 0, a = 0, b = 0;
                if (sscanf(m2, "%llx:%llx-%llx", &bs, &a, &b) == 3) {
                    dbg2_base = bs;
                    dbg2_lo = a;
                    dbg2_hi = b;
                } else if (sscanf(m2, "%127[^:]:%llx-%llx", dbg2_needle, &a, &b) == 3) {
                    dbg2_lo = a;
                    dbg2_hi = b;
                }
            }
            const char* m = getenv("ZEG_DEBUG_MOD");
            if (m) {
                unsigned long long bs = 0, a = 0, b = 0;
                if (sscanf(m, "%llx:%llx-%llx", &bs, &a, &b) == 3) {
                    dbg_base = bs;
                    dbg_lo = a;
                    dbg_hi = b;
                } else {
                    if (sscanf(m, "%127[^:]:%llx-%llx", dbg_needle, &a, &b) == 3) {
                        dbg_lo = a;
                        dbg_hi = b;
                    }
                }
            }
        }
    }

    static void exec_one(CPU* cpu) {
        exec_one_dispatch(cpu);
        // --state-trace=FILE: the whole architectural state AFTER the
        // instruction (rip is post-advance: every handler assigns the
        // trailing next_rip). Only guest instructions are traced: the
        // exit/exit_group handler _exits inside exec_one_dispatch, so no
        // line is produced for the process-ending syscall, and a fatal
        // guest error throws out of exec_one_dispatch before this runs --
        // both traces (ours and the native oracle's) end after the last
        // completed instruction. Written straight to the fd with an
        // explicit flush-free full write: the exit path _exits, so stdio
        // buffering would lose the tail of the trace.
        Emulator* emu = cpu->emu;
        if (emu->state_trace_fd >= 0) {
            char line[3000];
            char* p = line;
            static const int gpr_order[16] = {ZG_RAX, ZG_RBX, ZG_RCX, ZG_RDX,
                                              ZG_RSI, ZG_RDI, ZG_RBP, ZG_RSP,
                                              ZG_R8,  ZG_R9,  ZG_R10, ZG_R11,
                                              ZG_R12, ZG_R13, ZG_R14, ZG_R15};
            static const char* gpr_name[16] = {
                "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp",
                "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
            p += snprintf(p, sizeof(line), "S rip=%016llx",
                          (unsigned long long)cpu->rip);
            for (int i = 0; i < 16; i++)
                p += snprintf(p, sizeof(line) - (p - line), " %s=%016llx",
                              gpr_name[i],
                              (unsigned long long)cpu->gpr[gpr_order[i]].val);
            p += snprintf(p, sizeof(line) - (p - line), " fl=%08llx",
                          (unsigned long long)(cpu->rflags & 0xffffffffULL));
            for (int r = 0; r < 16; r++) {
                p += snprintf(p, sizeof(line) - (p - line), " ymm%d=", r);
                const uint8_t* bytes = cpu->xmm[r].bytes;
                // 512 bits as eight qwords q7..q0, MSW first, each qword
                // big-endian -- the register's low qword is the last 16
                // chars. Identical convention on the native-oracle side
                // (x86sem-tests/native-trace.c) and documented in
                // x86sem-tests/compare-traces.py.
                for (int k = 7; k >= 0; k--) {
                    uint64_t q;
                    memcpy(&q, bytes + 8 * k, 8);
                    p += snprintf(p, sizeof(line) - (p - line), "%016llx",
                                  (unsigned long long)q);
                }
            }
            *p++ = '\n';
            size_t total = p - line;
            size_t done = 0;
            while (done < total) {
                ssize_t n = write(emu->state_trace_fd, line + done,
                                  total - done);
                if (n <= 0) {
                    // The trace is best-effort diagnostics: never let a
                    // trace-write failure kill a guest run. Drop the rest
                    // of this line and stop tracing.
                    emu->state_trace_fd = -1;
                    break;
                }
                done += (size_t)n;
            }
        }
    }

    static void exec_one_dispatch(CPU* cpu) {
        const Dec& d = fetch_decode(cpu);
        // --history: record ops against this instruction's PC (pre-advance; RIP
        // is only advanced by the handlers' trailing next_rip assignments).
        zeg_history_pc = cpu->rip;
        if constexpr (TaintT::has_history) {
            // And stamp this instruction's global execution sequence: every
            // trail step records it, and the dump sorts by it to restore
            // chronological order (set-union merges assemble trails out of
            // execution order). Plain Taint never touches the counter.
            zeg_history_seq = zeg_history_seq_next();
        }
        if constexpr (TaintT::records_frames) {
            // --history=N/full: snapshot the register state so taint recording can
            // unwind the current stack (see zeg_history_record_stack).
            for (int i = 0; i < 16; i++)
                zeg_history_regs[i] = cpu->gpr[i].val;
            zeg_history_emu = cpu->emu;
        }
        if (cpu->emu->trace_insn)
            trace_insn(cpu, d);
        dbg_check();
        // CANNOT_VAR_TIME_OP: data-dependent-execution-time operand check for
        // every encoding path (before the EVEX/MVEX diversion and LOCK handling).
        // Branch (CTRL) and address (ADDR) dependencies stay on the existing
        // cannot-branch / cannot-index checks.
        check_var_time(cpu, d);
        bool dbg = false;
        if (dbg_lo) {
            uint64_t base = dbg_base ? dbg_base : cpu->emu->interp_base;
            // Throttle maps re-scans (they're slow).
            static thread_local uint64_t dbg_tick = 0;
            if (((!dbg_base && dbg_needle[0]) || (!dbg2_base && dbg2_needle[0])) &&
                ((++dbg_tick & 0xfffff) == 0 || (!dbg_base && dbg_needle[0]) ||
                 (!dbg2_base && dbg2_needle[0]))) {
                // DSO may load after first instruction: resolve on demand.
                FILE* mf = fopen("/proc/self/maps", "r");
                if (mf) {
                    char line[512];
                    while (fgets(line, sizeof(line), mf)) {
                        unsigned long long s0 = 0, s1 = 0, off = 0;
                        char perms[8] = {0};
                        if (sscanf(line, "%llx-%llx %7s %llx", &s0, &s1, perms,
                                   &off) < 3)
                            continue;
                        if (dbg_needle[0] && strstr(line, dbg_needle) && off == 0) {
                            // Prefer the highest file-offset-0 match: the host
                            // and guest may map the same DSO; the guest copy
                            // (loaded by our elf_loader) sits higher.
                            if (!dbg_base || s0 > dbg_base)
                                dbg_base = s0;
                        }
                        if (dbg2_needle[0] && strstr(line, dbg2_needle) && off == 0) {
                            if (!dbg2_base || s0 > dbg2_base)
                                dbg2_base = s0;
                        }
                    }
                    fclose(mf);
                    base = dbg_base ? dbg_base : cpu->emu->interp_base;
                }
            }
            if (base) {
                uint64_t off = cpu->rip - base;
                dbg = off >= dbg_lo && off < dbg_hi;
            } else {
                // No base (e.g. static binary without interpreter): the range
                // is an absolute RIP range (ZEG_DEBUG_OFF).
                dbg = cpu->rip >= dbg_lo && cpu->rip < dbg_hi;
            }
            if (!dbg && dbg2_hi) {
                uint64_t base2 = dbg2_base;
                if (!base2 && dbg2_needle[0])
                    base2 = 0; // resolved above when tick fires
                if (base2) {
                    uint64_t off = cpu->rip - base2;
                    dbg = off >= dbg2_lo && off < dbg2_hi;
                }
            }
        }

        if (is_evex(d) ||
            (d.insn.attributes & ZYDIS_ATTRIB_HAS_MVEX) ||
            d.insn.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX ||
            d.insn.encoding == ZYDIS_INSTRUCTION_ENCODING_MVEX) {
            if (d.insn.encoding == ZYDIS_INSTRUCTION_ENCODING_MVEX ||
                (d.insn.attributes & ZYDIS_ATTRIB_HAS_MVEX))
                unimplemented(cpu, d, "MVEX/KNC (not supported)");
            exec_evex(cpu, d);
            return;
        }

        if (dbg) {
            fprintf(stderr, "[zegdbg:tid=%d] ", cpu->tid);
            trace_insn(cpu, d);
            fprintf(stderr,
                    "    rax=%lx rbx=%lx rcx=%lx rdx=%lx rsi=%lx rdi=%lx rbp=%lx rsp=%lx "
                    "r8=%lx r9=%lx r10=%lx r11=%lx r12=%lx r13=%lx r14=%lx r15=%lx\n",
                    cpu->gpr[0].val, cpu->gpr[3].val, cpu->gpr[1].val,
                    cpu->gpr[2].val, cpu->gpr[6].val, cpu->gpr[7].val,
                    cpu->gpr[5].val, cpu->gpr[4].val, cpu->gpr[8].val,
                    cpu->gpr[9].val, cpu->gpr[10].val, cpu->gpr[11].val,
                    cpu->gpr[12].val, cpu->gpr[13].val, cpu->gpr[14].val,
                    cpu->gpr[15].val);
            // TEMPDEBUG: vector regs as floats.
            for (int ri = 0; ri < 8; ri++) {
                fprintf(stderr, "    ymm%d:", ri);
                for (int fi = 0; fi < 8; fi++) {
                    float f = 0;
                    memcpy(&f, cpu->xmm[ri].bytes + fi * 4, 4);
                    fprintf(stderr, " %g", f);
                }
                fprintf(stderr, "\n");
            }
            fflush(stderr);
        }

        bool locked = (d.insn.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
        // XCHG (reg/mem) and CMPXCHG8B/16B are implicitly locked even without
        // a LOCK prefix; serialize them too for atomicity across guest threads.
        if (!locked &&
            (d.insn.mnemonic == ZYDIS_MNEMONIC_XCHG ||
             d.insn.mnemonic == ZYDIS_MNEMONIC_CMPXCHG8B ||
             d.insn.mnemonic == ZYDIS_MNEMONIC_CMPXCHG16B)) {
            for (int i = 0; i < d.insn.operand_count; i++) {
                if (d.ops[i].visibility != ZYDIS_OPERAND_VISIBILITY_HIDDEN &&
                    d.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    locked = true;
                    break;
                }
            }
        }
        std::unique_lock<std::mutex> bus(g_bus_lock, std::defer_lock);
        if (locked)
            bus.lock();

        ZydisMnemonic m = d.insn.mnemonic;
        switch (m) {
            // -- data movement --
        case ZYDIS_MNEMONIC_MOV:
            if (touches_seg_or_sysreg(d))
                unimplemented(cpu, d, "segment/control-register mov");
            exec_mov(cpu, d);
            return;
        case ZYDIS_MNEMONIC_LEA: exec_lea(cpu, d); return;
        case ZYDIS_MNEMONIC_XCHG: exec_xchg(cpu, d); return;
        case ZYDIS_MNEMONIC_PUSH:
            if (touches_seg_or_sysreg(d))
                unimplemented(cpu, d, "segment push");
            exec_push(cpu, d);
            return;
        case ZYDIS_MNEMONIC_POP:
            if (touches_seg_or_sysreg(d))
                unimplemented(cpu, d, "segment pop");
            exec_pop(cpu, d);
            return;
        case ZYDIS_MNEMONIC_LEAVE: exec_leave(cpu, d); return;
        case ZYDIS_MNEMONIC_ENTER: exec_enter(cpu, d); return;
        case ZYDIS_MNEMONIC_XLAT: exec_xlat(cpu, d); return;
        case ZYDIS_MNEMONIC_MOVBE: exec_movbe(cpu, d); return;
        case ZYDIS_MNEMONIC_MOVNTI: exec_movnti(cpu, d); return;

            // -- integer ALU --
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_ADC:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_CMP:
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_OR:
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_TEST: exec_alu(cpu, d, m); return;
        case ZYDIS_MNEMONIC_INC: exec_incdec(cpu, d, true); return;
        case ZYDIS_MNEMONIC_DEC: exec_incdec(cpu, d, false); return;
        case ZYDIS_MNEMONIC_NEG: exec_neg(cpu, d); return;
        case ZYDIS_MNEMONIC_NOT: exec_not(cpu, d); return;
        case ZYDIS_MNEMONIC_SHL:
        case ZYDIS_MNEMONIC_SHR:
        case ZYDIS_MNEMONIC_SAR:
        case ZYDIS_MNEMONIC_ROL:
        case ZYDIS_MNEMONIC_ROR:
        case ZYDIS_MNEMONIC_RCL:
        case ZYDIS_MNEMONIC_RCR: exec_shift(cpu, d, m); return;
        case ZYDIS_MNEMONIC_SHLD: exec_shld_shrd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_SHRD: exec_shld_shrd(cpu, d, false); return;
        case ZYDIS_MNEMONIC_IMUL: exec_imul(cpu, d); return;
        case ZYDIS_MNEMONIC_MUL: exec_mul(cpu, d); return;
        case ZYDIS_MNEMONIC_DIV: exec_div(cpu, d, false); return;
        case ZYDIS_MNEMONIC_IDIV: exec_div(cpu, d, true); return;
        case ZYDIS_MNEMONIC_MOVZX: exec_movzx(cpu, d); return;
        case ZYDIS_MNEMONIC_MOVSX:
        case ZYDIS_MNEMONIC_MOVSXD: exec_movsx(cpu, d); return;
        case ZYDIS_MNEMONIC_CBW:
        case ZYDIS_MNEMONIC_CWDE:
        case ZYDIS_MNEMONIC_CDQE:
        case ZYDIS_MNEMONIC_CWD:
        case ZYDIS_MNEMONIC_CDQ:
        case ZYDIS_MNEMONIC_CQO: exec_cbw(cpu, d); return;
        case ZYDIS_MNEMONIC_BSWAP: exec_bswap(cpu, d); return;
        case ZYDIS_MNEMONIC_BT:
        case ZYDIS_MNEMONIC_BTS:
        case ZYDIS_MNEMONIC_BTR:
        case ZYDIS_MNEMONIC_BTC: exec_bit_test(cpu, d); return;
        case ZYDIS_MNEMONIC_BSF: exec_bsfbsr(cpu, d, false); return;
        case ZYDIS_MNEMONIC_BSR: exec_bsfbsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_POPCNT: exec_popcnt(cpu, d); return;
        case ZYDIS_MNEMONIC_TZCNT:
        case ZYDIS_MNEMONIC_LZCNT:
            exec_tzcnt_lzcnt(cpu, d, m == ZYDIS_MNEMONIC_TZCNT);
            return;
        case ZYDIS_MNEMONIC_CMPXCHG: exec_cmpxchg(cpu, d); return;
        case ZYDIS_MNEMONIC_CMPXCHG8B: exec_cmpxchg8b(cpu, d); return;
        case ZYDIS_MNEMONIC_CMPXCHG16B: exec_cmpxchg16b(cpu, d); return;
        case ZYDIS_MNEMONIC_XADD: exec_xadd(cpu, d); return;
        case ZYDIS_MNEMONIC_LAHF:
        case ZYDIS_MNEMONIC_SAHF: exec_lahf_sahf(cpu, d); return;
        case ZYDIS_MNEMONIC_STC:
        case ZYDIS_MNEMONIC_CLC:
        case ZYDIS_MNEMONIC_CMC:
        case ZYDIS_MNEMONIC_STD:
        case ZYDIS_MNEMONIC_CLD: exec_flag_simple(cpu, d); return;
        case ZYDIS_MNEMONIC_PUSHF:
        case ZYDIS_MNEMONIC_PUSHFD:
        case ZYDIS_MNEMONIC_PUSHFQ: exec_pushf(cpu, d); return;
        case ZYDIS_MNEMONIC_POPF:
        case ZYDIS_MNEMONIC_POPFD:
        case ZYDIS_MNEMONIC_POPFQ: exec_popf(cpu, d); return;

            // -- BMI/BMI2 --
        case ZYDIS_MNEMONIC_ANDN:
        case ZYDIS_MNEMONIC_BLSI:
        case ZYDIS_MNEMONIC_BLSMSK:
        case ZYDIS_MNEMONIC_BLSR:
        case ZYDIS_MNEMONIC_BZHI:
        case ZYDIS_MNEMONIC_SHLX:
        case ZYDIS_MNEMONIC_SHRX:
        case ZYDIS_MNEMONIC_SARX:
        case ZYDIS_MNEMONIC_RORX:
        case ZYDIS_MNEMONIC_MULX:
        case ZYDIS_MNEMONIC_PEXT:
        case ZYDIS_MNEMONIC_PDEP:
        case ZYDIS_MNEMONIC_ADCX:
        case ZYDIS_MNEMONIC_ADOX: exec_bmi_simple(cpu, d); return;
        case ZYDIS_MNEMONIC_BEXTR: exec_bextr(cpu, d); return;

            // -- control flow --
        case ZYDIS_MNEMONIC_CALL: exec_call(cpu, d); return;
        case ZYDIS_MNEMONIC_RET: exec_ret(cpu, d); return;
        case ZYDIS_MNEMONIC_JMP: exec_jmp(cpu, d); return;
        case ZYDIS_MNEMONIC_JCXZ:
        case ZYDIS_MNEMONIC_JECXZ:
        case ZYDIS_MNEMONIC_JRCXZ: exec_jcxz(cpu, d); return;
        case ZYDIS_MNEMONIC_LOOP:
        case ZYDIS_MNEMONIC_LOOPE:
        case ZYDIS_MNEMONIC_LOOPNE: exec_loop(cpu, d); return;

            // -- strings --
        case ZYDIS_MNEMONIC_MOVSB:
        case ZYDIS_MNEMONIC_MOVSW:
        case ZYDIS_MNEMONIC_MOVSQ:
        case ZYDIS_MNEMONIC_CMPSB:
        case ZYDIS_MNEMONIC_CMPSW:
        case ZYDIS_MNEMONIC_CMPSQ:
        case ZYDIS_MNEMONIC_SCASB:
        case ZYDIS_MNEMONIC_SCASW:
        case ZYDIS_MNEMONIC_SCASD:
        case ZYDIS_MNEMONIC_SCASQ:
        case ZYDIS_MNEMONIC_LODSB:
        case ZYDIS_MNEMONIC_LODSW:
        case ZYDIS_MNEMONIC_LODSD:
        case ZYDIS_MNEMONIC_LODSQ:
        case ZYDIS_MNEMONIC_STOSB:
        case ZYDIS_MNEMONIC_STOSW:
        case ZYDIS_MNEMONIC_STOSD:
        case ZYDIS_MNEMONIC_STOSQ: exec_string(cpu, d); return;
        case ZYDIS_MNEMONIC_MOVSD:
            if (has_vec_reg_operand(d))
                exec_movsd_sse(cpu, d);
            else
                exec_string(cpu, d);
            return;
        case ZYDIS_MNEMONIC_VMOVSD: exec_movsd_sse(cpu, d); return;
        case ZYDIS_MNEMONIC_CMPSD:
            if (has_vec_reg_operand(d))
                exec_sse_scalar(cpu, d, 7);
            else
                exec_string(cpu, d);
            return;

            // -- system --
        case ZYDIS_MNEMONIC_SYSCALL: exec_syscall(cpu, d); return;
        case ZYDIS_MNEMONIC_UD2: guest_error(cpu, "guest UD2 (invalid opcode)"); return;
        case ZYDIS_MNEMONIC_INT3: guest_error(cpu, "guest INT3 (breakpoint)"); return;
        case ZYDIS_MNEMONIC_HLT: guest_error(cpu, "guest HLT (privileged halt)"); return;
        case ZYDIS_MNEMONIC_INT: guest_error(cpu, "unimplemented INT (software interrupt)"); return;
        case ZYDIS_MNEMONIC_CPUID: exec_cpuid(cpu, d); return;
        case ZYDIS_MNEMONIC_XGETBV: exec_xgetbv(cpu, d); return;
        case ZYDIS_MNEMONIC_RDTSC: exec_rdtsc(cpu, d, false); return;
        case ZYDIS_MNEMONIC_RDTSCP: exec_rdtsc(cpu, d, true); return;
        case ZYDIS_MNEMONIC_RDRAND: exec_rdrand(cpu, d, false); return;
        case ZYDIS_MNEMONIC_RDSEED: exec_rdrand(cpu, d, true); return;
        case ZYDIS_MNEMONIC_RDPKRU: exec_pkru(cpu, d, false); return;
        case ZYDIS_MNEMONIC_WRPKRU: exec_pkru(cpu, d, true); return;
        case ZYDIS_MNEMONIC_CRC32: exec_crc32(cpu, d); return;
        case ZYDIS_MNEMONIC_RDSSPD:
        case ZYDIS_MNEMONIC_RDSSPQ: {
            // No shadow stack in the emulator: report SSP 0.
            Val out;
            out.v = 0;
            op_store(cpu, d, 0, out);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        case ZYDIS_MNEMONIC_INCSSPD:
        case ZYDIS_MNEMONIC_INCSSPQ:
            cpu->rip = next_rip(cpu, d);
            return;
        case ZYDIS_MNEMONIC_RDPID: {
            Val out;
            out.v = 0;
            op_store(cpu, d, 0, out);
            cpu->rip = next_rip(cpu, d);
            return;
        }
        case ZYDIS_MNEMONIC_RDFSBASE:
        case ZYDIS_MNEMONIC_RDGSBASE:
        case ZYDIS_MNEMONIC_WRFSBASE:
        case ZYDIS_MNEMONIC_WRGSBASE: exec_fsbase(cpu, d); return;

            // -- nop-like --
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_ENDBR32:
        case ZYDIS_MNEMONIC_ENDBR64:
        case ZYDIS_MNEMONIC_FNOP:
        case ZYDIS_MNEMONIC_FWAIT:
        case ZYDIS_MNEMONIC_PAUSE:
        case ZYDIS_MNEMONIC_LFENCE:
        case ZYDIS_MNEMONIC_MFENCE:
        case ZYDIS_MNEMONIC_SFENCE:
        case ZYDIS_MNEMONIC_SERIALIZE:
        case ZYDIS_MNEMONIC_PREFETCH:
        case ZYDIS_MNEMONIC_PREFETCHW:
        case ZYDIS_MNEMONIC_PREFETCHNTA:
        case ZYDIS_MNEMONIC_PREFETCHT0:
        case ZYDIS_MNEMONIC_PREFETCHT1:
        case ZYDIS_MNEMONIC_PREFETCHT2:
        case ZYDIS_MNEMONIC_CLFLUSH:
        case ZYDIS_MNEMONIC_CLFLUSHOPT:
        case ZYDIS_MNEMONIC_CLWB:
        case ZYDIS_MNEMONIC_CLAC:
        case ZYDIS_MNEMONIC_STAC: exec_nop_like(cpu, d); return;

            // -- vector moves --
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVAPD:
        case ZYDIS_MNEMONIC_MOVUPD:
        case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_MOVDQU:
        // LDDQU (SSE3 F2 0F F0) / VLDDQU (VEX F2 0F F0): architecturally an
        // unaligned 16-byte load identical to MOVDQU (the cache-line-
        // crossing hint is not software-visible); route through the same
        // move handler.  The legacy form keeps the upper YMM, the VEX forms
        // zero above the loaded width -- exec_vec_move implements exactly
        // that split.
        case ZYDIS_MNEMONIC_LDDQU:
        case ZYDIS_MNEMONIC_VLDDQU:
        case ZYDIS_MNEMONIC_VMOVAPS:
        case ZYDIS_MNEMONIC_VMOVUPS:
        case ZYDIS_MNEMONIC_VMOVAPD:
        case ZYDIS_MNEMONIC_VMOVUPD:
        case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVDQU:
        case ZYDIS_MNEMONIC_VMOVDQA32:
        case ZYDIS_MNEMONIC_VMOVDQA64:
        case ZYDIS_MNEMONIC_VMOVDQU32:
        case ZYDIS_MNEMONIC_VMOVDQU64:
        case ZYDIS_MNEMONIC_VMOVDQU8:
        case ZYDIS_MNEMONIC_VMOVDQU16:
        case ZYDIS_MNEMONIC_MOVNTPS:
        case ZYDIS_MNEMONIC_MOVNTPD:
        case ZYDIS_MNEMONIC_MOVNTDQ:
        case ZYDIS_MNEMONIC_MOVNTDQA:
        case ZYDIS_MNEMONIC_VMOVNTPS:
        case ZYDIS_MNEMONIC_VMOVNTPD:
        case ZYDIS_MNEMONIC_VMOVNTDQ:
        case ZYDIS_MNEMONIC_VMOVNTDQA: exec_vec_move(cpu, d); return;

            // -- vector logic --
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_XORPD:
        case ZYDIS_MNEMONIC_PXOR:
        case ZYDIS_MNEMONIC_VXORPS:
        case ZYDIS_MNEMONIC_VXORPD:
        case ZYDIS_MNEMONIC_VPXOR:
        case ZYDIS_MNEMONIC_VPXORD:
        case ZYDIS_MNEMONIC_VPXORQ: exec_vec_logic(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_ANDPS:
        case ZYDIS_MNEMONIC_ANDPD:
        case ZYDIS_MNEMONIC_PAND:
        case ZYDIS_MNEMONIC_VANDPS:
        case ZYDIS_MNEMONIC_VANDPD:
        case ZYDIS_MNEMONIC_VPAND:
        case ZYDIS_MNEMONIC_VPANDD:
        case ZYDIS_MNEMONIC_VPANDQ: exec_vec_logic(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_ORPS:
        case ZYDIS_MNEMONIC_ORPD:
        case ZYDIS_MNEMONIC_POR:
        case ZYDIS_MNEMONIC_VORPS:
        case ZYDIS_MNEMONIC_VORPD:
        case ZYDIS_MNEMONIC_VPOR:
        case ZYDIS_MNEMONIC_VPORD:
        case ZYDIS_MNEMONIC_VPORQ: exec_vec_logic(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_ANDNPS:
        case ZYDIS_MNEMONIC_ANDNPD:
        case ZYDIS_MNEMONIC_PANDN:
        case ZYDIS_MNEMONIC_VANDNPS:
        case ZYDIS_MNEMONIC_VANDNPD:
        case ZYDIS_MNEMONIC_VPANDN:
        case ZYDIS_MNEMONIC_VPANDND:
        case ZYDIS_MNEMONIC_VPANDNQ: exec_vec_logic(cpu, d, 3); return;

            // -- vector integer compare --
        case ZYDIS_MNEMONIC_PCMPEQB:
        case ZYDIS_MNEMONIC_VPCMPEQB: exec_pcmpeq(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_PCMPEQW:
        case ZYDIS_MNEMONIC_VPCMPEQW: exec_pcmpeq(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_PCMPEQD:
        case ZYDIS_MNEMONIC_VPCMPEQD: exec_pcmpeq(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_PCMPEQQ:
        case ZYDIS_MNEMONIC_VPCMPEQQ: exec_pcmpeq(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_PCMPGTB:
        case ZYDIS_MNEMONIC_VPCMPGTB: exec_pcmpeq(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_PCMPGTW:
        case ZYDIS_MNEMONIC_VPCMPGTW: exec_pcmpeq(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_PCMPGTD:
        case ZYDIS_MNEMONIC_VPCMPGTD: exec_pcmpeq(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_PCMPGTQ:
        case ZYDIS_MNEMONIC_VPCMPGTQ: exec_pcmpeq(cpu, d, 8, true); return;

            // -- vector integer arithmetic --
        case ZYDIS_MNEMONIC_PADDB:
        case ZYDIS_MNEMONIC_VPADDB: exec_padd(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_PADDW:
        case ZYDIS_MNEMONIC_VPADDW: exec_padd(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_PADDD:
        case ZYDIS_MNEMONIC_VPADDD: exec_padd(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_PADDQ:
        case ZYDIS_MNEMONIC_VPADDQ: exec_padd(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_PSUBB:
        case ZYDIS_MNEMONIC_VPSUBB: exec_padd(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_PSUBW:
        case ZYDIS_MNEMONIC_VPSUBW: exec_padd(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_PSUBD:
        case ZYDIS_MNEMONIC_VPSUBD: exec_padd(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_PSUBQ:
        case ZYDIS_MNEMONIC_VPSUBQ: exec_padd(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_PMULLW:
        case ZYDIS_MNEMONIC_VPMULLW: exec_pmull(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_PMULLD:
        case ZYDIS_MNEMONIC_VPMULLD: exec_pmull(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_PADDSB:
        case ZYDIS_MNEMONIC_VPADDSB: exec_padds(cpu, d, 1, true, true); return;
        case ZYDIS_MNEMONIC_PADDSW:
        case ZYDIS_MNEMONIC_VPADDSW: exec_padds(cpu, d, 2, true, true); return;
        case ZYDIS_MNEMONIC_PADDUSB:
        case ZYDIS_MNEMONIC_VPADDUSB: exec_padds(cpu, d, 1, false, true); return;
        case ZYDIS_MNEMONIC_PADDUSW:
        case ZYDIS_MNEMONIC_VPADDUSW: exec_padds(cpu, d, 2, false, true); return;
        case ZYDIS_MNEMONIC_PSUBSB:
        case ZYDIS_MNEMONIC_VPSUBSB: exec_padds(cpu, d, 1, true, false); return;
        case ZYDIS_MNEMONIC_PSUBSW:
        case ZYDIS_MNEMONIC_VPSUBSW: exec_padds(cpu, d, 2, true, false); return;
        case ZYDIS_MNEMONIC_PSUBUSB:
        case ZYDIS_MNEMONIC_VPSUBUSB: exec_padds(cpu, d, 1, false, false); return;
        case ZYDIS_MNEMONIC_PSUBUSW:
        case ZYDIS_MNEMONIC_VPSUBUSW: exec_padds(cpu, d, 2, false, false); return;
        case ZYDIS_MNEMONIC_PMAXUB:
        case ZYDIS_MNEMONIC_VPMAXUB: exec_pminmax(cpu, d, 1, false, true); return;
        case ZYDIS_MNEMONIC_PMAXSB:
        case ZYDIS_MNEMONIC_VPMAXSB: exec_pminmax(cpu, d, 1, true, true); return;
        case ZYDIS_MNEMONIC_PMAXUW:
        case ZYDIS_MNEMONIC_VPMAXUW: exec_pminmax(cpu, d, 2, false, true); return;
        case ZYDIS_MNEMONIC_PMAXSW:
        case ZYDIS_MNEMONIC_VPMAXSW: exec_pminmax(cpu, d, 2, true, true); return;
        case ZYDIS_MNEMONIC_PMAXUD:
        case ZYDIS_MNEMONIC_VPMAXUD: exec_pminmax(cpu, d, 4, false, true); return;
        case ZYDIS_MNEMONIC_PMAXSD:
        case ZYDIS_MNEMONIC_VPMAXSD: exec_pminmax(cpu, d, 4, true, true); return;
        case ZYDIS_MNEMONIC_PMINUB:
        case ZYDIS_MNEMONIC_VPMINUB: exec_pminmax(cpu, d, 1, false, false); return;
        case ZYDIS_MNEMONIC_PMINSB:
        case ZYDIS_MNEMONIC_VPMINSB: exec_pminmax(cpu, d, 1, true, false); return;
        case ZYDIS_MNEMONIC_PMINUW:
        case ZYDIS_MNEMONIC_VPMINUW: exec_pminmax(cpu, d, 2, false, false); return;
        case ZYDIS_MNEMONIC_PMINSW:
        case ZYDIS_MNEMONIC_VPMINSW: exec_pminmax(cpu, d, 2, true, false); return;
        case ZYDIS_MNEMONIC_PMINUD:
        case ZYDIS_MNEMONIC_VPMINUD: exec_pminmax(cpu, d, 4, false, false); return;
        case ZYDIS_MNEMONIC_PMINSD:
        case ZYDIS_MNEMONIC_VPMINSD: exec_pminmax(cpu, d, 4, true, false); return;

        case ZYDIS_MNEMONIC_PMOVMSKB:
        case ZYDIS_MNEMONIC_VPMOVMSKB: exec_pmovmskb(cpu, d); return;
        case ZYDIS_MNEMONIC_MOVMSKPS:
        case ZYDIS_MNEMONIC_VMOVMSKPS: exec_movmskps(cpu, d, false); return;
        case ZYDIS_MNEMONIC_MOVMSKPD:
        case ZYDIS_MNEMONIC_VMOVMSKPD: exec_movmskps(cpu, d, true); return;

        case ZYDIS_MNEMONIC_PSLLDQ:
        case ZYDIS_MNEMONIC_VPSLLDQ: exec_pshift_dq(cpu, d, true); return;
        case ZYDIS_MNEMONIC_PSRLDQ:
        case ZYDIS_MNEMONIC_VPSRLDQ: exec_pshift_dq(cpu, d, false); return;
        case ZYDIS_MNEMONIC_PSLLW:
        case ZYDIS_MNEMONIC_VPSLLW: exec_pshift_bits(cpu, d, 2, 0); return;
        case ZYDIS_MNEMONIC_PSLLD:
        case ZYDIS_MNEMONIC_VPSLLD: exec_pshift_bits(cpu, d, 4, 0); return;
        case ZYDIS_MNEMONIC_PSLLQ:
        case ZYDIS_MNEMONIC_VPSLLQ: exec_pshift_bits(cpu, d, 8, 0); return;
        case ZYDIS_MNEMONIC_PSRLW:
        case ZYDIS_MNEMONIC_VPSRLW: exec_pshift_bits(cpu, d, 2, 1); return;
        case ZYDIS_MNEMONIC_PSRLD:
        case ZYDIS_MNEMONIC_VPSRLD: exec_pshift_bits(cpu, d, 4, 1); return;
        case ZYDIS_MNEMONIC_PSRLQ:
        case ZYDIS_MNEMONIC_VPSRLQ: exec_pshift_bits(cpu, d, 8, 1); return;
        case ZYDIS_MNEMONIC_PSRAW:
        case ZYDIS_MNEMONIC_VPSRAW: exec_pshift_bits(cpu, d, 2, 2); return;
        case ZYDIS_MNEMONIC_PSRAD:
        case ZYDIS_MNEMONIC_VPSRAD: exec_pshift_bits(cpu, d, 4, 2); return;
        case ZYDIS_MNEMONIC_VPSRAQ: exec_pshift_bits(cpu, d, 8, 2); return;

            // Variable shifts (VEX forms of the EVEX VPSLLV*/VPSRLV*/VPSRAV*
            // family): per-lane counts from the second source.  (VPSRAVQ has
            // no VEX encoding; its EVEX form dispatches via exec_evex_shift.)
        case ZYDIS_MNEMONIC_VPSLLVD: exec_pshift_var(cpu, d, 4, 0); return;
        case ZYDIS_MNEMONIC_VPSLLVQ: exec_pshift_var(cpu, d, 8, 0); return;
        case ZYDIS_MNEMONIC_VPSRLVD: exec_pshift_var(cpu, d, 4, 1); return;
        case ZYDIS_MNEMONIC_VPSRLVQ: exec_pshift_var(cpu, d, 8, 1); return;
        case ZYDIS_MNEMONIC_VPSRAVD: exec_pshift_var(cpu, d, 4, 2); return;

        case ZYDIS_MNEMONIC_PSHUFD:
        case ZYDIS_MNEMONIC_VPSHUFD: exec_pshufd(cpu, d); return;
        case ZYDIS_MNEMONIC_SHUFPS:
        case ZYDIS_MNEMONIC_VSHUFPS: exec_shufpd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_SHUFPD:
        case ZYDIS_MNEMONIC_VSHUFPD: exec_shufpd(cpu, d, false); return;
        case ZYDIS_MNEMONIC_PSHUFB:
        case ZYDIS_MNEMONIC_VPSHUFB: exec_pshufb(cpu, d); return;
        case ZYDIS_MNEMONIC_PSHUFLW:
        case ZYDIS_MNEMONIC_VPSHUFLW: exec_pshuflw(cpu, d, false); return;
        case ZYDIS_MNEMONIC_PSHUFHW:
        case ZYDIS_MNEMONIC_VPSHUFHW: exec_pshuflw(cpu, d, true); return;

        case ZYDIS_MNEMONIC_PUNPCKLBW:
        case ZYDIS_MNEMONIC_VPUNPCKLBW: exec_punpck(cpu, d, 1, false); return;
        case ZYDIS_MNEMONIC_PUNPCKHBW:
        case ZYDIS_MNEMONIC_VPUNPCKHBW: exec_punpck(cpu, d, 1, true); return;
        case ZYDIS_MNEMONIC_PUNPCKLWD:
        case ZYDIS_MNEMONIC_VPUNPCKLWD: exec_punpck(cpu, d, 2, false); return;
        case ZYDIS_MNEMONIC_PUNPCKHWD:
        case ZYDIS_MNEMONIC_VPUNPCKHWD: exec_punpck(cpu, d, 2, true); return;
        case ZYDIS_MNEMONIC_PUNPCKLDQ:
        case ZYDIS_MNEMONIC_VPUNPCKLDQ: exec_punpck(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_PUNPCKHDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHDQ: exec_punpck(cpu, d, 4, true); return;
        case ZYDIS_MNEMONIC_PUNPCKLQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
        case ZYDIS_MNEMONIC_UNPCKLPD:
        case ZYDIS_MNEMONIC_VUNPCKLPD: exec_punpck(cpu, d, 8, false); return;
        case ZYDIS_MNEMONIC_PUNPCKHQDQ:
        case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        case ZYDIS_MNEMONIC_UNPCKHPD:
        case ZYDIS_MNEMONIC_VUNPCKHPD: exec_punpck(cpu, d, 8, true); return;
        case ZYDIS_MNEMONIC_UNPCKLPS:
        case ZYDIS_MNEMONIC_VUNPCKLPS: exec_punpck(cpu, d, 4, false); return;
        case ZYDIS_MNEMONIC_UNPCKHPS:
        case ZYDIS_MNEMONIC_VUNPCKHPS: exec_punpck(cpu, d, 4, true); return;

        case ZYDIS_MNEMONIC_PACKSSWB:
        case ZYDIS_MNEMONIC_VPACKSSWB: exec_pack(cpu, d, true, 2); return;
        case ZYDIS_MNEMONIC_PACKSSDW:
        case ZYDIS_MNEMONIC_VPACKSSDW: exec_pack(cpu, d, true, 4); return;
        case ZYDIS_MNEMONIC_PACKUSWB:
        case ZYDIS_MNEMONIC_VPACKUSWB: exec_pack(cpu, d, false, 2); return;
        case ZYDIS_MNEMONIC_PACKUSDW:
        case ZYDIS_MNEMONIC_VPACKUSDW: exec_pack(cpu, d, false, 4); return;

        case ZYDIS_MNEMONIC_PINSRB:
        case ZYDIS_MNEMONIC_VPINSRB:
        case ZYDIS_MNEMONIC_PINSRW:
        case ZYDIS_MNEMONIC_VPINSRW:
        case ZYDIS_MNEMONIC_PINSRD:
        case ZYDIS_MNEMONIC_VPINSRD:
        case ZYDIS_MNEMONIC_PINSRQ:
        case ZYDIS_MNEMONIC_VPINSRQ: exec_pinsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_PEXTRB:
        case ZYDIS_MNEMONIC_VPEXTRB:
        case ZYDIS_MNEMONIC_PEXTRW:
        case ZYDIS_MNEMONIC_VPEXTRW:
        case ZYDIS_MNEMONIC_PEXTRD:
        case ZYDIS_MNEMONIC_VPEXTRD:
        case ZYDIS_MNEMONIC_PEXTRQ:
        case ZYDIS_MNEMONIC_VPEXTRQ: exec_pinsr(cpu, d, false); return;

        case ZYDIS_MNEMONIC_PMOVSXBW:
        case ZYDIS_MNEMONIC_VPMOVSXBW: exec_pmovsx(cpu, d, 1, 2, true); return;
        case ZYDIS_MNEMONIC_PMOVSXBD:
        case ZYDIS_MNEMONIC_VPMOVSXBD: exec_pmovsx(cpu, d, 1, 4, true); return;
        case ZYDIS_MNEMONIC_PMOVSXBQ:
        case ZYDIS_MNEMONIC_VPMOVSXBQ: exec_pmovsx(cpu, d, 1, 8, true); return;
        case ZYDIS_MNEMONIC_PMOVSXWD:
        case ZYDIS_MNEMONIC_VPMOVSXWD: exec_pmovsx(cpu, d, 2, 4, true); return;
        case ZYDIS_MNEMONIC_PMOVSXWQ:
        case ZYDIS_MNEMONIC_VPMOVSXWQ: exec_pmovsx(cpu, d, 2, 8, true); return;
        case ZYDIS_MNEMONIC_PMOVSXDQ:
        case ZYDIS_MNEMONIC_VPMOVSXDQ: exec_pmovsx(cpu, d, 4, 8, true); return;
        case ZYDIS_MNEMONIC_PMOVZXBW:
        case ZYDIS_MNEMONIC_VPMOVZXBW: exec_pmovsx(cpu, d, 1, 2, false); return;
        case ZYDIS_MNEMONIC_PMOVZXBD:
        case ZYDIS_MNEMONIC_VPMOVZXBD: exec_pmovsx(cpu, d, 1, 4, false); return;
        case ZYDIS_MNEMONIC_PMOVZXBQ:
        case ZYDIS_MNEMONIC_VPMOVZXBQ: exec_pmovsx(cpu, d, 1, 8, false); return;
        case ZYDIS_MNEMONIC_PMOVZXWD:
        case ZYDIS_MNEMONIC_VPMOVZXWD: exec_pmovsx(cpu, d, 2, 4, false); return;
        case ZYDIS_MNEMONIC_PMOVZXWQ:
        case ZYDIS_MNEMONIC_VPMOVZXWQ: exec_pmovsx(cpu, d, 2, 8, false); return;
        case ZYDIS_MNEMONIC_PMOVZXDQ:
        case ZYDIS_MNEMONIC_VPMOVZXDQ: exec_pmovsx(cpu, d, 4, 8, false); return;

        case ZYDIS_MNEMONIC_PALIGNR:
        case ZYDIS_MNEMONIC_VPALIGNR: exec_palignr(cpu, d); return;

        case ZYDIS_MNEMONIC_PTEST:
        case ZYDIS_MNEMONIC_VPTEST: exec_ptest(cpu, d); return;
        case ZYDIS_MNEMONIC_VTESTPS:
        case ZYDIS_MNEMONIC_VTESTPD: exec_vtest(cpu, d); return;

        case ZYDIS_MNEMONIC_PBLENDVB:
        case ZYDIS_MNEMONIC_VPBLENDVB: exec_pblendvb(cpu, d); return;
        case ZYDIS_MNEMONIC_PBLENDW:
        case ZYDIS_MNEMONIC_VPBLENDW: exec_pblendw(cpu, d); return;
        case ZYDIS_MNEMONIC_BLENDPS:
        case ZYDIS_MNEMONIC_VBLENDPS: exec_blendps(cpu, d, false); return;
        case ZYDIS_MNEMONIC_BLENDPD:
        case ZYDIS_MNEMONIC_VBLENDPD: exec_blendps(cpu, d, true); return;
        case ZYDIS_MNEMONIC_BLENDVPS:
        case ZYDIS_MNEMONIC_VBLENDVPS: exec_blendv(cpu, d, false); return;
        case ZYDIS_MNEMONIC_BLENDVPD:
        case ZYDIS_MNEMONIC_VBLENDVPD: exec_blendv(cpu, d, true); return;

        case ZYDIS_MNEMONIC_MOVD:
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_VMOVD:
        case ZYDIS_MNEMONIC_VMOVQ:
            exec_movd(cpu, d,
                      m == ZYDIS_MNEMONIC_MOVQ || m == ZYDIS_MNEMONIC_VMOVQ);
            return;
        case ZYDIS_MNEMONIC_MOVSS: exec_movss_sse(cpu, d); return;
        case ZYDIS_MNEMONIC_VMOVSS: exec_movss_sse(cpu, d); return;

        case ZYDIS_MNEMONIC_MOVLPS:
        case ZYDIS_MNEMONIC_MOVLPD: exec_movlp(cpu, d, false, m == ZYDIS_MNEMONIC_MOVLPD); return;
        case ZYDIS_MNEMONIC_MOVHPS:
        case ZYDIS_MNEMONIC_MOVHPD: exec_movlp(cpu, d, true, m == ZYDIS_MNEMONIC_MOVHPD); return;
        case ZYDIS_MNEMONIC_MOVHLPS: exec_movhlps(cpu, d, true); return;
        case ZYDIS_MNEMONIC_MOVLHPS: exec_movhlps(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VMOVHLPS: exec_movhlps(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VMOVLHPS: exec_movhlps(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VMOVLPS:
        case ZYDIS_MNEMONIC_VMOVLPD: exec_movlp(cpu, d, false, m == ZYDIS_MNEMONIC_VMOVLPD); return;
        case ZYDIS_MNEMONIC_VMOVHPS:
        case ZYDIS_MNEMONIC_VMOVHPD: exec_movlp(cpu, d, true, m == ZYDIS_MNEMONIC_VMOVHPD); return;
        case ZYDIS_MNEMONIC_MOVSLDUP:
        case ZYDIS_MNEMONIC_VMOVSLDUP: exec_movdup(cpu, d, false); return;
        case ZYDIS_MNEMONIC_MOVSHDUP:
        case ZYDIS_MNEMONIC_VMOVSHDUP: exec_movdup(cpu, d, true); return;
        case ZYDIS_MNEMONIC_MOVDDUP:
        case ZYDIS_MNEMONIC_VMOVDDUP: exec_movddup(cpu, d); return;

            // -- scalar FP --
        case ZYDIS_MNEMONIC_ADDSS:
        case ZYDIS_MNEMONIC_VADDSS:
        case ZYDIS_MNEMONIC_ADDSD:
        case ZYDIS_MNEMONIC_VADDSD: exec_sse_scalar(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_MULSS:
        case ZYDIS_MNEMONIC_VMULSS:
        case ZYDIS_MNEMONIC_MULSD:
        case ZYDIS_MNEMONIC_VMULSD: exec_sse_scalar(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_SUBSS:
        case ZYDIS_MNEMONIC_VSUBSS:
        case ZYDIS_MNEMONIC_SUBSD:
        case ZYDIS_MNEMONIC_VSUBSD: exec_sse_scalar(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_DIVSS:
        case ZYDIS_MNEMONIC_VDIVSS:
        case ZYDIS_MNEMONIC_DIVSD:
        case ZYDIS_MNEMONIC_VDIVSD: exec_sse_scalar(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_SQRTSS:
        case ZYDIS_MNEMONIC_VSQRTSS:
        case ZYDIS_MNEMONIC_SQRTSD:
        case ZYDIS_MNEMONIC_VSQRTSD: exec_sse_scalar(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_RCPSS:
        case ZYDIS_MNEMONIC_VRCPSS: exec_sse_scalar(cpu, d, 8); return;
        case ZYDIS_MNEMONIC_RSQRTSS:
        case ZYDIS_MNEMONIC_VRSQRTSS: exec_sse_scalar(cpu, d, 9); return;
        case ZYDIS_MNEMONIC_MAXSS:
        case ZYDIS_MNEMONIC_VMAXSS:
        case ZYDIS_MNEMONIC_MAXSD:
        case ZYDIS_MNEMONIC_VMAXSD: exec_sse_scalar(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_MINSS:
        case ZYDIS_MNEMONIC_VMINSS:
        case ZYDIS_MNEMONIC_MINSD:
        case ZYDIS_MNEMONIC_VMINSD: exec_sse_scalar(cpu, d, 6); return;
        case ZYDIS_MNEMONIC_CMPSS:
        case ZYDIS_MNEMONIC_VCMPSS:
        case ZYDIS_MNEMONIC_VCMPSD: exec_sse_scalar(cpu, d, 7); return;
        case ZYDIS_MNEMONIC_UCOMISS:
        case ZYDIS_MNEMONIC_UCOMISD:
        case ZYDIS_MNEMONIC_COMISS:
        case ZYDIS_MNEMONIC_COMISD:
        case ZYDIS_MNEMONIC_VUCOMISS:
        case ZYDIS_MNEMONIC_VUCOMISD:
        case ZYDIS_MNEMONIC_VCOMISS:
        case ZYDIS_MNEMONIC_VCOMISD: exec_ucomi(cpu, d); return;
        case ZYDIS_MNEMONIC_CVTSI2SS:
        case ZYDIS_MNEMONIC_VCVTSI2SS: exec_cvtsi2s(cpu, d, false); return;
        case ZYDIS_MNEMONIC_CVTSI2SD:
        case ZYDIS_MNEMONIC_VCVTSI2SD: exec_cvtsi2s(cpu, d, true); return;
        case ZYDIS_MNEMONIC_CVTTSS2SI:
        case ZYDIS_MNEMONIC_VCVTTSS2SI: exec_cvts2si(cpu, d, false, true); return;
        case ZYDIS_MNEMONIC_CVTTSD2SI:
        case ZYDIS_MNEMONIC_VCVTTSD2SI: exec_cvts2si(cpu, d, true, true); return;
        case ZYDIS_MNEMONIC_CVTSS2SI:
        case ZYDIS_MNEMONIC_VCVTSS2SI: exec_cvts2si(cpu, d, false, false); return;
        case ZYDIS_MNEMONIC_CVTSD2SI:
        case ZYDIS_MNEMONIC_VCVTSD2SI: exec_cvts2si(cpu, d, true, false); return;
        case ZYDIS_MNEMONIC_CVTSS2SD:
        case ZYDIS_MNEMONIC_VCVTSS2SD: exec_cvtss2sd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_CVTSD2SS:
        case ZYDIS_MNEMONIC_VCVTSD2SS: exec_cvtss2sd(cpu, d, false); return;

            // -- packed FP --
        case ZYDIS_MNEMONIC_ADDPS:
        case ZYDIS_MNEMONIC_VADDPS:
        case ZYDIS_MNEMONIC_ADDPD:
        case ZYDIS_MNEMONIC_VADDPD: exec_packed_fp(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_MULPS:
        case ZYDIS_MNEMONIC_VMULPS:
        case ZYDIS_MNEMONIC_MULPD:
        case ZYDIS_MNEMONIC_VMULPD: exec_packed_fp(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_SUBPS:
        case ZYDIS_MNEMONIC_VSUBPS:
        case ZYDIS_MNEMONIC_SUBPD:
        case ZYDIS_MNEMONIC_VSUBPD: exec_packed_fp(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_DIVPS:
        case ZYDIS_MNEMONIC_VDIVPS:
        case ZYDIS_MNEMONIC_DIVPD:
        case ZYDIS_MNEMONIC_VDIVPD: exec_packed_fp(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_SQRTPS:
        case ZYDIS_MNEMONIC_VSQRTPS:
        case ZYDIS_MNEMONIC_SQRTPD:
        case ZYDIS_MNEMONIC_VSQRTPD: exec_packed_fp(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_RCPPS:
        case ZYDIS_MNEMONIC_VRCPPS: exec_packed_fp(cpu, d, 8); return;
        case ZYDIS_MNEMONIC_RSQRTPS:
        case ZYDIS_MNEMONIC_VRSQRTPS: exec_packed_fp(cpu, d, 9); return;
        case ZYDIS_MNEMONIC_MAXPS:
        case ZYDIS_MNEMONIC_VMAXPS:
        case ZYDIS_MNEMONIC_MAXPD:
        case ZYDIS_MNEMONIC_VMAXPD: exec_packed_fp(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_MINPS:
        case ZYDIS_MNEMONIC_VMINPS:
        case ZYDIS_MNEMONIC_MINPD:
        case ZYDIS_MNEMONIC_VMINPD: exec_packed_fp(cpu, d, 6); return;

        case ZYDIS_MNEMONIC_CVTDQ2PS:
        case ZYDIS_MNEMONIC_VCVTDQ2PS: exec_cvtdq2ps(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_CVTTPS2DQ:
        case ZYDIS_MNEMONIC_VCVTTPS2DQ: exec_cvtdq2ps(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_CVTPS2DQ:
        case ZYDIS_MNEMONIC_VCVTPS2DQ: exec_cvtdq2ps(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_CVTPD2PS:
        case ZYDIS_MNEMONIC_VCVTPD2PS: exec_cvtpd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_CVTPD2DQ:
        case ZYDIS_MNEMONIC_VCVTPD2DQ: exec_cvtpd2dq(cpu, d, false); return;
        case ZYDIS_MNEMONIC_CVTTPD2DQ:
        case ZYDIS_MNEMONIC_VCVTTPD2DQ: exec_cvtpd2dq(cpu, d, true); return;
        case ZYDIS_MNEMONIC_CVTPS2PD:
        case ZYDIS_MNEMONIC_VCVTPS2PD: exec_cvtpd(cpu, d, false); return;
        case ZYDIS_MNEMONIC_CVTDQ2PD:
        case ZYDIS_MNEMONIC_VCVTDQ2PD: exec_cvtdq2pd(cpu, d); return;
        case ZYDIS_MNEMONIC_ROUNDPS:
        case ZYDIS_MNEMONIC_VROUNDPS: exec_round(cpu, d, false, false); return;
        case ZYDIS_MNEMONIC_ROUNDPD:
        case ZYDIS_MNEMONIC_VROUNDPD: exec_round(cpu, d, true, false); return;
        case ZYDIS_MNEMONIC_ROUNDSS:
        case ZYDIS_MNEMONIC_VROUNDSS: exec_round(cpu, d, false, true); return;
        case ZYDIS_MNEMONIC_ROUNDSD:
        case ZYDIS_MNEMONIC_VROUNDSD: exec_round(cpu, d, true, true); return;

        case ZYDIS_MNEMONIC_VZEROUPPER:
        case ZYDIS_MNEMONIC_VZEROALL: exec_vzero(cpu, d, m == ZYDIS_MNEMONIC_VZEROALL); return;
        case ZYDIS_MNEMONIC_VBROADCASTSS:
        case ZYDIS_MNEMONIC_VBROADCASTSD:
        case ZYDIS_MNEMONIC_VBROADCASTF128:
        case ZYDIS_MNEMONIC_VBROADCASTI128:
        case ZYDIS_MNEMONIC_VPBROADCASTB:
        case ZYDIS_MNEMONIC_VPBROADCASTW:
        case ZYDIS_MNEMONIC_VPBROADCASTD:
        case ZYDIS_MNEMONIC_VPBROADCASTQ: exec_vbroadcast(cpu, d); return;
        case ZYDIS_MNEMONIC_VEXTRACTF128:
        case ZYDIS_MNEMONIC_VEXTRACTI128: exec_vextract(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VINSERTF128:
        case ZYDIS_MNEMONIC_VINSERTI128: exec_vextract(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPERM2F128:
        case ZYDIS_MNEMONIC_VPERM2I128: exec_vperm2(cpu, d); return;
        case ZYDIS_MNEMONIC_VPERMILPS:
        case ZYDIS_MNEMONIC_VPERMILPD: exec_vpermil(cpu, d, m == ZYDIS_MNEMONIC_VPERMILPD, false); return;
        case ZYDIS_MNEMONIC_VPERMPD: exec_vpermpd(cpu, d); return;
        case ZYDIS_MNEMONIC_VPERMQ: exec_vpermq(cpu, d); return;
        case ZYDIS_MNEMONIC_VPERMD: exec_vpermd(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_VPERMPS: exec_vpermd(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_VPTERNLOGD:
        case ZYDIS_MNEMONIC_VPTERNLOGQ: exec_vpternlog(cpu, d); return;

            // -- AES / PCLMULQDQ / GFNI / SHA (legacy + VEX; EVEX via exec_evex) --
        case ZYDIS_MNEMONIC_AESDEC:
        case ZYDIS_MNEMONIC_AESDECLAST:
        case ZYDIS_MNEMONIC_AESENC:
        case ZYDIS_MNEMONIC_AESENCLAST:
        case ZYDIS_MNEMONIC_AESIMC:
        case ZYDIS_MNEMONIC_AESKEYGENASSIST:
        case ZYDIS_MNEMONIC_VAESDEC:
        case ZYDIS_MNEMONIC_VAESDECLAST:
        case ZYDIS_MNEMONIC_VAESENC:
        case ZYDIS_MNEMONIC_VAESENCLAST:
        case ZYDIS_MNEMONIC_VAESIMC:
        case ZYDIS_MNEMONIC_VAESKEYGENASSIST: exec_aes(cpu, d); return;
        case ZYDIS_MNEMONIC_PCLMULQDQ:
        case ZYDIS_MNEMONIC_VPCLMULQDQ: exec_pclmul(cpu, d); return;
        case ZYDIS_MNEMONIC_GF2P8AFFINEQB:
        case ZYDIS_MNEMONIC_GF2P8AFFINEINVQB:
        case ZYDIS_MNEMONIC_GF2P8MULB:
        case ZYDIS_MNEMONIC_VGF2P8AFFINEQB:
        case ZYDIS_MNEMONIC_VGF2P8AFFINEINVQB:
        case ZYDIS_MNEMONIC_VGF2P8MULB: exec_gfni(cpu, d); return;
        case ZYDIS_MNEMONIC_SHA1RNDS4:
        case ZYDIS_MNEMONIC_SHA1NEXTE:
        case ZYDIS_MNEMONIC_SHA1MSG1:
        case ZYDIS_MNEMONIC_SHA1MSG2:
        case ZYDIS_MNEMONIC_SHA256RNDS2:
        case ZYDIS_MNEMONIC_SHA256MSG1:
        case ZYDIS_MNEMONIC_SHA256MSG2: exec_sha(cpu, d); return;

            // -- FMA / F16C / BF16 (VEX + EVEX) --
        case ZYDIS_MNEMONIC_VFMADD132PS:
        case ZYDIS_MNEMONIC_VFMADD132PD:
        case ZYDIS_MNEMONIC_VFMADD132SS:
        case ZYDIS_MNEMONIC_VFMADD132SD:
        case ZYDIS_MNEMONIC_VFMADD213PS:
        case ZYDIS_MNEMONIC_VFMADD213PD:
        case ZYDIS_MNEMONIC_VFMADD213SS:
        case ZYDIS_MNEMONIC_VFMADD213SD:
        case ZYDIS_MNEMONIC_VFMADD231PS:
        case ZYDIS_MNEMONIC_VFMADD231PD:
        case ZYDIS_MNEMONIC_VFMADD231SS:
        case ZYDIS_MNEMONIC_VFMADD231SD:
        case ZYDIS_MNEMONIC_VFMADDPS:
        case ZYDIS_MNEMONIC_VFMADDPD:
        case ZYDIS_MNEMONIC_VFMADDSS:
        case ZYDIS_MNEMONIC_VFMADDSD:
        case ZYDIS_MNEMONIC_VFNMADD132PS:
        case ZYDIS_MNEMONIC_VFNMADD132PD:
        case ZYDIS_MNEMONIC_VFNMADD132SS:
        case ZYDIS_MNEMONIC_VFNMADD132SD:
        case ZYDIS_MNEMONIC_VFNMADD213PS:
        case ZYDIS_MNEMONIC_VFNMADD213PD:
        case ZYDIS_MNEMONIC_VFNMADD213SS:
        case ZYDIS_MNEMONIC_VFNMADD213SD:
        case ZYDIS_MNEMONIC_VFNMADD231PS:
        case ZYDIS_MNEMONIC_VFNMADD231PD:
        case ZYDIS_MNEMONIC_VFNMADD231SS:
        case ZYDIS_MNEMONIC_VFNMADD231SD:
        case ZYDIS_MNEMONIC_VFNMADDPS:
        case ZYDIS_MNEMONIC_VFNMADDPD:
        case ZYDIS_MNEMONIC_VFNMADDSS:
        case ZYDIS_MNEMONIC_VFNMADDSD:
        case ZYDIS_MNEMONIC_VFMSUB132PS:
        case ZYDIS_MNEMONIC_VFMSUB132PD:
        case ZYDIS_MNEMONIC_VFMSUB132SS:
        case ZYDIS_MNEMONIC_VFMSUB132SD:
        case ZYDIS_MNEMONIC_VFMSUB213PS:
        case ZYDIS_MNEMONIC_VFMSUB213PD:
        case ZYDIS_MNEMONIC_VFMSUB213SS:
        case ZYDIS_MNEMONIC_VFMSUB213SD:
        case ZYDIS_MNEMONIC_VFMSUB231PS:
        case ZYDIS_MNEMONIC_VFMSUB231PD:
        case ZYDIS_MNEMONIC_VFMSUB231SS:
        case ZYDIS_MNEMONIC_VFMSUB231SD:
        case ZYDIS_MNEMONIC_VFMSUBPS:
        case ZYDIS_MNEMONIC_VFMSUBPD:
        case ZYDIS_MNEMONIC_VFMSUBSS:
        case ZYDIS_MNEMONIC_VFMSUBSD:
        case ZYDIS_MNEMONIC_VFNMSUB132PS:
        case ZYDIS_MNEMONIC_VFNMSUB132PD:
        case ZYDIS_MNEMONIC_VFNMSUB132SS:
        case ZYDIS_MNEMONIC_VFNMSUB132SD:
        case ZYDIS_MNEMONIC_VFNMSUB213PS:
        case ZYDIS_MNEMONIC_VFNMSUB213PD:
        case ZYDIS_MNEMONIC_VFNMSUB213SS:
        case ZYDIS_MNEMONIC_VFNMSUB213SD:
        case ZYDIS_MNEMONIC_VFNMSUB231PS:
        case ZYDIS_MNEMONIC_VFNMSUB231PD:
        case ZYDIS_MNEMONIC_VFNMSUB231SS:
        case ZYDIS_MNEMONIC_VFNMSUB231SD:
        case ZYDIS_MNEMONIC_VFNMSUBPS:
        case ZYDIS_MNEMONIC_VFNMSUBPD:
        case ZYDIS_MNEMONIC_VFNMSUBSS:
        case ZYDIS_MNEMONIC_VFNMSUBSD:
        case ZYDIS_MNEMONIC_VFMADDSUB132PS:
        case ZYDIS_MNEMONIC_VFMADDSUB132PD:
        case ZYDIS_MNEMONIC_VFMADDSUB213PS:
        case ZYDIS_MNEMONIC_VFMADDSUB213PD:
        case ZYDIS_MNEMONIC_VFMADDSUB231PS:
        case ZYDIS_MNEMONIC_VFMADDSUB231PD:
        case ZYDIS_MNEMONIC_VFMADDSUBPS:
        case ZYDIS_MNEMONIC_VFMADDSUBPD:
        case ZYDIS_MNEMONIC_VFMSUBADD132PS:
        case ZYDIS_MNEMONIC_VFMSUBADD132PD:
        case ZYDIS_MNEMONIC_VFMSUBADD213PS:
        case ZYDIS_MNEMONIC_VFMSUBADD213PD:
        case ZYDIS_MNEMONIC_VFMSUBADD231PS:
        case ZYDIS_MNEMONIC_VFMSUBADD231PD:
        case ZYDIS_MNEMONIC_VFMSUBADDPD:
        case ZYDIS_MNEMONIC_VFMSUBADDPS: exec_fma(cpu, d); return;
        case ZYDIS_MNEMONIC_VCVTPH2PS:
        case ZYDIS_MNEMONIC_VCVTPS2PH: exec_cvtph(cpu, d); return;
        case ZYDIS_MNEMONIC_VCVTNE2PS2BF16:
        case ZYDIS_MNEMONIC_VCVTNEPS2BF16: exec_cvtnebf16(cpu, d); return;

            // -- VEX classic gaps --
        case ZYDIS_MNEMONIC_PMADDWD:
        case ZYDIS_MNEMONIC_VPMADDWD: exec_pmadd(cpu, d, false); return;
        case ZYDIS_MNEMONIC_PMADDUBSW:
        case ZYDIS_MNEMONIC_VPMADDUBSW: exec_pmadd(cpu, d, true); return;
        case ZYDIS_MNEMONIC_PAVGB:
        case ZYDIS_MNEMONIC_VPAVGB: exec_pavg(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_PAVGW:
        case ZYDIS_MNEMONIC_VPAVGW: exec_pavg(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_PSADBW:
        case ZYDIS_MNEMONIC_VPSADBW: exec_psadbw(cpu, d); return;
        case ZYDIS_MNEMONIC_PMULHUW:
        case ZYDIS_MNEMONIC_VPMULHUW: exec_pmulh(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_PMULHW:
        case ZYDIS_MNEMONIC_VPMULHW: exec_pmulh(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_PMULHRSW:
        case ZYDIS_MNEMONIC_VPMULHRSW: exec_pmulhrsw(cpu, d); return;
        case ZYDIS_MNEMONIC_PMULUDQ:
        case ZYDIS_MNEMONIC_VPMULUDQ: exec_pmulh(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_PMULDQ:
        case ZYDIS_MNEMONIC_VPMULDQ: exec_pmulh(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_PHADDW:
        case ZYDIS_MNEMONIC_VPHADDW: exec_phadd(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_PHADDD:
        case ZYDIS_MNEMONIC_VPHADDD: exec_phadd(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_PHSUBW:
        case ZYDIS_MNEMONIC_VPHSUBW: exec_phadd(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_PHSUBD:
        case ZYDIS_MNEMONIC_VPHSUBD: exec_phadd(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_PHADDSW:
        case ZYDIS_MNEMONIC_VPHADDSW: exec_phadd(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_PHSUBSW:
        case ZYDIS_MNEMONIC_VPHSUBSW: exec_phadd(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_MPSADBW:
        case ZYDIS_MNEMONIC_VMPSADBW: exec_mpsadbw(cpu, d); return;
        case ZYDIS_MNEMONIC_EXTRACTPS:
        case ZYDIS_MNEMONIC_VEXTRACTPS: exec_extractps(cpu, d, false); return;
        case ZYDIS_MNEMONIC_INSERTPS:
        case ZYDIS_MNEMONIC_VINSERTPS: exec_extractps(cpu, d, true); return;
        case ZYDIS_MNEMONIC_HADDPS:
        case ZYDIS_MNEMONIC_VHADDPS: exec_hadd_fp(cpu, d, 0); return;
        case ZYDIS_MNEMONIC_HADDPD:
        case ZYDIS_MNEMONIC_VHADDPD: exec_hadd_fp(cpu, d, 1); return;
        case ZYDIS_MNEMONIC_HSUBPS:
        case ZYDIS_MNEMONIC_VHSUBPS: exec_hadd_fp(cpu, d, 2); return;
        case ZYDIS_MNEMONIC_VHSUBPD:
        case ZYDIS_MNEMONIC_HSUBPD: exec_hadd_fp(cpu, d, 3); return;
        case ZYDIS_MNEMONIC_ADDSUBPS:
        case ZYDIS_MNEMONIC_VADDSUBPS: exec_hadd_fp(cpu, d, 4); return;
        case ZYDIS_MNEMONIC_ADDSUBPD:
        case ZYDIS_MNEMONIC_VADDSUBPD: exec_hadd_fp(cpu, d, 5); return;
        case ZYDIS_MNEMONIC_PCMPESTRI:
        case ZYDIS_MNEMONIC_VPCMPESTRI: exec_pcmpestri(cpu, d, true); return;
        case ZYDIS_MNEMONIC_PCMPESTRM:
        case ZYDIS_MNEMONIC_VPCMPESTRM: exec_pcmpestri(cpu, d, false); return;
        case ZYDIS_MNEMONIC_PCMPISTRI:
        case ZYDIS_MNEMONIC_VPCMPISTRI: exec_pcmpestri(cpu, d, true); return;
        case ZYDIS_MNEMONIC_VPCMPISTRM:
        case ZYDIS_MNEMONIC_PCMPISTRM: exec_pcmpestri(cpu, d, false); return;
        case ZYDIS_MNEMONIC_VPBLENDD: exec_blendps(cpu, d, false); return;

            // -- opmask (K) instructions (VEX; EVEX via exec_evex) --
        case ZYDIS_MNEMONIC_KMOVB:
        case ZYDIS_MNEMONIC_KMOVW:
        case ZYDIS_MNEMONIC_KMOVD:
        case ZYDIS_MNEMONIC_KMOVQ:
        case ZYDIS_MNEMONIC_KMOV:
        case ZYDIS_MNEMONIC_KNOTB:
        case ZYDIS_MNEMONIC_KNOTW:
        case ZYDIS_MNEMONIC_KNOTD:
        case ZYDIS_MNEMONIC_KNOTQ:
        case ZYDIS_MNEMONIC_KNOT:
        case ZYDIS_MNEMONIC_KORB:
        case ZYDIS_MNEMONIC_KORW:
        case ZYDIS_MNEMONIC_KORD:
        case ZYDIS_MNEMONIC_KORQ:
        case ZYDIS_MNEMONIC_KOR:
        case ZYDIS_MNEMONIC_KADDB:
        case ZYDIS_MNEMONIC_KADDW:
        case ZYDIS_MNEMONIC_KADDD:
        case ZYDIS_MNEMONIC_KADDQ:
        case ZYDIS_MNEMONIC_KANDB:
        case ZYDIS_MNEMONIC_KANDW:
        case ZYDIS_MNEMONIC_KANDD:
        case ZYDIS_MNEMONIC_KANDQ:
        case ZYDIS_MNEMONIC_KAND:
        case ZYDIS_MNEMONIC_KXORB:
        case ZYDIS_MNEMONIC_KXORW:
        case ZYDIS_MNEMONIC_KXORD:
        case ZYDIS_MNEMONIC_KXORQ:
        case ZYDIS_MNEMONIC_KXOR:
        case ZYDIS_MNEMONIC_KXNORB:
        case ZYDIS_MNEMONIC_KXNORW:
        case ZYDIS_MNEMONIC_KXNORD:
        case ZYDIS_MNEMONIC_KXNORQ:
        case ZYDIS_MNEMONIC_KXNOR:
        case ZYDIS_MNEMONIC_KANDNB:
        case ZYDIS_MNEMONIC_KANDNW:
        case ZYDIS_MNEMONIC_KANDND:
        case ZYDIS_MNEMONIC_KANDNQ:
        case ZYDIS_MNEMONIC_KANDN:
        case ZYDIS_MNEMONIC_KANDNR:
        case ZYDIS_MNEMONIC_KORTESTB:
        case ZYDIS_MNEMONIC_KORTESTW:
        case ZYDIS_MNEMONIC_KORTESTD:
        case ZYDIS_MNEMONIC_KORTESTQ:
        case ZYDIS_MNEMONIC_KORTEST:
        case ZYDIS_MNEMONIC_KTESTB:
        case ZYDIS_MNEMONIC_KTESTW:
        case ZYDIS_MNEMONIC_KTESTD:
        case ZYDIS_MNEMONIC_KTESTQ:
        case ZYDIS_MNEMONIC_KSHIFTLB:
        case ZYDIS_MNEMONIC_KSHIFTLW:
        case ZYDIS_MNEMONIC_KSHIFTLD:
        case ZYDIS_MNEMONIC_KSHIFTLQ:
        case ZYDIS_MNEMONIC_KSHIFTRB:
        case ZYDIS_MNEMONIC_KSHIFTRW:
        case ZYDIS_MNEMONIC_KSHIFTRD:
        case ZYDIS_MNEMONIC_KSHIFTRQ:
        case ZYDIS_MNEMONIC_KUNPCKBW:
        case ZYDIS_MNEMONIC_KUNPCKWD:
        case ZYDIS_MNEMONIC_KUNPCKDQ: exec_kop(cpu, d); return;

            // -- gathers / scatters / maskmov (VEX legacy forms; EVEX via exec_evex) --
        case ZYDIS_MNEMONIC_VGATHERDPS: exec_vex_gather(cpu, d, 4, 4); return;
        case ZYDIS_MNEMONIC_VGATHERDPD: exec_vex_gather(cpu, d, 4, 8); return;
        case ZYDIS_MNEMONIC_VGATHERQPS: exec_vex_gather(cpu, d, 8, 4); return;
        case ZYDIS_MNEMONIC_VGATHERQPD: exec_vex_gather(cpu, d, 8, 8); return;
        case ZYDIS_MNEMONIC_VPGATHERDD: exec_vex_gather(cpu, d, 4, 4); return;
        case ZYDIS_MNEMONIC_VPGATHERDQ: exec_vex_gather(cpu, d, 4, 8); return;
        case ZYDIS_MNEMONIC_VPGATHERQD: exec_vex_gather(cpu, d, 8, 4); return;
        case ZYDIS_MNEMONIC_VPGATHERQQ: exec_vex_gather(cpu, d, 8, 8); return;
        case ZYDIS_MNEMONIC_VMASKMOVPS:
        case ZYDIS_MNEMONIC_VMASKMOVPD:
        case ZYDIS_MNEMONIC_VPMASKMOVD:
        case ZYDIS_MNEMONIC_VPMASKMOVQ: exec_maskmov(cpu, d); return;

        case ZYDIS_MNEMONIC_LDMXCSR: exec_ldmxcsr(cpu, d, true); return;
        case ZYDIS_MNEMONIC_STMXCSR: exec_ldmxcsr(cpu, d, false); return;
        case ZYDIS_MNEMONIC_FXSAVE:
        case ZYDIS_MNEMONIC_FXSAVE64: exec_fxsave(cpu, d, true); return;
        case ZYDIS_MNEMONIC_FXRSTOR:
        case ZYDIS_MNEMONIC_FXRSTOR64: exec_fxsave(cpu, d, false); return;
        case ZYDIS_MNEMONIC_XSAVE:
        case ZYDIS_MNEMONIC_XSAVE64:
        case ZYDIS_MNEMONIC_XSAVEOPT:
        case ZYDIS_MNEMONIC_XSAVEOPT64:
        case ZYDIS_MNEMONIC_XSAVES:
        case ZYDIS_MNEMONIC_XSAVES64: exec_xsave(cpu, d, true, false); return;
        case ZYDIS_MNEMONIC_XSAVEC:
        case ZYDIS_MNEMONIC_XSAVEC64: exec_xsave(cpu, d, true, true); return;
        case ZYDIS_MNEMONIC_XRSTOR:
        case ZYDIS_MNEMONIC_XRSTOR64:
        case ZYDIS_MNEMONIC_XRSTORS:
        case ZYDIS_MNEMONIC_XRSTORS64: exec_xsave(cpu, d, false, false); return;

            // -- x87 --
        case ZYDIS_MNEMONIC_FLD:
        case ZYDIS_MNEMONIC_FST:
        case ZYDIS_MNEMONIC_FSTP:
        case ZYDIS_MNEMONIC_FILD:
        case ZYDIS_MNEMONIC_FIST:
        case ZYDIS_MNEMONIC_FISTP:
        case ZYDIS_MNEMONIC_FISTTP:
        case ZYDIS_MNEMONIC_FLDZ:
        case ZYDIS_MNEMONIC_FLD1:
        case ZYDIS_MNEMONIC_FLDPI:
        case ZYDIS_MNEMONIC_FLDL2T:
        case ZYDIS_MNEMONIC_FLDL2E:
        case ZYDIS_MNEMONIC_FLDLG2:
        case ZYDIS_MNEMONIC_FLDLN2:
        case ZYDIS_MNEMONIC_FADD:
        case ZYDIS_MNEMONIC_FMUL:
        case ZYDIS_MNEMONIC_FSUB:
        case ZYDIS_MNEMONIC_FDIV:
        case ZYDIS_MNEMONIC_FSUBR:
        case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FADDP:
        case ZYDIS_MNEMONIC_FMULP:
        case ZYDIS_MNEMONIC_FSUBP:
        case ZYDIS_MNEMONIC_FDIVP:
        case ZYDIS_MNEMONIC_FSUBRP:
        case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIADD:
        case ZYDIS_MNEMONIC_FISUB:
        case ZYDIS_MNEMONIC_FIMUL:
        case ZYDIS_MNEMONIC_FIDIV:
        case ZYDIS_MNEMONIC_FCOM:
        case ZYDIS_MNEMONIC_FCOMP:
        case ZYDIS_MNEMONIC_FUCOM:
        case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FUCOMPP:
        case ZYDIS_MNEMONIC_FCOMPP:
        case ZYDIS_MNEMONIC_FICOMP:
        case ZYDIS_MNEMONIC_FCOMI:
        case ZYDIS_MNEMONIC_FUCOMI:
        case ZYDIS_MNEMONIC_FCOMIP:
        case ZYDIS_MNEMONIC_FUCOMIP:
        case ZYDIS_MNEMONIC_FCMOVB:
        case ZYDIS_MNEMONIC_FCMOVE:
        case ZYDIS_MNEMONIC_FCMOVBE:
        case ZYDIS_MNEMONIC_FCMOVU:
        case ZYDIS_MNEMONIC_FCMOVNB:
        case ZYDIS_MNEMONIC_FCMOVNE:
        case ZYDIS_MNEMONIC_FCMOVNBE:
        case ZYDIS_MNEMONIC_FCMOVNU:
        case ZYDIS_MNEMONIC_FNSTSW:
        case ZYDIS_MNEMONIC_FLDCW:
        case ZYDIS_MNEMONIC_FNSTCW:
        case ZYDIS_MNEMONIC_FCHS:
        case ZYDIS_MNEMONIC_FABS:
        case ZYDIS_MNEMONIC_FXCH:
        case ZYDIS_MNEMONIC_FRNDINT:
        case ZYDIS_MNEMONIC_FPREM:
        case ZYDIS_MNEMONIC_FPREM1:
        case ZYDIS_MNEMONIC_FSCALE:
        case ZYDIS_MNEMONIC_FSQRT:
        case ZYDIS_MNEMONIC_FSIN:
        case ZYDIS_MNEMONIC_FCOS:
        case ZYDIS_MNEMONIC_F2XM1:
        case ZYDIS_MNEMONIC_FYL2X:
        case ZYDIS_MNEMONIC_FPATAN:
        case ZYDIS_MNEMONIC_FPTAN:
        case ZYDIS_MNEMONIC_FSINCOS:
        case ZYDIS_MNEMONIC_FTST:
        case ZYDIS_MNEMONIC_FXAM:
        case ZYDIS_MNEMONIC_FFREE:
        case ZYDIS_MNEMONIC_FINCSTP:
        case ZYDIS_MNEMONIC_FDECSTP:
        case ZYDIS_MNEMONIC_FNINIT:
        case ZYDIS_MNEMONIC_FNCLEX:
        case ZYDIS_MNEMONIC_FBLD:
        case ZYDIS_MNEMONIC_FBSTP:
        case ZYDIS_MNEMONIC_FLDENV:
        case ZYDIS_MNEMONIC_FNSTENV: exec_x87(cpu, d); return;

        default: break;
        }

        // Jcc / SETcc / CMOVcc families (16 mnemonics each).
        if (is_jcc(m)) {
            exec_jcc(cpu, d);
            return;
        }
        if (is_setcc(m)) {
            exec_setcc(cpu, d);
            return;
        }
        if (is_cmovcc(m)) {
            exec_cmovcc(cpu, d);
            return;
        }
        unimplemented(cpu, d, "opcode");
    }

    static void run_cpu_loop(CPU* cpu) {
        while (!cpu->emu->exiting) {
            LoopScope loop(cpu);
            try {
                exec_one(cpu);
            } catch (GuestError& e) {
                int eff = guest_fatal_signo(e.reason, 0);
                // Exit-code plumbing (see zeg_fatal_exit_code): the
                // --error-exitcode / config `error exitcode`/`error
                // signal` overrides apply to poison-class errors only, so
                // unimplemented-instruction errors keep 128+SIGILL even
                // when the override is set.
                int exit_code = zeg_fatal_exit_code(cpu->emu, e.reason, eff,
                                                    &eff);
                dump_core(e.cpu ? e.cpu : cpu, e.reason, e.fault_addr, eff,
                          e.poison_history);
                fflush(stdout);
                fflush(stderr);
                _exit(exit_code);
            }
            // Host signals (SIGSEGV/SIGBUS/SIGILL/SIGFPE) raised during guest
            // execution land here via the loop recovery scope.
            int signo = 0;
            uint64_t faddr = 0;
            if (mem_loop_fault(&signo, &faddr)) {
                const char* reason = "guest signal (host fault during emulation)";
                if (signo == SIGSEGV)
                    reason = "guest SIGSEGV (host signal during emulation)";
                else if (signo == SIGBUS)
                    reason = "guest SIGBUS (host signal during emulation)";
                else if (signo == SIGILL)
                    reason = "guest SIGILL (host signal during emulation)";
                else if (signo == SIGFPE)
                    reason = "guest SIGFPE (host signal during emulation)";
                try {
                    guest_error(cpu, reason, faddr);
                } catch (GuestError& e) {
                    int eff = signo ? signo : guest_fatal_signo(e.reason, 0);
                    // Same plumbing as the GuestError path (the host-signal
                    // reasons are other-class, so no override fires there --
                    // routed through the helper for uniformity).
                    int exit_code = zeg_fatal_exit_code(cpu->emu, e.reason,
                                                        eff, &eff);
                    dump_core(e.cpu ? e.cpu : cpu, e.reason, e.fault_addr, eff,
                              e.poison_history);
                    fflush(stdout);
                    fflush(stderr);
                    _exit(exit_code);
                }
            }
            // NOTE: no catch(...) here: pthread_exit (guest thread exit)
            // unwinds the host stack with forced unwinding, which must
            // propagate (catching it would break thread exit).
        }
    }

}; // Engine<TaintT>

// Thread entry: interpreter loop until exit syscall or fatal error (see
// decode_exec.h). Forwarders over the Engine template with explicit
// instantiations for both taint types; all engine code is generated here.
template<typename TaintT>
void run_cpu_loop(CPU<TaintT>* cpu) {
    Engine<TaintT>::run_cpu_loop(cpu);
}
template void run_cpu_loop<Taint>(CPU<Taint>* cpu);
template void run_cpu_loop<HistoryTaint>(CPU<HistoryTaint>* cpu);
template void run_cpu_loop<DeepHistoryTaint>(CPU<DeepHistoryTaint>* cpu);
