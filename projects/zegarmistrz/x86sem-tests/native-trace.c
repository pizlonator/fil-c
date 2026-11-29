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
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL FILIP PIZLO OR CONTRIBUTORS
// BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
// BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
// WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
// OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
// IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// native-trace: the x86sem-suite hardware oracle. Runs a freestanding
// _start guest on the REAL CPU and writes the whole architectural state
// after every guest instruction, in exactly the same line format as
// `zegarmistrz --state-trace=FILE` (see the emulator side). The resulting
// native trace is the oracle that x86sem-tests/compare-traces.py checks
// the emulator's trace against.
//
// Two stepping modes, selected with ZEG_X86SEM_NATIVE (default "self"):
//
// self (default) -- how it steps WITHOUT ptrace: this container (and some
// hardened hosts) block ptrace, so gdb single-stepping is unavailable
// here. Instead the dumper loads the guest into its own address space,
// arms the x86 trap flag (TF), and jumps to the guest's entry: every
// guest instruction then raises #DB, delivered as SIGTRAP, and the
// SIGTRAP handler dumps the state and re-arms TF for the next
// instruction. No ptrace, no privileges; one kernel round trip per
// instruction, which is also much faster than gdb single-stepping. This
// mode records state from the SIGTRAP signal frame, which the kernel
// validates at sigreturn: the frame rewrite at guest entry must never
// claim an xsave feature the host lacks (see fixup_entry_frame -- on a
// PKU-less host like djb's Zen 2 box, the old hard-coded
// XSTATE_BV = x87|SSE|PKRU made sigreturn's XRSTOR fault on the
// unsupported PKRU bit, and the kernel then force_sigsegv()ed the
// process: "guest fault sig=11 rip=<entry> addr=0 after 0 steps").
//
// ptrace -- the portable fallback for hosts where ptrace IS allowed
// (djb's box): fork + PTRACE_TRACEME, the child builds the SAME guest
// image (mmap at fixed vaddrs, the same deterministic stack), raises
// SIGSTOP to sync, and jumps to the guest entry without the TF arming.
// The parent then drives the guest with PTRACE_SINGLESTEP and reads the
// state at every stop via PTRACE_GETREGSET (NT_PRSTATUS for the GPRs,
// NT_X86_XSTATE for the xsave image -- same layout as the signal frame:
// FXSAVE legacy area at 0, xsave header at 512, AVX component at the
// CPUID(0xD,2).EBX offset). No signal frame is ever rewritten, so this
// mode is immune to the sigreturn frame-rejection problem; the trace it
// writes is byte-identical to the self mode's for the same guest.
//
// The state after instruction k is captured from the signal frame the
// kernel built at trap delivery: GPRs + EFLAGS from ucontext
// uc_mcontext.gregs, and the vector state from the frame's xsave image
// (uc_mcontext.fpregs): the FXSAVE-format legacy area holds the LOW 128
// bits of every ymm in xmm_space (offset 160 + 16*N), and the AVX state
// component (offset from CPUID leaf 0xD, 576 here) holds the UPPER 128
// bits of every ymm (16 bytes per register), present iff XSTATE_BV has
// the AVX bit. Reading the LIVE vector registers inside the handler does
// NOT work: the kernel deactivates the FPU when delivering a signal, so
// the first FP instruction in the handler lazily restores a stale image,
// and glibc helpers (sprintf etc) clobber ymm0-15 with their own
// internals. The signal frame is the kernel's authoritative copy of the
// guest state at delivery; it is what a ptrace-based dumper would see.
//
// Trace format (identical on both sides; see compare-traces.py and the
// suite README):
//   S rip=<16hex> rax=<16hex> ... r15=<16hex> fl=<8hex> ymm0=<128hex> ... ymm15=<128hex>
// GPRs/rip are natural hex (MSB first), fl is the raw 32-bit EFLAGS, and
// each ymmN is the 512-bit register written as its eight qwords q7..q0,
// each qword big-endian, so the register's LOW qword is the LAST 16 hex
// chars. The upper 256 bits (bits 256..511 of the zmm) are always
// written as zero: the kernel zeroes them at execve, no corpus
// instruction writes above 256 bits (no EVEX), and the emulator side
// keeps them zero too, so both sides agree on zeros by construction.
//
// Termination: the imported corpus programs end with an appended
// exit-group epilogue (movq $60, %rax; xorq %rdi, %rdi; syscall). The
// handler detects the syscall instruction before it executes (the only
// syscall in any corpus program is that epilogue) and exits cleanly
// with status 0, so the trace ends exactly like the emulator's: after
// the last completed instruction, without a record for the syscall
// itself. A guest fault (SIGSEGV/SIGILL/...) flushes what was traced and
// exits 3; the 10000-step cap (matching the kframework harness) flushes
// and exits 0.
//
// Initial guest state matches what a Linux execve of the guest binary
// would establish: all GPRs zero, fresh deterministic stack with a
// minimal initial stack image (argc/argv/envp/auxv), EFLAGS = IF|TF|1
// (the comparator ignores all but CF/PF/AF/ZF/SF/OF), and the
// execve-initial FP state (x87 init, MXCSR 0x1f80, all vector registers
// zero). The FP state is fixed up at the first trap (rip == entry,
// before the guest's first instruction): the handler rewrites the
// signal frame's FP image to the execve-init values and hard-fails if
// the integer state is not clean, so glibc residue from this dumper's
// own startup can never leak into the guest.
//
// FP-extraction self-test: immediately before the guest is entered, all
// 16 ymm registers are loaded with DISTINCT known 256-bit probe
// patterns (both the xmm half and the ymm-upper half). The pre-entry
// trap then verifies the signal-frame extraction returns every pattern
// bit-exactly and dies loudly naming the mismatched register otherwise
// (see validate_entry_fp). This is the guard that makes a
// host/kernel-specific extraction failure (a different xsave layout, a
// kernel that does not save the AVX component into the frame, a
// different CPUID(0xD,2) offset) diagnose ITSELF instead of silently
// producing wrong ymm slots whose divergences masquerade as emulator
// bugs on some other machine. NT_NO_FIXUP and NT_DIRTY_FP (debug hooks)
// skip the planting and the self-test.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <elf.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef NT_X86_XSTATE
#define NT_X86_XSTATE 0x202 // the kernel xsave-area regset (x86-64)
#endif

// The guest code range (from the executable PT_LOADs) and entry point.
static uint64_t g_lo, g_hi, g_entry;
static int g_fd = -1;
static int g_started = 0;      // set once the pre-entry trap is seen
static long g_steps = 0;
static long g_cap = 10000;
static const char* g_guest_path = "";

// Stepping mode (ZEG_X86SEM_NATIVE): "self" (default) = in-process TF
// stepping + signal frames; "ptrace" = fork + PTRACE_SINGLESTEP.
enum oracle_mode { MODE_SELF, MODE_PTRACE };
static enum oracle_mode g_mode = MODE_SELF;
static pid_t g_child = -1;     // ptrace mode: the guest-running child

// The host's XCR0 (read once at startup). Used by fixup_entry_frame as the
// fallback xstate-supported mask when the signal frame's sw_reserved is
// unusable (see fixup_entry_frame).
static uint64_t g_xcr0 = 0;

// CPUID(0xD, 2).EBX: offset of the AVX state component in an
// uncompacted xsave area (576 on every x86-64 Linux: 512 legacy + 64
// header). Validated against the frame's magic at startup.
static unsigned g_avx_off = 576;

