/*
 * mz_trace.h - observe-only backend for the D3D8 presentation abstraction.
 *
 * The trace backend dumps every mz_draw_cmd_t and then forwards the command
 * to the registered CPU fallback, so enabling it never changes what is on
 * screen.  It exists to prove the command stream is complete before a real
 * GPU backend is written, and to provide a canonical per-frame digest that a
 * later Metal/Vulkan backend can be checked against.
 *
 * Enable at runtime with:  MONTEZUMA_RENDER_BACKEND=trace
 * Optional knobs:
 *   MONTEZUMA_TRACE_OUT=<path>   write here instead of stderr
 *   MONTEZUMA_TRACE_FRAMES=<n>   only dump the first n frames (default 3)
 *   MONTEZUMA_TRACE_DRAWS=<n>    global cap on dumped draws (default 2000)
 *   MONTEZUMA_TRACE_FULL=1       dump all vertices + full state per draw
 *   MONTEZUMA_TRACE_HASH=1       print a canonical FNV-1a digest per frame
 */
#ifndef MZ_TRACE_H
#define MZ_TRACE_H

#include "d3d8_render.h"

/* Install the trace backend if, and only if, MONTEZUMA_RENDER_BACKEND=trace.
 * Safe to call more than once; subsequent calls are no-ops. */
void mz_trace_init(void);

#endif /* MZ_TRACE_H */
