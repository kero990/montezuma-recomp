#!/usr/bin/env python3
"""mk_vk_shaders.py - turn a vkprobe capture into a Vulkan SPIR-V cache.

Usage:
  python3 tools/mk_vk_shaders.py --dir vk_shaders --out vk_shaders.bin \
      [--glslang glslangValidator]

The probe writes one `<key>.vert` / `<key>.frag` pair and one manifest line per
distinct generated shader program:

  <key16> <vs_sm2_hex> <ps_sm2_hex> fvf=<fvf_hex>

This tool compiles the GLSL with glslang (Vulkan 1.0 target) and writes the
little-endian cache read by the `vk` backend:

  "MZVKSHD1" | u32 count | count x { u64 key, u32 vs_len, u32 ps_len,
                                     u8 vs[vs_len], u8 ps[ps_len] }

`key` is copied verbatim from the manifest; the backend recomputes the same key
from the SM2 bytes the game generates at run time, so an unchanged shader is a
cache hit.  Adding new shaders means extending the manifest and re-running this
tool - no game rebuild and no Vulkan headers in the default build.
"""
import argparse
import pathlib
import struct
import subprocess
import sys
import tempfile

MAGIC = b"MZVKSHD1"


def parse_manifest(path):
    out = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        f = line.split()
        if len(f) < 3:
            continue
        try:
            key = int(f[0], 16)
            bytes.fromhex(f[1])
            bytes.fromhex(f[2])
        except ValueError:
            continue
        out[key] = line
    return out


def compile_spv(glslang, src, dst, stage):
    # glslang infers the stage from the extension; keep .vert/.frag names.
    cmd = [glslang, "-V", "--target-env", "vulkan1.0", str(src), "-o", str(dst)]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise RuntimeError("%s: %s" % (stage, r.stderr.decode("utf-8", "replace").strip()))
    data = dst.read_bytes()
    if len(data) < 4 or len(data) % 4:
        raise RuntimeError("%s: not aligned SPIR-V" % stage)
    return data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="vk_shaders", help="probe output directory")
    ap.add_argument("--out", default="vk_shaders.bin", help="cache file to write")
    ap.add_argument("--manifest", default=None, help="manifest path (default: <dir>/manifest.txt)")
    ap.add_argument("--glslang", default="glslangValidator", help="glslang executable")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    d = pathlib.Path(a.dir)
    manifest = pathlib.Path(a.manifest) if a.manifest else d / "manifest.txt"
    if not manifest.exists():
        print("ERROR: no manifest at %s (run with MONTEZUMA_RENDER_BACKEND=vkprobe first)" % manifest)
        return 2
    entries = parse_manifest(manifest)
    if not entries:
        print("ERROR: manifest has no usable lines")
        return 2

    records = []
    with tempfile.TemporaryDirectory(prefix="mzvkspv_") as tmp:
        tmp = pathlib.Path(tmp)
        for key in sorted(entries):
            vert = d / ("%016x.vert" % key)
            frag = d / ("%016x.frag" % key)
            if not vert.exists() or not frag.exists():
                print("skip %016x: missing GLSL" % key)
                continue
            try:
                vs = compile_spv(a.glslang, vert, tmp / "v.spv", "VS")
                ps = compile_spv(a.glslang, frag, tmp / "p.spv", "PS")
            except (RuntimeError, OSError) as e:
                print("skip %016x: %s" % (key, e))
                continue
            records.append((key, vs, ps))
            print("%016x  VS %6d B  PS %6d B" % (key, len(vs), len(ps)))

    if not records:
        print("ERROR: no shaders compiled")
        return 2
    blob = bytearray(MAGIC)
    blob += struct.pack("<I", len(records))
    for key, vs, ps in records:
        blob += struct.pack("<QII", key, len(vs), len(ps))
        blob += vs
        blob += ps
    if a.dry_run:
        print("DRY-RUN: %d pairs, %d bytes" % (len(records), len(blob)))
        return 0
    pathlib.Path(a.out).write_bytes(blob)
    print("wrote %s: %d pairs, %d bytes" % (a.out, len(records), len(blob)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
