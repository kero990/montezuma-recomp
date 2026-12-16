#!/usr/bin/env python3
"""_genpatch.py -- locate a function inside a split generated tree.

The post-processing steps address guest functions by name, never by file:
the split layout is a function of --per-chunk and the lifter's output order,
so a script that hard-codes recomp_0014_06.c breaks the moment either moves.
Scanning the tree costs a few hundred milliseconds and cannot drift.
"""
import os
import re


class Found(object):
    def __init__(self, path, lines, start, end, eol):
        self.path = path
        self.lines = lines
        self.start = start
        self.end = end
        self.eol = eol

    def text(self):
        return '\n'.join(self.lines[self.start:self.end])

    def write(self):
        # newline='' keeps the file's own line endings: without it Python turns
        # every '\n' into os.linesep, so re-writing a CRLF file on Windows would
        # produce '\r\r\n' -- one stray CR per line, thousands of them.
        with open(self.path, 'w', encoding='utf-8', newline='') as f:
            f.write(self.eol.join(self.lines))


def find_function(gen_dir, func):
    """Return Found for `void func(void) {` in gen_dir, or None.

    A split file is one big translation unit of complete functions, so the
    span runs from the definition to the next top-level `void sub_`.
    """
    pat = re.compile(r'^void %s\(void\) \{' % re.escape(func), re.M)
    for name in sorted(os.listdir(gen_dir)):
        if not name.endswith('.c'):
            continue
        path = os.path.join(gen_dir, name)
        with open(path, 'rb') as f:
            raw = f.read()
        eol = '\r\n' if b'\r\n' in raw else '\n'
        lines = raw.decode('utf-8', 'replace').replace('\r\n', '\n').split('\n')
        start = None
        for i, line in enumerate(lines):
            if pat.match(line):
                start = i
                break
        if start is None:
            continue
        end = len(lines)
        for j in range(start + 1, len(lines)):
            if lines[j].startswith('void sub_'):
                end = j
                break
        return Found(path, lines, start, end, eol)
    return None
