#!/usr/bin/env python3
"""patch_jmp.py -- host landing pads for guest setjmp/longjmp.

The three lifted functions that call the guest's _setjmp3 (0x005920BC) are
resumed by the guest's _longjmp (0x00592040) at a continuation inside their own
body. The dispatch table only knows function entries, so without a pad the
longjmp has nothing to land on. See src/montezuma_jmp.h for the mechanism.

Sites are addressed by guest VA and function name, never by file name: the
split layout depends on --per-chunk, so the file that holds a function is
whatever the scan finds (tools/_genpatch.py).

Idempotent -- the pad is detected per function, so a second run is a no-op.
Re-run after tools/recompile.sh regenerates the split tree.

Usage:
  python3 tools/patch_jmp.py [--gen DIR]      # DIR defaults to .../gen/split
"""
import argparse
import os
import re
import sys

from _genpatch import find_function

# (function, _setjmp3 call VA, continuation VA)
SITES = [
    ("sub_00568AA2", 0x00568AE1, 0x00568AE6),
    ("sub_0056948E", 0x005694F8, 0x005694FD),
    ("sub_00575E02", 0x00575E19, 0x00575E1E),
]


def pad_lines(call, cont):
    return [
        "    /* guest setjmp/longjmp landing pad -- see src/montezuma_jmp.h.",
        "     * 0x%08X calls the guest's _setjmp3, whose longjmp continuation is"
        % call,
        "     * 0x%08X, inside this body and therefore invisible to the dispatch"
        % cont,
        "     * table. The guest registers are already restored when we get here. */",
        "    static const uint32_t _jmp_sites[] = { 0x%08Xu, 0 };" % cont,
        "    RECOMP_JMP_FRAME(_jmp_sites);",
        "    if (setjmp(_jf.jb)) {",
        "        /* longjmp restored the guest registers into the globals; reload",
        "         * them in case this build keeps them in locals (RECOMP_LOCAL_REGS). */",
        "        RECOMP_REGS_IN();",
        "        _flag_a = 0; _flag_b = 0; _cf = 0; _df = 1; _flag_k = FK_NONE;",
        "        switch (_jf.resume) {",
        "        case 0x%08Xu: goto L_%08X;" % (cont, cont),
        "        }",
        "    }",
        "    recomp_jmp_push(&_jf);",
    ]


def patch(gen_dir, func, call, cont):
    f = find_function(gen_dir, func)
    if f is None:
        return "ERROR: %s not found under %s" % (func, gen_dir)
    if "RECOMP_JMP_FRAME(_jmp_sites)" in f.text():
        return "already patched"

    lines = f.lines
    start, end = f.start, f.end
    if not any(l.strip() == '#include "montezuma_jmp.h"' for l in lines):
        lines.insert(0, '#include "montezuma_jmp.h"')
        start += 1
        end += 1

    ent = next((j for j in range(start, end) if "RECOMP_ENTER(" in lines[j]), None)
    if ent is None:
        return "ERROR: RECOMP_ENTER not found in %s" % func

    # continuation label, right before the instruction carrying that VA
    label = "L_%08X:" % cont
    cpat = re.compile(r"/\* 0x%08X:" % cont)
    for j in range(ent, end):
        if cpat.search(lines[j]):
            if not lines[j].startswith(label):
                lines.insert(j, label)
                end += 1
            break
    else:
        return "ERROR: continuation 0x%08X not found in %s" % (cont, func)

    for k, l in enumerate(pad_lines(call, cont)):
        lines.insert(ent + 1 + k, l)

    # The guest's _setjmp3 stores [esp] -- the return address -- into buf->Rip.
    # Under recomp there is no return address there, only RECOMP_RETADDR, so
    # _longjmp would target something that "looks like" a return and be dropped
    # by RECOMP_ITAIL's sentinel case. Save the real continuation instead.
    # buf is arg1 at [esp] until the callee's `ret 8`.
    # The lifter renders the call target without leading zeros: "call 0x5920bc".
    cpat = re.compile(r"/\* 0x%08X: call 0x0*5920BC \*/" % call, re.I)
    ci = next((j for j in range(start, len(lines)) if cpat.search(lines[j])), None)
    if ci is None:
        return "ERROR: _setjmp3 call 0x%08X not found in %s" % (call, func)
    if "_jb_buf_%08X" % call in lines[ci - 1]:
        return "already patched"
    lines.insert(ci + 1,
                 "    if (_jb_buf_%08X) MEM32(_jb_buf_%08X + 0x14) = 0x%08Xu;"
                 " /* buf->Rip: recomp left the sentinel here */"
                 % (call, call, cont))
    lines.insert(ci,
                 "    uint32_t _jb_buf_%08X = MEM32(esp); /* arg1, still pushed */"
                 % call)

    f.end = end
    f.write()
    return "patched"


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--gen', default=os.path.join(root, 'src/game/recomp/gen/split'),
                    help='split tree (default: the repo tree)')
    args = ap.parse_args()

    gen = os.path.abspath(args.gen)
    if not os.path.isdir(gen):
        sys.exit('patch_jmp: no such directory: %s' % gen)
    bad = 0
    for func, call, cont in SITES:
        r = patch(gen, func, call, cont)
        bad += r.startswith('ERROR')
        print('%-14s %s' % (func, r))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
