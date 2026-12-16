/*
 * eh32: guest C++ exceptions for lifted x86-32 code (MSVC's frame-based EH).
 *
 * Ported from pcrecomp-main/runtime/native32/eh32.c (the same recompiler).
 * A static-CRT guest throws by calling RaiseException(0xE06D7363) from its own
 * _CxxThrowException. The host knows nothing about the guest's fs:[0] frame
 * chain, so a throw the guest would catch one frame up kills the process.
 *
 * The guest describes its own frames: fs:[0] heads a chain of {next, handler}
 * records the lifted prologues build in guest memory. A C++ frame's handler is
 * a stub `mov eax, FuncInfo; jmp __CxxFrameHandler`; FuncInfo holds the unwind
 * map and try blocks. The frame's state is at record+8, its ebp at record+12.
 * We dispatch entirely from guest data, as __CxxFrameHandler would:
 *   1. walk the chain for a try block covering the frame state with a catch
 *      matching the ThrowInfo (by decorated type name);
 *   2. run unwind funclets from the throw down to the catching frame's try;
 *   3. store the exception object, run the catch funclet as guest code, which
 *      returns the resume address;
 *   4. longjmp into the lifted body that owns the frame (its landing pad,
 *      installed by RECOMP_EH_FRAME) at the resume label.
 *
 * A landing pad must be patched into each catching lifted function by the
 * lift-side patch scripts (not part of this repository), mirroring the
 * setjmp pads.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "recomp_types.h"
#include "win32hle.h"       /* hle_ptr */

#define EH_MAGIC_VC6   0x19930520u
#define EH_MAGIC_VC7   0x19930521u
#define EH_MAGIC_VC8   0x19930522u

/* Sentinel resume value: the patched landing pad's switch uses this to branch
 * to a clean continuation epilogue when the catch funclet was inlined/dropped
 * by the lifter (see the EH dispatch below). */
#define EH_UNWIND_RESUME 0x0E1F0000u

/* Guest runs one lifted thread at a time (win32hle machine lock), so a plain
 * global stack is enough; kept per the model used by montezuma_jmp.c. */
static recomp_ehframe_t* t_frames;             /* newest first */
static uint32_t t_cur_obj, t_cur_info;         /* active exception for `throw;` */

void recomp_eh_push(recomp_ehframe_t* f) { f->prev = t_frames; t_frames = f; }

void recomp_eh_pop(recomp_ehframe_t* f) {
    /* A longjmp past this frame already dropped it. */
    for (recomp_ehframe_t* p = t_frames; p; p = p->prev)
        if (p == f) { t_frames = f->prev; return; }
}

recomp_ehframe_t* recomp_eh_owner(uint32_t esp) {
    for (recomp_ehframe_t* f = t_frames; f; f = f->prev)
        if (f->entry_esp > esp) return f;
    return NULL;
}

void recomp_eh_resume(recomp_ehframe_t* f, uint32_t resume) {
    t_frames = f;                 /* everything above is abandoned */
    f->resume = resume;
    g_cur_func = f->func;
    longjmp(f->jb, 1);
}

/* The frame whose handlers use guest ebp `ebp`: its body is live on the host
 * stack. off = entry_esp - frame_ebp. */
static recomp_ehframe_t* eh_frame_at(uint32_t ebp) {
    for (recomp_ehframe_t* f = t_frames; f; f = f->prev)
        if (f->entry_esp == ebp + f->off) return f;
    return NULL;
}

/* The frame whose body continues at `va` with guest ebp `ebp`, or NULL. */
recomp_ehframe_t* recomp_eh_find(uint32_t va, uint32_t ebp) {
    for (recomp_ehframe_t* f = t_frames; f; f = f->prev) {
        if (!f->resume_at || f->entry_esp != ebp + f->off) continue;
        for (const uint32_t* r = f->resume_at; *r; r++)
            if (*r == va) return f;
    }
    return NULL;
}

static int eh_trace = -1;

/* recomp_eh_jump_hook: a guest handler continuing at `va` with the frame's
 * ebp (only an address the frame lists, so a genuinely unresolved target is
 * still reported as one). longjmp back into the body; never returns if found. */
int recomp_eh_jump(uint32_t va) {
    if (eh_trace < 0) eh_trace = getenv("NATIVE32_TRACE_EH") != NULL;
    if (eh_trace)
        fprintf(stderr, "[eh32] miss at 0x%08X ebp=0x%08X: handler continuation?\n", va, g_ebp);
    recomp_ehframe_t* f = recomp_eh_find(va, g_ebp);
    if (!f) return 0;
    if (eh_trace)
        fprintf(stderr, "[eh32] continue at 0x%08X in sub_%08X (ebp 0x%08X)\n", va, f->func, g_ebp);
    recomp_eh_resume(f, va);
    return 0;
}

/* The FuncInfo a C++ frame's handler stub names, or 0 if it is not one. The
 * stub is `mov eax, FuncInfo; jmp __CxxFrameHandler`, after a /GS cookie check
 * in VC8+. Scan the first 40 guest bytes for B8 imm32 followed by E9 or FF25. */
