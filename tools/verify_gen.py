#!/usr/bin/env python3
"""Check a recompiled source tree against src/game/recomp/gen/MANIFEST.sha256.

The recompiled C files are not in this repository (see docs/RECOMPILED_CODE.md):
they are a mechanical translation of the game's executable, produced with a
recompiler from a copy of the game you own. To build, put that tree at
src/game/recomp/gen/ (or point CMake at it with -DMONTEZUMA_GEN_DIR=...).

This is how you tell whether the tree you have is the one the project expects:

    python3 tools/verify_gen.py                 # check the default location
    python3 tools/verify_gen.py --gen /path/dir # check a tree elsewhere
    python3 tools/verify_gen.py --list-missing  # only say what is absent

Exit status: 0 everything matches, 1 differences, 2 no manifest to read.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_GEN = os.path.join(ROOT, "src", "game", "recomp", "gen")


def read_manifest(path: str) -> list[tuple[str, str]]:
    """Lines are sha256sum(1) format: '<64 hex><space><space or *><path>'."""
    entries: list[tuple[str, str]] = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            digest, _, rest = line.partition(" ")
            rest = rest.lstrip(" *")
            if len(digest) == 64 and rest:
                entries.append((digest.lower(), rest))
    return entries


def sha256_of(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--gen", default=os.environ.get("MONTEZUMA_GEN_DIR") or DEFAULT_GEN,
                    help="recompiled source tree (default: %(default)s)")
    ap.add_argument("--list-missing", action="store_true", help="list absent files only")
    ap.add_argument("--quiet", action="store_true", help="summary only")
    args = ap.parse_args()

    manifest = os.path.join(DEFAULT_GEN, "MANIFEST.sha256")
    if not os.path.isfile(manifest):
        print(f"error: no manifest at {manifest}", file=sys.stderr)
        return 2
    entries = read_manifest(manifest)
    if not entries:
        print(f"error: {manifest} is empty", file=sys.stderr)
        return 2

    gen = os.path.abspath(args.gen)
    print(f"tree:     {gen}")
    print(f"manifest: {manifest} ({len(entries)} files)")

    if not os.path.isdir(gen):
        print(f"\nmissing: the whole tree is absent ({len(entries)} files expected)")
        print("CMake will refuse to configure until it is there.")
        return 1

    missing, bad, ok = [], [], 0
    for digest, rel in entries:
        p = os.path.join(gen, rel)
        if not os.path.isfile(p):
            missing.append(rel)
            continue
        if sha256_of(p) != digest:
            bad.append(rel)
        else:
            ok += 1

    # Files the build would compile that the manifest does not know about: a
    # stale tree from a different recompiler run, which links but is not this
    # build. Manifest paths use forward slashes even on Windows.
    known = {rel.replace(os.sep, "/") for _, rel in entries}
    extra = []
    split = os.path.join(gen, "split")
    if os.path.isdir(split):
        for name in sorted(os.listdir(split)):
            if name.endswith(".c") and f"split/{name}" not in known:
                extra.append(f"split/{name}")

    if args.list_missing:
        for rel in missing:
            print(f"missing  {rel}")
    elif not args.quiet:
        for rel in missing:
            print(f"missing  {rel}")
        for rel in bad:
            print(f"differs  {rel}")
        for rel in extra:
            print(f"extra    {rel}")

    print(f"\n{ok}/{len(entries)} match"
          f"{f', {len(missing)} missing' if missing else ''}"
          f"{f', {len(bad)} differ' if bad else ''}"
          f"{f', {len(extra)} extra' if extra else ''}")
    return 0 if not (missing or bad or extra) else 1


if __name__ == "__main__":
    sys.exit(main())