// FP-extraction self-test (see validate_entry_fp below): 16 DISTINCT
// 256-bit patterns, one per ymm register, written immediately before the
// guest is entered. The pre-entry trap then verifies the signal frame
// returned every pattern bit-exactly -- the low 128 bits from the frame's
// FXSAVE legacy xmm_space AND the upper 128 bits from the AVX xsave
// component (the extraction whose offset/gating is host- and
// kernel-dependent). A mismatch means this host/kernel's frame layout
// differs from what the dumper assumes, so every vector slot it traces
// would be garbage; the oracle then dies loudly instead of producing a
// native trace whose divergences look like emulator bugs. This is what
// makes a host-reportable divergence (e.g. an unknown kernel's xsave
// layout) diagnose itself on first run.
static unsigned long long g_fp_probe[16][4];
static int g_validate_fp = 1;

static void die(int code) {
    if (g_fd >= 0)
        close(g_fd);
    _exit(code);
}

static void cpuid(unsigned leaf, unsigned sub, unsigned* a, unsigned* b,
                  unsigned* c, unsigned* d) {
    __asm__ volatile("cpuid"
                     : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(sub));
}

// Sanity-check the AVX feature set and the xsave component offset.
static void init_xsave_offsets(void) {
    unsigned a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    if (!((c >> 26) & 1) || !((c >> 27) & 1)) {
        fprintf(stderr, "native-trace: CPU lacks xsave/OSXSAVE\n");
        exit(2);
    }
    unsigned xcr0_lo, xcr0_hi;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    g_xcr0 = xcr0_lo | ((uint64_t)xcr0_hi << 32);
    uint64_t xcr0 = g_xcr0;
    if (!(xcr0 & (1ULL << 2))) {
        fprintf(stderr, "native-trace: AVX not enabled in XCR0\n");
        exit(2);
    }
    cpuid(0xD, 2, &a, &b, &c, &d);
    if (b < 576 || a < 256) {
        fprintf(stderr,
                "native-trace: unexpected AVX xsave layout (off=%u size=%u)\n",
                b, a);
        exit(2);
    }
    g_avx_off = b;
}

// zsnap is not used for tracing (the signal frame is the source of
// truth) but only by the FP-state fix-up at guest entry, which must
// zero the registers without glibc involvement.
__asm__(
    ".globl zsnap\n"
    "zsnap:\n"
    "  vmovups %ymm0, 0x000(%rdi)\n"
    "  vmovups %ymm1, 0x020(%rdi)\n"
    "  vmovups %ymm2, 0x040(%rdi)\n"
    "  vmovups %ymm3, 0x060(%rdi)\n"
    "  vmovups %ymm4, 0x080(%rdi)\n"
    "  vmovups %ymm5, 0x0a0(%rdi)\n"
    "  vmovups %ymm6, 0x0c0(%rdi)\n"
    "  vmovups %ymm7, 0x0e0(%rdi)\n"
    "  vmovups %ymm8, 0x100(%rdi)\n"
    "  vmovups %ymm9, 0x120(%rdi)\n"
    "  vmovups %ymm10, 0x140(%rdi)\n"
    "  vmovups %ymm11, 0x160(%rdi)\n"
    "  vmovups %ymm12, 0x180(%rdi)\n"
    "  vmovups %ymm13, 0x1a0(%rdi)\n"
    "  vmovups %ymm14, 0x1c0(%rdi)\n"
    "  vmovups %ymm15, 0x1e0(%rdi)\n"
    "  ret\n");
extern void zsnap(void* buf);

// Zero all 16 ymm registers and set MXCSR to the execve-init value,
// without any glibc code running around it.
static void zero_fp_state(void) {
    unsigned mxcsr = 0x1f80;
    __asm__ volatile("fninit\n\t"
                     "fnclex\n\t"
                     "ldmxcsr %0\n\t"
                     "vpxor %%ymm0, %%ymm0, %%ymm0\n\t"
                     "vpxor %%ymm1, %%ymm1, %%ymm1\n\t"
                     "vpxor %%ymm2, %%ymm2, %%ymm2\n\t"
                     "vpxor %%ymm3, %%ymm3, %%ymm3\n\t"
                     "vpxor %%ymm4, %%ymm4, %%ymm4\n\t"
                     "vpxor %%ymm5, %%ymm5, %%ymm5\n\t"
                     "vpxor %%ymm6, %%ymm6, %%ymm6\n\t"
                     "vpxor %%ymm7, %%ymm7, %%ymm7\n\t"
                     "vpxor %%ymm8, %%ymm8, %%ymm8\n\t"
                     "vpxor %%ymm9, %%ymm9, %%ymm9\n\t"
                     "vpxor %%ymm10, %%ymm10, %%ymm10\n\t"
                     "vpxor %%ymm11, %%ymm11, %%ymm11\n\t"
                     "vpxor %%ymm12, %%ymm12, %%ymm12\n\t"
                     "vpxor %%ymm13, %%ymm13, %%ymm13\n\t"
                     "vpxor %%ymm14, %%ymm14, %%ymm14\n\t"
                     "vpxor %%ymm15, %%ymm15, %%ymm15\n\t"
                     :: "m"(mxcsr)
                     : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
                       "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
                       "xmm13", "xmm14", "xmm15");
}

static char g_line[4096];
static uint64_t g_prev_rip = 0;

// Fill dst (16 * 64 bytes: one 64-byte slice per ymm register, holding the
// register image in LITTLE-ENDIAN qword order: [low 128 bits (16 bytes),
// ymm upper 128 bits (16 bytes), 32 zero bytes]) from an xsave-format
// image: fp points at the FXSAVE legacy area (xmm_space at 160) and the
// AVX component sits at fp + g_avx_off. The printer emits q[7]..q[0]
// (descending), rendering the 512-bit value MSW-first with the register's
// LOW qword as the last 16 hex chars. The upper halves are copied only
// when uppers is nonzero -- the caller has already gated that on the
// image's XSTATE_BV AVX bit. The upper 256 bits are pinned zero (see the
// file comment).
//
// Shared by both stepping modes: the self mode's signal frame and the
// ptrace mode's NT_X86_XSTATE regset buffer have the same shape (FXSAVE
// legacy area at offset 0, xsave components at the CPUID(0xD,2).EBX
// offset); they differ only in WHERE the XSTATE_BV header lives (a signal
// frame's "XSAV" magic search vs a fixed 512 in a regset buffer).
static void ymm_extract(unsigned char* dst, const unsigned char* fp,
                        int uppers) {
    for (int r = 0; r < 16; r++) {
        memset(dst + 64 * r, 0, 64);
        // Low 128 bits: the FXSAVE legacy area's xmm_space at 160.
        memcpy(dst + 64 * r, fp + 160 + 16 * r, 16);
    }
    if (!uppers)
        return;
    // The AVX component holds only the upper 128 bits of each ymm, 16
    // bytes per register, at the CPUID(0xD,2).EBX offset (576). If the AVX
    // bit is clear the uppers are in init state (zero).
    for (int r = 0; r < 16; r++)
        memcpy(dst + 64 * r + 16, fp + g_avx_off + 16 * r, 16);
}

// Extract the 512-bit state of ymm0..15 into dst (32 bytes per register,
// low 256 bits in the low 32 bytes; upper 256 bits pinned zero) from the
// signal frame's xsave image. See the file comment for the layout and
// why the live registers cannot be read here.
static void frame_ymm(ucontext_t* uc, unsigned char* dst) {
    const unsigned char* fp = (const unsigned char*)uc->uc_mcontext.fpregs;
    if (!fp) {
        memset(dst, 0, 16 * 64);
        return;
    }
    // The frame's xsave header (magic "XSAV" = 0x46505853) sits at 464
    // with XSTATE_BV at +8. Fallback header location 512 is checked too in
    // case a different kernel writes the standard 512-legacy + 64-header
    // area without the fpx_sw_bytes magic.
    unsigned hdr = 464;
    uint32_t magic = 0;
    memcpy(&magic, fp + hdr, 4);
    if (magic != 0x46505853u) {
        hdr = 512;
        memcpy(&magic, fp + hdr, 4);
    }
    if (magic != 0x46505853u) {
        fprintf(stderr,
                "native-trace: no xsave header in signal frame (magic=%08x)\n",
                magic);
        die(2);
    }
    uint64_t bv = 0;
    memcpy(&bv, fp + hdr + 8, 8);
    ymm_extract(dst, fp, (int)((bv >> 2) & 1));
}

