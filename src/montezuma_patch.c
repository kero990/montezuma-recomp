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
