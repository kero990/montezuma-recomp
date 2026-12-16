#!/usr/bin/env python3
"""Route B step 2: install the observe-only trace backend.

Idempotent: every edit is guarded by a marker. Safe to re-run.
  python patch_render_trace.py --dry-run  # check only
  python patch_render_trace.py            # apply

Locates the source tree either from work/ (script at root, tree in
./montezuma-arm64-source/source) or from inside the tree (script in
source/tools/).  New files mz_trace.h/.c are taken from beside the script or
from the tree's own src/ (as in the shipped r10 package).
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
D3D8 = ROOT / "src" / "montezuma_d3d8.c"
HDR = ROOT / "src" / "d3d8_render.h"
IMPL = ROOT / "src" / "d3d8_render.c"
CMAKE = ROOT / "CMakeLists.txt"

MARK_FWD_DECL = "void mz_render_cpu_draw(const mz_draw_cmd_t *cmd);"
MARK_FWD_IMPL = "void mz_render_cpu_draw(const mz_draw_cmd_t *cmd) {"
MARK_INCLUDE = '#include "mz_trace.h"'
MARK_INIT = "mz_trace_init();"
MARK_CMAKE = '"${CMAKE_SOURCE_DIR}/src/mz_trace.c"'


def read_keep_nl(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write_keep_nl(path, text):
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def apply(path, old, new, marker, label, dry, changes):
    text = read_keep_nl(path)
    nl = "\r\n" if "\r\n" in text else "\n"
    old_f, new_f = old.replace("\n", nl), new.replace("\n", nl)
    if marker.replace("\n", nl) in text:
        print(f"  [{label}] already applied")
        return text
    if old_f not in text:
        print(f"  [{label}] ERROR: anchor not found", file=sys.stderr)
        changes.append(False)
        return text
    print(f"  [{label}] apply")
    out = text.replace(old_f, new_f, 1)
    if not dry:
        write_keep_nl(path, out)
    changes.append(True)
    return out


def install_file(src, dst, label, dry, changes):
    if not src.exists():
        # Shipped tree: the file already lives in src/.  Nothing to install.
        if dst.exists():
            print(f"  [{label}] present in tree (source copy beside script absent)")
            return
        print(f"  [{label}] ERROR: neither source copy nor target exists", file=sys.stderr)
        changes.append(False)
        return
    if dst.exists():
        same = dst.read_bytes() == src.read_bytes()
        print(f"  [{label}] present ({'identical' if same else 'DIFFERS, overwritten'})")
    else:
        print(f"  [{label}] install")
        changes.append(True)
    if not dry:
        shutil.copyfile(src, dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    dry = args.dry_run
    changes = []

    print(f"ROOT = {ROOT}")
    if not ROOT.exists():
        print("ERROR: r9 tree not found", file=sys.stderr)
        return 2

    print("\n[1] render abstraction: CPU forward hook")
    apply(HDR,
        "/* Counters for verifying that a backend actually consumed the draws. */\n"
        "void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend);\n",
        "/* Counters for verifying that a backend actually consumed the draws. */\n"
        "void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend);\n\n"
        "/* Forward one command to the installed CPU fallback.  Observe-only\n"
        " * backends (e.g. trace) call this so the picture stays unchanged. */\n"
        "void mz_render_cpu_draw(const mz_draw_cmd_t *cmd);\n",
        MARK_FWD_DECL, "forward decl", dry, changes)

    apply(IMPL,
        "void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend) {\n"
        "    if (submitted) *submitted = g_reg.n_submit;\n"
        "    if (cpu)       *cpu       = g_reg.n_cpu;\n"
        "    if (backend)   *backend   = g_reg.n_backend;\n"
        "}\n",
        "void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend) {\n"
        "    if (submitted) *submitted = g_reg.n_submit;\n"
        "    if (cpu)       *cpu       = g_reg.n_cpu;\n"
        "    if (backend)   *backend   = g_reg.n_backend;\n"
        "}\n\n"
        "void mz_render_cpu_draw(const mz_draw_cmd_t *cmd) {\n"
        "    if (g_reg.cpu_draw) g_reg.cpu_draw(g_reg.cpu_ctx, cmd);\n"
        "}\n",
        MARK_FWD_IMPL, "forward impl", dry, changes)

    print("\n[2] d3d8 shim: include + init hook")
    apply(D3D8,
        '#include "d3d8_render.h"\n',
        '#include "d3d8_render.h"\n#include "mz_trace.h"\n',
        MARK_INCLUDE, "include mz_trace.h", dry, changes)

    apply(D3D8,
        "void hle_d3d8_init(void) {\n    win32hle_register(d3d8_exports);\n",
        "void hle_d3d8_init(void) {\n    win32hle_register(d3d8_exports);\n"
        "    mz_trace_init();\n",
        MARK_INIT, "trace init hook", dry, changes)

    print("\n[3] CMake: add mz_trace.c")
    apply(CMAKE,
        '    "${CMAKE_SOURCE_DIR}/src/d3d8_render.c"\n',
        '    "${CMAKE_SOURCE_DIR}/src/d3d8_render.c"\n'
        '    "${CMAKE_SOURCE_DIR}/src/mz_trace.c"\n',
        MARK_CMAKE, "cmake source", dry, changes)

    print("\n[4] install new source files")
    install_file(HERE / "mz_trace.h", ROOT / "src" / "mz_trace.h",
                 "mz_trace.h", dry, changes)
    install_file(HERE / "mz_trace.c", ROOT / "src" / "mz_trace.c",
                 "mz_trace.c", dry, changes)

    print(f"\n{'DRY RUN: ' if dry else ''}{len(changes)} change(s)")
    return 0 if all(changes) else 1


if __name__ == "__main__":
    sys.exit(main())