// Verify, at the pre-entry trap (before any guest instruction), that the
// signal-frame extraction returns the exact probe patterns planted in
// ymm0..15 before gogo. Both halves of every register must round-trip:
// the xmm (low 128) half via the FXSAVE legacy area and the ymm-upper
// (high 128) half via the AVX xsave component gated on XSTATE_BV.
static void validate_entry_fp(ucontext_t* uc) {
    unsigned char ybuf[16 * 64];
    frame_ymm(uc, ybuf); // dies loudly if the xsave header is missing
    for (int r = 0; r < 16; r++) {
        const unsigned char* got = ybuf + 64 * r;
        if (memcmp(got, g_fp_probe[r], 32) == 0)
            continue;
        unsigned long long* want = g_fp_probe[r];
        unsigned long long gl, gu;
        memcpy(&gl, got, 8);
        memcpy(&gu, got + 16, 8);
        fprintf(stderr,
                "native-trace: FP EXTRACTION SELF-TEST FAILED: ymm%d "
                "(low half expected %016llx%016llx, upper %016llx%016llx; "
                "frame gave low %016llx... upper %016llx...): the "
                "signal-frame vector-state extraction is wrong on this "
                "host/kernel (check the xsave layout: XSTATE_BV AVX gating "
                "and the CPUID(0xD,2) component offset); every ymm slot "
                "this oracle traces would be garbage\n",
                r, want[0], want[1], want[2], want[3], gl, gu);
        die(2);
    }
}

// Emit ONE trace record: the S-line both oracles (and the emulator) write.
// r holds the 17 registers in the record's order (rip, then rax, rbx, rcx,
// rdx, rsi, rdi, rbp, rsp, r8..r15); fl is the raw 32-bit EFLAGS; ybuf is
// the 16 * 64-byte ymm image from ymm_extract(). Shared verbatim by both
// stepping modes so their traces are byte-identical.
static void emit_state(const unsigned long long* r, unsigned fl,
                       const unsigned char* ybuf) {
    char* p = g_line;
    p += sprintf(p,
                 "S rip=%016llx rax=%016llx rbx=%016llx rcx=%016llx "
                 "rdx=%016llx rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx",
                 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8]);
    for (int i = 0; i < 8; i++)
        p += sprintf(p, " r%d=%016llx", 8 + i, r[9 + i]);
    p += sprintf(p, " fl=%08llx", (unsigned long long)fl);
    for (int r = 0; r < 16; r++) {
        unsigned long long* q = (unsigned long long*)(ybuf + 64 * r);
        p += sprintf(p, " ymm%d=", r);
        for (int k = 7; k >= 0; k--)
            p += sprintf(p, "%016llx", q[k]);
    }
    *p++ = '\n';
    if (write(g_fd, g_line, p - g_line) < 0) {
        perror("native-trace: write");
        die(9);
    }
}

// Self mode: one record from the SIGTRAP signal frame.
static void write_one(ucontext_t* uc) {
    unsigned char ybuf[16 * 64];
    frame_ymm(uc, ybuf);
    greg_t* g = uc->uc_mcontext.gregs;
    // gregs indices: R8..R15 = 0..7, RDI=8, RSI=9, RBP=10, RBX=11, RDX=12,
    // RAX=13, RCX=14, RSP=15, RIP=16, EFL=17.
    unsigned long long r[17] = {g[16], g[13], g[11], g[14], g[12], g[9],
                                g[8],  g[10], g[15], g[0],  g[1],  g[2],
                                g[3],  g[4],  g[5],  g[6],  g[7]};
    emit_state(r, (unsigned)(g[17] & 0xffffffffULL), ybuf);
}

// The trap after the pre-entry jump (rip == entry, no guest instruction
// executed yet): rewrite the signal frame's FP image to the execve-init
// state so the sigreturn installs it before the guest's first
// instruction, and verify the integer state is clean.
static void fixup_entry_frame(ucontext_t* uc) {
    unsigned char* fp = (unsigned char*)uc->uc_mcontext.fpregs;
    if (!fp) {
        fprintf(stderr, "native-trace: no fpregs in signal frame\n");
        die(2);
    }
    unsigned hdr = 464;
    uint32_t magic = 0;
    memcpy(&magic, fp + hdr, 4);
    if (magic != 0x46505853u) {
        hdr = 512;
        memcpy(&magic, fp + hdr, 4);
    }
    if (magic != 0x46505853u) {
        fprintf(stderr,
                "native-trace: no xsave header at guest entry (magic=%08x)\n",
                magic);
        die(2);
    }
    // execve-init FP image: FCW 0x37f, everything else zero, MXCSR
    // 0x1f80 (+ mask 0xffff), all st/xmm zero. Then rewrite the xsave
    // header's XSTATE_BV (frame offset 512, the kernel's xsave_hdr_struct)
    // and zero the AVX component bytes for good measure.
    //
    // THE XSTATE_BV RULE: the rewritten XSTATE_BV may only claim features
    // the HOST KERNEL actually supports. The kernel's restore path hands
    // this header straight to XRSTOR (the restore request mask comes from
    // the fpx_sw_bytes copy at fp+hdr+8, masked by the kernel's own
    // supported-user-features mask), and XRSTOR faults #GP if XSTATE_BV
    // sets a bit for a feature the CPU does not have enabled in XCR0. A
    // faulting sigreturn makes restore_sigcontext fail -- AFTER it has
    // already restored the frame's integer registers into pt_regs -- so
    // signal_fault() force_sigsegv()s the process with rip = the frame's
    // rip (= the guest entry) and si_addr = 0. That is exactly the
    // "guest fault sig=11 rip=<entry> addr=0 after 0 steps" the old
    // hard-coded XSTATE_BV = x87|SSE|PKRU produced on PKU-less hosts
    // (e.g. djb's Zen 2 box: bit 9 is not in that CPU's XCR0, so the
    // frame was rejected at the very first sigreturn; PKU-equipped hosts
    // silently accepted it).
    //
    // Supported mask = the frame's DELIVERED fpx_sw_bytes.xfeatures: the
    // kernel writes fpstate->user_xfeatures (the authoritative
    // user-ABI-supported xstate mask) there at signal delivery. Fallback
    // (mirror unusable, i.e. lacking the mandatory x87|SSE bits): XCR0 &
    // the delivered XSTATE_BV. The new BV is every supported feature
    // EXCEPT AVX (bit 2 -- the uppers must be init/zero, which the kernel
    // then establishes by the XRSTOR init rule), with x87|SSE always
    // valid. On a PKU host the PKRU bit survives (behavior unchanged);
    // on a PKU-less host it stays clear -- that is the whole fix.
    uint64_t delivered_bv = 0, supported = 0;
    memcpy(&delivered_bv, fp + 512, 8);
    memcpy(&supported, fp + hdr + 8, 8);
    if (!(supported & 3)) {
        supported = g_xcr0 & delivered_bv;
        if (!(supported & 3))
            supported = 3; // x87|SSE are always valid
    }
    uint64_t bv = (supported & ~(1ULL << 2)) | 3; // AVX clear = uppers init
    if (getenv("NT_DEBUG_BV")) {
        fprintf(stderr,
                "native-trace: NT_DEBUG_BV: delivered xstate_bv=%llx "
                "sw_reserved=%llx xcr0=%llx old bv=0x203 new bv=%llx\n",
                (unsigned long long)delivered_bv,
                (unsigned long long)supported, (unsigned long long)g_xcr0,
                (unsigned long long)bv);
    }
    const char* phase = getenv("NT_FIXUP_PHASE");
    // Phases: 1 = legacy FP area, 2 = the xsave header XSTATE_BV, 3 =
    // zeroing the AVX component. (The fpx_sw_bytes block at fp+hdr is
    // deliberately left EXACTLY as the kernel delivered it: its xfeatures
    // field is the kernel's own supported-user-features mask -- the
    // kernel's sw_reserved -- and sigreturn reads the restore mask from
    // it, so keeping the kernel's own value both preserves the kernel's
    // convention and keeps the frame self-describing. Partial phases leave
    // a self-inconsistent frame -- e.g. phase 2 marks the uppers init but
    // leaves the probe patterns in the component -- and the entry check
    // below reports that; that is the knob working as a bisection tool.)
    int upto = phase ? atoi(phase) : 3;
    if (upto >= 1) {
        memset(fp, 0, 416);
        uint16_t fcw = 0x37f;
        memcpy(fp, &fcw, 2);
        uint32_t mxcsr = 0x1f80, mxcsr_mask = 0xffff;
        memcpy(fp + 24, &mxcsr, 4);
        memcpy(fp + 28, &mxcsr_mask, 4);
    }
    if (upto >= 2)
        memcpy(fp + 512, &bv, 8); // xsave_hdr_struct.xstate_bv
    if (upto >= 3)
        memset(fp + g_avx_off, 0, 256);
    // Integer state must already be clean (gogo zeroes it); verify.
    static const int greg_zero_check[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
                                          11, 12, 13, 14};
    greg_t* g = uc->uc_mcontext.gregs;
    for (unsigned i = 0; i < sizeof(greg_zero_check) / sizeof(int); i++) {
        if (g[greg_zero_check[i]] != 0) {
            fprintf(stderr,
                    "native-trace: guest entry greg #%d is nonzero (%llx); "
                    "the dumper is broken\n",
                    greg_zero_check[i], (unsigned long long)g[greg_zero_check[i]]);
            die(2);
        }
    }
    unsigned char ybuf[16 * 64];
    frame_ymm(uc, ybuf);
    for (unsigned i = 0; i < sizeof(ybuf); i++) {
        if (ybuf[i]) {
            fprintf(stderr,
                    "native-trace: guest entry vector state is nonzero "
                    "(byte %u = %02x); the dumper is broken\n",
                    i, ybuf[i]);
            die(2);
        }
    }
}

