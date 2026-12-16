/*
 * crash_trace.c - poor-man's backtrace for the lifted guest.
 *
 * No gdb available in this environment. On SIGSEGV/SIGBUS/SIGILL we dump:
 *   - the faulting host address
 *   - g_cur_func   : the lifted guest function executing at the fault
 *   - the last imports attempted (host_lite.c tracks them)
 *   - the ICALL ring: last indirect-call targets + their callers
 * That combination pins a crash to a guest VA and the call that led there.
 *
 * Install with crash_trace_install() from main().
 */
#if defined(__APPLE__)
/* Darwin's <ucontext.h> only declares the (deprecated) routines when
 * _XOPEN_SOURCE is defined. */
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#endif
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>     /* _exit(): <signal.h> only pulls this in via
                         * <bits/sigstksz.h> on glibc >= 2.40 */
#include <string.h>
#include <ucontext.h>
#if !defined(__ANDROID__) && !defined(MZ_IOS)
#include <execinfo.h>   /* backtrace(); bionic has no execinfo, iOS SDK neither */
#endif
#include "win32hle.h"   /* hle_ptr() */

/* from host_lite.c / recomp_types.h */
extern uint32_t g_cur_func;
/* guest x86 registers (global-register model) */
extern uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esp, g_esi, g_edi, g_ebp;
extern uint32_t g_icall_trace[128];
extern uint32_t g_icall_from[128];
extern uint32_t g_icall_trace_idx;
extern uint32_t g_icall_count;
/* g_last_import_va is file-static in host_lite.c (not exported); skip it. */
const char *hle_name(uint32_t va);   /* resolve a guest VA to a name */

/* Kept for the one-off investigation it was written for; the ring dump below
 * is what runs on a crash. */
static void __attribute__((unused)) hexdump_ring(const char *label, uint32_t *buf, uint32_t idx) {
    fprintf(stderr, "\n[%s] last 16 (newest first; idx=%u):\n", label, idx);
    for (int k = 0; k < 16; k++) {
        uint32_t slot = (idx - 1 - k) & 127u;
        fprintf(stderr, "  -%2d  idx=%3u  0x%08X\n", k + 1, slot, buf[slot]);
    }
}

