#include "pfonts_cpu.h"

#include <math.h>
#include <pixman.h>

#include "truetype.h"

static uint32_t* pfonts_cpu_pixels = NULL;
static int pfonts_cpu_width = 0;
static int pfonts_cpu_height = 0;
static int pfonts_cpu_stride = 0; /* pixels, not bytes */

/* Wraps the atlas' 8-bit coverage bitmap as a pixman a8 image. Rebuilt
 * whenever the atlas is repacked or grown, same trigger as is_dirty on the
 * GL backend - checked once per draw call, which is cheap next to the
 * composite itself. */
static pixman_image_t* pfonts_cpu_mask_image = NULL;
static unsigned char* pfonts_cpu_mask_data = NULL;
static int pfonts_cpu_mask_width = 0;
static int pfonts_cpu_mask_height = 0;

#define PFONTS_CPU_ATLAS_START_SIZE 512

void pfonts_cpu_init(){
  if(!pfonts_atlas->data){
    if(!pfonts_init_atlas(pfonts_atlas, PFONTS_CPU_ATLAS_START_SIZE,
                          PFONTS_CPU_ATLAS_START_SIZE))
      return;
  }

  pfonts_atlas_preload_range(pfonts_atlas, 32, 126);
}

void pfonts_cpu_shutdown(){
  if(pfonts_cpu_mask_image){
    pixman_image_unref(pfonts_cpu_mask_image);
    pfonts_cpu_mask_image = NULL;
  }

  pfonts_free_atlas(pfonts_atlas);
}

void pfonts_cpu_set_target(uint32_t* pixels, int width, int height, int stride){
  pfonts_cpu_pixels = pixels;
  pfonts_cpu_width = width;
  pfonts_cpu_height = height;
  pfonts_cpu_stride = stride;
}

void pfonts_cpu_begin_text(){}
void pfonts_cpu_end_text(){}

/* The atlas bitmap is reallocated (not resized in place) whenever it grows
 * or repacks, and pointers into old memory would be a use-after-free, so the
 * mask image is rebuilt whenever atlas->data or its dimensions have changed
 * since the last draw - same signal opengl.c uses via atlas->is_dirty, just
 * checked against pointer identity instead since a CPU draw has no upload
 * step to clear that flag. */
static void pfonts_cpu_sync_mask(){
  if(pfonts_cpu_mask_image
      && pfonts_cpu_mask_data == pfonts_atlas->data
      && pfonts_cpu_mask_width == pfonts_atlas->width
      && pfonts_cpu_mask_height == pfonts_atlas->height)
    return;

  if(pfonts_cpu_mask_image)
    pixman_image_unref(pfonts_cpu_mask_image);

  pfonts_cpu_mask_image = pixman_image_create_bits(PIXMAN_a8,
      pfonts_atlas->width, pfonts_atlas->height,
      (uint32_t*)pfonts_atlas->data, pfonts_atlas->width);

  pfonts_cpu_mask_data = pfonts_atlas->data;
  pfonts_cpu_mask_width = pfonts_atlas->width;
  pfonts_cpu_mask_height = pfonts_atlas->height;
}

static pixman_image_t* pfonts_cpu_target_image(){
  return pixman_image_create_bits(PIXMAN_x8r8g8b8, pfonts_cpu_width,
      pfonts_cpu_height, pfonts_cpu_pixels, pfonts_cpu_stride * 4);
}

/* PColor components are 0..1 float; pixman solid fills want premultiplied
 * 16-bit-per-channel, full alpha since terminal output is always opaque.
 *
 * The channel is clamped before the cast: GL clamped out-of-range colours to
 * [0,1] on its own, but a C cast of anything past 1.0 wraps the uint16_t and
 * turns a full-intensity channel into ~0, i.e. white silently draws black. */
static uint16_t pfonts_cpu_channel(float value){
  if(value <= 0.f)
    return 0;

  if(value >= 1.f)
    return 65535;

  return (uint16_t)(value * 65535.f);
}

static pixman_color_t pfonts_cpu_to_pixman_color(PColor color, float alpha){
  pixman_color_t out;
  out.red = pfonts_cpu_channel(color.r * alpha);
  out.green = pfonts_cpu_channel(color.g * alpha);
  out.blue = pfonts_cpu_channel(color.b * alpha);
  out.alpha = pfonts_cpu_channel(alpha);
  return out;
}