// True iff the bytes at rip start with a REP/REPNZ-prefixed string
// instruction (MOVS/CMPS/SCAS/LODS/STOS): the only instructions whose
// trap-flag single-stepping reports per-iteration.
// True iff the bytes at rip start with a REP/REPNZ-prefixed string
// instruction (MOVS/CMPS/SCAS/LODS/STOS): the only instructions whose
// trap-flag single-stepping reports per-iteration.
static int is_rep_string_bytes(const unsigned char* bytes, size_t n) {
    size_t i = 0;
    int rep = 0;
    while (i < n) {
        unsigned char b = bytes[i];
        if (b == 0x66 || b == 0x67 || b == 0xf0 || b == 0x2e || b == 0x36 ||
            b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65) {
            i++;
        } else if (b == 0xf2 || b == 0xf3) {
            rep = 1;
            i++;
        } else if (b >= 0x40 && b <= 0x4f) {
            i++; // REX
        } else {
            break;
        }
    }
    if (!rep || i >= n)
        return 0;
    unsigned char op = bytes[i];
    if (op == 0x0f && i + 1 < n)
        op = bytes[i + 1]; // two-byte opcode forms (none are rep-string)
    switch (op) {
    case 0xa4: case 0xa5: // movs
    case 0xa6: case 0xa7: // cmps
    case 0xaa: case 0xab: // stos
    case 0xac: case 0xad: // lods
    case 0xae: case 0xaf: // scas
        return 1;
    }
    return 0;
}

// Self mode: the guest code lives in this address space; read it directly.
static int is_rep_string(uint64_t rip) {
    unsigned char bytes[16];
    memcpy(bytes, (const void*)(uintptr_t)rip, sizeof(bytes));
    return is_rep_string_bytes(bytes, sizeof(bytes));
}

static void trap(int sig, siginfo_t* si, void* vuc) {
    (void)sig;
    (void)si;
    ucontext_t* uc = (ucontext_t*)vuc;
    greg_t* g = uc->uc_mcontext.gregs;
    unsigned long long rip = g[16];
    // Keep the single-stepping armed for the resumed instruction.
    g[17] |= 0x100ULL;
    if (!g_started) {
        // The only pre-guest trap: the one right after gogo's ret landed
        // on the entry point. Fix the frame's FP state to execve-init
        // (sigreturn applies it before the guest's first instruction).
        if (rip != g_entry) {
            fprintf(stderr,
                    "native-trace: first trap rip=%#llx is not the guest "
                    "entry (%#llx)\n",
                    rip, (unsigned long long)g_entry);
            die(2);
        }
        if (getenv("NT_NO_FIXUP")) { g_started = 1; return; }
        // Extraction self-test FIRST (the patterns are still live in the
        // frame here; the fixup below zeroes them out afterwards).
        if (g_validate_fp)
            validate_entry_fp(uc);
        fixup_entry_frame(uc);
        // gogo's pushq $0x302 / popfq / ret run on the guest stack and leave
        // residue just below the initial guest rsp: the push spills 0x302 at
        // [rsp-16, rsp-8) and the popped entry word stays at [rsp-8, rsp). A
        // guest that scans below rsp (the corpus's `leaq -8(%rsp); scasw`
        // reads exactly this region) would then compare against those bytes,
        // which exist only in this TF-stepping oracle -- a ptrace-stepped
        // execve (the upstream kframework oracle) sees a clean zero stack
        // there, and so does the emulator. Zero the region once here, before
        // the first guest instruction, so the below-rsp state matches the
        // execve environment on every oracle. (Later deliveries do not touch
        // the guest stack: frames go to the sigaltstack.)
        {
            unsigned long long rsp = g[REG_RSP];
            if (rsp >= 512)
                memset((void*)(uintptr_t)(rsp - 512), 0, 512);
        }
        g_started = 1;
        return;
    }
    if (rip < g_lo || rip >= g_hi)
        return; // still stepping dumper code (should not happen)
    // REP string instructions single-step PER ITERATION when the trap
    // flag is set (documented x86 behavior: #DB fires after each
    // iteration, with RIP still pointing at the rep instruction). The
    // emulator executes a rep as ONE instruction (one record), and the
    // architectural instruction boundary is the whole rep, so coalesce:
    // a trap whose rip equals the last recorded rip AND whose
    // instruction at rip is a REP-prefixed string op is an intermediate
    // iteration -- skip it. (The rip==prev test alone would also swallow
    // genuine one-instruction loops like "loop $-2"; hence the rep
    // prefix check.) The record written when the rep completes is the
    // architectural post-instruction state.
    if (g_prev_rip == rip && is_rep_string(rip)) {
        // Intermediate REP iteration: not a record, but it IS executed
        // work -- count it toward the step cap so an infinite REP loop
        // with a huge RCX cannot bypass the 10000-step bound by
        // trapping here forever.
        g_steps++;
        if (g_steps > g_cap)
            die(0); // capped, like the kframework harness's nstep 10000
        return;
    }
    g_steps++;
    if (g_steps > g_cap)
        die(0); // capped, like the kframework harness's nstep 10000
    write_one(uc);
    g_prev_rip = rip;
    // End of the corpus program: the next instruction is the appended
    // epilogue's syscall (exit or exit_group). Stop now, having just
    // recorded the state after the last completed instruction -- the
    // emulator trace ends the same way (its syscall handler _exits
    // before any record), so the traces align record for record; the
    // exit code is 0 on both sides. The syscall itself is never executed
    // here.
    unsigned short next = 0;
    memcpy(&next, (const void*)(uintptr_t)rip, sizeof(next));
    if (next == 0x050f && (g[13] == 60 || g[13] == 231))
        die(0);
}

