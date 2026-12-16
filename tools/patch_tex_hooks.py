#!/usr/bin/env python3
"""
patch_tex_hooks.py - route B step 5: wire mz_tex_handle into the D3D8 shim's
texture lifecycle.

From an r12 tree, this:
  1. adds mz_tex_touch() to mz_tex_handle.h/.c (bump revision on in-place writes)
  2. includes mz_tex_handle.h in montezuma_d3d8.c + adds dormant hook helpers
  3. hooks CreateTexture / UpdateTexture / tx_UnlockRect / d3res_Release
  4. adds an opt-in MONTEZUMA_TEXTRACK stats dump in publish_frame

Runtime behaviour is unchanged by default: every hook is gated behind
MONTEZUMA_TEXTRACK (cached once), CPU raster + trace digest are untouched.
Idempotent: every edit is guarded by a marker. Line endings preserved.

Usage: python patch_tex_hooks.py [--dry-run]   (works from work/, source/, source/tools/)
"""
import argparse
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
_CANDIDATES = [
    HERE / "montezuma-arm64-source" / "source",
    HERE.parent,
    HERE,
]
ROOT = next((p for p in _CANDIDATES if (p / "src" / "montezuma_d3d8.c").exists()), None)
if ROOT is None:
    print("ERROR: cannot locate source tree (need src/montezuma_d3d8.c)", file=sys.stderr)
    sys.exit(2)
SRC = ROOT / "src"


