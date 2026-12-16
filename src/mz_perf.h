/*
 * mz_perf.h - opt-in, low-overhead frame timing for the port.
 *
 * Why this exists: "it feels slower" cannot guide an optimisation pass.  The
 * port has three very different costs -- lifted guest code (-O0), the render
 * backend (CPU rasteriser or Vulkan), and presentation (readback + SDL blit) --
 * and only a per-frame split tells us which one to attack.
 *
 * Disabled by default: the only cost on a normal run is one int load and a
 * branch at each instrumentation point.  Enable with MONTEZUMA_PERF=1; the
 * report is printed every MONTEZUMA_PERF_EVERY frames (default 120).
 */
#ifndef MZ_PERF_H
#define MZ_PERF_H

#include <stdint.h>

enum {
    MZ_PERF_BACKEND = 0,   /* ns inside the active backend's draw callback */
    MZ_PERF_CPU     = 1,   /* ns inside the CPU rasteriser fallback */
    MZ_PERF_PRESENT = 2,   /* ns in present() + guest framebuffer -> SDL blit */
    MZ_PERF_FRAME   = 3,   /* ns of wall time between publish_frame() calls */
    MZ_PERF_DRAWS   = 4,   /* count: triangles submitted */
    MZ_PERF_SUBMITS = 5,   /* count: vkQueueSubmit + fence wait round trips */
    MZ_PERF_SLOTS   = 6
};

/* 0 unless MONTEZUMA_PERF is set.  Guards every instrumentation site. */
extern int mz_perf_enabled;

void     mz_perf_init(void);
uint64_t mz_perf_now(void);
void     mz_perf_add(int slot, uint64_t ns);
void     mz_perf_count(int slot, uint64_t n);
/* Call once per publish_frame(); prints and resets the window periodically. */
void     mz_perf_frame(uint32_t frame_no);

#endif /* MZ_PERF_H */