static uint32_t funcinfo(uint32_t handler) {
    if (handler < 0x10000u) return 0;
    for (int k = 0; k < 40; k++) {
        if (MEM8(handler + k) != 0xB8) continue;
        uint8_t op = MEM8(handler + k + 5);
        if (op != 0xE9 && !(op == 0xFF && MEM8(handler + k + 6) == 0x25)) continue;
        uint32_t fi = MEM32(handler + k + 1);
        if (fi < 0x10000u) continue;
        uint32_t magic = MEM32(fi);
        if (magic == EH_MAGIC_VC6 || magic == EH_MAGIC_VC7 || magic == EH_MAGIC_VC8) return fi;
    }
    return 0;
}

/* Run guest code at va as MSVC's _CallSettingFrame does: ebp = the frame's,
 * on the current guest stack. Returns eax; every other register is kept. */
static uint32_t call_funclet(uint32_t va, uint32_t frame_ebp) {
    recomp_func_t fn = recomp_lookup(va);
    if (!fn) {
        fprintf(stderr, "[eh32] funclet 0x%08X is not lifted\n", va);
        return 0;
    }
    uint32_t esp = g_esp, ebp = g_ebp, ebx = g_ebx, esi = g_esi, edi = g_edi, cur = g_cur_func;
    g_ebp = frame_ebp;
    g_esp -= 4;
    MEM32(g_esp) = 0;                   /* return address: the funclet's ret pops it */
    fn();
    uint32_t eax = g_eax;
    g_esp = esp, g_ebp = ebp, g_ebx = ebx, g_esi = esi, g_edi = edi, g_cur_func = cur;
    return eax;
}

/* Destroy a C++ frame's locals from its current state down to `to`. */
static void unwind_to(uint32_t rec, uint32_t fi, int to) {
    int s = (int)MEM32(rec + 8);
    uint32_t map = MEM32(fi + 8);
    int max = (int)MEM32(fi + 4);
    while (s != to && s >= 0 && s < max) {
        int next = (int)MEM32(map + 8 * s);
        uint32_t action = MEM32(map + 8 * s + 4);
        MEM32(rec + 8) = (uint32_t)next;
        if (action) call_funclet(action, rec + 12);
        s = next;
    }
}

/* The ThrowInfo's CatchableType that a catch of `type` takes, or 0. */
static uint32_t catchable(uint32_t info, uint32_t type) {
    uint32_t arr = MEM32(info + 12);
    if (!arr) return 0;
    int n = (int)MEM32(arr);
    for (int i = 0; i < n; i++) {
        uint32_t ct = MEM32(arr + 4 + 4 * i);
        uint32_t td = MEM32(ct + 4);
        if (td == type || (td >= 0x10000u && type >= 0x10000u &&
            !strcmp((const char*)hle_ptr(td + 8), (const char*)hle_ptr(type + 8))))
            return ct;
    }
    return 0;
}

/* Store the thrown object into the catch's variable. */
static void bind_catch_object(uint32_t handler, uint32_t ct, uint32_t obj, uint32_t frame_ebp) {
    uint32_t adj = MEM32(handler), disp = MEM32(handler + 8);
    if (!MEM32(handler + 4) || !disp || !ct) return;       /* catch(...) or no variable */
    uint32_t dst = frame_ebp + disp;
    uint32_t src = obj + MEM32(ct + 8);                     /* this-displacement (mdisp) */
    uint32_t size = MEM32(ct + 20), copy = MEM32(ct + 24);
    if (adj & 8) MEM32(dst) = src;                          /* by reference */
    else if (MEM32(ct) & 1 || !copy) memcpy(hle_ptr(dst), hle_ptr(src), size);
    else {                                                  /* copy constructor, thiscall */
        uint32_t ecx = g_ecx;
        g_ecx = dst;
        g_esp -= 4;
        MEM32(g_esp) = src;
        call_funclet(copy, g_ebp);   /* ret 4 pops the argument */
        g_ecx = ecx;
    }
}

static const char* throw_type(uint32_t info) {
    uint32_t arr = info ? MEM32(info + 12) : 0;
    if (arr && MEM32(arr)) {
        uint32_t td = MEM32(MEM32(arr + 4) + 4);
        if (td >= 0x10000u) return (const char*)hle_ptr(td + 8);
    }
    return "?";
}