void pfonts_cpu_draw_rect(PColor color, float x, float y, float width,
                          float height){
  if(!pfonts_cpu_pixels)
    return;

  pixman_image_t* target = pfonts_cpu_target_image();
  pixman_color_t fill = pfonts_cpu_to_pixman_color(color, 1.f);

  pixman_box32_t box = {
    .x1 = (int32_t)floorf(x + 0.5f),
    .y1 = (int32_t)floorf(y + 0.5f),
    .x2 = (int32_t)floorf(x + width + 0.5f),
    .y2 = (int32_t)floorf(y + height + 0.5f),
  };

  pixman_image_fill_boxes(PIXMAN_OP_SRC, target, &fill, 1, &box);

  pixman_image_unref(target);
}

/* Composites a solid color through an a8 coverage mask cut from the glyph
 * atlas at (mask_x, mask_y) - the standard way to draw antialiased text with
 * pixman, and the CPU-side equivalent of opengl.c's textured glyph quad. */
static void pfonts_cpu_composite_mask(PColor color, int mask_x, int mask_y,
                                      int dst_x, int dst_y, int width,
                                      int height){
  pixman_image_t* target = pfonts_cpu_target_image();
  pixman_color_t fill = pfonts_cpu_to_pixman_color(color, 1.f);
  pixman_image_t* source = pixman_image_create_solid_fill(&fill);

  pfonts_cpu_sync_mask();

  pixman_image_composite32(PIXMAN_OP_OVER, source, pfonts_cpu_mask_image,
      target, 0, 0, mask_x, mask_y, dst_x, dst_y, width, height);

  pixman_image_unref(source);
  pixman_image_unref(target);
}

static void pfonts_cpu_draw_block_element(const PFontsBlockElement* element,
                                          PColor color, float x,
                                          float baseline_y){
  float cell_left = floorf(x + 0.5f);
  float cell_top = floorf(baseline_y - pfonts_get_ascent() + 0.5f);
  float cell_width = pfonts_get_cell_width();
  float cell_height = pfonts_get_cell_height();

  PColor shaded = color;

  for(int i = 0; i < element->rect_count; i++){
    const float* rect = element->rects[i];

    float x0 = cell_left + floorf(rect[0] * cell_width + 0.5f);
    float y0 = cell_top + floorf(rect[1] * cell_height + 0.5f);
    float x1 = cell_left + floorf(rect[2] * cell_width + 0.5f);
    float y1 = cell_top + floorf(rect[3] * cell_height + 0.5f);

    if(element->alpha >= 1.f){
      pfonts_cpu_draw_rect(shaded, x0, y0, x1 - x0, y1 - y0);
      continue;
    }

    /* Shades (2591-2593) blend toward whatever is already there, so this
     * has to be an actual OVER composite with a solid alpha source, not an
     * opaque fill like the full blocks above. */
    pixman_image_t* target = pfonts_cpu_target_image();
    pixman_color_t fill = pfonts_cpu_to_pixman_color(shaded, element->alpha);
    pixman_image_t* source = pixman_image_create_solid_fill(&fill);

    pixman_box32_t box = {
      .x1 = (int32_t)x0, .y1 = (int32_t)y0,
      .x2 = (int32_t)x1, .y2 = (int32_t)y1,
    };

    pixman_image_composite32(PIXMAN_OP_OVER, source, NULL, target,
        0, 0, 0, 0, box.x1, box.y1, box.x2 - box.x1, box.y2 - box.y1);

    pixman_image_unref(source);
    pixman_image_unref(target);
  }
}

void pfonts_cpu_draw_glyph(uint32_t codepoint, PColor color, float x,
                           float baseline_y){
  if(!pfonts_cpu_pixels)
    return;

  PFontsBlockElement element;

  if(pfonts_get_block_element(codepoint, &element)){
    pfonts_cpu_draw_block_element(&element, color, x, baseline_y);
    return;
  }

  PFontsGlyphInfo* glyph = pfonts_atlas_get_glyph(pfonts_atlas, codepoint);

  if(!glyph || glyph->bitmap_width == 0)
    return;

  int atlas_x = (int)roundf(glyph->u0 * (float)pfonts_atlas->width);
  int atlas_y = (int)roundf(glyph->v0 * (float)pfonts_atlas->height);

  int dst_x = (int)floorf(x + glyph->x_offset + 0.5f);
  int dst_y = (int)floorf(baseline_y + glyph->y_offset + 0.5f);

  pfonts_cpu_composite_mask(color, atlas_x, atlas_y, dst_x, dst_y,
      glyph->bitmap_width, glyph->bitmap_height);
}
