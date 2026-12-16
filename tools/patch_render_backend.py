#!/usr/bin/env python3
"""Add the game-independent D3D8 presentation abstraction (route B step 1).

Idempotent: every edit is guarded by a marker. Safe to re-run.
  python tools/patch_render_backend.py            # apply
  python tools/patch_render_backend.py --dry-run  # check only
"""
import argparse
import hashlib
import pathlib
import shutil
import sys

_HERE = pathlib.Path(__file__).resolve().parent
_CANDIDATES = [
    _HERE / "montezuma-arm64-source" / "source",   # run from work/
    _HERE.parent,                                   # run from source/tools/
    _HERE,                                          # run from source/
]
ROOT = next((p for p in _CANDIDATES if (p / "src" / "montezuma_d3d8.c").exists()), None)
if ROOT is None:
    print("ERROR: cannot locate source tree (need src/montezuma_d3d8.c)", file=sys.stderr)
    sys.exit(2)
D3D8 = ROOT / "src" / "montezuma_d3d8.c"
CMAKE = ROOT / "CMakeLists.txt"
HDR = ROOT / "src" / "d3d8_render.h"
IMPL = ROOT / "src" / "d3d8_render.c"

MARK_INCLUDE = '#include "d3d8_render.h"'
MARK_FALLBACK = "static void cpu_draw_adapter(void *ctx, const mz_draw_cmd_t *cmd)"
MARK_WRAPPER = "static void draw_tri(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex)"
MARK_FRAME = "mz_render_frame(nframe);"
MARK_PRESENT = "if (!mz_render_present())"
MARK_CMAKE = '"${CMAKE_SOURCE_DIR}/src/d3d8_render.c"'


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()[:16]


