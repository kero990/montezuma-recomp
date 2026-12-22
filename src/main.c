/*
 * main.c - native launch driver for the Montezuma recompilation.
 *
 * Runs the lifted 32-bit PE on win32hle (based/64-bit mode), with a D3D8 shim
 * that turns the game's Direct3D 8 calls into host rendering. No Wine, no
 * 32-bit runtime: the guest is 32-bit *semantics* in uint32_t; the host is
 * whatever architecture this is compiled for (x86_64 / aarch64 / loongarch64).
 *
 * Bring-up order (HLE_BOOT_PERMISSIVE=1, the default):
 *   1. permissive IAT bind -> unknown imports become self-naming stubs
 *   2. run until the first call that is still unimplemented
 *   3. implement it, repeat. HLE_D3D8TRACE=1 logs every D3D8 method the game uses.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

#include "win32hle.h"
#include "host.h"
#include "pe_loader.h"
#include "montezuma_jmp.h"
#include "eh32.h"
#include "mz_platform.h"
#include "mz_perf.h"

#if defined(__ANDROID__) || defined(MZ_IOS)
/* Android: SDLActivity loads libmain.so and dlsym()s "SDL_main".  iOS: SDL
 * provides main() (UIKit's run loop) and calls SDL_main.  The header renames
 * main() for those two platforms only; desktop entry points are unchanged. */
#include <SDL2/SDL_main.h>
#endif

/* D3D8 shim, implemented in d3d8.c */
void hle_d3d8_init(void);
/* crash backtrace, implemented in crash_trace.c */
void crash_trace_install(void);

/* The game opens "Data\\Gfx\\Loading.jpg" - a path with no drive letter, which
 * win32hle resolves against the host's cwd (see hle_path.c). A Win32 game's
 * cwd is its install directory, so the driver has to reproduce that: chdir to
 * the EXE's directory and map C: there too, for the paths that do carry one.
 * Getting this wrong is not a load failure anyone reports directly - the game
 * just says "Unable to load Loading.jpg Texture" and exits. */
static void enter_game_dir(const char *exe) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", exe);
    char *slash = strrchr(buf, '/');
    if (slash) *slash = 0;
    else snprintf(buf, sizeof buf, ".");
    if (chdir(buf) != 0) {
        fprintf(stderr, "[montezuma] chdir(%s) failed: %s\n", buf, strerror(errno));
        return;
    }
    hle_set_drive('C', ".");
    fprintf(stderr, "[montezuma] cwd=%s (C: mapped here)\n", buf);
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "usage: %s <path/to/TheTreasuresofMontezuma.exe> [game args...]\n"
        "\n"
        "The EXE's directory becomes the process cwd and guest C: (the game\n"
        "opens Data\\... relative to it). Put the EXE next to Data/ and bass.dll.\n"
        "\n"
        "Diagnostics:\n"
        "  HLE_FILETRACE=1         log every file the guest opens and how it resolved\n"
        "  HLE_BOOT_PERMISSIVE=1   bind unknown imports to self-naming stubs (default)\n"
        "  HLE_D3D8TRACE=1         log every D3D8 method the game calls\n"
        "  HLE_D3DTRACE=1          log the DX6 layer (if used)\n"
        "  MONTEZUMA_GL=1          use the OpenGL backend (default: software then GL)\n", argv0);
}

/* A missed indirect jump landing inside a lifted body is either a C++ EH
 * handler continuation (try the EH frames, ebp-checked) or a guest setjmp
 * longjmp. Give the EH frames first refusal, then fall back to the jmp pads. */
static int eh_jump_combined(uint32_t va) {
    if (recomp_eh_find(va, g_ebp)) {
        recomp_eh_jump(va);          /* longjmps into the body, does not return */
    }
    return recomp_jmp_resume(va);
}

/* The guest's UI hit test (0x55BEE0 and its nine siblings) found a control.
 * Say which one, and where the cursor was, so a click can be traced from the
 * host's input to the control it reached. MONTEZUMA_HITTRACE=1 turns it on. */
