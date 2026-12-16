#!/usr/bin/env python3
"""patch_eh.py -- host landing pad for a guest MSVC C++ catch funclet.

The lifter inlines the catch funclet into sub_004A4A80 as a label right after
the throw call, but emits no dispatch entry for 0x004A5A3A. recomp_eh_jump_hook
therefore longjmps to this pad, which goto's the funclet label; the funclet then
unwinds with its own `return`. See vendor/win32hle/eh32.c.

Located by function name, not file name (tools/_genpatch.py): the split layout
depends on --per-chunk. Idempotent; re-run after tools/recompile.sh.

Usage:
  python3 tools/patch_eh.py [--gen DIR]      # DIR defaults to .../gen/split
"""
import argparse
import os
import re
import sys

from _genpatch import find_function

# (function, catch funclet VA)
SITES = [
    ("sub_004A4A80", 0x004A5A3A),
]


def pad_lines(funclet):
    return [
        "    /* guest C++ EH landing pad (see vendor/win32hle/eh32.c): a caught",
        "     * throw resumes at the inlined catch funclet 0x%08X, which has no" % funclet,
        "     * dispatch entry of its own. */",
        "    static const uint32_t _eh_sites[] = { 0x%08Xu, 0 };" % funclet,
        "    recomp_ehframe_t _ehf __attribute__((cleanup(recomp_eh_pop)));",
        "    _ehf.entry_esp = g_esp;",
        "    _ehf.func = g_cur_func;",
        "    _ehf.off = 4u;",
        "    _ehf.resume_at = _eh_sites;",
        "    recomp_eh_push(&_ehf);",
        "    if (setjmp(_ehf.jb)) {",
        "        RECOMP_REGS_IN();",
        "        _flag_k = FK_NONE;",
        "        switch (_ehf.resume) {",
        "        case 0x%08Xu: goto L_%08X;" % (funclet, funclet),
        "        }",
        "    }",
    ]


def patch(gen_dir, func, funclet):
    f = find_function(gen_dir, func)
    if f is None:
        return "ERROR: %s not found under %s" % (func, gen_dir)
    if "recomp_eh_push(&_ehf)" in f.text():
        return "already patched"

    lines = f.lines
    ent = next((j for j in range(f.start, f.end) if "RECOMP_ENTER(" in lines[j]), None)
    if ent is None:
        return "ERROR: RECOMP_ENTER not found in %s" % func

    end = f.end
    for k, l in enumerate(pad_lines(funclet)):
        lines.insert(ent + 1 + k, l)
        end += 1

    # label at the funclet's entry instruction
    label = "L_%08X:" % funclet
    cpat = re.compile(r"/\* 0x%08X:" % funclet)
    found = next((j for j in range(ent, end) if cpat.search(lines[j])), None)
    if found is None:
        return "ERROR: funclet entry 0x%08X not found in %s" % (funclet, func)
    if not lines[found].startswith(label):
        lines.insert(found, label)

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
        sys.exit('patch_eh: no such directory: %s' % gen)
    bad = 0
    for func, funclet in SITES:
        r = patch(gen, func, funclet)
        bad += r.startswith('ERROR')
        print('%-14s %s' % (func, r))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