def read_keep_nl(path):
    """Read text with newlines preserved (newline='' stops Python translating
    CRLF to LF). The r8 tree has LF in .c files but CRLF in CMakeLists.txt; a
    silent rewrite of all line endings would turn a 9-hunk patch into 2174. """
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write_keep_nl(path, text):
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def apply(path, old, new, marker, label, dry, changes):
    text = read_keep_nl(path)
    nl = "\r\n" if "\r\n" in text else "\n"
    # Anchors are written with \n; adapt to the file's own line ending so CRLF
    # files (CMakeLists.txt) match without rewriting their line endings.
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    dry = args.dry_run
    changes = []

    print(f"root: {ROOT}")
    for p in (HDR, IMPL, D3D8, CMAKE):
        if not p.exists():
            print(f"missing: {p}", file=sys.stderr)
            return 2

    text = D3D8.read_text(encoding="utf-8")

    # 1. include
    text = apply(D3D8,
        '#include "win32hle.h"\n#include "recomp_types.h"\n',
        '#include "win32hle.h"\n#include "recomp_types.h"\n#include "d3d8_render.h"\n',
        MARK_INCLUDE, "include header", dry, changes)

    # 2. per-draw primitive type global, next to g_drawfn
    text = apply(D3D8,
        'static const char *g_drawfn = "?";\n',
        'static const char *g_drawfn = "?";\n'
        'static uint32_t g_cur_prim = 0;    /* D3DPT_* of the draw in flight, for render cmds */\n',
        'static uint32_t g_cur_prim = 0;', "draw-type global", dry, changes)

    # 3. rename the raster body draw_tri -> draw_tri_cpu (only the definition)
    text = apply(D3D8,
        'static void draw_tri(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex) {\n'
        '    if (!g_fb_va) return;\n',
        'static void draw_tri_cpu(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex) {\n'
        '    if (!g_fb_va) return;\n',
        'static void draw_tri_cpu(', "rename raster body", dry, changes)

    # 4. insert CPU adapter + new dispatching draw_tri just before draw_vertices
    adapter = r'''
/* ---- presentation abstraction: CPU fallback + command emitter ---------- */
/* The CPU adapter unpacks a command back into the original raster call. It
 * is the only place that knows guest device pointers; GPU backends never see
 * them. Fields are copied by value so the caller can build the cmd on stack. */
static void cpu_draw_adapter(void *ctx, const mz_draw_cmd_t *cmd) {
    (void)ctx;
    if (!cmd || !cmd->device) return;
    vtx_t a, b, c;
    memcpy(&a, &cmd->v[0], sizeof a);
    memcpy(&b, &cmd->v[1], sizeof b);
    memcpy(&c, &cmd->v[2], sizeof c);
    draw_tri_cpu((d3d_dev_t *)cmd->device, a, b, c, cmd->st.texture);
}

/* Emit one triangle command. Vertices are the raw FVF-derived values (before
 * the fixed-function transform); a GPU backend applies mvp itself, while the
 * CPU adapter lets draw_tri_cpu do the transform exactly as before. */
static void draw_tri(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex) {
    static int cpu_registered;
    if (!cpu_registered) {
        cpu_registered = 1;
        mz_render_set_cpu_draw(cpu_draw_adapter, NULL);
    }
    if (d->mvp_dirty) dev_update_mvp(d);
    mz_draw_cmd_t cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.device    = d;
    cmd.prim_type = g_cur_prim;
    memcpy(cmd.mvp, d->mvp, sizeof cmd.mvp);
    cmd.vp_x = d->vp_x;  cmd.vp_y = d->vp_y;
    cmd.vp_w = d->vp_w;  cmd.vp_h = d->vp_h;
    cmd.vp_minz = d->vp_minz;  cmd.vp_maxz = d->vp_maxz;
    memcpy(&cmd.v[0], &a, sizeof a);
    memcpy(&cmd.v[1], &b, sizeof b);
    memcpy(&cmd.v[2], &c, sizeof c);
    cmd.st.texture   = tex;
    cmd.st.fvf       = d->fvf;
    for (int i = 0; i < 2; i++) {
        cmd.st.texop[i]    = d->texop[i];
        cmd.st.texarg1[i]  = d->texarg1[i];
        cmd.st.texarg2[i]  = d->texarg2[i];
        cmd.st.alphaop[i]  = d->alphaop[i];
        cmd.st.alphaarg1[i]= d->alphaarg1[i];
        cmd.st.alphaarg2[i]= d->alphaarg2[i];
        cmd.st.texlin[i]   = d->texlin[i];
    }
    cmd.st.srcblend   = d->srcblend;
    cmd.st.dstblend   = d->dstblend;
    cmd.st.alphablend = d->alphablend;
    cmd.st.alphatest  = d->alphatest;
    cmd.st.alpharef   = d->alpharef;
    cmd.st.alphafunc  = d->alphafunc;
    cmd.st.zenable    = d->zenable;
    cmd.st.zwrite     = d->zwrite;
    cmd.st.zfunc      = d->zfunc;
    cmd.st.cull       = d->cull;
    cmd.st.texfactor  = d->texfactor;
    mz_render_submit(&cmd);
}

'''
    text = apply(D3D8,
        'static void draw_vertices(uint32_t obj, uint32_t type, uint32_t start, uint32_t count,',
        adapter + 'static void draw_vertices(uint32_t obj, uint32_t type, uint32_t start, uint32_t count,',
        MARK_FALLBACK, "insert CPU adapter + emitter", dry, changes)

    # 5. set g_cur_prim in the two draw paths
    text = apply(D3D8,
        '    uint32_t tex = d->cur_tex;\n    int step = (type==D3DPT_TRIANGLELIST)?3:',
        '    uint32_t tex = d->cur_tex;\n    g_cur_prim = type;\n    int step = (type==D3DPT_TRIANGLELIST)?3:',
        '    g_cur_prim = type;\n    int step = (type==D3DPT_TRIANGLELIST)?3:', "prim in draw_vertices", dry, changes)
    text = apply(D3D8,
        '    uint32_t tex=d->cur_tex;\n    {   /* per-frame triangle accounting',
        '    uint32_t tex=d->cur_tex;\n    g_cur_prim = type;\n    {   /* per-frame triangle accounting',
        '    g_cur_prim = type;\n    {   /* per-frame triangle accounting', "prim in indexed draw", dry, changes)

    # 6. frame hook in publish_frame: run before the g_fb_va early return so a
    #    GPU backend still gets frame events, plus a stats diagnostic.
    text = apply(D3D8,
        'static void publish_frame(void) {\n'
        '    static uint32_t nframe;\n'
        '    if (!g_fb_va) return;\n'
        '    nframe++;\n',
        'static void publish_frame(void) {\n'
        '    static uint32_t nframe;\n'
        '    nframe++;\n'
        '    mz_render_frame(nframe);\n'
        '    {   /* MONTEZUMA_RENDER_STATS=1 dumps abstraction counters each frame. */\n'
        '        static int stats_on = -1;\n'
        '        if (stats_on < 0) stats_on = getenv("MONTEZUMA_RENDER_STATS") != NULL;\n'
        '        if (stats_on) {\n'
        '            uint64_t sub, cpu, be;\n'
        '            mz_render_stats(&sub, &cpu, &be);\n'
        '            fprintf(stderr, "[render] frame=%u submit=%llu cpu=%llu backend=%llu\\n",\n'
        '                    nframe, (unsigned long long)sub, (unsigned long long)cpu,\n'
        '                    (unsigned long long)be);\n'
        '        }\n'
        '    }\n'
        '    if (!g_fb_va) return;\n',
        MARK_FRAME, "frame hook", dry, changes)

    # 7. present hook: GPU backend can present itself, otherwise keep SDL blit
    text = apply(D3D8,
        '    hle_gdi_window_surface((uint8_t *)hle_ptr(g_fb_va), g_fb_w, g_fb_h, g_fb_pitch, 32);\n',
        '    if (!mz_render_present())\n'
        '        hle_gdi_window_surface((uint8_t *)hle_ptr(g_fb_va), g_fb_w, g_fb_h, g_fb_pitch, 32);\n',
        MARK_PRESENT, "present hook", dry, changes)

    # 8. CMake source list
    text = apply(CMAKE,
        '    "${CMAKE_SOURCE_DIR}/src/montezuma_d3d8.c"\n',
        '    "${CMAKE_SOURCE_DIR}/src/montezuma_d3d8.c"\n'
        '    "${CMAKE_SOURCE_DIR}/src/d3d8_render.c"\n',
        MARK_CMAKE, "CMake source", dry, changes)

    if not dry:
        D3D8.write_text(text, encoding="utf-8") if False else None  # written per-edit above
    print("\nchanges:", sum(1 for c in changes if c), "applied,",
          sum(1 for c in changes if not c), "already present")
    if all(changes):
        print("d3d8.c sha256:", sha(D3D8))
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
