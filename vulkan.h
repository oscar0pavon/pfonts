#ifndef PFONTS_VULKAN_H
#define PFONTS_VULKAN_H

#include <vulkan/vulkan.h>

#include "pfonts.h"

/* Vulkan rendering backend: draws glyph quads with a small dedicated
 * pipeline the host binds inside its own render pass, using the same CPU
 * glyph atlas as opengl.c and pfonts_cpu.c (rasterizing is already CPU-only,
 * see truetype.c) but uploading it as a sampled image instead of a GL
 * texture or compositing into a pixel buffer.
 *
 * Use this INSTEAD of pfonts_init()/pfonts_draw_glyph()/pfonts_draw_rect(),
 * never alongside them - all three backends read pfonts_atlas but only one
 * should be driving a frame.
 *
 * Unlike the other two backends this one cannot upload the atlas texture
 * from inside pfonts_vulkan_draw_glyph(): Vulkan does not allow a transfer
 * command (vkCmdCopyBufferToImage) inside an active render pass instance the
 * way GL's glTexSubImage2D can run any time. A codepoint rasterized for the
 * first time therefore draws blank until the next pfonts_vulkan_sync_atlas()
 * call, which must run outside any render pass - see its own comment. Most
 * text does not hit this: pfonts_load_font() already preloads ASCII. */

/* Everything pfonts_vulkan needs from the host and never creates itself. The
 * host keeps owning its device/queue/pool; pfonts_vulkan only allocates the
 * pipeline, the atlas image, and one vertex buffer per frame in flight.
 *
 * frame_count is how many of those it needs - the same number the host sized
 * its own per-frame resources with (a swapchain's image count, typically).
 * One shared vertex buffer written by frame N+1 while frame N's command
 * buffer is still executing on the GPU would be a data race; a buffer per
 * frame in flight, indexed by pfonts_vulkan_begin_text()'s frame_index, is
 * the same fix the host almost certainly already applied to its own
 * per-frame buffers (uniform buffers, etc). */
typedef struct PFontsVulkanContext {
  VkDevice device;
  VkPhysicalDevice physical_device;
  VkRenderPass render_pass;   /* the pipeline is only compatible with this */
  VkCommandPool command_pool; /* for the one-shot atlas upload */
  VkQueue queue;              /* submits that upload, then waits idle */
  uint32_t frame_count;

  /* The sample count of render_pass's subpass 0 color attachment - a
   * mismatch here is a real VkCreateGraphicsPipelines failure, not just a
   * quality difference, since a pipeline's rasterizationSamples has to match
   * the subpass it draws into. 0 defaults to VK_SAMPLE_COUNT_1_BIT, for a
   * host with no multisampling. */
  VkSampleCountFlagBits sample_count;
} PFontsVulkanContext;

/* GL-context counterpart. Builds the pipeline (compatible with
 * context.render_pass), the descriptor set layout and one vertex buffer per
 * frame in flight. Needs no atlas yet - the atlas image is created the first
 * time pfonts_vulkan_sync_atlas() sees one. Call after pfonts_load_font().
 * Returns 1 on success, 0 on failure. */
int pfonts_vulkan_init(PFontsVulkanContext context);

void pfonts_vulkan_shutdown();

/* Uploads the CPU atlas bitmap to its sampled image if pfonts_atlas is
 * dirty, (re)creating the image/view/sampler/descriptor set first if it has
 * grown or does not exist yet. This records a transfer on the context's
 * queue and waits for it to finish, so call it OUTSIDE any render pass -
 * typically once at the start of a frame, before the render pass that will
 * draw text begins. A no-op when the atlas has not changed.
 *
 * It syncs the font in use. A program of several sizes calls it with each of
 * them in use, and may then switch fonts inside a batch. Up to
 * PFONTS_VULKAN_MAX_FONTS have an image, until pfonts_vulkan_shutdown(). */
void pfonts_vulkan_sync_atlas();

/* Pixel-space size of the render target, used to turn a pixel position into
 * clip space - call whenever it changes, before the next begin/end pair. */
void pfonts_vulkan_set_extent(float width, float height);

/* Batching. Every glyph between begin and end goes into frame_index's vertex
 * buffer and is drawn with one vkCmdDraw at pfonts_vulkan_end_text(),
 * matching pfonts_begin_text()/pfonts_end_text()'s quad-stream batching on
 * the GL backend - one pipeline bind instead of one per glyph. cmd must be
 * inside a render pass compatible with the one given to pfonts_vulkan_init().
 * frame_index selects which frame's vertex buffer to write, see
 * PFontsVulkanContext.frame_count above.
 *
 * The vertex buffer is a fixed size (PFONTS_VULKAN_MAX_VERTICES, override at
 * build time) rather than growable: growing it would mean freeing the old
 * buffer, which - unlike the CPU-side glyph atlas - might still be read by
 * the GPU from a frame still in flight. Overflowing it drops the rest of
 * that batch and prints a warning once. */
void pfonts_vulkan_begin_text(VkCommandBuffer cmd, uint32_t frame_index);
void pfonts_vulkan_end_text();

/* Unlike pfonts_draw_rect()/pfonts_draw_glyph() on the other two backends,
 * these three do nothing outside a pfonts_vulkan_begin_text()/end_text()
 * pair: there is no implicit "current command buffer" to fall back on, and
 * the actual vkCmdDraw only happens once, at end_text(). */
void pfonts_vulkan_draw_rect(PColor color, float x, float y, float width,
                             float height);

void pfonts_vulkan_draw_glyph(uint32_t codepoint, PColor color, float x,
                              float baseline_y);

/* Draws a UTF-8 string and returns the pen x position after the last glyph. */
float pfonts_vulkan_draw_text(const char* utf8_text, PColor color, float x,
                              float baseline_y);

#endif
