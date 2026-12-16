#!/usr/bin/env python3
"""split_gen.py -- split oversized recomp_NNNN.c into compiler-sized chunks.

The lifter writes ~42 translation units, the largest 79 MB / a million lines.
gcc 15 hits an ICE (an RTL/GIMPLE segfault) on those, so each one is cut at
function boundaries. A chunk is capped by BOTH --per-chunk complete functions
and --max-lines: a few functions are ~19k lines long, so 40 of them make a
650k-line TU, which gcc 15.2 segfaults on even at -O0 with -j1. Every chunk
keeps the original prologue (#defines, includes) and nothing else: they all
compile with `-include recomp_funcs.h` and no chunk references another's
statics, so no cross-chunk declarations are needed.

Input:  <gen>/recomp_0000.c ...      (left in place)
Output: <gen>/split/recomp_0000_00.c ...

Usage:
  python3 tools/split_gen.py                      # gen dir defaults to the repo
  python3 tools/split_gen.py --gen /tmp/gen --per-chunk 40
"""
import argparse
import os
import re
import sys

FUNC_RE = re.compile(r'^void sub_[0-9A-Fa-f]+\(void\) \{', re.M)


def split_one(path, outdir, per_chunk, max_lines):
    name = os.path.basename(path)
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read().replace('\r\n', '\n')     # normalise: output is LF on every host
    matches = list(FUNC_RE.finditer(text))
    if not matches:
        return None
    prologue = text[:matches[0].start()]
    starts = [m.start() for m in matches] + [len(text)]
    base = name[:-2]                              # recomp_0000

    # Group complete functions, never exceeding either cap. A single function
    # larger than max_lines still gets its own chunk: splitting inside a
    # function would break its labels and local variables.
    groups = []
    lo = 0
    while lo < len(matches):
        hi = lo + 1
        while (hi < len(matches) and hi - lo < per_chunk and
               text.count('\n', starts[lo], starts[hi + 1]) <= max_lines):
            hi += 1
        groups.append((lo, hi))
        lo = hi

    for ci, (lo, hi) in enumerate(groups):
        out = os.path.join(outdir, '%s_%02d.c' % (base, ci))
        # newline='\n': the generated tree must be byte-identical on every host,
        # because MANIFEST.sha256 is what says "this is the tree we tested".
        # Python's default would translate '\n' to os.linesep and make a Windows
        # tree differ from a Linux one in every line.
        with open(out, 'w', encoding='utf-8', newline='\n') as f:
            f.write(prologue)
            f.write(text[starts[lo]:starts[hi]])
    return len(matches), len(groups)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--gen', default=os.path.join(root, 'src/game/recomp/gen'),
                    help='generated-code directory (default: the repo tree)')
    ap.add_argument('--per-chunk', type=int, default=40,
                    help='max functions per output file (default 40)')
    ap.add_argument('--max-lines', type=int, default=100000,
                    help='max lines per output file (default 100000; gcc 15 ICEs '
                         'on much larger generated TUs)')
    args = ap.parse_args()

    gen = os.path.abspath(args.gen)
    outdir = os.path.join(gen, 'split')
    if not os.path.isdir(gen):
        sys.exit('split_gen: no such directory: %s' % gen)

    # A re-run must not leave chunks from an earlier split behind: they would
    # still be globbed by CMake and would define the same functions twice.
    if os.path.isdir(outdir):
        stale = [f for f in os.listdir(outdir) if f.endswith('.c')]
        for f in stale:
            os.remove(os.path.join(outdir, f))
        if stale:
            print('cleared %d chunk(s) from %s' % (len(stale), outdir))
    os.makedirs(outdir, exist_ok=True)

    total_in = total_out = 0
    for name in sorted(os.listdir(gen)):
        if not re.fullmatch(r'recomp_\d{4}\.c', name):
            continue
        r = split_one(os.path.join(gen, name), outdir, args.per_chunk,
                      args.max_lines)
        if r is None:
            print('%s: no functions found, skipped' % name)
            continue
        nfuncs, nchunks = r
        total_in += 1
        total_out += nchunks
        print('%s: %d funcs -> %d chunks' % (name, nfuncs, nchunks))

    if not total_in:
        sys.exit('split_gen: no recomp_NNNN.c in %s -- run the lifter first '
                 '(tools/recompile.sh)' % gen)
    print('\nDONE: %d files split into %d chunks in %s'
          % (total_in, total_out, outdir))
    return 0


if __name__ == '__main__':
    sys.exit(main())
