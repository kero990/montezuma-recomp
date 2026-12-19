/*
 * mz_perf.c - see mz_perf.h.
 *
 * clock_gettime(CLOCK_MONOTONIC) is available on Linux, Android (bionic) and
 * macOS/iOS 10.12+, all of which this port targets.  On anything else the
 * instrumentation compiles to a no-op rather than breaking the build.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   /* nanosleep / clock_gettime with -std=c11 */
#endif
#include "mz_perf.h"
/* The sampling profiler hooks the win32hle shim table; standalone host tests
 * (test_vk_offscreen) compile mz_perf.c without vendor/win32hle on the
 * include path, so fall back to a no-op profiler there. */
#if defined(__has_include)
# if __has_include("win32hle.h")
#  include "win32hle.h"
#  define MZ_PERF_HAVE_HLE 1
# endif
#endif
#ifndef MZ_PERF_HAVE_HLE
#define MZ_PERF_HAVE_HLE 0
#endif

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>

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

/* ------------------------------------------------------------------ */
/* Sampling profiler for the lifted guest code (MONTEZUMA_PROFILE=1)    */
/* ------------------------------------------------------------------ */
/* The lifted translation is ~430 straight-line -O0 translation units and
 * dominates frame time in game (the render backend is a couple of ms).  A
 * background thread samples g_cur_func -- the VA of the lifted function
 * currently executing -- every millisecond and reports the hottest guest
 * functions every few seconds.  The VAs are identical on every platform, so
 * a report from an arm64 board maps straight onto the same translation units
 * as one taken on x86_64.  Diagnostics only. */
#if MZ_PERF_HAVE_HLE
extern uint32_t g_cur_func;

#define MZ_PROF_CAP 8192
static struct { uint32_t va; uint64_t n; } g_prof[MZ_PROF_CAP];
static uint64_t g_prof_total;
static volatile int g_prof_on;

static void prof_record(uint32_t va) {
    uint32_t h = (va * 2654435761u) & (MZ_PROF_CAP - 1);
    uint32_t probes = 0;
    while (probes++ < MZ_PROF_CAP) {
        if (g_prof[h].va == va) { ++g_prof[h].n; return; }
        if (!g_prof[h].va) { g_prof[h].va = va; g_prof[h].n = 1; return; }
        h = (h + 1) & (MZ_PROF_CAP - 1);
    }
}

static void prof_dump(void) {
    static uint64_t top[32 * 2];
    uint32_t i, n = 0;
    if (!g_prof_total) return;
    for (i = 0; i < MZ_PROF_CAP; ++i) {
        uint32_t j;
        if (!g_prof[i].va) continue;
        if (n == 32 && g_prof[i].n <= top[31 * 2 + 1]) continue;
        j = n < 32 ? n++ : 31;
        while (j > 0 && top[(j - 1) * 2 + 1] < g_prof[i].n) {
            top[j * 2] = top[(j - 1) * 2];
            top[j * 2 + 1] = top[(j - 1) * 2 + 1];
            --j;
        }
        top[j * 2] = g_prof[i].va;
        top[j * 2 + 1] = g_prof[i].n;
    }
    fprintf(stderr, "[prof] %llu samples; hottest functions (guest VA or shim name: share)",
            (unsigned long long)g_prof_total);
    for (i = 0; i < n && i < 12; ++i) {
        uint32_t k = (uint32_t)top[i * 2];
        if (k & 0x80000000u) {
            const char *nm = hle_shim_name_at((int)(k & 0x7FFFFFFFu));
            fprintf(stderr, " %s:%.1f%%", nm ? nm : "?", 
                    100.0 * (double)top[i * 2 + 1] / (double)g_prof_total);
        } else {
            fprintf(stderr, " %08X:%.1f%%", (unsigned)k,
                    100.0 * (double)top[i * 2 + 1] / (double)g_prof_total);
        }
    }
    fprintf(stderr, "\n");
    for (i = 0; i < MZ_PROF_CAP; ++i) g_prof[i].va = 0, g_prof[i].n = 0;
    g_prof_total = 0;
}

static void *prof_thread(void *arg) {
    struct timespec ts = { 0, 1000000 };   /* 1 ms */
    uint64_t since = 0;
    (void)arg;
    while (g_prof_on) {
        int shim;
        uint32_t va;
        nanosleep(&ts, NULL);
        shim = hle_in_shim_main;
        va = g_cur_func;
        if (shim >= 0) { prof_record(0x80000000u | (uint32_t)shim); ++g_prof_total; }
        else if (va) { prof_record(va); ++g_prof_total; }
        if (++since >= 5000) { prof_dump(); since = 0; }
    }
    return NULL;
}

static void prof_start(void) {
    pthread_t th;
    if (!getenv("MONTEZUMA_PROFILE")) return;
    hle_shim_timing = 1;        /* shim_entry then tracks hle_in_shim_main */
    hle_mark_main_thread();     /* the game loop runs on this thread */
    g_prof_on = 1;
    if (pthread_create(&th, NULL, prof_thread, NULL) == 0)
        pthread_detach(th);
    else
        g_prof_on = 0;
}
#else
static void prof_start(void) {}
#endif

void mz_perf_init(void) {
    const char *v = getenv("MONTEZUMA_PERF");
    prof_start();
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
