#include "pfonts.h"
#include <math.h>
#include "shader.h"
#include "truetype.h"

GLuint pfont_texture_id;

/* Set between pfonts_begin_text() and pfonts_end_text(): the GL state and the
 * quad stream are open, so glyphs only emit vertices. */
static int pfonts_is_batching = 0;

void pfonts_set_ortho_projection(float width, float height){


    glLoadIdentity();

    //2D projection where 0,0 is top-left and width,height is bottom-right
    float left = 0.0f;
    float right = (float)width; //window's width
    float bottom = (float)height; //window's height
    float top = 0.0f;
    float near = -1.0f; // Near clipping plane
    float far = 1.0f;   // Far clipping plane

    glOrtho(left, right, bottom, top, near, far);

}

void pfonts_draw_rect(PColor color,  float x, float y, float width, float height){
    glColor4f(color.r, color.g, color.b,1.f); 

    glBegin(GL_QUADS);
        glVertex3f(x, y,-1);
        glVertex3f(x + width, y,-1);
        glVertex3f(x + width, y + height,-1);
        glVertex3f(x, y + height,-1);
    glEnd();
}

void pfonts_draw_char(uint8_t character, PColor color, float x, float y,
                  float width, float height) {

  float char_x = character % 16;
  float char_y = floor((float)character / 16);

  float char_size_x = 32.f / 512.f;
  float char_size_y = 32.f / 512.f;

  PUV uv1;
  PUV uv2;
  PUV uv3;
  PUV uv4;

  // button left
  uv1.x = char_x * char_size_x;
  uv1.y = char_y * char_size_y;

  // button right
  uv2.x = (char_x + 1) * char_size_x;
  uv2.y = char_y * char_size_y;

  // top right
  uv3.x = (char_x + 1) * char_size_x;
  uv3.y = (char_y + 1) * char_size_y;

  // top left
  uv4.x = char_x * char_size_x;
  uv4.y = (char_y + 1) * char_size_y;

  glEnable(GL_BLEND);
  glEnable(GL_TEXTURE_2D);

  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

  glBindTexture(GL_TEXTURE_2D, pfont_texture_id);


  glColor3f(color.r, color.g, color.b);

  glBegin(GL_QUADS);
  glTexCoord2f(uv1.x, uv1.y);
  glVertex2f(x, y);
  glTexCoord2f(uv2.x, uv2.y);
  glVertex2f(x + width, y);
  glTexCoord2f(uv3.x, uv3.y);
  glVertex2f(x + width, y + height);
  glTexCoord2f(uv4.x, uv4.y);
  glVertex2f(x, y + height);
  glEnd();

  glDisable(GL_TEXTURE_2D);

  glDisable(GL_BLEND);
}

static void pfonts_bind_text_state(){
  glUseProgram(pfonts_shader);

  glEnable(GL_TEXTURE_2D);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

  glBindTexture(GL_TEXTURE_2D, pfonts_atlas.texture_id);
}

static void pfonts_unbind_text_state(){
  glDisable(GL_TEXTURE_2D);
  glDisable(GL_BLEND);

  glUseProgram(0);
}

void pfonts_begin_text(){
  if (pfonts_is_batching)
    return;

  pfonts_atlas_upload(&pfonts_atlas);

  pfonts_bind_text_state();

  glBegin(GL_QUADS);

  pfonts_is_batching = 1;
}

void pfonts_end_text(){
  if (!pfonts_is_batching)
    return;

  glEnd();

  pfonts_unbind_text_state();

  pfonts_is_batching = 0;
}

/* Emits the two triangles' worth of vertices for one glyph. The caller owns the
 * surrounding glBegin/glEnd. */
static void pfonts_emit_glyph_quad(const PFontsGlyphInfo* glyph, PColor color,
                                   float x, float baseline_y){
  /* stb_truetype offsets are already top left origin and y down, matching the
   * ortho projection, so they are added to the pen position as they come. */
  float x0 = floorf(x + glyph->x_offset + 0.5f);
  float y0 = floorf(baseline_y + glyph->y_offset + 0.5f);
  float x1 = x0 + (float)glyph->bitmap_width;
  float y1 = y0 + (float)glyph->bitmap_height;

  glColor4f(color.r, color.g, color.b, 1.f);

  glTexCoord2f(glyph->u0, glyph->v0);
  glVertex2f(x0, y0);

  glTexCoord2f(glyph->u1, glyph->v0);
  glVertex2f(x1, y0);

  glTexCoord2f(glyph->u1, glyph->v1);
  glVertex2f(x1, y1);

  glTexCoord2f(glyph->u0, glyph->v1);
  glVertex2f(x0, y1);
}

/* U+2580..U+259F are defined as exact fractions of the character cell, and a
 * font's outlines never land on the cell boundary exactly: at a 9 pixel cell
 * FiraCode's full block inks about 8.84 pixels, so tiled blocks show a seam
 * down every join. They are drawn as rectangles snapped to the cell instead,
 * which is what a solid bar in a TUI is supposed to look like.
 *
 * Each entry is up to two rectangles in cell fractions (x0, y0, x1, y1) with y
 * measured down from the top of the cell, plus the alpha for the shades. */
