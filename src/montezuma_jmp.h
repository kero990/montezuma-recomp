/* Guest setjmp/longjmp continuations.
 *
 * The game carries its own statically linked CRT. Two of its routines are the
 * pair `0x005920BC` / `0x00592040`:
 *
 *   0x005920BC(buf, ...)    saves ebp, ebx, edi, esi, esp and the return
 *                           address into buf -- an MSVC _JUMP_BUFFER, whose
 *                           +0x10 is Rsp and +0x14 is Rip -- plus fs:[0]
 *                           ("VC20" marker at +0x20). That is _setjmp3.
 *   0x00592040(buf, val)    restores those registers, sets esp = buf->Rsp + 4
 *                           and jumps to buf->Rip. That is longjmp.
 *
 * buf->Rip is the instruction right after the `call _setjmp3`, so it is *inside*
 * a lifted function body and has no dispatch entry. RECOMP_ITAIL then misses:
 * it prints one line and returns, leaving the emulated esp pointing into the
 * frame the longjmp was abandoning -- every later push/pop is off and the next
 * dereference is wild. That is exactly how the stream subsystem died
 * (sub_00568AA2 -> sub_00568A43 -> longjmp).
 *
 * A lifted function that calls the guest's setjmp therefore gets a host landing
 * pad: it registers a recomp_jmpframe_t naming its continuation addresses, and
 * the missed tail jump longjmps back into the function, which then `goto`s the
 * continuation label. The guest registers are already correct at that point --
 * longjmp itself restored them into g_eax..g_ebp before the jump -- so the pad
 * only has to clear the flag model.
 *
 * Only three functions in this guest install a jump buffer (setjmp call sites
 * 0x00568AE1, 0x005694F8, 0x00575E19), so the pads are patched in by
 * a lift-side patch script (not part of this repository) rather than by
 * teaching the lifter about _setjmp3.
 */
#ifndef MONTEZUMA_JMP_H
#define MONTEZUMA_JMP_H

#include <setjmp.h>
#include <stdint.h>

typedef struct recomp_jmpframe {
    struct recomp_jmpframe* prev;
    jmp_buf jb;
    uint32_t entry_esp;         /* guest esp at entry, for stale-frame checks */
    uint32_t func;              /* the lifted function that owns the frame */
    uint32_t resume;            /* set by recomp_jmp_resume, the target VA */
    const uint32_t* resume_at;  /* 0-terminated continuation VAs in this body */
} recomp_jmpframe_t;

void recomp_jmp_push(recomp_jmpframe_t* f);
void recomp_jmp_pop(recomp_jmpframe_t* f);      /* safe on an unregistered frame */
/* Returns 0 if no landing pad owns the address, so it can be assigned straight
 * to recomp_eh_jump_hook (recomp_types.h asks that hook about every indirect
 * call/tail jump it cannot resolve, right after flushing the guest registers). */
int  recomp_jmp_resume(uint32_t va);

/* Declares the frame at function scope (so the cleanup runs on `return`, not
 * when control leaves an inner block) and arms the landing pad. The caller
 * follows it with its own `switch (_jf.resume)` over its continuation labels:
 *
 *     static const uint32_t _sites[] = { 0x00568AE6u, 0 };
 *     RECOMP_JMP_FRAME(_sites);
 *     if (setjmp(_jf.jb)) {
 *         _flag_k = FK_NONE;
 *         switch (_jf.resume) { case 0x00568AE6u: goto L_00568AE6; }
 *     }
 *     recomp_jmp_push(&_jf);
 */
#define RECOMP_JMP_FRAME(list_)                                        \
    recomp_jmpframe_t _jf __attribute__((cleanup(recomp_jmp_pop)));    \
    _jf.entry_esp = esp;                                               \
    _jf.func = g_cur_func;                                             \
    _jf.resume = 0;                                                    \
    _jf.resume_at = (list_)

#endif /* MONTEZUMA_JMP_H */
