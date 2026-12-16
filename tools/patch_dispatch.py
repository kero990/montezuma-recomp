#!/usr/bin/env python3
"""patch_dispatch.py -- register hand-lifted functions in the generated tables.

Some guest functions are lifted by hand in src/montezuma_patch.c because the
automated discovery never sees them (that file explains each case). The
lifter's output knows nothing about them, so this step adds them to the two
tables it wrote:

  recomp_funcs.h      void sub_XXXXXXXX(void);  /* 0xXXXXXXXX (hand-lifted) */
  recomp_dispatch.c   { 0xXXXXXXXXu, sub_XXXXXXXX },   in address order
                      recomp_dispatch_count = <number of entries>

The list of functions is read from montezuma_patch.c itself, so adding a new
hand lift there is enough -- this script needs no edit. Idempotent; re-run
after tools/recompile.sh regenerates the tree.

Usage:
  python3 tools/patch_dispatch.py [--gen DIR] [--patch-src FILE]
"""
import argparse
import os
import re
import sys

HAND_LIFT_RE = re.compile(r'^void (sub_([0-9A-Fa-f]{8}))\(void\) \{', re.M)
DECL_RE = re.compile(r'^void (sub_([0-9A-Fa-f]{8}))\(void\);', re.M)
ENTRY_RE = re.compile(r'^\s*\{ 0x([0-9A-Fa-f]{8})u, sub_([0-9A-Fa-f]{8}) \},')


def hand_lifts(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    funcs = [(name, int(va, 16)) for name, va in HAND_LIFT_RE.findall(text)]
    if not funcs:
        sys.exit('patch_dispatch: no `void sub_XXXXXXXX(void) {` in %s' % path)
    return sorted(funcs, key=lambda t: t[1])


def insert_sorted(lines, pattern, make_line, va, key):
    """Insert make_line() before the first entry whose address exceeds va."""
    for i, line in enumerate(lines):
        m = pattern.match(line)
        if not m:
            continue
        other = int(key(m), 16)
        if other == va:
            return False                      # already present
        if other > va:
            lines.insert(i, make_line())
            return True
    return None                               # caller reports "no table"


def patch_decls(path, funcs):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    eol = '\r\n' if '\r\n' in text else '\n'
    lines = text.replace('\r\n', '\n').split('\n')
    added = []
    for name, va in funcs:
        r = insert_sorted(
            lines, DECL_RE,
            lambda n=name, v=va: 'void %s(void);  /* 0x%08X (hand-lifted: see '
                                 'src/montezuma_patch.c) */' % (n, v),
            va, lambda m: m.group(2))
        if r is None:
            sys.exit('patch_dispatch: no declarations found in %s' % path)
        if r:
            added.append(name)
    if added:
        with open(path, 'w', encoding='utf-8', newline='') as f:
            f.write(eol.join(lines))
    return added


def patch_table(path, funcs):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    eol = '\r\n' if '\r\n' in text else '\n'
    lines = text.replace('\r\n', '\n').split('\n')
    added = []
    for name, va in funcs:
        r = insert_sorted(
            lines, ENTRY_RE,
            lambda n=name, v=va: '    { 0x%08Xu, %s },' % (v, n),
            va, lambda m: m.group(1))
        if r is None:
            sys.exit('patch_dispatch: no dispatch table found in %s' % path)
        if r:
            added.append(name)

    # Recount rather than increment: a second run, or a table from a tree where
    # the hand lift was already present, must land on the same number.
    n = sum(1 for line in lines if ENTRY_RE.match(line))
    count_re = re.compile(r'^(const uint32_t recomp_dispatch_count = )(\d+);',
                          re.M)
    text = eol.join(lines)
    m = count_re.search(text)
    if not m:
        sys.exit('patch_dispatch: no recomp_dispatch_count in %s' % path)
    old = int(m.group(2))
    if old != n:
        text = count_re.sub(lambda mm: '%s%d;' % (mm.group(1), n), text, count=1)
        print('%s: recomp_dispatch_count %d -> %d' % (os.path.basename(path), old, n))
    with open(path, 'w', encoding='utf-8', newline='') as f:
        f.write(text)
    return added


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--gen', default=os.path.join(root, 'src/game/recomp/gen'),
                    help='generated-code directory (default: the repo tree)')
    ap.add_argument('--patch-src', default=os.path.join(root, 'src/montezuma_patch.c'),
                    help='file holding the hand-lifted functions')
    args = ap.parse_args()

    gen = os.path.abspath(args.gen)
    funcs = hand_lifts(args.patch_src)
    print('hand lifts in %s: %s' % (os.path.basename(args.patch_src),
                                    ', '.join('%s(0x%08X)' % f for f in funcs)))

    d = patch_decls(os.path.join(gen, 'recomp_funcs.h'), funcs)
    t = patch_table(os.path.join(gen, 'recomp_dispatch.c'), funcs)
    for name, _ in funcs:
        state = []
        state.append('declaration added' if name in d else 'declaration present')
        state.append('dispatch added' if name in t else 'dispatch present')
        print('  %s: %s' % (name, ', '.join(state)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