// The guest-fault report. Both stepping modes end here with the SAME line
// format (the suite's triage greps for it; do not change it).
static void report_fault(int sig, unsigned long long rip,
                         unsigned long long addr) {
    fprintf(stderr,
            "native-trace: guest fault sig=%d rip=%#llx addr=%#llx after %ld "
            "steps\n",
            sig, rip, addr, g_steps);
    // Signature of the sigreturn frame-rejection failure: the kernel
    // rejected the pre-entry signal frame (its XSTATE_BV claimed an
    // unsupported xsave feature -- the old hard-coded PKRU bit on
    // PKU-less hosts), restore_sigcontext had already loaded the frame's
    // rip, and force_sigsegv delivered with si_addr 0 before ANY guest
    // instruction ran. A genuinely faulting FIRST guest instruction
    // reports the same shape (a null-pointer store has addr=0 too), so
    // this is a hint, not a verdict. The self mode's fault handler is
    // the only place a rewritten frame exists; the ptrace mode reports
    // the same line from its step loop.
    if (sig == SIGSEGV && g_steps == 0) {
        if (g_mode == MODE_SELF) {
            fprintf(stderr,
                    "native-trace: hint: entry SEGV with 0 steps usually "
                    "means the rewritten pre-entry signal frame was "
                    "rejected at sigreturn (XSTATE_BV claimed an xsave "
                    "feature this CPU/kernel does not support); try "
                    "NT_NO_FIXUP=1 (skip the frame rewrite), "
                    "NT_FIXUP_PHASE=1..3 (partial fixups), NT_DEBUG_BV=1 "
                    "(print the rewritten XSTATE_BV), or "
                    "ZEG_X86SEM_NATIVE=ptrace (or gdb) for an oracle that "
                    "never rewrites a signal frame\n");
        } else {
            fprintf(stderr,
                    "native-trace: hint: entry SEGV with 0 steps in ptrace "
                    "mode is a genuine fault of the guest's first "
                    "instruction (no signal frame is rewritten in this "
                    "mode)\n");
        }
    }
    die(3);
}

static void fault(int sig, siginfo_t* si, void* vuc) {
    ucontext_t* uc = (ucontext_t*)vuc;
    report_fault(sig, (unsigned long long)uc->uc_mcontext.gregs[16],
                 (unsigned long long)si->si_addr);
}

// gogo: switch to the guest stack and ret into [rsp] (the entry point).
// Every integer GPR is zeroed so the guest starts exactly like after
// execve. EFLAGS = TF|IF|1 via popfq arms single-stepping; the ret into
// the guest then traps at rip == entry (the pre-state trap handled
// above).
__asm__(
    ".globl gogo\n"
    "gogo:\n"
    "  movq %rdi, %rsp\n"
    "  xorq %rbx, %rbx\n"
    "  xorq %rax, %rax\n"
    "  xorq %rcx, %rcx\n"
    "  xorq %rdx, %rdx\n"
    "  xorq %rsi, %rsi\n"
    "  xorq %rdi, %rdi\n"
    "  xorq %rbp, %rbp\n"
    "  xorq %r8, %r8\n"
    "  xorq %r9, %r9\n"
    "  xorq %r10, %r10\n"
    "  xorq %r11, %r11\n"
    "  xorq %r12, %r12\n"
    "  xorq %r13, %r13\n"
    "  xorq %r14, %r14\n"
    "  xorq %r15, %r15\n"
    "  pushq $0x302\n"
    "  popfq\n"
    "  ret\n");
extern void gogo(uint64_t rsp);

// gogo_ptrace: the ptrace mode's entry, derived from gogo by dropping the
// trap-flag arming -- the parent drives stepping with PTRACE_SINGLESTEP,
// so the guest must NOT run with TF set (a TF set by us would make the
// kernel report every #DB as a signal instead of a clean ptrace stop).
// Everything else is identical: switch to the guest stack, zero every
// integer GPR so the guest starts exactly like after execve, and enter
// with plain execve-like flags IF|bit1 (EFLAGS = 0x202; the self mode
// enters with 0x302 = the same flags plus TF, and the TF bit is not
// compared by the suite -- the ptrace emitter re-sets it to keep the
// traces byte-identical). The pushq/popfq pair leaves the same 16 bytes
// of residue below rsp as gogo does; the parent zeroes [rsp-512, rsp) at
// the entry stop, exactly like the self mode's pre-entry trap does.
__asm__(
    ".globl gogo_ptrace\n"
    "gogo_ptrace:\n"
    "  movq %rdi, %rsp\n"
    "  xorq %rbx, %rbx\n"
    "  xorq %rax, %rax\n"
    "  xorq %rcx, %rcx\n"
    "  xorq %rdx, %rdx\n"
    "  xorq %rsi, %rsi\n"
    "  xorq %rdi, %rdi\n"
    "  xorq %rbp, %rbp\n"
    "  xorq %r8, %r8\n"
    "  xorq %r9, %r9\n"
    "  xorq %r10, %r10\n"
    "  xorq %r11, %r11\n"
    "  xorq %r12, %r12\n"
    "  xorq %r13, %r13\n"
    "  xorq %r14, %r14\n"
    "  xorq %r15, %r15\n"
    "  pushq $0x202\n"
    "  popfq\n"
    "  ret\n");
extern void gogo_ptrace(uint64_t rsp);

// Parse the guest's ELF64 header + program headers and record the
// executable PT_LOAD range (g_lo/g_hi) and the entry point (g_entry).
// Read-only: no mappings. Shared by both stepping modes -- the self mode
// maps right after parsing; the ptrace mode's parent only needs the rip
// window and entry (the child maps in its own address space). Returns the
// program-header array (caller frees) and its count via *nph_out for
// load_guest's mapping loop.
static Elf64_Phdr* parse_elf(FILE* f, const char* path, int* nph_out) {
    Elf64_Ehdr eh;
    if (fread(&eh, sizeof(eh), 1, f) != 1 ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64) {
        fprintf(stderr, "native-trace: %s is not an ELF64 image\n", path);
        exit(2);
    }
    Elf64_Phdr* ph = malloc(eh.e_phnum * sizeof(*ph));
    if (fseek(f, (long)eh.e_phoff, SEEK_SET) ||
        fread(ph, sizeof(*ph), eh.e_phnum, f) != eh.e_phnum) {
        fprintf(stderr, "native-trace: bad program headers\n");
        exit(2);
    }
    *nph_out = (int)eh.e_phnum;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X))
            continue;
        uint64_t va0 = ph[i].p_vaddr & ~0xfffULL;
        uint64_t va1 = (ph[i].p_vaddr + ph[i].p_memsz + 0xfff) & ~0xfffULL;
        if (!g_lo)
            g_lo = va0;
        if (va1 > g_hi)
            g_hi = va1;
    }
    g_entry = eh.e_entry;
    if (!g_entry || !g_lo) {
        fprintf(stderr, "native-trace: no entry point / no executable "
                        "segment\n");
        exit(2);
    }
    return ph;
}

// Read-only guest scan (ptrace mode's parent): rip window + entry only.
static void scan_guest(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        perror("native-trace: open guest");
        exit(2);
    }
    int nph;
    Elf64_Phdr* ph = parse_elf(f, path, &nph);
    free(ph);
    fclose(f);
}

