#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "truetype.h"
#include "pfonts.h"
#include "shader.h"

#define PFONTS_ATLAS_START_SIZE 512
#define PFONTS_ATLAS_MAX_SIZE 4096

/* Drawn when the font has no glyph for a codepoint. */
#define PFONTS_REPLACEMENT_CODEPOINT 0xFFFD

/* A font at one pixel height: the outlines, the metrics derived from them and
 * the atlas they rasterize into. Sizes are separate fonts because a glyph is
 * rasterized at the size it is drawn at, and scaling a rasterized glyph is
 * what makes enlarged text blurry. */
struct PFontsFont {
  stbtt_fontinfo info;
  unsigned char* buffer; /* stb points into this, it must outlive info */
  int is_loaded;

  float scale;

  float ascent;
  float descent;
  float line_gap;
  float cell_width;
  float cell_height;

  PFontsAtlas atlas;
};

/* The font pfonts_load_font() fills, so the common single size case needs no
 * handle and no cleanup. */
static PFontsFont pfonts_default_font;

static PFontsFont* pfonts_current_font = &pfonts_default_font;

PFontsAtlas* pfonts_atlas = &pfonts_default_font.atlas;

#define E8 0.125f

int pfonts_get_block_element(uint32_t codepoint, PFontsBlockElement* out) {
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

/* stb's scaling regularly lands a hair above a whole pixel (10.000001 for a
 * 10 pixel advance), and a plain ceilf() would then add a full pixel to every
 * cell. Anything within a small tolerance of an exact pixel counts as exact. */
static float pfonts_ceil_pixels(float value) {
  return ceilf(value - 0.03f);
}

static unsigned int pfonts_hash_codepoint(uint32_t codepoint) {
  /* Knuth multiplicative hash, codepoints are dense so any spread works. */
  return (unsigned int)(codepoint * 2654435761u);
}

/* Finds the slot holding `codepoint`, or the free slot where it belongs. */
static PFontsGlyphInfo* pfonts_atlas_find_slot(PFontsAtlas* atlas,
                                               uint32_t codepoint) {
  unsigned int mask = (unsigned int)atlas->glyphs_capacity - 1;
  unsigned int index = pfonts_hash_codepoint(codepoint) & mask;

  for (int probe = 0; probe < atlas->glyphs_capacity; probe++) {
    PFontsGlyphInfo* glyph = &atlas->glyphs[index];

    if (!glyph->is_used || glyph->codepoint == codepoint) {
      return glyph;
    }

    index = (index + 1) & mask;
  }

  return NULL;
}

static int pfonts_atlas_grow_table(PFontsAtlas* atlas) {
  int new_capacity = atlas->glyphs_capacity * 2;

  PFontsGlyphInfo* old_glyphs = atlas->glyphs;
  int old_capacity = atlas->glyphs_capacity;

  PFontsGlyphInfo* new_glyphs =
      (PFontsGlyphInfo*)calloc(new_capacity, sizeof(PFontsGlyphInfo));

  if (!new_glyphs) {
    printf("pfonts: can't allocate glyph table\n");
    return 0;
  }

  atlas->glyphs = new_glyphs;
  atlas->glyphs_capacity = new_capacity;

  for (int i = 0; i < old_capacity; i++) {
    if (!old_glyphs[i].is_used)
      continue;

    PFontsGlyphInfo* slot =
        pfonts_atlas_find_slot(atlas, old_glyphs[i].codepoint);

    *slot = old_glyphs[i];
  }

  free(old_glyphs);

  return 1;
}

/* Reserves a `width` x `height` region, advancing the shelf packer.
 * Returns 0 when the atlas is full. */
static int pfonts_atlas_pack(PFontsAtlas* atlas, int width, int height,
                             int* out_x, int* out_y) {
  if (width > atlas->width)
    return 0;

  if (atlas->pen_x + width > atlas->width) {
    atlas->pen_x = 0;
    atlas->pen_y += atlas->row_height + 1;
    atlas->row_height = 0;
  }

  if (atlas->pen_y + height > atlas->height)
    return 0;

  *out_x = atlas->pen_x;
  *out_y = atlas->pen_y;

  atlas->pen_x += width + 1;

  if (height > atlas->row_height)
    atlas->row_height = height;

  return 1;
}

/* Reserves a small fully opaque patch and remembers the UV of its centre. */
static void pfonts_atlas_reserve_white(PFontsAtlas* atlas) {
  const int size = 4;
  int x, y;

  if (!pfonts_atlas_pack(atlas, size, size, &x, &y))
    return;

  for (int row = 0; row < size; row++)
    memset(&atlas->data[(y + row) * atlas->width + x], 255, size);

  atlas->white_u = (float)(x + size / 2) / (float)atlas->width;
  atlas->white_v = (float)(y + size / 2) / (float)atlas->height;

  atlas->is_dirty = 1;
}

/* Rasterizes the codepoint and copies it into the atlas bitmap.
 * Returns 0 when the atlas has no room left. */
static int pfonts_atlas_add_glyph(PFontsAtlas* atlas, uint32_t codepoint,
                                  int glyph_index, PFontsGlyphInfo* out) {
  int advance, left_side_bearing;
  stbtt_GetGlyphHMetrics(&pfonts_current_font->info, glyph_index, &advance,
                         &left_side_bearing);

  memset(out, 0, sizeof(*out));
  out->codepoint = codepoint;
  out->is_used = 1;
  out->advance_x = advance * pfonts_current_font->scale;

  int width, height, x_offset, y_offset;
  int atlas_x, atlas_y;

  /* Glyphs are rasterized at the size they are drawn at, one texel to one
   * pixel, so this is plain antialiased coverage rather than a distance field.
   * A distance field only pays for itself when glyphs get scaled, and at 1:1 it
   * costs sharpness: the shader has to soften every edge over a pixel or so,
   * which both blurs the glyph and fattens it. */
  int box_x0, box_y0, box_x1, box_y1;

  stbtt_GetGlyphBitmapBox(&pfonts_current_font->info, glyph_index, pfonts_current_font->scale,
                          pfonts_current_font->scale, &box_x0, &box_y0, &box_x1,
                          &box_y1);

  width = box_x1 - box_x0;
  height = box_y1 - box_y0;

  /* Whitespace has no outline. The entry stays valid with an advance and no
   * bitmap, so it is not re-rasterized on every frame. */
  if (width <= 0 || height <= 0)
    return 1;

  if (!pfonts_atlas_pack(atlas, width, height, &atlas_x, &atlas_y))
    return 0;

  /* Rendered straight into the atlas, which is why the stride is passed. */
  stbtt_MakeGlyphBitmap(&pfonts_current_font->info,
                        &atlas->data[atlas_y * atlas->width + atlas_x], width,
                        height, atlas->width, pfonts_current_font->scale,
                        pfonts_current_font->scale, glyph_index);

  x_offset = box_x0;
  y_offset = box_y0;

  out->bitmap_width = width;
  out->bitmap_height = height;
  out->x_offset = (float)x_offset;
  out->y_offset = (float)y_offset;

  /* The bitmap is stored top down and the projection is top left origin, so v
   * grows downwards like y does and no flip is needed here. */
  out->u0 = (float)atlas_x / (float)atlas->width;
  out->v0 = (float)atlas_y / (float)atlas->height;
  out->u1 = (float)(atlas_x + width) / (float)atlas->width;
  out->v1 = (float)(atlas_y + height) / (float)atlas->height;

  atlas->is_dirty = 1;

  return 1;
}

/* Doubles the atlas and re-rasterizes every cached glyph into it. Called when
 * the packer runs out of room. */
static int pfonts_atlas_grow_bitmap(PFontsAtlas* atlas) {
  int new_height = atlas->height * 2;
  int new_width = atlas->width;

  /* Keep it roughly square: widen first, then get taller. */
  if (new_height > new_width * 2) {
    new_width = atlas->width * 2;
    new_height = atlas->height;
  }

  if (new_width > PFONTS_ATLAS_MAX_SIZE || new_height > PFONTS_ATLAS_MAX_SIZE) {
    printf("pfonts: glyph atlas is full\n");
    return 0;
  }

  unsigned char* new_data = (unsigned char*)calloc(new_width * new_height, 1);

  if (!new_data) {
    printf("pfonts: can't allocate atlas of %ix%i\n", new_width, new_height);
    return 0;
  }

  /* Repacking invalidates every UV, so collect the codepoints and rebuild the
   * table from scratch. */
  uint32_t* codepoints =
      (uint32_t*)malloc(sizeof(uint32_t) * (size_t)atlas->glyphs_count);

  if (!codepoints) {
    free(new_data);
    return 0;
  }

  int codepoints_count = 0;

  for (int i = 0; i < atlas->glyphs_capacity; i++) {
    if (atlas->glyphs[i].is_used)
      codepoints[codepoints_count++] = atlas->glyphs[i].codepoint;
  }

  free(atlas->data);
  atlas->data = new_data;
  atlas->width = new_width;
  atlas->height = new_height;

  memset(atlas->glyphs, 0,
         sizeof(PFontsGlyphInfo) * (size_t)atlas->glyphs_capacity);
  atlas->glyphs_count = 0;

  atlas->pen_x = 0;
  atlas->pen_y = 0;
  atlas->row_height = 0;
  atlas->is_dirty = 1;

  pfonts_atlas_reserve_white(atlas);

  for (int i = 0; i < codepoints_count; i++) {
    uint32_t codepoint = codepoints[i];

    int glyph_index = stbtt_FindGlyphIndex(&pfonts_current_font->info, (int)codepoint);

    PFontsGlyphInfo glyph;

    if (!pfonts_atlas_add_glyph(atlas, codepoint, glyph_index, &glyph))
      continue;

    PFontsGlyphInfo* slot = pfonts_atlas_find_slot(atlas, codepoint);

    if (slot) {
      *slot = glyph;
      atlas->glyphs_count++;
    }
  }

  free(codepoints);

  return 1;
}

PFontsGlyphInfo* pfonts_atlas_get_glyph(PFontsAtlas* atlas,
                                        uint32_t codepoint) {
  if (!pfonts_current_font->is_loaded || !atlas->glyphs)
    return NULL;

  PFontsGlyphInfo* slot = pfonts_atlas_find_slot(atlas, codepoint);

  if (slot && slot->is_used)
    return slot;

  int glyph_index = stbtt_FindGlyphIndex(&pfonts_current_font->info, (int)codepoint);

  /* Glyph index 0 is .notdef. Prefer the replacement character when the font
   * has one, so unsupported codepoints are visible rather than blank. */
  if (glyph_index == 0 && codepoint != PFONTS_REPLACEMENT_CODEPOINT) {
    int replacement = stbtt_FindGlyphIndex(&pfonts_current_font->info,
                                           PFONTS_REPLACEMENT_CODEPOINT);
    if (replacement != 0)
      return pfonts_atlas_get_glyph(atlas, PFONTS_REPLACEMENT_CODEPOINT);
  }

  if (atlas->glyphs_count * 2 >= atlas->glyphs_capacity) {
    if (!pfonts_atlas_grow_table(atlas))
      return NULL;
  }

  PFontsGlyphInfo glyph;

  if (!pfonts_atlas_add_glyph(atlas, codepoint, glyph_index, &glyph)) {
    if (!pfonts_atlas_grow_bitmap(atlas))
      return NULL;

    if (!pfonts_atlas_add_glyph(atlas, codepoint, glyph_index, &glyph))
      return NULL;
  }

  slot = pfonts_atlas_find_slot(atlas, codepoint);

  if (!slot)
    return NULL;

  *slot = glyph;
  atlas->glyphs_count++;

  return slot;
}

void pfonts_atlas_preload_range(PFontsAtlas* atlas, uint32_t first,
                                uint32_t last) {
  for (uint32_t codepoint = first; codepoint <= last; codepoint++) {
    pfonts_atlas_get_glyph(atlas, codepoint);
  }
}

void pfonts_atlas_upload(PFontsAtlas* atlas) {
  if (!atlas->is_dirty || !atlas->data)
    return;

  if (atlas->texture_id == 0) {
    pfonts_generate_texture_gray(&atlas->texture_id, (const char*)atlas->data,
                                atlas->width, atlas->height);
  } else {
    glBindTexture(GL_TEXTURE_2D, atlas->texture_id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, atlas->width, atlas->height, 0,
                 GL_LUMINANCE, GL_UNSIGNED_BYTE, atlas->data);
  }

  atlas->is_dirty = 0;
}

int pfonts_init_atlas(PFontsAtlas* atlas, int width, int height) {
  memset(atlas, 0, sizeof(*atlas));

  atlas->width = width;
  atlas->height = height;
  atlas->data = (unsigned char*)calloc((size_t)width * (size_t)height, 1);

  if (!atlas->data) {
    printf("pfonts: can't allocate atlas bitmap\n");
    return 0;
  }

  atlas->glyphs_capacity = 256; /* power of two, the probing depends on it */
  atlas->glyphs =
      (PFontsGlyphInfo*)calloc(atlas->glyphs_capacity, sizeof(PFontsGlyphInfo));

  if (!atlas->glyphs) {
    printf("pfonts: can't allocate glyph table\n");
    free(atlas->data);
    atlas->data = NULL;
    return 0;
  }

  atlas->is_dirty = 1;

  pfonts_atlas_reserve_white(atlas);

  return 1;
}

void pfonts_free_atlas(PFontsAtlas* atlas) {
  if (atlas->texture_id) {
    glDeleteTextures(1, &atlas->texture_id);
    atlas->texture_id = 0;
  }

  free(atlas->data);
  free(atlas->glyphs);

  memset(atlas, 0, sizeof(*atlas));
}

/* Fills `font` from the file. Leaves it untouched and returns 0 on failure,
 * so a bad path never destroys a font that was working. */
static int pfonts_read_font(PFontsFont* font, const char* font_path,
                            float pixel_height) {
  FILE* file = fopen(font_path, "rb");

  if (!file) {
    printf("pfonts: font file not found: %s\n", font_path);
    return 0;
  }

  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  fseek(file, 0, SEEK_SET);

  if (size <= 0) {
    printf("pfonts: empty font file: %s\n", font_path);
    fclose(file);
    return 0;
  }

  unsigned char* buffer = (unsigned char*)malloc((size_t)size);

  if (!buffer) {
    printf("pfonts: can't allocate font buffer\n");
    fclose(file);
    return 0;
  }

  if (fread(buffer, 1, (size_t)size, file) != (size_t)size) {
    printf("pfonts: can't read font file: %s\n", font_path);
    free(buffer);
    fclose(file);
    return 0;
  }

  fclose(file);

  stbtt_fontinfo info;

  if (!stbtt_InitFont(&info, buffer, 0)) {
    printf("pfonts: failed to init font: %s\n", font_path);
    free(buffer);
    return 0;
  }

  /* Only replace what was there once the new font is known to be good. */
  free(font->buffer);
  font->buffer = buffer;
  font->info = info;
  font->is_loaded = 1;

  font->scale = stbtt_ScaleForPixelHeight(&font->info, pixel_height);

  int ascent, descent, line_gap;
  stbtt_GetFontVMetrics(&font->info, &ascent, &descent, &line_gap);

  font->ascent = pfonts_ceil_pixels(ascent * font->scale);
  font->descent = -pfonts_ceil_pixels(-descent * font->scale); /* negative */
  font->line_gap = line_gap * font->scale;

  font->cell_height =
      font->ascent - font->descent + pfonts_ceil_pixels(font->line_gap);

  /* Monospace cell width, taken from a glyph that is always present. */
  int advance, left_side_bearing;
  stbtt_GetCodepointHMetrics(&font->info, 'M', &advance, &left_side_bearing);

  font->cell_width = pfonts_ceil_pixels(advance * font->scale);

  if (font->cell_width < 1.f)
    font->cell_width = 1.f;

  return 1;
}

/* Discards every cached glyph, which a change of font or size invalidates,
 * and fills the atlas again from the font now in use. */
static void pfonts_reset_atlas(PFontsAtlas* atlas) {
  if (!atlas->data) {
    if (!pfonts_init_atlas(atlas, PFONTS_ATLAS_START_SIZE,
                           PFONTS_ATLAS_START_SIZE))
      return;
  } else {
    memset(atlas->glyphs, 0,
           sizeof(PFontsGlyphInfo) * (size_t)atlas->glyphs_capacity);
    memset(atlas->data, 0, (size_t)atlas->width * (size_t)atlas->height);
    atlas->glyphs_count = 0;
    atlas->pen_x = 0;
    atlas->pen_y = 0;
    atlas->row_height = 0;
    atlas->is_dirty = 1;
  }

  pfonts_atlas_reserve_white(atlas);
  pfonts_atlas_preload_range(atlas, 32, 126);
}

int pfonts_load_font(const char* font_path, float pixel_height) {
  PFontsFont* previous = pfonts_use_font(&pfonts_default_font);

  if (!pfonts_read_font(&pfonts_default_font, font_path, pixel_height)) {
    pfonts_use_font(previous);
    return 0;
  }

  pfonts_reset_atlas(&pfonts_default_font.atlas);

  return 1;
}

PFontsFont* pfonts_open_font(const char* font_path, float pixel_height) {
  PFontsFont* font = (PFontsFont*)calloc(1, sizeof(PFontsFont));

  if (!font) {
    printf("pfonts: can't allocate font\n");
    return NULL;
  }

  /* Rasterizing reads the font in use, so the new one has to be current while
   * its atlas is filled. */
  PFontsFont* previous = pfonts_use_font(font);

  if (!pfonts_read_font(font, font_path, pixel_height)) {
    pfonts_use_font(previous);
    free(font);
    return NULL;
  }

  pfonts_reset_atlas(&font->atlas);

  pfonts_use_font(previous);

  return font;
}

PFontsFont* pfonts_use_font(PFontsFont* font) {
  PFontsFont* previous = pfonts_current_font;

  if (!font)
    font = &pfonts_default_font;

  pfonts_current_font = font;
  pfonts_atlas = &font->atlas;

  return previous;
}

PFontsFont* pfonts_get_font() { return pfonts_current_font; }

void pfonts_close_font(PFontsFont* font) {
  if (!font || font == &pfonts_default_font)
    return;

  if (pfonts_current_font == font)
    pfonts_use_font(&pfonts_default_font);

  pfonts_free_atlas(&font->atlas);
  free(font->buffer);
  free(font);
}

float pfonts_get_cell_width() { return pfonts_current_font->cell_width; }

float pfonts_get_cell_height() { return pfonts_current_font->cell_height; }

float pfonts_get_ascent() { return pfonts_current_font->ascent; }

float pfonts_get_descent() { return pfonts_current_font->descent; }

float pfonts_get_line_gap() { return pfonts_current_font->line_gap; }

float pfonts_get_glyph_advance(uint32_t codepoint) {
  if (!pfonts_current_font->is_loaded)
    return 0.f;

  int advance, left_side_bearing;
  stbtt_GetCodepointHMetrics(&pfonts_current_font->info, (int)codepoint, &advance,
                             &left_side_bearing);

  return advance * pfonts_current_font->scale;
}

int pfonts_get_glyph_cell_width(uint32_t codepoint) {
  float advance = pfonts_get_glyph_advance(codepoint);

  if (advance <= 0.f)
    return 0;

  int cells = (int)((advance / pfonts_current_font->cell_width) + 0.5f);

  if (cells < 1)
    cells = 1;
  if (cells > 2)
    cells = 2;

  return cells;
}

void pfonts_init() {
  pfonts_create_shaders();

  if (!pfonts_atlas->data)
    pfonts_reset_atlas(pfonts_atlas);

  pfonts_atlas_upload(pfonts_atlas);
}

void pfonts_shutdown() {
  pfonts_use_font(&pfonts_default_font);

  pfonts_free_atlas(&pfonts_default_font.atlas);

  free(pfonts_default_font.buffer);
  pfonts_default_font.buffer = NULL;
  pfonts_default_font.is_loaded = 0;
}