typedef struct PFontsBlockElement {
  float rects[2][4];
  int rect_count;
  float alpha;
} PFontsBlockElement;

#define E8 0.125f

static int pfonts_get_block_element(uint32_t codepoint,
                                    PFontsBlockElement* out) {
  static const PFontsBlockElement elements[] = {
      /* 2580 upper half */ {{{0, 0, 1, .5f}}, 1, 1},
      /* 2581 lower 1/8 */  {{{0, 7 * E8, 1, 1}}, 1, 1},
      /* 2582 lower 2/8 */  {{{0, 6 * E8, 1, 1}}, 1, 1},
      /* 2583 lower 3/8 */  {{{0, 5 * E8, 1, 1}}, 1, 1},
      /* 2584 lower half */ {{{0, 4 * E8, 1, 1}}, 1, 1},
      /* 2585 lower 5/8 */  {{{0, 3 * E8, 1, 1}}, 1, 1},
      /* 2586 lower 6/8 */  {{{0, 2 * E8, 1, 1}}, 1, 1},
      /* 2587 lower 7/8 */  {{{0, 1 * E8, 1, 1}}, 1, 1},
      /* 2588 full block */ {{{0, 0, 1, 1}}, 1, 1},
      /* 2589 left 7/8 */   {{{0, 0, 7 * E8, 1}}, 1, 1},
      /* 258A left 6/8 */   {{{0, 0, 6 * E8, 1}}, 1, 1},
      /* 258B left 5/8 */   {{{0, 0, 5 * E8, 1}}, 1, 1},
      /* 258C left half */  {{{0, 0, 4 * E8, 1}}, 1, 1},
      /* 258D left 3/8 */   {{{0, 0, 3 * E8, 1}}, 1, 1},
      /* 258E left 2/8 */   {{{0, 0, 2 * E8, 1}}, 1, 1},
      /* 258F left 1/8 */   {{{0, 0, 1 * E8, 1}}, 1, 1},
      /* 2590 right half */ {{{.5f, 0, 1, 1}}, 1, 1},
      /* 2591 light shade */{{{0, 0, 1, 1}}, 1, .25f},
      /* 2592 medium shade*/{{{0, 0, 1, 1}}, 1, .5f},
      /* 2593 dark shade */ {{{0, 0, 1, 1}}, 1, .75f},
      /* 2594 upper 1/8 */  {{{0, 0, 1, 1 * E8}}, 1, 1},
      /* 2595 right 1/8 */  {{{7 * E8, 0, 1, 1}}, 1, 1},
      /* 2596 lower left */ {{{0, .5f, .5f, 1}}, 1, 1},
      /* 2597 lower right */{{{.5f, .5f, 1, 1}}, 1, 1},
      /* 2598 upper left */ {{{0, 0, .5f, .5f}}, 1, 1},
      /* 2599 all but UR */ {{{0, 0, .5f, 1}, {0, .5f, 1, 1}}, 2, 1},
      /* 259A UL and LR */  {{{0, 0, .5f, .5f}, {.5f, .5f, 1, 1}}, 2, 1},
      /* 259B all but LR */ {{{0, 0, 1, .5f}, {0, 0, .5f, 1}}, 2, 1},
      /* 259C all but LL */ {{{0, 0, 1, .5f}, {.5f, 0, 1, 1}}, 2, 1},
      /* 259D upper right */{{{.5f, 0, 1, .5f}}, 1, 1},
      /* 259E UR and LL */  {{{.5f, 0, 1, .5f}, {0, .5f, .5f, 1}}, 2, 1},
      /* 259F all but UL */ {{{.5f, 0, 1, 1}, {0, .5f, 1, 1}}, 2, 1},
  };

  if (codepoint < 0x2580 || codepoint > 0x259F)
    return 0;

  *out = elements[codepoint - 0x2580];

  return 1;
}

/* Emits one cell aligned rectangle, sampling the atlas' opaque patch so it can
 * share the glyph batch and shader. */
static void pfonts_emit_block_element(const PFontsBlockElement* element,
                                      PColor color, float x, float baseline_y) {
  float cell_left = floorf(x + 0.5f);
  float cell_top = floorf(baseline_y - pfonts_get_ascent() + 0.5f);
  float cell_width = pfonts_get_cell_width();
  float cell_height = pfonts_get_cell_height();

  glColor4f(color.r, color.g, color.b, element->alpha);

  for (int i = 0; i < element->rect_count; i++) {
    const float* rect = element->rects[i];

    /* Rounded off the cell origin, so a fraction of 1 lands exactly on the
     * next cell's edge and neighbouring blocks meet with no seam. */
    float x0 = cell_left + floorf(rect[0] * cell_width + 0.5f);
    float y0 = cell_top + floorf(rect[1] * cell_height + 0.5f);
    float x1 = cell_left + floorf(rect[2] * cell_width + 0.5f);
    float y1 = cell_top + floorf(rect[3] * cell_height + 0.5f);

    glTexCoord2f(pfonts_atlas.white_u, pfonts_atlas.white_v);
    glVertex2f(x0, y0);
    glTexCoord2f(pfonts_atlas.white_u, pfonts_atlas.white_v);
    glVertex2f(x1, y0);
    glTexCoord2f(pfonts_atlas.white_u, pfonts_atlas.white_v);
    glVertex2f(x1, y1);
    glTexCoord2f(pfonts_atlas.white_u, pfonts_atlas.white_v);
    glVertex2f(x0, y1);
  }
}