// Self mode / ptrace-mode child: map the guest's PT_LOADs at their fixed
// vaddrs (the corpus guests are non-PIE at 0x400000) and fill them in.
static void load_guest(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        perror("native-trace: open guest");
        exit(2);
    }
    int nph;
    Elf64_Phdr* ph = parse_elf(f, path, &nph);
    for (int i = 0; i < nph; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        uint64_t va0 = ph[i].p_vaddr & ~0xfffULL;
        uint64_t va1 = (ph[i].p_vaddr + ph[i].p_memsz + 0xfff) & ~0xfffULL;
        void* m = mmap((void*)va0, va1 - va0,
                       PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (m == MAP_FAILED) {
            perror("native-trace: mmap guest segment");
            exit(2);
        }
        if (ph[i].p_filesz) {
            if (fseek(f, (long)ph[i].p_offset, SEEK_SET) ||
                fread((void*)(uintptr_t)ph[i].p_vaddr, 1, ph[i].p_filesz, f) !=
                    ph[i].p_filesz) {
                fprintf(stderr, "native-trace: short read of segment\n");
                exit(2);
            }
        }
        int prot = 0;
        if (ph[i].p_flags & PF_R)
            prot |= PROT_READ;
        if (ph[i].p_flags & PF_W)
            prot |= PROT_WRITE;
        if (ph[i].p_flags & PF_X)
            prot |= PROT_EXEC;
        mprotect((void*)va0, va1 - va0, prot);
    }
    fclose(f);
    free(ph);
}

// ---------------------------------------------------------------------
// ptrace mode (ZEG_X86SEM_NATIVE=ptrace): fork + PTRACE_TRACEME + the SAME
// guest image construction as the self mode, then PTRACE_SINGLESTEP from
// the parent. No signal frame is ever built or rewritten, so this mode is
// immune to the sigreturn frame-rejection failure that plagues the self
// mode on hosts whose kernels reject unsupported XSTATE_BV bits (the
// PKU-less-host bug). It needs ptrace for one's own children -- allowed
// on ordinary hosts (djb's Zen 2 box) even where hardened containers
// (like this one) block it.

// Read len bytes from the child at addr. process_vm_readv first (one
// syscall, byte granular); PTRACE_PEEKDATA fallback (whole words; 8-byte
// aligned reads never cross a page boundary, so word-at-a-time always
// lands inside the page that holds addr).
static int read_remote(uint64_t addr, void* buf, size_t len) {
    unsigned char* p = buf;
    while (len) {
        struct iovec local = {p, len};
        struct iovec remote = {(void*)(uintptr_t)addr, len};
        ssize_t n = process_vm_readv(g_child, &local, 1, &remote, 1, 0);
        if (n == (ssize_t)len)
            return 0;
        if (n > 0) { // partial read: advance and keep going
            p += n;
            addr += n;
            len -= n;
            continue;
        }
        uint64_t a = addr & ~7ULL;
        errno = 0;
        long word = ptrace(PTRACE_PEEKDATA, g_child, (void*)(uintptr_t)a, 0);
        if (errno)
            return -1;
        size_t off = (size_t)(addr - a);
        size_t take = 8 - off;
        if (take > len)
            take = len;
        memcpy(p, (unsigned char*)&word + off, take);
        p += take;
        addr += take;
        len -= take;
    }
    return 0;
}

// Write len bytes to the child at addr (used only to zero the below-rsp
// region at the entry stop, mirroring the self mode's pre-entry trap).
// process_vm_writev first; PTRACE_POKEDATA fallback writes whole words,
// which may overwrite up to 7 bytes below the region start -- always
// anonymous-mmap stack zeros, never anything meaningful.
static int write_remote(uint64_t addr, const void* buf, size_t len) {
    const unsigned char* p = buf;
    while (len) {
        struct iovec local = {(void*)p, len};
        struct iovec remote = {(void*)(uintptr_t)addr, len};
        ssize_t n = process_vm_writev(g_child, &local, 1, &remote, 1, 0);
        if (n == (ssize_t)len)
            return 0;
        if (n > 0) {
            p += n;
            addr += n;
            len -= n;
            continue;
        }
        unsigned char tmp[8];
        uint64_t a = addr & ~7ULL;
        size_t off = (size_t)(addr - a);
        size_t take = 8 - off;
        if (take > len) {
            errno = 0;
            long word = ptrace(PTRACE_PEEKDATA, g_child, (void*)(uintptr_t)a, 0);
            if (errno)
                return -1;
            memcpy(tmp, &word, 8);
            take = len;
        } else {
            memset(tmp, 0, 8);
        }
        memcpy(tmp + off, p, take);
        long word;
        memcpy(&word, tmp, 8);
        if (ptrace(PTRACE_POKEDATA, g_child, (void*)(uintptr_t)a,
                   (void*)(uintptr_t)word) < 0)
            return -1;
        p += take;
        addr += take;
        len -= take;
    }
    return 0;
}

static void ptrace_read_regs(struct user_regs_struct* regs) {
    struct iovec iov = {regs, sizeof(*regs)};
    memset(regs, 0, sizeof(*regs));
    if (ptrace(PTRACE_GETREGSET, g_child, (void*)(uintptr_t)NT_PRSTATUS,
               &iov) < 0 ||
        iov.iov_len < sizeof(*regs)) {
        fprintf(stderr, "native-trace: PTRACE_GETREGSET NT_PRSTATUS: %s\n",
                strerror(errno));
        die(2);
    }
}

// The child's xsave image (NT_X86_XSTATE): FXSAVE legacy area at 0, the
// xsave header at 512 (XSTATE_BV at 512 -- a regset buffer has no
// fpx_sw_bytes magic), components at the CPUID(0xD,2).EBX offset. Same
// layout the signal-frame path parses.
static unsigned char g_xbuf[4096];
static unsigned char* ptrace_read_xstate(void) {
    struct iovec iov = {g_xbuf, sizeof(g_xbuf)};
    memset(g_xbuf, 0, sizeof(g_xbuf));
    if (ptrace(PTRACE_GETREGSET, g_child, (void*)(uintptr_t)NT_X86_XSTATE,
               &iov) < 0 ||
        iov.iov_len < 576) {
        fprintf(stderr,
                "native-trace: PTRACE_GETREGSET NT_X86_XSTATE: %s; this "
                "kernel cannot supply the child's vector state\n",
                strerror(errno));
        die(2);
    }
    return g_xbuf;
}

static void ptrace_entry_check(const struct user_regs_struct* regs) {
    // The ptrace analog of the self mode's pre-entry trap fixup: the
    // child just jumped to the guest entry, so everything must already be
    // execve-clean, and the below-rsp residue gogo_ptrace left must be
    // zeroed exactly like the self mode zeroes it.
    const struct {
        const char* name;
        unsigned long long v;
    } gprs[] = {
        {"rax", regs->rax}, {"rbx", regs->rbx}, {"rcx", regs->rcx},
        {"rdx", regs->rdx}, {"rsi", regs->rsi}, {"rdi", regs->rdi},
        {"rbp", regs->rbp}, {"r8", regs->r8},   {"r9", regs->r9},
        {"r10", regs->r10}, {"r11", regs->r11}, {"r12", regs->r12},
        {"r13", regs->r13}, {"r14", regs->r14}, {"r15", regs->r15},
    };
    for (unsigned i = 0; i < sizeof(gprs) / sizeof(gprs[0]); i++) {
        if (gprs[i].v) {
            fprintf(stderr,
                    "native-trace: child entry GPR %s is nonzero (%llx); "
                    "the ptrace child setup is broken\n",
                    gprs[i].name, gprs[i].v);
            die(2);
        }
    }
    // FP state from zero_fp_state(): FCW 0x37f (fninit), MXCSR 0x1f80
    // (ldmxcsr), all xmm (low ymm halves) zero, ymm uppers zero. The x87
    // data/pointer bytes below xmm_space are not checked: fninit empties
    // the stack but does not zero the stored data, and that state is
    // never traced (no corpus instruction reads FIP/FDP or the x87 stack).
    unsigned char* x = ptrace_read_xstate();
    uint16_t fcw = 0;
    memcpy(&fcw, x, 2);
    uint32_t mxcsr = 0;
    memcpy(&mxcsr, x + 24, 4);
    if (fcw != 0x37f || mxcsr != 0x1f80) {
        fprintf(stderr,
                "native-trace: child entry FP state is wrong (fcw=%#x "
                "mxcsr=%#x, want fcw=0x37f mxcsr=0x1f80); the ptrace child "
                "setup is broken\n",
                fcw, mxcsr);
        die(2);
    }
    for (unsigned i = 160; i < 320; i++) {
        if (x[i]) {
            fprintf(stderr,
                    "native-trace: child entry vector state is nonzero "
                    "(byte %u = %02x); the ptrace child setup is broken\n",
                    i, x[i]);
            die(2);
        }
    }
    uint64_t bv = 0;
    memcpy(&bv, x + 512, 8);
    if (bv & 4) {
        for (unsigned i = 0; i < 256; i++) {
            if (x[g_avx_off + i]) {
                fprintf(stderr,
                        "native-trace: child entry ymm uppers are nonzero "
                        "(byte %u = %02x); the ptrace child setup is "
                        "broken\n",
                        i, x[g_avx_off + i]);
                die(2);
            }
        }
    }
    // Zero [rsp-512, rsp): the same region the self mode's pre-entry trap
    // zeroes (gogo's pushq/popfq/ret residue below the initial guest rsp;
    // the corpus's `leaq -8(%rsp); scasw` scans part of it).
    static const char zeros[512] = {0};
    if (regs->rsp < 512 ||
        write_remote(regs->rsp - 512, zeros, sizeof(zeros)) < 0) {
        fprintf(stderr,
                "native-trace: cannot zero the child's below-rsp region: "
                "%s\n",
                strerror(errno));
        die(2);
    }
}

