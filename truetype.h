#ifndef PFONTS_TRUETYPE_H
#define PFONTS_TRUETYPE_H

#include "pfonts.h"

typedef struct PFontsGlyphInfo {
  uint32_t codepoint;
  int is_used;

  float advance_x;

  int bitmap_width, bitmap_height;
  float u0, v0, u1, v1; /* UVs */
  float x_offset, y_offset;
} PFontsGlyphInfo;

/* Glyph cache keyed by Unicode codepoint: an open addressing hash table over
 * `glyphs` plus a shelf packer writing into `data`. Glyphs are added on demand,
 * so any codepoint the font covers can be drawn without knowing it up front. */
typedef struct PFontsAtlas {
  PFontsGlyphInfo* glyphs;
  int glyphs_capacity;
  int glyphs_count;

  int width;
  int height;
  unsigned char* data;
  GLuint texture_id;

  /* shelf packing cursor */
  int pen_x;
  int pen_y;
  int row_height;

  /* A fully opaque patch, so solid shapes can be drawn in the same batch and
   * with the same shader as the glyphs instead of breaking the quad stream. */
  float white_u;
  float white_v;

  int is_dirty; /* CPU data changed, texture needs a re-upload */
} PFontsAtlas;

extern PFontsAtlas pfonts_atlas;

int pfonts_init_atlas(PFontsAtlas* atlas, int width, int height);

void pfonts_free_atlas(PFontsAtlas* atlas);

/* Returns the cached glyph, rasterizing and packing it on first use, or NULL if
 * the font has no glyph for the codepoint and no fallback could be packed.
 *
 * The returned pointer is only valid until the next call: adding a glyph can
 * rehash the table or repack the atlas. Use it before asking for another one. */
PFontsGlyphInfo* pfonts_atlas_get_glyph(PFontsAtlas* atlas, uint32_t codepoint);

void pfonts_atlas_preload_range(PFontsAtlas* atlas, uint32_t first, uint32_t last);

/* Uploads the CPU atlas to its texture if it changed. Needs a GL context. */
void pfonts_atlas_upload(PFontsAtlas* atlas);

#endif
