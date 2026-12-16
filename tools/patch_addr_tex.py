#!/usr/bin/env python3
"""
patch_addr_tex.py - route B step 4: complete the trace digest + texture-handle table.

From an r11 tree, this:
  1. adds texaddu/texaddrv[2] to mz_draw_state_t (d3d8_render.h)
  2. fills them in draw_tri's command assembly (montezuma_d3d8.c)
  3. hashes + dumps them in the trace backend (mz_trace.c)
  4. emits ADDRESSU/V into sampler_state and fixes the reversed shim semantics
     (d3d8_rs_map.h/.c)
  5. installs mz_tex_handle.h/.c (guest VA -> resource id table) and adds the
     .c to CMakeLists MAIN_SOURCES

Idempotent: every edit is guarded by a marker; files are byte-compared.
Line endings preserved (all touched files are LF).
Usage: python patch_addr_tex.py [--dry-run]   (works from work/, source/, source/tools/)
"""
import argparse
import pathlib
import shutil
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


def install(name, dry, changes):
    # Source copy may sit beside this script or already be in src/.
    src = next((d / name for d in (HERE, HERE.parent, SRC) if (d / name).exists()), None)
    dst = SRC / name
    if src is None and dst.exists():
        print(f"  [{name}] present in tree, no source copy -> keep")
        return
    if src is None:
        print(f"  [{name}] ERROR: source not found", file=sys.stderr)
        changes.append(False)
        return
    same_path = src.resolve() == dst.resolve()
    if dst.exists():
        same = dst.read_bytes() == src.read_bytes()
        print(f"  [{name}] present ({'identical' if same else 'DIFFERS -> overwrite'})")
        if not same and not same_path:
            changes.append(True)
    else:
        print(f"  [{name}] install")
        changes.append(True)
    if not dry and not same_path:
        shutil.copyfile(src, dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    dry = args.dry_run
    changes = []

    # 1. state struct: add texaddu/texaddrv with the semantic note
    edit(SRC / "d3d8_render.h",
         "    uint32_t texlin[2];               /* D3DTEXF_LINEAR on min/mag for the stage */\n"
         "    uint32_t srcblend, dstblend, alphablend;",
         "    uint32_t texlin[2];               /* D3DTEXF_LINEAR on min/mag for the stage */\n"
         "    /* Texture address mode, raw D3DTADDRESS_* value from SetTextureStageState.\n"
         "     * NOTE: the CPU raster's addr_coord interprets these as 2/4=CLAMP,\n"
         "     * 3=MIRROR, everything else=WRAP -- which is the reverse of the standard\n"
         "     * D3D8 enum (2=MIRROR, 3=CLAMP).  We record the raw guest value here and\n"
         "     * let d3d8_rs_map convert it to the D3D9 sampler value that reproduces the\n"
         "     * CPU raster's actual sampling.  See the comment there. */\n"
         "    uint32_t texaddu[2], texaddrv[2];\n"
         "    uint32_t srcblend, dstblend, alphablend;",
         "uint32_t texaddu[2], texaddrv[2];",
         "render.h +address fields", dry, changes)

    # 2. command assembly fills the two fields
    edit(SRC / "montezuma_d3d8.c",
         "        cmd.st.alphaarg2[i]= d->alphaarg2[i];\n"
         "        cmd.st.texlin[i]   = d->texlin[i];\n"
         "    }",
         "        cmd.st.alphaarg2[i]= d->alphaarg2[i];\n"
         "        cmd.st.texlin[i]   = d->texlin[i];\n"
         "        cmd.st.texaddu[i]  = d->texaddu[i];\n"
         "        cmd.st.texaddrv[i] = d->texaddrv[i];\n"
         "    }",
         "cmd.st.texaddu[i]  = d->texaddu[i];",
         "d3d8.c fill address", dry, changes)

    # 3a. trace digest hashes them
    edit(SRC / "mz_trace.c",
         "        hash_u32(&h, s->texlin[i]);\n"
         "    }",
         "        hash_u32(&h, s->texlin[i]);\n"
         "        hash_u32(&h, s->texaddu[i]); hash_u32(&h, s->texaddrv[i]);\n"
         "    }",
         "hash_u32(&h, s->texaddu[i]);",
         "trace digest +address", dry, changes)

    # 3b. trace full dump prints them
    edit(SRC / "mz_trace.c",
         '            fprintf(o, " st=(texop=%u/%u alphaop=%u/%u blend=%u/%u/%u "\n'
         '                       "at=%u/%u z=%u/%u/%u cull=%u tf=0x%08x)",',
         '            fprintf(o, " st=(texop=%u/%u alphaop=%u/%u blend=%u/%u/%u "\n'
         '                       "at=%u/%u z=%u/%u/%u cull=%u tf=0x%08x "\n'
         '                       "lin=%u/%u addu=%u/%u addr=%u/%u)",',
         '"lin=%u/%u addu=%u/%u addr=%u/%u)"',
         "trace dump fmt +address", dry, changes)

    edit(SRC / "mz_trace.c",
         "                    s->cull, s->texfactor);\n"
         "        }",
         "                    s->cull, s->texfactor,\n"
         "                    s->texlin[0], s->texlin[1], s->texaddu[0], s->texaddu[1],\n"
         "                    s->texaddrv[0], s->texaddrv[1]);\n"
         "        }",
         "s->texaddrv[0], s->texaddrv[1]);",
         "trace dump args +address", dry, changes)

    # 4a. header: D3D9 address enum
    edit(SRC / "d3d8_rs_map.h",
         "/* ---- D3DTEXTUREFILTERTYPE ---- */\n"
         "enum { MZ_TEXF_POINT = 1, MZ_TEXF_LINEAR = 2 };",
         "/* ---- D3DTEXTUREADDRESS (public D3D9 values for sampler_state[][]) ---- */\n"
         "enum {\n"
         "    MZ_TEXA_WRAP    = 1,\n"
         "    MZ_TEXA_MIRROR  = 2,\n"
         "    MZ_TEXA_CLAMP   = 3,\n"
         "    MZ_TEXA_BORDER  = 4\n"
         "};\n\n"
         "/* ---- D3DTEXTUREFILTERTYPE ---- */\n"
         "enum { MZ_TEXF_POINT = 1, MZ_TEXF_LINEAR = 2 };",
         "MZ_TEXA_BORDER  = 4",
         "map.h +address enum", dry, changes)

    # 4b. header: gap list update
    edit(SRC / "d3d8_rs_map.h",
         "/* ---- Gaps found during the 2026-12-13 audit (NOT yet in mz_draw_state_t) ----\n"
         " *\n"
         " *  - texture address modes (d->texaddu / d->texaddrv) are used by our CPU\n"
         " *    raster but are absent from mz_draw_state_t, so neither trace nor the\n"
         " *    bridge currently observes them.  They must be added before a GPU\n"
         " *    backend can claim pixel parity on CLAMP/MIRROR changes.\n"
         " *  - `texture` is our guest VA of the texture surface; kit's\n"
         " *    HostD9Draw.sampler_texture[] wants a *resource id*.  A texture-handle\n"
         " *    translation table is required (shim-layer work).\n"
         " */\n"
         "#define MZ_ABBRIDGE_KNOWN_GAPS 2",
         "/* ---- Known gaps ----\n"
         " *\n"
         " *  RESOLVED 2026-12-14: texture address modes (d->texaddu/texaddrv) are now\n"
         " *  in mz_draw_state_t, hashed by the trace backend, and emitted into\n"
         " *  sampler_state[][ADDRESSU/ADDRESSV] by mz_rs_emit().  See the semantic\n"
         " *  note in mz_rs_emit: the shim's mode values are deliberately reversed\n"
         " *  from the standard D3D8 enum, so conversion is not a plain copy.\n"
         " *\n"
         " *  OPEN: `texture` is our guest COM-object VA of an IDirect3DTexture8;\n"
         " *  kit's HostD9Draw.sampler_texture[] wants a *resource id*.  A texture-\n"
         " *  handle translation table is required (shim-layer work).  See\n"
         " *  mz_tex_handle.h for the interface.\n"
         " */\n"
         "#define MZ_ABBRIDGE_KNOWN_GAPS 1",
         "#define MZ_ABBRIDGE_KNOWN_GAPS 1",
         "map.h gap list", dry, changes)

    # 4c. impl: shim_addr_to_sampler helper
    edit(SRC / "d3d8_rs_map.c",
         "static void put(uint32_t *rs, uint8_t *set, uint32_t slot, uint32_t v) {\n"
         "    if (rs)  rs[slot]  = v;\n"
         "    if (set) set[slot] = 1;\n"
         "}",
         "static void put(uint32_t *rs, uint8_t *set, uint32_t slot, uint32_t v) {\n"
         "    if (rs)  rs[slot]  = v;\n"
         "    if (set) set[slot] = 1;\n"
         "}\n\n"
         "/* Convert the shim's raw address-mode value into the D3D9 sampler enum.\n"
         " *\n"
         " * The CPU raster's addr_coord() (montezuma_d3d8.c) interprets the value as:\n"
         " *   2 or 4 -> CLAMP,  3 -> MIRROR,  everything else -> WRAP.\n"
         " * That is the REVERSE of the standard D3D8 D3DTEXTUREADDRESS enum\n"
         " * (1=WRAP, 2=MIRROR, 3=CLAMP, 4=BORDER) for the 2/3 cases.  A GPU backend\n"
         " * must reproduce what the CPU raster actually does, not what the guest\n"
         " * nominally asked for, so mirror the shim's behaviour here byte-for-byte. */\n"
         "static uint32_t shim_addr_to_sampler(uint32_t mode) {\n"
         "    if (mode == 2 || mode == 4) return MZ_TEXA_CLAMP;\n"
         "    if (mode == 3)              return MZ_TEXA_MIRROR;\n"
         "    return MZ_TEXA_WRAP;                       /* 1 and anything else */\n"
         "}",
         "static uint32_t shim_addr_to_sampler(uint32_t mode)",
         "map.c helper", dry, changes)

    # 4d. impl: emit address into sampler_state
    edit(SRC / "d3d8_rs_map.c",
         "            sampler_state[s][MZ_SAMP_MIPFILTER] = MZ_TEXF_POINT;",
         "            sampler_state[s][MZ_SAMP_MIPFILTER] = MZ_TEXF_POINT;\n"
         "            sampler_state[s][MZ_SAMP_ADDRESSU] = shim_addr_to_sampler(st->texaddu[s]);\n"
         "            sampler_state[s][MZ_SAMP_ADDRESSV] = shim_addr_to_sampler(st->texaddrv[s]);\n"
         "            sampler_state[s][MZ_SAMP_ADDRESSW] = MZ_TEXA_WRAP;  /* 2D: never used */",
         "shim_addr_to_sampler(st->texaddu[s])",
         "map.c emit address", dry, changes)

    # 5. texture handle table files
    install("mz_tex_handle.h", dry, changes)
    install("mz_tex_handle.c", dry, changes)

    # 6. CMake: add mz_tex_handle.c after mz_vtx_repack.c
    cmake = ROOT / "CMakeLists.txt"
    text = read(cmake)
    nl = "\r\n" if "\r\n" in text else "\n"
    marker = 'src/mz_tex_handle.c'
    if marker in text:
        print("  [cmake +mz_tex_handle.c] already applied")
    else:
        anchor = '    "${CMAKE_SOURCE_DIR}/src/mz_vtx_repack.c"' + nl
        if anchor not in text:
            print("  [cmake +mz_tex_handle.c] ERROR: anchor not found", file=sys.stderr)
            changes.append(False)
        else:
            print("  [cmake +mz_tex_handle.c] apply")
            changes.append(True)
            if not dry:
                # anchor already supplies the .../src/ prefix; append the bare filename.
                write(cmake, text.replace(anchor, anchor + '    "${CMAKE_SOURCE_DIR}/src/mz_tex_handle.c"' + nl, 1))

    print(("DRY-RUN: " if dry else "") +
          f"{sum(1 for c in changes if c)} change(s), "
          f"{sum(1 for c in changes if not c)} error(s)")
    if any(not c for c in changes):
        sys.exit(1)


if __name__ == "__main__":
    main()
