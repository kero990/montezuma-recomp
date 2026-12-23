/* Runtime half of the guest setjmp/longjmp support; see montezuma_jmp.h for
 * why a lifted body needs a landing pad and what _setjmp3/_longjmp look like
 * in this guest. */
#include "montezuma_jmp.h"
#include "recomp_types.h"   /* g_esp, g_cur_func, recomp_eh_jump_hook */

#include <stdio.h>
#include <stdlib.h>

/* The guest runs with one thread of lifted code at a time (win32hle's machine
 * lock), so the frame chain can be a plain global stack. */
static recomp_jmpframe_t* g_jmp_top;

void recomp_jmp_push(recomp_jmpframe_t* f) {
    f->prev = g_jmp_top;
    g_jmp_top = f;
}

/* Called from the cleanup attribute, so it also runs when the function returns
 * without ever arming (the push happens after setjmp). Unlink defensively: a
 * longjmp over this frame has already dropped it from the chain. */
void recomp_jmp_pop(recomp_jmpframe_t* f) {
    if (g_jmp_top == f) { g_jmp_top = f->prev; return; }
    for (recomp_jmpframe_t* p = g_jmp_top; p; p = p->prev) {
        if (p->prev == f) { p->prev = f->prev; return; }
    }
}

int recomp_jmp_resume(uint32_t va) {
    static int trace = -1;
    if (trace < 0) trace = getenv("MONTEZUMA_JMPTRACE") != NULL;
    for (recomp_jmpframe_t* f = g_jmp_top; f; f = f->prev) {
        if (!f->resume_at) continue;
        for (const uint32_t* p = f->resume_at; *p; ++p) {
            if (*p != va) continue;
            /* An unconditional stderr line per longjmp added ~90 writes to
             * startup (and 11 on scene changes); on a slow console/SD that is
             * measurable. Opt in with MONTEZUMA_JMPTRACE=1 when tracing EH. */
            if (trace)
                fprintf(stderr, "[jmp] resume 0x%08X inside sub_%08X "
                        "(guest esp 0x%08X -> entry 0x%08X)\n",
                        va, f->func, (unsigned)g_esp, f->entry_esp);
            f->resume = va;
            g_jmp_top = f;          /* everything above it is abandoned */
            g_cur_func = f->func;   /* longjmp came from the CRT stub */
            longjmp(f->jb, 1);
        }
    }
    return 0;
}