def read(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write(p, s):
    with open(p, "w", encoding="utf-8", newline="") as f:
        f.write(s)


def edit(path, old, new, marker, label, dry, changes):
    text = read(path)
    if marker in text:
        print(f"  [{label}] already applied")
        return
    if old not in text:
        print(f"  [{label}] ERROR: anchor not found", file=sys.stderr)
        changes.append(False)
        return
    print(f"  [{label}] apply")
    changes.append(True)
    if not dry:
        write(path, text.replace(old, new, 1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    dry = args.dry_run
    changes = []

    d3 = SRC / "montezuma_d3d8.c"

    # ---- 1a. header: declare mz_tex_touch ----
    edit(SRC / "mz_tex_handle.h",
         "uint32_t mz_tex_register(uint32_t guest_va, uint32_t pixel_va,\n"
         "                         uint32_t w, uint32_t h, uint32_t pitch,\n"
         "                         uint32_t bpp, uint32_t fmt);\n\n"
         "/* Look up by guest texture VA.",
         "uint32_t mz_tex_register(uint32_t guest_va, uint32_t pixel_va,\n"
         "                         uint32_t w, uint32_t h, uint32_t pitch,\n"
         "                         uint32_t bpp, uint32_t fmt);\n\n"
         "/* Pixel bytes were rewritten in place (LockRect/UnlockRect or\n"
         " * UpdateTexture) with no change to pixel_va or dimensions.  Bump the\n"
         " * entry's revision so a GPU backend knows to re-upload.  No-op for an\n"
         " * unknown VA. */\n"
         "void mz_tex_touch(uint32_t guest_va);\n\n"
         "/* Look up by guest texture VA.",
         "void mz_tex_touch(uint32_t guest_va);",
         "tex.h +touch decl", dry, changes)

    # ---- 1b. impl: mz_tex_touch ----
    edit(SRC / "mz_tex_handle.c",
         "uint32_t mz_tex_resource_id(uint32_t guest_va) {\n"
         "    const mz_tex_entry_t *e = find_slot(guest_va);\n"
         "    return e ? e->id : 0;\n"
         "}\n\n"
         "void mz_tex_invalidate(uint32_t guest_va) {",
         "uint32_t mz_tex_resource_id(uint32_t guest_va) {\n"
         "    const mz_tex_entry_t *e = find_slot(guest_va);\n"
         "    return e ? e->id : 0;\n"
         "}\n\n"
         "void mz_tex_touch(uint32_t guest_va) {\n"
         "    mz_tex_entry_t *e = find_slot(guest_va);\n"
         "    if (e) e->revision++;\n"
         "}\n\n"
         "void mz_tex_invalidate(uint32_t guest_va) {",
         "void mz_tex_touch(uint32_t guest_va) {",
         "tex.c +touch impl", dry, changes)

    # ---- 1c. header: lifecycle note ----
    edit(SRC / "mz_tex_handle.h",
         " * The CPU raster and trace backend do NOT need this -- they read guest memory\n"
         " * directly.  It is a bridge-layer asset, dormant unless a GPU backend calls\n"
         " * into it, so current Linux behaviour is untouched.\n",
         " * The CPU raster and trace backend do NOT need this -- they read guest memory\n"
         " * directly.  It is a bridge-layer asset, dormant unless a GPU backend calls\n"
         " * into it, so current Linux behaviour is untouched.\n"
         " * Since r13 the shim feeds it at the real texture lifecycle points\n"
         " * (CreateTexture / UpdateTexture / UnlockRect / Release), gated by\n"
         " * MONTEZUMA_TEXTRACK; see textrack_* in montezuma_d3d8.c.\n",
         " * Since r13 the shim feeds it at the real texture lifecycle points",
         "tex.h lifecycle note", dry, changes)

    # ---- 2a. include ----
    edit(d3,
         '#include "d3d8_render.h"\n'
         '#include "mz_trace.h"\n',
         '#include "d3d8_render.h"\n'
         '#include "mz_trace.h"\n'
         '#include "mz_tex_handle.h"\n',
         '#include "mz_tex_handle.h"',
         "d3d8 +include", dry, changes)

    # ---- 2b. hook helpers, after make_surface() ----
    edit(d3,
         "    SURF_PITCH(st) = pitch; SURF_FMT(st) = fmt; SURF_BPP(st) = bpp_of(fmt);\n"
         "    return o;\n"
         "}\n\n"
         "/* ---- device state ---- */",
         "    SURF_PITCH(st) = pitch; SURF_FMT(st) = fmt; SURF_BPP(st) = bpp_of(fmt);\n"
         "    return o;\n"
         "}\n\n"
         "/* ---- texture-handle table hooks (bridge asset; dormant by default) ----\n"
         " * Feed the guest-VA -> resource-id table from the shim's real texture\n"
         " * lifecycle.  Pure bookkeeping: no guest memory read/written, no pixel\n"
         " * changes, so the CPU raster and trace digest are unaffected.  Every\n"
         " * hook is gated by MONTEZUMA_TEXTRACK (cached once) so the default run\n"
         " * stays byte-for-byte identical to r12. */\n"
         "static int textrack_on(void) {\n"
         "    static int on = -1;\n"
         "    if (on < 0) on = getenv(\"MONTEZUMA_TEXTRACK\") != NULL;\n"
         "    return on;\n"
         "}\n"
         "/* A fresh texture: register tex (texture object VA) with the metadata\n"
         " * of its level-0 surface. */\n"
         "static void textrack_create(uint32_t tex, uint32_t surf) {\n"
         "    if (!textrack_on()) return;\n"
         "    uint32_t ss = state_of(surf);\n"
         "    mz_tex_register(tex, SURF_PX(ss), SURF_W(ss), SURF_H(ss),\n"
         "                    SURF_PITCH(ss), SURF_BPP(ss), SURF_FMT(ss));\n"
         "}\n"
         "/* Pixel bytes were (re)written in place: signal a GPU re-upload. */\n"
         "static void textrack_touch(uint32_t tex) {\n"
         "    if (!textrack_on() || !tex) return;\n"
         "    mz_tex_touch(tex);\n"
         "}\n"
         "/* COM object Release: drop the entry only when the refcount hits zero\n"
         " * and the object actually was a texture (d3res_Release is shared by\n"
         " * Surface/VB/SwapChain/Texture). Releasing 3->2 must NOT invalidate. */\n"
         "static void textrack_release(uint32_t obj, uint32_t refs) {\n"
         "    if (!textrack_on() || !obj || refs) return;\n"
         "    if (STKIND(obj) == K_TEXTURE8) mz_tex_invalidate(obj);\n"
         "}\n\n"
         "/* ---- device state ---- */",
         "static int textrack_on(void) {",
         "d3d8 +hook helpers", dry, changes)

    # ---- 3a. CreateTexture hook ----
    edit(d3,
         "    uint32_t surf = make_surface(g_vt_Surface8, w, h, fmt, 0);\n"
         "    MEM32(ts+8) = surf;                            /* mip level 0 */\n"
         "    if (pp) MEM32(pp) = t;\n",
         "    uint32_t surf = make_surface(g_vt_Surface8, w, h, fmt, 0);\n"
         "    MEM32(ts+8) = surf;                            /* mip level 0 */\n"
         "    textrack_create(t, surf);\n"
         "    if (pp) MEM32(pp) = t;\n",
         "    textrack_create(t, surf);",
         "d3d8 CreateTexture hook", dry, changes)

    # ---- 3b. UpdateTexture hook (after a successful copy) ----
    edit(d3,
         '        if (on) fprintf(stderr, "[update] %08X -> %08X %ux%u bpp=%u->%u\\n",\n'
         "                        srcT, dstT, w, h, sb, db);\n"
         "    }\n"
         "    RET(D3D_OK, 3);\n"
         "}\n"
         "static void dv_CopyRects(void) {",
         '        if (on) fprintf(stderr, "[update] %08X -> %08X %ux%u bpp=%u->%u\\n",\n'
         "                        srcT, dstT, w, h, sb, db);\n"
         "    }\n"
         "    textrack_touch(dstT);   /* dst texture pixels were rewritten */\n"
         "    RET(D3D_OK, 3);\n"
         "}\n"
         "static void dv_CopyRects(void) {",
         "textrack_touch(dstT);",
         "d3d8 UpdateTexture hook", dry, changes)

    # ---- 3c. tx_UnlockRect hook ----
    edit(d3,
         "static void tx_UnlockRect(void) { RET(D3D_OK, 2); }",
         "static void tx_UnlockRect(void) {\n"
         "    textrack_touch(A32(0));   /* this = texture object VA; pixels written */\n"
         "    RET(D3D_OK, 2);\n"
         "}",
         "textrack_touch(A32(0));",
         "d3d8 tx_UnlockRect hook", dry, changes)

    # ---- 3d. d3res_Release hook ----
    edit(d3,
         "static void d3res_Release(void) { uint32_t s=A32(0), n=MEM32(s+4)?MEM32(s+4)-1:0; MEM32(s+4)=n; RET(n,1); }",
         "static void d3res_Release(void) {\n"
         "    uint32_t s=A32(0), n=MEM32(s+4)?MEM32(s+4)-1:0; MEM32(s+4)=n;\n"
         "    textrack_release(s, n);\n"
         "    RET(n,1);\n"
         "}",
         "textrack_release(s, n);",
         "d3d8 Release hook", dry, changes)

    # ---- 4. publish_frame stats dump ----
    edit(d3,
         "            fprintf(stderr, \"[render] frame=%u submit=%llu cpu=%llu backend=%llu\\n\",\n"
         "                    nframe, (unsigned long long)sub, (unsigned long long)cpu,\n"
         "                    (unsigned long long)be);\n"
         "        }\n"
         "    }\n"
         "    if (!g_fb_va) return;",
         "            fprintf(stderr, \"[render] frame=%u submit=%llu cpu=%llu backend=%llu\\n\",\n"
         "                    nframe, (unsigned long long)sub, (unsigned long long)cpu,\n"
         "                    (unsigned long long)be);\n"
         "        }\n"
         "    }\n"
         "    {   /* MONTEZUMA_TEXTRACK: prove the table is fed from real lifecycle\n"
         "         * events on the ARM64 target (once at frame 2, then every 600). */\n"
         "        if (textrack_on() && (nframe == 2 || (nframe % 600) == 0)) {\n"
         "            uint32_t ne=0, mx=0, co=0;\n"
         "            mz_tex_stats(&ne, &mx, &co);\n"
         "            fprintf(stderr, \"[textrack] frame=%u entries=%u max_id=%u collisions=%u\\n\",\n"
         "                    nframe, ne, mx, co);\n"
         "        }\n"
         "    }\n"
         "    if (!g_fb_va) return;",
         "[textrack] frame=%u entries=%u",
         "d3d8 textrack stats", dry, changes)

    print(("DRY-RUN: " if dry else "") +
          f"{sum(1 for c in changes if c)} change(s), "
          f"{sum(1 for c in changes if not c)} error(s)")
    if any(not c for c in changes):
        sys.exit(1)


if __name__ == "__main__":
    main()
