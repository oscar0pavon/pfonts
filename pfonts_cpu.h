#ifndef PFONTS_CPU_H
#define PFONTS_CPU_H

#include "pfonts.h"

/* CPU rendering backend: draws into a plain pixel buffer instead of GL, using
 * the same glyph atlas as opengl.c (rasterizing is already CPU-only - see
 * truetype.c) but skipping the GL texture upload entirely, since a CPU draw
 * reads atlas->data directly.
 *
 * Use this INSTEAD of pfonts_init()/pfonts_draw_glyph()/pfonts_draw_rect(),
 * never alongside them - both backends read pfonts_atlas but only one should
 * be driving a frame. */

/* CPU counterpart to pfonts_init(): builds the glyph atlas without creating
 * any shader or GL texture, so it needs no GL context. Call after
 * pfonts_load_font(), same as pfonts_init(). */
void pfonts_cpu_init();

void pfonts_cpu_shutdown();

/* Points every pfonts_cpu_draw_*() call at a destination buffer until the
 * next call to this. pixels is packed 0xAARRGGBB per 32-bit word (alpha is
 * written as 0xFF and otherwise ignored by the compositor), row-major,
 * top-left origin - matching wl_shm's WL_SHM_FORMAT_XRGB8888 exactly, so a
 * buffer from pway_shm_get_buffer() can be passed straight through. stride
 * is in pixels (words), not bytes, matching pway_shm_get_buffer()'s stride
 * divided by 4. */
void pfonts_cpu_set_target(uint32_t* pixels, int width, int height, int stride);

/* No batching state to open/close on this backend - every draw call is
 * already a single composite. Present for API parity with the GL backend so
 * a caller that toggles backends doesn't need an #ifdef around these. */
void pfonts_cpu_begin_text();
void pfonts_cpu_end_text();

void pfonts_cpu_draw_rect(PColor color, float x, float y, float width,
                          float height);

void pfonts_cpu_draw_glyph(uint32_t codepoint, PColor color, float x,
                           float baseline_y);

#endif
