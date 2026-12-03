/* GPU recorder: a rasterizer backend (raster.h) that records screen-space primitives, render
 * state, clears and texture uploads into a command stream in memory, and hands the stream to
 * the host at Present. The browser host executes it with WebGPU (host/web/gpu.js).
 *
 * The stream is a sequence of 32-bit words. Each command starts with its code:
 *   GPU_TARGET   color_addr w h format depth_id
 *   GPU_CLEAR    x0 y0 x1 y1 flags(1 colour, 2 depth, 4 stencil) argb z(float bits) stencil
 *   GPU_TEXTURE  id generation levels, then per level: w h and w*h ARGB words
 *   GPU_DRAW     topology first count scissor(x0 y0 x1 y1), GPU_PIPELINE_WORDS pipeline words,
 *                R_MAX_TEX texture ids, GPU_UNIFORM_WORDS uniform words, program key
 *                (0: the fixed-function texture stages)
 *   GPU_PRESENT  color_addr w h format
 *   GPU_PROGRAM  key nbytes, then the WGSL text padded to whole words: a pixel shader
 *   GPU_UPLOAD   color_addr w h format, then w*h ARGB words: the guest's pixels for a target
 *   GPU_READBACK color_addr w h format host_ptr pitch flag_ptr: the executor writes the
 *                target's pixels to host_ptr in the target's format, then sets *flag_ptr to 1
 * Vertices are GPU_VERTEX_FLOATS floats each, in a separate array (see gpu.c). */
#ifndef ANIMUS_GPU_H
#define ANIMUS_GPU_H

#include <stdint.h>

#include "raster.h"

enum { GPU_TARGET = 1, GPU_CLEAR = 2, GPU_TEXTURE = 3, GPU_DRAW = 4, GPU_PRESENT = 5, GPU_UPLOAD = 6, GPU_READBACK = 7, GPU_PROGRAM = 8 };
enum { GPU_TRIANGLES = 0, GPU_LINES = 1, GPU_POINTS = 2 };

#define GPU_VERTEX_FLOATS 32
#define GPU_PIPELINE_WORDS 16
#define GPU_STAGE_WORDS 16
#define GPU_UNIFORM_WORDS (12 + R_MAX_TEX * GPU_STAGE_WORDS + 32)   /* ... then 8 pixel shader constants */

/* Receives a finished stream. The words and vertices are valid until the call returns. */
typedef void (*GpuFlush)(const uint32_t *cmds, uint32_t nwords, const float *verts, uint32_t nverts);

extern const RBackend gpu_backend;

/* Sends recorded commands to `flush` (NULL: the browser's executor). */
void gpu_set_flush(GpuFlush flush);

/* Installs the recorder as the backend when the host can execute it: in the browser, when the
 * page has a WebGPU device. Returns 1 when installed. */
int gpu_install(void);

#endif