static void handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = (ucontext_t *)uc;
    /* Disarm ourselves first: without this, a fault inside the handler's own
     * fprintf/hle_ptr (e.g. dereferencing guest VA 0) re-enters via SA_NODEFER
     * and floods stderr, truncating the ICALL ring we came to report. */
    signal(sig, SIG_DFL);
    /* async-signal-safe-ish: fprintf is not strictly safe, but this is a
     * crash path and we accept it for diagnostics. */
    fprintf(stderr, "\n========== CRASH TRACE (signal %d, si_addr=%p) ==========\n",
            sig, si ? si->si_addr : (void *)0);
    if (u) {
        /* The host PC says *which C function* faulted. If it is a shim rather
         * than lifted code, g_cur_func (last lifted entry) is misleading and
         * this is the only honest answer. The register names differ per ABI:
         * x86-64 keeps everything in gregs[] behind REG_* constants, arm64
         * keeps the GPRs in regs[31] with sp/pc beside them (fp is x29). */
#if defined(__x86_64__)
        fprintf(stderr, "[HOST PC] rip=%p rsp=%p rbp=%p\n",
                (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RIP],
                (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RSP],
                (void *)(uintptr_t)u->uc_mcontext.gregs[REG_RBP]);
#elif defined(__aarch64__) && defined(__APPLE__)
        /* Darwin: uc_mcontext is a pointer to __darwin_mcontext64 and the
         * arm64 thread state uses __pc/__sp/__lr/__x[] (unlike Linux). */
        fprintf(stderr, "[HOST PC] pc=%p sp=%p fp=%p lr=%p\n",
                (void *)(uintptr_t)u->uc_mcontext->__ss.__pc,
                (void *)(uintptr_t)u->uc_mcontext->__ss.__sp,
                (void *)(uintptr_t)u->uc_mcontext->__ss.__x[29],
                (void *)(uintptr_t)u->uc_mcontext->__ss.__lr);
#elif defined(__aarch64__)
        fprintf(stderr, "[HOST PC] pc=%p sp=%p fp=%p lr=%p\n",
                (void *)(uintptr_t)u->uc_mcontext.pc,
                (void *)(uintptr_t)u->uc_mcontext.sp,
                (void *)(uintptr_t)u->uc_mcontext.regs[29],
                (void *)(uintptr_t)u->uc_mcontext.regs[30]);
#else
        fprintf(stderr, "[HOST PC] (no register dump for this architecture)\n");
#endif
        fprintf(stderr, "[HOST BT] (innermost first):\n");
#if defined(__ANDROID__) || defined(MZ_IOS)
        fprintf(stderr, "  (no host backtrace on this platform: HOST PC above is the fault site)\n");
#else
        void *bt[24];
        int n = backtrace(bt, 24);
        backtrace_symbols_fd(bt, n > 12 ? 12 : n, 2);
#endif
    }
    fprintf(stderr, "g_cur_func = 0x%08X  (%s)\n", g_cur_func,
            hle_name(g_cur_func) ? hle_name(g_cur_func) : "?");
    fprintf(stderr, "icall_count = %u, icall_trace_idx = %u\n",
            g_icall_count, g_icall_trace_idx);
    fprintf(stderr, "\n[GUEST REGS] eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "[GUEST REGS] esp=%08X esi=%08X edi=%08X ebp=%08X\n",
            g_esp, g_esi, g_edi, g_ebp);
    fprintf(stderr, "[GUEST REGS] ebx=%08X (this-candidate)\n", g_ebx);
    /* stack top = return address of the currently-executing lifted function.
     * g_esp is a guest VA; hle_ptr() maps it into the host address space. */
    if (g_esp >= 0x10000) {
        uint32_t *st = (uint32_t *)hle_ptr(g_esp);
        fprintf(stderr, "[STACK] [esp]=%08X [esp+4]=%08X [esp+8]=%08X [esp+C]=%08X\n",
                st[0], st[1], st[2], st[3]);
        fprintf(stderr, "[STACK] [esp+10]=%08X [esp+14]=%08X [esp+18]=%08X [esp+1C]=%08X\n",
                st[4], st[5], st[6], st[7]);
    }
    /* deref chain used at crash site: eax = [ [ebx] ] + 0x28 ; write [eax+0x38] */
    /* Bound the deref: 0xFFFFFFFF is "a guest ptr" by the >=0x10000 test but
     * reading 4 bytes there runs off the end of the mapping and faults inside
     * this handler, which (having already restored SIG_DFL) kills the report. */
    if (g_ebx >= 0x10000u && g_ebx <= 0xFFFFFFFCu && MEM32(g_ebx) >= 0x10000u
        && MEM32(g_ebx) <= 0xFFFFFFFCu) {
        fprintf(stderr, "[DEREF] ebx=%08X -> [ebx]=%08X -> [[ebx]]=%08X\n",
                g_ebx, MEM32(g_ebx), MEM32(MEM32(g_ebx)));
    } else {
        fprintf(stderr, "[DEREF] ebx=%08X (not a readable guest ptr)\n", g_ebx);
    }
    fprintf(stderr, "[DEREF] si_addr low32=%08X\n",
            si ? (uint32_t)(uintptr_t)si->si_addr : 0);
    /* Was the fault a *guest* address? Guest memory is one host mapping at
     * g_mem_base, so guest_va = si_addr - base. Outside [0,4G) means the
     * pointer was never a guest VA (host pointer, or overflowed arithmetic). */
    if (si && si->si_addr) {
        uintptr_t off = (uintptr_t)si->si_addr - (uintptr_t)g_mem_base;
        fprintf(stderr, "[MEM] base=%p guest_va=%08X  %s\n",
                (void *)g_mem_base, (uint32_t)off,
                off < 0x100000000ULL ? "IS a guest VA" : "NOT a guest VA");
    }

    /* Heap window around the object in esi: a NULL argument usually comes from
     * a field of the object being constructed, so the neighbours are evidence. */
    if (g_esi >= 0x10000u && g_esi < 0x10000000u) {
        uint32_t lo = (g_esi - 0x60u) & ~0xFu, hi = (g_esi + 0x80u) & ~0xFu;
        fprintf(stderr, "[HEAP] guest window %08X..%08X\n", lo, hi);
        for (uint32_t a = lo; a < hi; a += 16) {
            uint32_t *p = (uint32_t *)hle_ptr(a);
            fprintf(stderr, "  %08X: %08X %08X %08X %08X\n",
                    a, p[0], p[1], p[2], p[3]);
        }
    }

    /* interleave target + caller so the chain is readable */
    uint32_t idx = g_icall_trace_idx;
    fprintf(stderr, "\n[ICALL] last 16 indirect calls (target <- caller):\n");
    for (int k = 0; k < 16; k++) {
        uint32_t slot = (idx - 1 - k) & 127u;
        uint32_t tgt = g_icall_trace[slot], caller = g_icall_from[slot];
        const char *tn = hle_name(tgt);
        const char *cn = hle_name(caller);
        fprintf(stderr, "  -%2d  0x%08X (%s) <- 0x%08X (%s)\n", k + 1,
                tgt, tn ? tn : "?", caller, cn ? cn : "?");
    }
    fprintf(stderr, "========== END CRASH TRACE ==========\n");
    fflush(stderr);
    _exit(128 + sig);
}

void crash_trace_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;   /* no SA_NODEFER: handler disarms itself instead */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}
