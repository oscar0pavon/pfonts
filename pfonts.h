#ifndef PFONTS_H
#define PFONTS_H

#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include <stddef.h>
#include <stdint.h>

typedef struct PUV{
    float x;
    float y;
}PUV;

typedef struct PColor{
  GLfloat r;
  GLfloat g;
  GLfloat b;
} PColor;

/* Font loading.
 *
 * pfonts_load_font() is CPU only: it reads the file, initializes stb_truetype
 * and computes the metrics, so cell sizes can be queried before a window
 * exists. It does NOT need a current GL context.
 *
 * pfonts_init() creates the shader and the glyph atlas texture and DOES need a
 * current GL context. Call it after the context is created.
 *
 * Returns 1 on success, 0 on failure. */
int pfonts_load_font(const char* font_path, float pixel_height);

void pfonts_init();

void pfonts_shutdown();

/* Metrics, in pixels, valid right after pfonts_load_font(). */
float pfonts_get_cell_width();
float pfonts_get_cell_height();
float pfonts_get_ascent();
float pfonts_get_descent();
float pfonts_get_line_gap();

/* Advance width of a single codepoint. Wide characters (CJK) report roughly
 * twice the cell width. */
float pfonts_get_glyph_advance(uint32_t codepoint);

/* Number of terminal cells a codepoint occupies (0, 1 or 2). */
int pfonts_get_glyph_cell_width(uint32_t codepoint);

/* Text drawing. Any Unicode codepoint is accepted; glyphs are rasterized and
 * cached in the atlas the first time they are seen.
 *
 * x is the pen position and baseline_y is the baseline, so the top of a
 * terminal row at row_y draws at baseline_y = row_y + pfonts_get_ascent(). */
void pfonts_draw_glyph(uint32_t codepoint, PColor color, float x,
                       float baseline_y);

/* Draws a UTF-8 string and returns the pen x position after the last glyph. */
float pfonts_draw_text(const char* utf8_text, PColor color, float x,
                       float baseline_y);

/* Batching. Every glyph between begin and end goes into a single quad stream
 * with the shader and atlas bound once, which matters when drawing a whole
 * terminal screen. pfonts_draw_glyph() works outside a batch too. */
void pfonts_begin_text();
void pfonts_end_text();

void pfonts_draw_rect(PColor color,  float x, float y, float width, float height);

void pfonts_set_ortho_projection(float width, float height);

/* Legacy fixed 16x16 grid bitmap font path, kept for callers that supply their
 * own font image instead of a TTF. */
void pfonts_draw_char(uint8_t character, PColor color, float x, float y,
                  float width, float height);

void pfonts_load_image_data(const char* image_data, int width, int height);

void pfonts_generate_texture(GLuint* texture, const char* image_data, int width, int height);

void pfonts_generate_texture_gray(GLuint* texture, const char* image_data, int width, int height);

extern GLuint pfont_texture_id;

#endif
