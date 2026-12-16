#!/usr/bin/env python3
"""patch_eh.py -- host landing pad for a guest MSVC C++ catch funclet.

sub_004A4A80 (the Quest.sav loader) wraps a `catch (int code)`: its FuncInfo
(0x005C62C0) names 0x004A5A3A as the handler. The lifter inlines the funclet
body into sub_004A4A80 as a label (`L_004A5A3A`), but it does not register
0x004A5A3A as a function entry. src/montezuma_patch.c hand-lifts the funclet so
eh32.c can call it; the funclet returns the continuation address MSVC's
__CxxFrameHandler would unwind to (0x004A5A56, 0x004A5A9A, 0x004A5ADE,
0x004A5B22), each of which the lifter DID lift as its own function.

This pad gives sub_004A4A80 the setjmp landing point eh32.c longjmps to: on a
caught throw it runs the lifted continuation from here (restoring guest state
and returning from the host function), or jumps to an address inside the body
that the lifter left inline (the funclet itself, in the fallback path). See
vendor/win32hle/eh32.c.

Older revisions of this script only emitted the inline-label switch. Trees
patched by those are upgraded in place.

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

# Marker only present in pads written by the current version.
PAD_MARK = "recomp_lookup(_ehf.resume)"


def pad_head(funclet):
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
    ]


def pad_tail(funclet):
    return [
        "        switch (_ehf.resume) {",
        "        case 0x%08Xu: goto L_%08X;" % (funclet, funclet),
        "        }",
        "        /* The catch funclet returns the continuation address MSVC's",
        "         * __CxxFrameHandler would RtlUnwind to. Where the lifter also",
        "         * lifted that continuation as its own function (sub_004A4A80's",
        "         * 0x004A5A56/0x4A5A9A/0x4A5ADE/0x4A5B22 are), run it here:",
        "         * it restores fs:[0] and the callee-saved registers and does",
        "         * the `ret 4`, leaving the guest exactly as this function",
        "         * returning would. The host stack is already unwound to this",
        "         * frame by the longjmp, so returning afterwards is sound. */",
        "        {",
        "            recomp_func_t _cont = recomp_lookup(_ehf.resume);",
        "            if (_cont) { _cont(); return; }",
        "            fprintf(stderr, \"[eh32] no lifted continuation 0x%08X for sub_%08X\\n\",",
        "                    _ehf.resume, _ehf.func);",
        "        }",
        "        return;",
    ]


def pad_lines(funclet):
    return pad_head(funclet) + pad_tail(funclet) + ["    }"]


def upgrade_legacy_pad(lines, start, end, funclet):
    """Older pad: switch on the inline funclet label only, no continuation."""
    i = next((j for j in range(start, end)
              if lines[j].strip() == "switch (_ehf.resume) {"), None)
    if i is None:
        return False
    # closing brace of the enclosing `if (setjmp(...)) {` follows the switch
    j = next((k for k in range(i + 1, min(i + 16, end)) if lines[k] == "    }"), None)
    if j is None:
        return False
    lines[i:j + 1] = pad_tail(funclet) + ["    }"]
    return True


def patch(gen_dir, func, funclet):
    f = find_function(gen_dir, func)
    if f is None:
        return "ERROR: %s not found under %s" % (func, gen_dir)
    text = f.text()
    if PAD_MARK in text:
        return "already patched"
    if "recomp_eh_push(&_ehf)" in text:
        lines = f.lines
        if not upgrade_legacy_pad(lines, f.start, f.end, funclet):
            return "ERROR: legacy pad in %s not recognised" % func
        f.write()
        return "upgraded"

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
