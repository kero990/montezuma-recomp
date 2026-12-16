/* montezuma_patch.c -- guest functions the automated lifter never discovered.
 *
 * The lifter finds code by walking direct call/jmp targets, the prologue
 * patterns, and the runs of code pointers in the image's data sections. A
 * function reached only through the MSVC CRT's _initterm idiom -- its address
 * stored in a .CRT$XCU array, called through a function pointer -- falls
 * through all of those scans: the array sits in a region no scan walks.
 *
 * 0x00595D69 is exactly that case. The lifter did find its two neighbours
 * (0x00595D23, the filter itself, and 0x00595D7A, the deregister thunk), which
 * is why the array looked complete in the dispatch table, but the one entry
 * that registers the filter was missing. At run time _initterm then reported
 *
 *     ICALL: unresolved VA 0x00595D69 from 0x005924B7
 *
 * and skipped it, so SetUnhandledExceptionFilter was never called.
 *
 * The body below is the original instruction sequence, one lifted statement
 * per instruction, in the same shape the lifter emits.
 */
#define RECOMP_GENERATED_CODE 1
#include "recomp_types.h"
#include "recomp_funcs.h"

/* 0x00595D69  _CxxSetUnhandledExceptionFilter()
 *
 *     595d69: 68 23 5d 59 00      push 0x595D23      ; _CxxUnhandledExceptionFilter
 *     595d6e: ff 15 68 61 5b 00   call [0x5B6168]    ; SetUnhandledExceptionFilter
 *     595d74: a3 90 1e 5e 00      mov  [0x5E1E90], eax
 *     595d79: c3                  ret
 *
 * [0x5E1E90] holds the filter the CRT replaced; the guest's own 0x00595D46
 * tests it before chaining to the previous handler, and 0x00595D7A (the
 * deregister thunk, already lifted) passes it back on exit.
 */
void sub_00595D69(void) {
    uint32_t _cf = 0, _flag_a = 0, _flag_b = 0, _flag_k = FK_NONE;
    RECOMP_ENTER(0x00595D69u);

    PUSH32(esp, 0x00595D23u);          /* 0x00595D69: push 0x595D23 */
    RECOMP_ICALL(MEM32(0x005B6168));   /* 0x00595D6E: call [0x5b6168] */
    RECOMP_FLAGS_IN();
    MEM32(0x005E1E90u) = eax;          /* 0x00595D74: mov [0x5e1e90], eax */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x00595D79: ret */
}

/* 0x004A5A3A  catch funclet of sub_004A4A80 (Quest.sav loader)
 *
 * The guest's FuncInfo (0x005C62C0) names 0x004A5A3A as the only catch
 * handler for the function's try block -- `catch (int code)`. The automatic
 * lifter walked the function body and emitted these blocks inside
 * sub_004A4A80 (as L_004A5A3A..L_004A5B43), but it never registered
 * 0x004A5A3A as a function entry, so eh32.c could not call it: a thrown
 * exception (e.g. the missing Players\Player\Quest.sav when starting a new
 * game) fell into the "inlined funclet" fallback and the resumed body ran
 * with a torn frame. The ret below returns the continuation address MSVC's
 * __CxxFrameHandler unwinds to (0x004A5A56 / 0x9A / 0xADE / 0xB22), each of
 * which the lifter did lift as its own function (they perform the frame
 * epilogue and `ret 4`).
 *
 * Body copied verbatim from the generated tree; registered in the dispatch
 * table by tools/patch_dispatch.py (which scans this file).
 */
