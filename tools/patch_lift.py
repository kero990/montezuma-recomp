#!/usr/bin/env python3
"""patch_lift.py -- undo one known pcrecomp regression on this game.

A current upstream lift of TheTreasuresofMontezuma.exe emits 16 extra flag
snapshots at guest VA 0x004029A7 (`add esp, 4`, inlined 16 times):

    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(4);

The tree this port was validated against does not have them. They overwrite
_flag_a/_flag_b right after RECOMP_FLAGS_IN(), so a jcc statically paired with
the *previous* cmp now tests "esp == 4". The result builds and reaches the main
menu, but the level-start path dies in a guest C++ EH handler on a null `this`.

The patch is deliberately narrow: it only removes that snapshot line when the
instruction two lines below is the `add esp, 4` at 0x004029A7. Other add-esp
sites with the same snapshot are left alone (there are tens of thousands of
legitimate ones). It is idempotent: running it twice is a no-op.

Usage:
  python3 tools/patch_lift.py [--gen src/game/recomp/gen]
"""
import argparse
import os
import re
import sys

SNAPSHOT = '_flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(4);'
TARGET_VA = '0x004029A7'
# The snapshot is emitted two lines before the add it describes:
#   _flag_a = ... _flag_b = ...
#   _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);
#   esp = esp + 4; /* 0x004029A7: add esp, 4 */
ADD_RE = re.compile(r'/\*\s*%s:\s*add esp, 4\s*\*/' % re.escape(TARGET_VA), re.I)


def patch_file(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        raw = f.read()
    had_crlf = '\r\n' in raw
    lines = raw.replace('\r\n', '\n').split('\n')
    keep = []
    removed = 0
    for i, line in enumerate(lines):
        if (line.strip() == SNAPSHOT and i + 2 < len(lines)
                and ADD_RE.search(lines[i + 2])):
            removed += 1
            continue
        keep.append(line)
    if removed:
        text = '\n'.join(keep)
        if had_crlf:
            text = text.replace('\n', '\r\n')
        # The rest of the pipeline normalises to LF; writing LF here too keeps
        # this step byte-identical on Windows and Linux.
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text.replace('\r\n', '\n'))
    return removed


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--gen', default=os.path.join(root, 'src/game/recomp/gen'))
    args = ap.parse_args()
    gen = os.path.abspath(args.gen)
    total = 0
    touched = []
    for name in sorted(os.listdir(gen)):
        if not re.fullmatch(r'recomp_\d{4}\.c', name):
            continue
        n = patch_file(os.path.join(gen, name))
        if n:
            touched.append((name, n))
            total += n
    if total:
        for name, n in touched:
            print('patch_lift: %s: removed %d flag snapshot(s)' % (name, n))
    else:
        print('patch_lift: nothing to do (tree already patched or from an '
              'older lifter)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