static uint64_t build_guest_stack(void);

static void ptrace_mode(void) {
    // The parent only needs the rip window + entry (read-only scan); the
    // child maps the guest into its own address space below.
    scan_guest(g_guest_path);

    pid_t pid = fork();
    if (pid < 0) {
        perror("native-trace: fork");
        exit(2);
    }
    if (pid == 0) {
        // Child: build the SAME guest image the self mode builds, then
        // hand control to the parent and jump into the guest. The trace
        // fd is the parent's; close it (the child must never write it).
        close(g_fd);
        g_fd = -1;
        // Deterministic mappings, best effort exactly like the self mode.
        personality(ADDR_NO_RANDOMIZE);
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) < 0) {
            perror("native-trace: PTRACE_TRACEME");
            _exit(2);
        }
        load_guest(g_guest_path);
        uint64_t rsp = build_guest_stack();
        // The child is forked, not execed, so it inherited this dumper's
        // vector state; reset it to the execve-init state as the very
        // last thing before the jump (the parent verifies it at the
        // entry stop -- the ptrace analog of the self mode's entry-frame
        // fixup + self-test).
        zero_fp_state();
        raise(SIGSTOP); // sync: the parent waits for exactly this stop
        gogo_ptrace(rsp);
        _exit(9); // unreachable
    }
    g_child = pid;

    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        perror("native-trace: waitpid (initial sync)");
        die(2);
    }
    if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGSTOP) {
        fprintf(stderr,
                "native-trace: child did not stop with SIGSTOP (status "
                "%#x); ptrace setup failed\n",
                (unsigned)st);
        die(2);
    }
    // Kill the child if this dumper dies (it runs freestanding guest
    // code; an orphan would be unkillable from the suite's timeout).
    if (ptrace(PTRACE_SETOPTIONS, pid, 0, (void*)(uintptr_t)PTRACE_O_EXITKILL) <
        0) {
        perror("native-trace: PTRACE_SETOPTIONS");
        die(2);
    }

    int started = 0;
    for (;;) {
        if (ptrace(PTRACE_SINGLESTEP, pid, 0, 0) < 0) {
            fprintf(stderr,
                    "native-trace: PTRACE_SINGLESTEP failed (%s) after %ld "
                    "steps\n",
                    strerror(errno), g_steps);
            die(2);
        }
        if (waitpid(pid, &st, 0) < 0) {
            perror("native-trace: waitpid (step)");
            die(2);
        }
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
            fprintf(stderr,
                    "native-trace: child died unexpectedly (status %#x) "
                    "after %ld steps\n",
                    (unsigned)st, g_steps);
            die(2);
        }
        if (!WIFSTOPPED(st)) {
            fprintf(stderr,
                    "native-trace: unexpected child state (status %#x)\n",
                    (unsigned)st);
            die(2);
        }
        int sig = WSTOPSIG(st);
        struct user_regs_struct regs;
        ptrace_read_regs(&regs);
        unsigned long long rip = regs.rip;
        if (sig == SIGSEGV || sig == SIGILL || sig == SIGFPE ||
            sig == SIGBUS) {
            // A genuine guest fault. Same report as the self mode's fault
            // handler (si_addr from the kernel's siginfo).
            siginfo_t si;
            memset(&si, 0, sizeof(si));
            if (ptrace(PTRACE_GETSIGINFO, pid, 0, &si) < 0) {
                fprintf(stderr,
                        "native-trace: PTRACE_GETSIGINFO failed: %s\n",
                        strerror(errno));
                si.si_addr = 0;
            }
            report_fault(sig, rip, (unsigned long long)(uintptr_t)si.si_addr);
        }
        if (sig != SIGTRAP) {
            fprintf(stderr,
                    "native-trace: unexpected child stop sig=%d rip=%#llx\n",
                    sig, rip);
            die(2);
        }
        if (!started) {
            // Still stepping this dumper's own code between the SIGSTOP
            // sync and the jump; the FIRST stop at rip == entry is the
            // pre-guest state (nothing of the guest has run yet).
            if (rip != g_entry)
                continue;
            ptrace_entry_check(&regs);
            started = 1;
            continue; // no record for the pre-entry state, like the self mode
        }
        if (rip < g_lo || rip >= g_hi)
            continue; // still stepping dumper code (should not happen)
        // REP string instructions single-step PER ITERATION, with rip
        // still pointing at the rep instruction; the trap at the
        // architectural boundary reports the NEXT instruction's rip. Same
        // coalescing rule as the self mode: skip traps whose rip equals
        // the last recorded rip while the instruction there is a
        // rep-string (iterations still count toward the step cap).
        if (g_prev_rip == rip) {
            unsigned char bytes[16];
            memset(bytes, 0, sizeof(bytes));
            size_t take = sizeof(bytes);
            uint64_t page_end = (rip & ~0xfffULL) + 0x1000;
            if (rip + take > page_end)
                take = (size_t)(page_end - rip);
            if (read_remote(rip, bytes, take) == 0 &&
                is_rep_string_bytes(bytes, sizeof(bytes))) {
                g_steps++;
                if (g_steps > g_cap)
                    die(0); // capped, like the kframework harness
                continue;
            }
        }
        g_steps++;
        if (g_steps > g_cap)
            die(0); // capped, like the kframework harness
        unsigned char* x = ptrace_read_xstate();
        unsigned char ybuf[16 * 64];
        uint64_t bv = 0;
        memcpy(&bv, x + 512, 8);
        ymm_extract(ybuf, x, (int)((bv >> 2) & 1));
        unsigned long long r[17] = {
            regs.rip, regs.rax, regs.rbx, regs.rcx, regs.rdx, regs.rsi,
            regs.rdi, regs.rbp, regs.rsp, regs.r8,  regs.r9,  regs.r10,
            regs.r11, regs.r12, regs.r13, regs.r14, regs.r15};
        // The self mode's records always carry the re-armed TF bit (the
        // handler sets it in the frame before every record); mirror that
        // bit so the two modes' traces are byte-identical (the suite's
        // comparator ignores TF either way).
        emit_state(r, (unsigned)(regs.eflags & 0xffffffffULL) | 0x100u, ybuf);
        g_prev_rip = rip;
        // End of the corpus program: the next instruction is the appended
        // epilogue's syscall (exit or exit_group). Stop now, having just
        // recorded the state after the last completed instruction, and
        // WITHOUT executing the syscall -- exactly like the self mode.
        unsigned short next = 0;
        if (read_remote(rip, &next, sizeof(next)) == 0 &&
            next == 0x050f && (regs.rax == 60 || regs.rax == 231))
            die(0);
    }
}