void pfonts_draw_glyph(uint32_t codepoint, PColor color, float x,
                       float baseline_y){

  PFontsBlockElement element;

  if (pfonts_get_block_element(codepoint, &element)) {
    if (pfonts_is_batching) {
      pfonts_emit_block_element(&element, color, x, baseline_y);
      return;
    }

    pfonts_atlas_upload(&pfonts_atlas);
    pfonts_bind_text_state();

    glBegin(GL_QUADS);
    pfonts_emit_block_element(&element, color, x, baseline_y);
    glEnd();

    pfonts_unbind_text_state();
    return;
  }

  PFontsGlyphInfo* glyph = pfonts_atlas_get_glyph(&pfonts_atlas, codepoint);

  if (!glyph || glyph->bitmap_width == 0)
    return;

  if (pfonts_is_batching) {
    /* A newly cached glyph cannot be uploaded inside glBegin/glEnd, so close
     * the quad stream, push the atlas, and reopen it. */
    if (pfonts_atlas.is_dirty) {
      PFontsGlyphInfo glyph_copy = *glyph;

      glEnd();
      pfonts_atlas_upload(&pfonts_atlas);
      glBindTexture(GL_TEXTURE_2D, pfonts_atlas.texture_id);
      glBegin(GL_QUADS);

      pfonts_emit_glyph_quad(&glyph_copy, color, x, baseline_y);
      return;
    }

    pfonts_emit_glyph_quad(glyph, color, x, baseline_y);
    return;
  }

  PFontsGlyphInfo glyph_copy = *glyph;

  pfonts_atlas_upload(&pfonts_atlas);

  pfonts_bind_text_state();

  glBegin(GL_QUADS);
  pfonts_emit_glyph_quad(&glyph_copy, color, x, baseline_y);
  glEnd();

  pfonts_unbind_text_state();
}

/* Minimal UTF-8 decoder: returns the codepoint and advances *text past it. */
static uint32_t pfonts_utf8_next(const char** text){
  const unsigned char* bytes = (const unsigned char*)*text;
  unsigned char first = bytes[0];

  int extra;
  uint32_t codepoint;

  if (first < 0x80) {
    *text += 1;
    return first;
  } else if ((first & 0xE0) == 0xC0) {
    extra = 1;
    codepoint = first & 0x1F;
  } else if ((first & 0xF0) == 0xE0) {
    extra = 2;
    codepoint = first & 0x0F;
  } else if ((first & 0xF8) == 0xF0) {
    extra = 3;
    codepoint = first & 0x07;
  } else {
    *text += 1;
    return 0xFFFD;
  }

  for (int i = 1; i <= extra; i++) {
    if ((bytes[i] & 0xC0) != 0x80) {
      /* Truncated sequence, consume what was valid and report it as invalid. */
      *text += i;
      return 0xFFFD;
    }

    codepoint = (codepoint << 6) | (bytes[i] & 0x3F);
  }

  *text += extra + 1;

  return codepoint;
}

float pfonts_draw_text(const char* utf8_text, PColor color, float x,
                       float baseline_y){
  if (!utf8_text)
    return x;

  int was_batching = pfonts_is_batching;

  if (!was_batching)
    pfonts_begin_text();

  const char* cursor = utf8_text;
  float pen_x = x;

  while (*cursor) {
    uint32_t codepoint = pfonts_utf8_next(&cursor);

    pfonts_draw_glyph(codepoint, color, pen_x, baseline_y);

    pen_x += pfonts_get_glyph_advance(codepoint);
  }

  if (!was_batching)
    pfonts_end_text();

  return pen_x;
}

void pfonts_generate_texture_gray(GLuint* texture, const char* image_data, int width, int height) {
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);

    // CRITICAL: stbt_truetype outputs 1 byte per pixel. 
    // If your width is not a multiple of 4, OpenGL will misread rows without this.
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1); 

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // Use GL_LUMINANCE for both internal format and data format.
    // This tells OpenGL that each byte in image_data is a single grayscale value.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0, GL_LUMINANCE,
                 GL_UNSIGNED_BYTE, image_data);
}

void pfonts_generate_texture(GLuint* texture, const char* image_data, int width, int height){

  glGenTextures(1, texture);

  glBindTexture(GL_TEXTURE_2D, *texture);

  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);


  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, image_data);
}


void pfonts_load_image_data(const char* image_data, int width, int height){

  pfonts_generate_texture(&pfont_texture_id, image_data, width, height);

}
