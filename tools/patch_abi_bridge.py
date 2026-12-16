#!/usr/bin/env python3
"""
patch_abi_bridge.py - install the ABI bridge assets (route B, step 3b).

From an r10 tree, installs:
  src/d3d8_rs_map.h/.c     D3DRS/D3DTSS/sampler state mapping
  src/mz_vtx_repack.h/.c   decoded vertex -> raw FVF byte-array primitives
  src/host_api_subset.h    local mirror of recomp-kit's host ABI shapes
and adds the two .c files to CMakeLists MAIN_SOURCES.

Idempotent: every edit is guarded by a marker; files are byte-compared.
Preserves each file's original line endings (CMakeLists is CRLF, src/*.c LF).

Usage:
  python patch_abi_bridge.py            # apply
  python patch_abi_bridge.py --dry-run  # check only
Works from work/, source/, or source/tools/.
"""
import argparse
import pathlib
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent
_CANDIDATES = [
    HERE / "montezuma-arm64-source" / "source",   # run from work/
    HERE.parent,                                   # run from source/tools/
    HERE,                                          # run from source/
]
ROOT = next((p for p in _CANDIDATES if (p / "src" / "montezuma_d3d8.c").exists()), None)
if ROOT is None:
    print("ERROR: cannot locate source tree (need src/montezuma_d3d8.c)", file=sys.stderr)
    sys.exit(2)

NEW = ["d3d8_rs_map.h", "d3d8_rs_map.c", "mz_vtx_repack.h",
       "mz_vtx_repack.c", "host_api_subset.h"]
CMAKE = ROOT / "CMakeLists.txt"


def read_keep_nl(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write_keep_nl(p, s):
    with open(p, "w", encoding="utf-8", newline="") as f:
        f.write(s)


def install(src, dst, label, dry, changes):
    if not src.exists():
        print(f"  [{label}] ERROR: source {src} missing", file=sys.stderr)
        changes.append(False)
        return
    same_path = src.resolve() == dst.resolve()
    if dst.exists():
        same = dst.read_bytes() == src.read_bytes()
        print(f"  [{label}] present ({'identical' if same else 'DIFFERS -> overwrite'})")
        if not same and not same_path:
            changes.append(True)
    else:
        print(f"  [{label}] install")
        changes.append(True)
    if not dry and not same_path:
        shutil.copyfile(src, dst)


def add_cmake_sources(dry, changes):
    text = read_keep_nl(CMAKE)
    nl = "\r\n" if "\r\n" in text else "\n"
    for name, marker in [
        ("d3d8_rs_map.c", "src/d3d8_rs_map.c"),
        ("mz_vtx_repack.c", "src/mz_vtx_repack.c"),
    ]:
        if marker in text:
            print(f"  [cmake +{name}] already applied")
            continue
        anchor = '    "${CMAKE_SOURCE_DIR}/src/mz_trace.c"' + nl
        if anchor not in text:
            print(f"  [cmake +{name}] ERROR: anchor not found", file=sys.stderr)
            changes.append(False)
            continue
        insert = anchor + '    "${CMAKE_SOURCE_DIR}/src/' + name + '"' + nl
        print(f"  [cmake +{name}] apply")
        changes.append(True)
        text = text.replace(anchor, insert, 1)
    if not dry:
        write_keep_nl(CMAKE, text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    dry = args.dry_run
    changes = []

    # New files may sit beside this script (work/ or source/) or in src/
    search = [HERE, HERE.parent, ROOT / "src"]
    for name in NEW:
        src = next((d / name for d in search if (d / name).exists()), None)
        if src is None:
            dst = ROOT / "src" / name
            if dst.exists():
                print(f"  [{name}] present in tree, no source copy -> keep")
                continue
            print(f"  [{name}] ERROR: not found in {search}", file=sys.stderr)
            changes.append(False)
            continue
        install(src, ROOT / "src" / name, name, dry, changes)

    add_cmake_sources(dry, changes)

    print(("DRY-RUN: " if dry else "") +
          f"{sum(1 for c in changes if c)} change(s), "
          f"{sum(1 for c in changes if not c)} error(s)")
    if any(not c for c in changes):
        sys.exit(1)


if __name__ == "__main__":
    main()