// Build the fresh deterministic guest stack at the fixed 0x700000000000
// (nothing else lives there in a PIE process; this dumper's own image is
// PIE and sits far above 4GB). Shared by both stepping modes: the self
// mode maps it in its own address space, the ptrace mode's child in the
// forked child's. Returns the rsp to enter the guest with.
static uint64_t build_guest_stack(void) {
    const uint64_t stk_base = 0x700000000000ULL, stk_size = 8ULL << 20;
    if (mmap((void*)stk_base, stk_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED) {
        perror("native-trace: mmap guest stack");
        exit(2);
    }
    uint64_t rsp = stk_base + stk_size;
    const char* argv0 = "x86sem";
    size_t nlen = strlen(argv0) + 1;
    rsp -= nlen;
    memcpy((void*)rsp, argv0, nlen);
    uint64_t name_addr = rsp;
    rsp &= ~15ULL;
    // Minimal initial stack image, laid out like the kernel's: entry
    // word consumed by gogo's ret, then argc, argv0, NULL argv, NULL
    // envp, AT_PAGESZ, AT_NULL. The corpus never reads past argv, but a
    // faithful image costs nothing.
    rsp -= 9 * 8;
    uint64_t* w = (uint64_t*)rsp;
    w[0] = g_entry;
    w[1] = 1;
    w[2] = name_addr;
    w[3] = 0;
    w[4] = 0;
    w[5] = 6; // AT_PAGESZ
    w[6] = 4096;
    w[7] = 0; // AT_NULL
    w[8] = 0;

    return rsp;
}

// Self mode: install the trap/fault handlers on an altstack (keeps signal
// frames off the guest stack entirely), plant the FP-extraction probe
// patterns, and jump into the guest with TF armed. The pre-entry trap
// then fixes the frame up (fixup_entry_frame) before the guest runs.
static void self_mode(uint64_t rsp) {
    stack_t ss;
    ss.ss_sp = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ss.ss_size = 1 << 20;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = trap;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigaction(SIGTRAP, &sa, NULL);
    sa.sa_sigaction = fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    // The guest must start with execve-like FP state. glibc above used
    // the vector unit, so zero it as the very last thing before gogo;
    // the entry-trap fixup then double-checks (and force-fixes) the
    // signal frame regardless.
    zero_fp_state();
    if (getenv("NT_NO_FIXUP")) {
        // Debug mode: the guest starts with whatever the dumper left in
        // the vector registers, so the probe patterns must NOT be planted
        // (the self-test at entry would trip on them) and are skipped.
        g_validate_fp = 0;
    } else if (getenv("NT_DIRTY_FP")) {
        // Deliberately dirty the vector state after the zeroing (debug
        // hook, mutually exclusive with the probe planting): the
        // entry-frame fixup must still start the guest clean. No
        // self-test in this mode (the junk would trip it).
        g_validate_fp = 0;
        static unsigned long long junk[4] = {0xdeadbeefcafebabeULL,
                                             0x1122334455667788ULL,
                                             0xfeedface0c0ffeeULL,
                                             0x0123456789abcdefULL};
        __asm__ volatile("vmovups %0, %%ymm0\n\t"
                         "vmovups %0, %%ymm15\n\t"
                         "vaddps %%ymm0, %%ymm0, %%ymm1\n\t"
                         :: "m"(junk) : "xmm0", "xmm1", "xmm15");
    } else {
        // Plant 16 distinct 256-bit probe patterns (register number
        // encoded in every qword) as the last vector writes before the
        // guest runs; the pre-entry trap verifies the signal frame
        // returned them bit-exactly (see validate_entry_fp). Ordered
        // after zero_fp_state by the volatile asm boundaries.
        for (int r = 0; r < 16; r++) {
            g_fp_probe[r][0] = 0xa5a5a5a5a5a5a500ULL + (unsigned)r;
            g_fp_probe[r][1] = 0x5a5a5a5a5a5a5a00ULL + (unsigned)r;
            g_fp_probe[r][2] = 0xc0dec0dec0de0000ULL + (unsigned)r;
            g_fp_probe[r][3] = 0xfeedfeedfeed0000ULL + (unsigned)r;
        }
        __asm__ volatile(
            "vmovups %0, %%ymm0\n\t"
            "vmovups %1, %%ymm1\n\t"
            "vmovups %2, %%ymm2\n\t"
            "vmovups %3, %%ymm3\n\t"
            "vmovups %4, %%ymm4\n\t"
            "vmovups %5, %%ymm5\n\t"
            "vmovups %6, %%ymm6\n\t"
            "vmovups %7, %%ymm7\n\t"
            "vmovups %8, %%ymm8\n\t"
            "vmovups %9, %%ymm9\n\t"
            "vmovups %10, %%ymm10\n\t"
            "vmovups %11, %%ymm11\n\t"
            "vmovups %12, %%ymm12\n\t"
            "vmovups %13, %%ymm13\n\t"
            "vmovups %14, %%ymm14\n\t"
            "vmovups %15, %%ymm15\n\t"
            :: "m"(g_fp_probe[0][0]), "m"(g_fp_probe[1][0]),
               "m"(g_fp_probe[2][0]), "m"(g_fp_probe[3][0]),
               "m"(g_fp_probe[4][0]), "m"(g_fp_probe[5][0]),
               "m"(g_fp_probe[6][0]), "m"(g_fp_probe[7][0]),
               "m"(g_fp_probe[8][0]), "m"(g_fp_probe[9][0]),
               "m"(g_fp_probe[10][0]), "m"(g_fp_probe[11][0]),
               "m"(g_fp_probe[12][0]), "m"(g_fp_probe[13][0]),
               "m"(g_fp_probe[14][0]), "m"(g_fp_probe[15][0])
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
              "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
              "xmm13", "xmm14", "xmm15");
    }
    gogo(rsp);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr,
                "usage: native-trace <guest> <trace-out> [cap]\n"
                "  ZEG_X86SEM_NATIVE=self (default) | ptrace | gdb\n"
                "  (gdb is the runner's gdb-state-trace.gdb oracle, not "
                "this binary)\n");
        return 2;
    }
    g_guest_path = argv[1];
    const char* mode = getenv("ZEG_X86SEM_NATIVE");
    if (!mode || !strcmp(mode, "self")) {
        g_mode = MODE_SELF;
    } else if (!strcmp(mode, "ptrace")) {
        g_mode = MODE_PTRACE;
    } else if (!strcmp(mode, "gdb")) {
        fprintf(stderr,
                "native-trace: ZEG_X86SEM_NATIVE=gdb selects the runner's "
                "gdb-state-trace.gdb oracle; native-trace itself only "
                "steps in the self and ptrace modes\n");
        return 2;
    } else {
        fprintf(stderr,
                "native-trace: unknown ZEG_X86SEM_NATIVE '%s' (self, "
                "ptrace, or gdb)\n",
                mode);
        return 2;
    }
    // Deterministic mappings: trace content must not depend on ASLR.
    personality(ADDR_NO_RANDOMIZE);
    init_xsave_offsets();
    g_fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (g_fd < 0) {
        perror("native-trace: open trace");
        return 2;
    }
    if (argc > 3)
        g_cap = atol(argv[3]);

    if (g_mode == MODE_PTRACE) {
        ptrace_mode();
        return 0; // unreachable
    }

    load_guest(g_guest_path);
    uint64_t rsp = build_guest_stack();
    self_mode(rsp);
    return 0; // unreachable
}