void sub_004A5A3A(void) {
    int _fpu_cmp = 0;
    uint32_t _cf = 0;  /* carry flag */
    int _df = 1;  /* direction flag (1=forward, -1=backward) */
    uint32_t _flag_a = 0, _flag_b = 0;  /* flag-operand snapshots */
    uint32_t _flag_k = FK_NONE;  /* which instruction wrote them */
    RECOMP_ENTER(0x004A5A3Au);

    eax = MEM32(ebp + (-0xDC)); /* 0x004A5A3A: mov eax, dword ptr [ebp - 0xdc] */
    /* cmp eax, 3 */ /* 0x004A5A40: cmp eax, 3 */
    _flag_a = (uint32_t)(eax); _flag_b = (uint32_t)(3);
    _cf = (uint32_t)CMP_B(_flag_a, _flag_b);
    _flag_k = FK_CMP;
    if (CMP_A(_flag_a, _flag_b)) goto L_004A5B37; /* 0x004A5A43: ja 0x4a5b37 */

    { uint32_t _jt = MEM32(eax * 4 + 0x4A5B70); /* 0x004A5A49: jmp dword ptr [eax*4 + 0x4a5b70] */
    switch (_jt) {
    case 0x004A5A50u: goto L_004A5A50;
    case 0x004A5A6Bu: goto L_004A5A6B;
    case 0x004A5AAFu: goto L_004A5AAF;
    case 0x004A5AF3u: goto L_004A5AF3;
    default: RECOMP_ITAIL(_jt); return;
    } }

L_004A5A50:
    eax = 0x004A5A56u; /* 0x004A5A50: mov eax, 0x4a5a56 */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x004A5A55: ret  */

L_004A5A6B:
    PUSH32(esp, 0x005D61E8u); /* 0x004A5A6B: push 0x5d61e8 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5A70: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    edx = MEM32(ebp + 0x8); /* 0x004A5A75: mov edx, dword ptr [ebp + 8] */
    PUSH32(esp, edx); /* 0x004A5A78: push edx */
    RECOMP_CALL(sub_005631E0); /* 0x004A5A79: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    PUSH32(esp, 0x005D5024u); /* 0x004A5A7E: push 0x5d5024 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5A83: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    eax = MEM32(ebp + (-0x28)); /* 0x004A5A88: mov eax, dword ptr [ebp - 0x28] */
    PUSH32(esp, eax); /* 0x004A5A8B: push eax */
    RECOMP_CALL(sub_00590B87); /* 0x004A5A8C: call 0x590b87 */
    RECOMP_FLAGS_IN();
    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(0x10u);
    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);
    esp = esp + 0x10u; /* 0x004A5A91: add esp, 0x10 */
    _flag_k = FK_ADD;
    eax = 0x004A5A9Au; /* 0x004A5A94: mov eax, 0x4a5a9a */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x004A5A99: ret  */

L_004A5AAF:
    PUSH32(esp, 0x005D61C8u); /* 0x004A5AAF: push 0x5d61c8 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5AB4: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    ecx = MEM32(ebp + 0x8); /* 0x004A5AB9: mov ecx, dword ptr [ebp + 8] */
    PUSH32(esp, ecx); /* 0x004A5ABC: push ecx */
    RECOMP_CALL(sub_005631E0); /* 0x004A5ABD: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    PUSH32(esp, 0x005D5024u); /* 0x004A5AC2: push 0x5d5024 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5AC7: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    edx = MEM32(ebp + (-0x28)); /* 0x004A5ACC: mov edx, dword ptr [ebp - 0x28] */
    PUSH32(esp, edx); /* 0x004A5ACF: push edx */
    RECOMP_CALL(sub_00590B87); /* 0x004A5AD0: call 0x590b87 */
    RECOMP_FLAGS_IN();
    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(0x10u);
    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);
    esp = esp + 0x10u; /* 0x004A5AD5: add esp, 0x10 */
    _flag_k = FK_ADD;
    eax = 0x004A5ADEu; /* 0x004A5AD8: mov eax, 0x4a5ade */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x004A5ADD: ret  */

L_004A5AF3:
    PUSH32(esp, 0x005D61B0u); /* 0x004A5AF3: push 0x5d61b0 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5AF8: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    eax = MEM32(ebp + 0x8); /* 0x004A5AFD: mov eax, dword ptr [ebp + 8] */
    PUSH32(esp, eax); /* 0x004A5B00: push eax */
    RECOMP_CALL(sub_005631E0); /* 0x004A5B01: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    PUSH32(esp, 0x005D5024u); /* 0x004A5B06: push 0x5d5024 */
    RECOMP_CALL(sub_005631E0); /* 0x004A5B0B: call 0x5631e0 */
    RECOMP_FLAGS_IN();
    ecx = MEM32(ebp + (-0x28)); /* 0x004A5B10: mov ecx, dword ptr [ebp - 0x28] */
    PUSH32(esp, ecx); /* 0x004A5B13: push ecx */
    RECOMP_CALL(sub_00590B87); /* 0x004A5B14: call 0x590b87 */
    RECOMP_FLAGS_IN();
    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(0x10u);
    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);
    esp = esp + 0x10u; /* 0x004A5B19: add esp, 0x10 */
    _flag_k = FK_ADD;
    eax = 0x004A5B22u; /* 0x004A5B1C: mov eax, 0x4a5b22 */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x004A5B21: ret  */

L_004A5B37:
    eax = 0x004A5B3Du; /* 0x004A5B37: mov eax, 0x4a5b3d */
    RECOMP_FLAGS_OUT(); esp += 4; return; /* 0x004A5B3C: ret  */
}
