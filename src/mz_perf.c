/*
 * mz_perf.c - see mz_perf.h.
 *
 * clock_gettime(CLOCK_MONOTONIC) is available on Linux, Android (bionic) and
 * macOS/iOS 10.12+, all of which this port targets.  On anything else the
 * instrumentation compiles to a no-op rather than breaking the build.
 */
#include "mz_perf.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int mz_perf_enabled;

#if defined(CLOCK_MONOTONIC)
#define MZ_PERF_HAVE_CLOCK 1
#else
#define MZ_PERF_HAVE_CLOCK 0
#endif

static uint64_t g_acc[MZ_PERF_SLOTS];
static uint64_t g_last_frame;
static uint32_t g_window_frames;
static uint32_t g_every = 120;

void mz_perf_init(void) {
    const char *v = getenv("MONTEZUMA_PERF");
    mz_perf_enabled = (v && *v && v[0] != '0') && MZ_PERF_HAVE_CLOCK;
    if (!mz_perf_enabled) return;
    v = getenv("MONTEZUMA_PERF_EVERY");
    if (v && *v) {
        long n = strtol(v, NULL, 10);
        if (n > 0 && n <= 100000) g_every = (uint32_t)n;
    }
    fprintf(stderr, "[perf] on: report every %u frames "
                    "(backend=GPU/vk draw, cpu=CPU raster, present=blit/readback)\n",
            g_every);
}

uint64_t mz_perf_now(void) {
#if MZ_PERF_HAVE_CLOCK
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    return 0;
#endif
}

void mz_perf_add(int slot, uint64_t ns) {
    if ((unsigned)slot < MZ_PERF_SLOTS) g_acc[slot] += ns;
}

void mz_perf_count(int slot, uint64_t n) { mz_perf_add(slot, n); }

void mz_perf_frame(uint32_t frame_no) {
    uint64_t now, wall, backend, cpu, present, draws, submits, logic, render;
    double ms, fps;

    if (!mz_perf_enabled) return;
    (void)frame_no;
    now = mz_perf_now();
    if (g_last_frame) g_acc[MZ_PERF_FRAME] += now - g_last_frame;
    g_last_frame = now;
    ++g_window_frames;
    if (g_window_frames < g_every) return;

    ms = 1000000.0;
    wall     = g_acc[MZ_PERF_FRAME];
    backend  = g_acc[MZ_PERF_BACKEND];
    cpu      = g_acc[MZ_PERF_CPU];
    present  = g_acc[MZ_PERF_PRESENT];
    draws    = g_acc[MZ_PERF_DRAWS];
    submits  = g_acc[MZ_PERF_SUBMITS];
    /* A backend may fall back to the CPU rasteriser, so MZ_PERF_CPU is a
     * subset of MZ_PERF_BACKEND there.  Only the larger of the two is the
     * time actually spent rendering; subtracting both would double count. */
    render = backend > cpu ? backend : cpu;
    logic  = wall > render + present ? wall - render - present : 0;
    fps    = wall ? (double)g_window_frames * 1000000000.0 / (double)wall : 0.0;
    fprintf(stderr,
            "[perf] %u frames  %.2f ms/frame (%.1f fps) | "
            "logic %.2f backend %.2f (cpu %.2f) present %.2f ms/f | "
            "draws %.0f/f submits %.0f/f\n",
            g_window_frames,
            wall / ms / (double)g_window_frames,
            fps,
            logic / ms / (double)g_window_frames,
            backend / ms / (double)g_window_frames,
            cpu / ms / (double)g_window_frames,
            present / ms / (double)g_window_frames,
            (double)draws / (double)g_window_frames,
            (double)submits / (double)g_window_frames);
    for (int i = 0; i < MZ_PERF_SLOTS; ++i) g_acc[i] = 0;
    g_window_frames = 0;
}