static int dispatch(uint32_t obj, uint32_t info) {
    uint32_t top = MEM32(g_fs_base);
    for (uint32_t rec = top; rec && rec != 0xFFFFFFFFu; rec = MEM32(rec)) {
        uint32_t fi = funcinfo(MEM32(rec + 4));
        if (!fi) continue;
        int state = (int)MEM32(rec + 8);
        uint32_t tries = MEM32(fi + 16);
        int ntry = (int)MEM32(fi + 12);
        for (int t = 0; t < ntry; t++) {
            uint32_t tb = tries + 20 * t;
            int lo = (int)MEM32(tb), hi = (int)MEM32(tb + 4), ncatch = (int)MEM32(tb + 12);
            if (state < lo || state > hi) continue;
            for (int c = 0; c < ncatch; c++) {
                uint32_t h = MEM32(tb + 16) + 16 * c;
                uint32_t type = MEM32(h + 4);
                uint32_t ct = type ? catchable(info, type) : 0;
                if (type && !ct) continue;
                if (eh_trace)
                    fprintf(stderr, "[eh32] %s caught by frame 0x%08X (catch funclet 0x%08X)\n",
                            throw_type(info), rec + 12, MEM32(h + 12));
                /* Caught: unwind everything above, then this frame to the try. */
                for (uint32_t r = top; r != rec; r = MEM32(r)) {
                    uint32_t f = funcinfo(MEM32(r + 4));
                    if (f) unwind_to(r, f, -1);
                }
                unwind_to(rec, fi, lo);
                MEM32(g_fs_base) = rec;
                MEM32(rec + 8) = (uint32_t)(hi + 1);
                uint32_t ebp = rec + 12;
                bind_catch_object(h, ct, obj, ebp);
                uint32_t prev_obj = t_cur_obj, prev_info = t_cur_info;
                t_cur_obj = obj, t_cur_info = info;

                /* Some lifters inline the catch funclet into the owning body
                 * and drop its dispatch entry (recomp_lookup == NULL). Worse,
                 * the funclet's continuation epilogue is not lifted either, so
                 * call_funclet cannot restore fs:[0]/ebp/esp. In that case the
                 * patched landing pad owns a clean unwind epilogue; resume
                 * there with the frame's registers, exactly as the funclet's
                 * `ret <continuation>` would have left them. */
                uint32_t funclet = MEM32(h + 12);
                recomp_ehframe_t* f = eh_frame_at(ebp);
                if (f && !recomp_lookup(funclet)) {
                    /* catch(int)/scalar: the MSVC continuation begins with
                     * `xor eax,eax`, so the function returns 0 to its caller. */
                    g_ebp = ebp;
                    g_esp = MEM32(ebp - 0x10);
                    g_eax = 0;
                    if (eh_trace)
                        fprintf(stderr, "[eh32] inlined funclet 0x%08X -> unwind epilogue in sub_%08X\n",
                                funclet, f->func);
                    recomp_eh_resume(f, EH_UNWIND_RESUME);
                    return 1;               /* not reached */
                }

                uint32_t resume = call_funclet(funclet, ebp);
                t_cur_obj = prev_obj, t_cur_info = prev_info;
                if (f) {
                    g_ebp = ebp;
                    g_esp = MEM32(ebp - 0x10);
                    g_eax = resume;
                    recomp_eh_resume(f, resume);
                }
                fprintf(stderr, "[eh32] frame 0x%08X caught, no lifted body owns it (resume 0x%08X)\n",
                        ebp, resume);
                return 1;   /* caught, but could not resume */
            }
        }
    }
    return 0;   /* no guest frame caught it */
}

/* RaiseException(0xE06D7363, ...): a throw from a statically linked CRT's
 * _CxxThrowException. ExceptionInformation = {magic, object, ThrowInfo}.
 * Returns 1 if a guest frame caught it (and resumed, so do not hle_exit). */
int native32_cxx_raise(uint32_t n, uint32_t args) {
    if (eh_trace < 0) eh_trace = getenv("NATIVE32_TRACE_EH") != NULL;
    if (n < 3 || !args) return 0;
    uint32_t magic = MEM32(args), obj = MEM32(args + 4), info = MEM32(args + 8);
    if (magic != EH_MAGIC_VC6 && magic != EH_MAGIC_VC7 && magic != EH_MAGIC_VC8) return 0;
    if (eh_trace)
        fprintf(stderr, "[eh32] raise %s 0x%08X (first word 0x%08X) from sub_%08X\n",
                info ? throw_type(info) : "(rethrow)", obj, obj >= 0x10000u ? MEM32(obj) : 0, g_cur_func);
    if (!info) obj = t_cur_obj, info = t_cur_info;          /* `throw;` */
    int caught = info ? dispatch(obj, info) : 0;
    if (eh_trace && !caught) fprintf(stderr, "[eh32] %s: no guest frame catches it\n", throw_type(info));
    /* A static-CRT game relies on the throw's caller continuing in a state the
     * guest would have unwound to. This lifter inlines its catch funclets as
     * fall-through code right after the throw call, so returning here lets that
     * code run instead of terminating the process. Controlled by an env knob
     * so it can be A/B'd against strict dispatch. */
    if (!caught) {
        static int lenient = -1;
        if (lenient < 0) lenient = getenv("MONTEZUMA_EH_LENIENT") != NULL;
        if (lenient) return 1;
    }
    return caught;
}

void eh32_init(void) {
    eh_trace = getenv("NATIVE32_TRACE_EH") != NULL ? 1 : 0;
    /* The jump hook is installed by main.c as a combined hook: EH first, then
     * the setjmp/longjmp landing pads. Do not overwrite it here. */
}