void recomp_hit_probe(uint32_t id, uint32_t ctrl) {
    static int on = -1;
    if (on < 0) on = getenv("MONTEZUMA_HITTRACE") != NULL;
    if (!on) return;
    int mx = 0, my = 0;
    hle_input_position(&mx, &my);
    fprintf(stderr, "[hit] idx=%u ctrl=0x%08X at %d,%d\n", (unsigned)id, ctrl, mx, my);
}

#ifndef MONTEZUMA_VERSION
#define MONTEZUMA_VERSION "dev"
#endif

int main(int argc, char **argv) {
#if !defined(__ANDROID__) && !defined(MZ_IOS)
    if (argc < 2) { usage(argv[0]); return 64; }
#else
    /* Android: make the fprintf(stderr, ...) diagnostics visible in logcat.
     * iOS: redirect stderr to Documents/montezuma.log. The stage markers let
     * a device with no debugger report how far startup got before a crash. */
    fprintf(stderr, "[stage] main entered\n");
    mz_platform_log_init();
#endif
    fprintf(stderr, "[stage] after log init\n");
    fprintf(stderr, "[montezuma] version %s\n", MONTEZUMA_VERSION);

    /* Mobile and arm64 desktop: the CPU rasteriser cannot keep up on these
     * machines (aarch64 boards were measured at 1-5 fps with the default
     * backend), so use the Vulkan 1.0 backend by default there.  An explicit
     * MONTEZUMA_RENDER_BACKEND / MONTEZUMA_GL still wins, and a missing or
     * broken Vulkan device falls back to the CPU rasteriser as before. */
#if defined(__ANDROID__) || defined(MZ_IOS) || \
    (defined(__linux__) && (defined(__aarch64__) || defined(__arm__)))
    if (!getenv("MONTEZUMA_RENDER_BACKEND") && !getenv("MONTEZUMA_GL"))
        setenv("MONTEZUMA_RENDER_BACKEND", "vk", 0);
#endif

    mz_perf_init();

    /* Register every Win32 shim, then the D3D8 layer. Order matters: d3d8
     * overwrites the pseudo-module so GetProcAddress("Direct3DCreate8") works. */
    recomp_host_init();
    fprintf(stderr, "[stage] host init done\n");
    crash_trace_install();
    fprintf(stderr, "[stage] crash handler installed\n");
    /* A missed indirect jump that lands on a continuation inside a lifted body
     * is the guest's longjmp (0x592040) returning into it; hand it to the
     * landing pads the patched functions install. See src/montezuma_jmp.h. */
    eh32_init();
    recomp_eh_jump_hook = eh_jump_combined;
    hle_d3d8_init();

    /* Rendering backend selection (set before the guest creates its window):
     *  - default (0): the D3D8 shim rasterises into a guest framebuffer and
     *    publishes it through hle_gdi_window_surface; screen.c presents it via
     *    SDL_RenderCopy (GPU-accelerated on Linux = OpenGL). Simplest path,
     *    use it first to prove the whole game logic chain works.
     *  - MONTEZUMA_GL=1: hle_screen_gl=1 makes screen.c create an
     *    SDL_WINDOW_OPENGL with no renderer; the D3D8 backend then creates the
     *    GL context on hle_screen_sdl_window() and draws textured quads in GL.
     */
    if (getenv("MONTEZUMA_GL")) {
        const char *v = getenv("MONTEZUMA_GL");
        hle_screen_gl = (v[0] == '2') ? 2 : 1;   /* 1 = OpenGL, 2 = Vulkan */
    } else {
        /* The Vulkan backend presents straight to the window, so the SDL
         * window must be created with SDL_WINDOW_VULKAN.  Without it
         * SDL_Vulkan_CreateSurface() fails and every frame would have to be
         * read back to the CPU for the software presenter. */
        const char *be = getenv("MONTEZUMA_RENDER_BACKEND");
        if (be && !strcmp(be, "vk")) hle_screen_gl = 2;
    }

    /* HLE_TRACE=1 logs every HLE shim as it is dispatched (win32hle's own
     * dispatcher prints the name). The D3D8 layer has its own HLE_D3D8TRACE,
     * which is finer: it shows arguments and results. */
    if (getenv("HLE_TRACE")) win32hle_trace = 1;

    /* Resolve the game EXE before opening any window.  Desktop returns
     * argv[1] unchanged; Android/iOS ship no game data, so the first run asks
     * the user to import it (Android: system folder picker, which pauses the
     * activity -- doing this before the SDL window / Vulkan surface exists
     * avoids having to recreate the surface afterwards). */
    const char *game_exe;
    {
        const char *exe;
        fprintf(stderr, "[stage] resolving game EXE\n");
        exe = mz_platform_game_exe(argc > 1 ? argv[1] : NULL);
        fprintf(stderr, "[stage] game EXE resolved: %s\n", exe ? exe : "(none)");
        if (!exe) {
            fprintf(stderr, "[montezuma] no game data (see docs/BUILD-MOBILE.md)\n");
            return 1;
        }
        game_exe = exe;
    }

    /* Interactive window, opened by default. Requiring SDL_VIDEODRIVER to be
     * set was wrong: on a desktop it is *unset* and SDL picks x11/wayland by
     * itself, so no window was ever created. The shim still rendered into the
     * guest framebuffer and the game simply looked hung -- no window, no
     * input, one core busy. Headless is now something you ask for:
     * MONTEZUMA_WINDOW=0, SDL_VIDEODRIVER=dummy/offscreen, or no display
     * server at all (ssh, CI). */
    {
        const char *vd = getenv("SDL_VIDEODRIVER");
        const char *wenv = getenv("MONTEZUMA_WINDOW");
        int want_window = !(wenv && (!*wenv || !strcmp(wenv, "0")));
        if (vd && (!strcmp(vd, "dummy") || !strcmp(vd, "offscreen") || !strcmp(vd, "headless")))
            want_window = 0;
        /* Android defines __linux__ too, but has no DISPLAY/WAYLAND_DISPLAY:
         * SDL_VIDEODRIVER=android always has a window (SDLActivity's surface).
         * Without this exclusion the whole window/renderer setup was skipped
         * on phones, the game ran headless and the screen stayed black while
         * the music played.  iOS is not __linux__ and never hits this. */
#if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(MZ_IOS)
        /* An explicit MONTEZUMA_WINDOW=1 wins: let SDL try and report the real
         * error instead of silently running headless with only audio. */
        if (!vd && !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")
            && !(wenv && !strcmp(wenv, "1")))
            want_window = 0;                 /* nothing to open the window on */
#endif
        if (want_window) {
            /* This game has no cursor sprite of its own: it draws no 32x32 quad
             * anywhere in the frame, and loads no RT_CURSOR resource. It asks
             * USER32 for the pointer instead (LoadCursorA / SetCursor /
             * ShowCursor) and lets Windows draw it, so the window must show the
             * guest's cursor rather than assume the game paints one. The hook
             * also honours ShowCursor(FALSE): the count going negative hides
             * the pointer, exactly as on Windows. */
            hle_screen_cursor_hook = hle_cursor_shown;
            /* SDL's pointer barrier is invalid on Xvfb (XFixesCreatePointerBarrier
             * rejects it) and absolute mouse input is what a UI needs here. */
            hle_screen_confine(0);
            if (hle_screen_open("The Treasures of Montezuma (recomp)", 0, 0) != 0)
                fprintf(stderr, "[montezuma] window open failed; continuing headless\n");
        }
    }

    {
        const char *exe = game_exe;
        const char *permissive;
        int rc;
        if (!exe || !*exe) {
            fprintf(stderr, "[montezuma] no game data (see docs/BUILD-MOBILE.md)\n");
            return 1;
        }
        enter_game_dir(exe);
        permissive = getenv("HLE_BOOT_PERMISSIVE");
        rc = (permissive && !strcmp(permissive, "0"))
           ? recomp_host_boot(exe)
           : recomp_host_boot_permissive(exe);
        if (rc) {
            fprintf(stderr, "[montezuma] boot failed (%d)\n", rc);
            return rc;
        }
    }
    fprintf(stderr, "[montezuma] entry=0x%08X, running\n", recomp_host_entry());
    return (int)recomp_host_run();
}
