/*
 * mz_vk_backend.h - D3D8 shim adapter for the Vulkan 1.0 offscreen backend.
 *
 * Installed from hle_d3d8_init().  Two modes are selected by
 * MONTEZUMA_RENDER_BACKEND:
 *
 *   vkprobe  observe-only.  For every distinct generated VS/PS pair, dump the
 *            Vulkan GLSL and a manifest line, then hand the triangle to the
 *            CPU raster so the picture is unchanged.  No Vulkan required.
 *   vk       render on the GPU.  Loads a precompiled SPIR-V cache produced
 *            from the probe output (tools/mk_vk_shaders.py), renders each
 *            frame offscreen and composites the result into the shim's back
 *            buffer.  Draws without a cached shader fall back to the CPU.
 *
 * Shader cache file format (little-endian, no padding):
 *
 *   "MZVKSHD1" (8 bytes) | u32 count
 *   count x { u64 key, u32 vs_len, u32 ps_len, u8 vs[vs_len], u8 ps[ps_len] }
 *
 * `key` is mz_sg_program_key() over the generated SM2 bytes.  The cache is a
 * plain file so new shaders can be added without rebuilding the game.
 */
#ifndef MZ_VK_BACKEND_H
#define MZ_VK_BACKEND_H

#ifdef __cplusplus
extern "C" {
#endif

/* Call once after the D3D8 shim and the render registry are installed. */
void mz_vk_backend_init(void);

/* 1 when a Vulkan-backed mode was selected (used to enable texture bookkeeping). */
int mz_vk_backend_active(void);

#ifdef __cplusplus
}
#endif
#endif /* MZ_VK_BACKEND_H */
