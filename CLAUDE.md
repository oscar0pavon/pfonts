# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

`pfonts` is a small C static library (`libpfonts.a`) that renders Unicode text with
OpenGL from a TrueType font, using glyphs rasterized at runtime by `stb_truetype` and
cached in a texture atlas. There is no executable here — the library is consumed by a
host app that owns the GL context and window (`/root/pterminal` is the one consumer).

## Build

```sh
./configure          # downloads stb_truetype.h if missing (needs network + wget)
make                 # -> libpfonts.a
make clean
sudo make install    # libpfonts.a -> /usr/local/lib, headers -> /usr/local/include/pfonts
```

There is no test framework. Verification is visual plus offscreen: an EGL pbuffer context
(no compositor needed) renders text and the pixels are checked directly — that is how the
glyph orientation, block tiling and atlas growth were validated. Reach for that before
squinting at screenshots.

Build notes worth knowing before editing the Makefile or adding files:
- `SRC = $(wildcard *.c)` — any new `.c` at the repo root is compiled and archived
  automatically. This is also why the vendored `cJSON.c` ends up in the archive even
  though nothing in pfonts calls it.
- `stb_truetype.h` and `cJSON.[ch]` are vendored and **gitignored** — never commit them,
  and don't hand-edit them (they get re-downloaded / replaced).
- The archive is not linked against libGL; the consuming app links `-lGL` itself.
- Consumers' Makefiles generally do not depend on `libpfonts.a`, so after changing this
  library force a relink over there rather than trusting an incremental `make`.

## Architecture

### One font per size

`PFontsFont` bundles one TTF at one pixel height: the outlines, the metrics derived from
them, and the atlas they rasterize into. A glyph is rasterized at the size it is drawn
at, so **a bigger size is a different font, not the same one scaled** — scaling a
rasterized glyph is exactly what makes enlarged text blurry.

`pfonts_load_font()` fills a built-in default font, so a caller that only ever needs one
size needs no handle and no cleanup. `pfonts_open_font()` adds another size alongside it,
and `pfonts_use_font()` swaps which one every drawing and metrics call reads, returning
the previous one to put back. The struct is private to truetype.c; `pfonts_atlas` is a
**pointer** to the atlas of the font in use, re-pointed by `pfonts_use_font()`.

Rasterizing reads the font in use, so anything that fills an atlas has to make that font
current first — `pfonts_open_font()` does this internally and restores the caller's font
before returning.

prufus is the reason this exists: it drew section headings by rendering at body size into
a scratch buffer and having pixman bilinear-upscale it 1.7x, which is the blurry path.

Two-phase initialization, and the split is load-bearing:

- **`pfonts_load_font(path, pixel_height)`** — CPU only, no GL context required. Reads
  the TTF, calls `stbtt_InitFont`, computes the metrics. A host can therefore ask for the
  cell size *before* it has a window to put the text in.
- **`pfonts_init()`** — needs a current GL context. Compiles the shader, creates the
  atlas texture, preloads ASCII.

Layer split (roughly one concern per file):

- **truetype.c** — font loading, metrics, and the glyph cache. Also owns `pfonts_init()`.
- **opengl.c** — all GL calls: ortho projection, texture upload, quad emission, batching,
  and the procedurally drawn block elements.
- **shader.c** — the single GLSL **#version 120** program (`pfonts_shader`).
- **pfonts.h** — the public surface. Defines `GL_GLEXT_PROTOTYPES` before `<GL/gl.h>`,
  so GL entry points resolve without a loader like GLEW/glad; keep that ordering.

### The glyph cache

`PFontsAtlas` (truetype.h) is an open-addressing hash table keyed by **Unicode
codepoint** over a shelf-packed bitmap. Glyphs are rasterized on first use, so any
codepoint the font covers works without being declared up front.

`pfonts_atlas_get_glyph()` returns a pointer **valid only until the next call** — adding
a glyph can rehash the table or repack the whole atlas. Copy it before asking for
another. When the packer runs out of room the atlas doubles (alternating width and
height, capped at 4096) and *every* cached glyph is re-rasterized into it, which
invalidates all UVs; that is why callers must re-query each frame rather than caching
glyph structs.

Codepoints the font lacks fall back to U+FFFD when the font has it, otherwise to
`.notdef` (glyph index 0). Whitespace has no outline, so it is cached with a valid
advance and an empty bitmap rather than being re-rasterized every frame.

### Coverage, not distance fields

Glyphs are rasterized with `stbtt_MakeGlyphBitmap` as plain antialiased coverage, one
texel per pixel, at the size they will be drawn. The fragment shader takes the texel as
the alpha directly.

It used to use `stbtt_GetGlyphSDF`, and that was wrong here. A distance field is worth it
only when glyphs get **scaled**; this atlas is always rasterized at the display size, so
the shader had to soften every edge with `smoothstep`/`fwidth` for nothing. Measured
against foot rendering the same string, the SDF laid down **27% more ink** — visibly
fatter and blurrier. Don't reintroduce it without a scaling use case; if zoom lands, the
right move is to re-rasterize the atlas at the new size (which `pfonts_load_font` already
does), not to go back to SDF.

The one adjustment is `PFONTS_TEXT_GAMMA` in shader.c, default `1.8`. stb_truetype does
no hinting, so a 1.3px stem spreads over two pixels at ~65% instead of being snapped to
one solid pixel, and text looks washed out; pulling the midtones up restores the weight.
1.45 was the original value, picked by matching foot's measured ink (366.6 vs its 367.4).
It was raised to 1.8 because ~75% of a glyph's ink is partial coverage, which blends with
the cell background: over a neutral background that is invisible, but over a saturated
one (a diff's `#005f00`) every stroke takes the background's hue and grey text reads as
green. 1.8 lays down 7.6% more ink than foot, measured the same way — deliberately off
foot's weight, so re-measure rather than eyeball it if you change it again.

**Block elements U+2580..U+259F are drawn procedurally** (opengl.c), as rectangles
snapped to the cell, because they are defined as exact fractions of the cell and no
font's outlines land on the cell boundary exactly: FiraCode's full block inks ~8.84px in
a 9px cell, so tiled blocks showed a seam at every join. The rectangles sample a small
opaque patch reserved in the atlas (`white_u`/`white_v`), so they share the glyph batch
and shader instead of breaking the quad stream. The shades are flat 25/50/75% alpha,
which reads better than the font's dither at terminal sizes.

### The Vulkan backend (vulkan.c/h)

A third backend alongside opengl.c and pfonts_cpu.c, for a host that owns a
Vulkan device instead of a GL context or a raw pixel buffer - pengine
(`/root/pengine`, consumed by `/root/pwow`) is the first consumer, wired up
through `pengine/src/engine/text.c`.

The host hands in a `PFontsVulkanContext` (device, physical device, an
existing render pass, a command pool, a queue, how many frames are in
flight, and the render pass's sample count) rather than pfonts creating any
of its own Vulkan objects - same spirit as `pfonts_cpu_set_target()`, just a
bigger struct because Vulkan has more state to borrow.

Each synced font has its own atlas image and descriptor set. A batch may mix
fonts: a change of font draws what came before it.

Two things don't translate directly from the GL backend and are worth
knowing before touching this file:

- **The atlas upload cannot happen inside `pfonts_vulkan_draw_glyph()`.**
  `glTexSubImage2D` can run at any time on the GL backend, including mid
  `glBegin`/`glEnd`; Vulkan does not allow a transfer command
  (`vkCmdCopyBufferToImage`) inside an active render pass instance.
  `pfonts_vulkan_sync_atlas()` is a separate call the host makes once a
  frame, *outside* any render pass, that uploads the atlas if it is dirty
  (recreating the image first if it grew) - a codepoint rasterized for the
  first time inside a render pass draws blank until the next one.
  `pfonts_load_font()`'s ASCII preload means this rarely bites in practice.
- **The pipeline's sample count has to match the host's render pass**, or
  `vkCreateGraphicsPipelines` is asking for an incompatible pipeline - this
  is not a quality knob the way MSAA usually is. Found by wiring this up to
  pengine, whose main render pass is 4x MSAA (`pe_vk_msaa_samples`); the
  first version hardcoded `VK_SAMPLE_COUNT_1_BIT` and would have needed a
  validation layer to catch it. `PFontsVulkanContext.sample_count` exists
  because of this.

Everything else follows the immediate-batching shape the other two backends
use: `pfonts_vulkan_begin_text(cmd, frame_index)` /
`pfonts_vulkan_end_text()` wrap a batch, glyphs and rects append into
`frame_index`'s persistently-mapped vertex buffer (one buffer **per frame in
flight**, not one shared buffer - the same reason the host almost certainly
already has per-frame uniform buffers: a shared buffer that frame N+1
overwrites while frame N's command buffer is still executing on the GPU is
a data race), and the actual `vkCmdDraw` happens once, in `end_text()`. The
buffer is a fixed size (`PFONTS_VULKAN_MAX_VERTICES`, override at build
time) rather than growable, because growing it would mean freeing the old
one while a still-in-flight frame might be reading it - simpler to size it
generously and warn once if a batch overflows it.

The two shaders (`vulkan_vert.vert`/`vulkan_frag.frag`) are precompiled with
`glslc` and embedded as byte arrays (`vulkan_vert_spv.h`/`vulkan_frag_spv.h`,
regenerate with `glslc file.vert -o file.spv && xxd -i file.spv`, then add
`static const` to the two generated declarations) rather than loaded from a
file at runtime, so a consumer links one archive and needs no shader
compiler or installed asset path. This does mean `PFONTS_TEXT_GAMMA` is not
overridable at the consumer's build time the way it is on the GL backend -
edit the constant in vulkan_frag.frag and regenerate the header instead.

A consumer links `-lpfonts -lvulkan`, and **also needs `-lGL`** even though
this backend never creates a GL context or calls a GL function: truetype.c
(font loading, the glyph atlas - the part every backend shares) is one
translation unit with `pfonts_init()`/`pfonts_atlas_upload()`, which call
real GL entry points for the *other* backend. Pulling in anything from
truetype.o pulls in the whole object file, undefined GL references and all;
`-lGL` only has to resolve those symbols, never call them. pengine's
`include.make` documents this same thing on its own `-lGL` line.

Verified end to end twice: a headless offscreen render (an instance with no
surface, a target image instead of a swapchain, read back and diffed for
lit pixels) against AMD RADV directly, and for real inside pwow (`main.c`'s
`pwow_draw_scene`, a one-line HUD showing the map name and player position)
with a screenshot showing genuine antialiased text composited over the 3D
terrain.

### Rendering model

Deliberately fixed-function / immediate mode (`glBegin`/`glEnd`, `glOrtho`,
`gl_TexCoord`), not VAO/VBO. Match that style when adding draw calls.

`pfonts_begin_text()` / `pfonts_end_text()` wrap one `glBegin(GL_QUADS)` for many glyphs.
Inside a batch, caching a new glyph dirties the atlas, and `glTexSubImage2D` is illegal
between `glBegin`/`glEnd` — `pfonts_draw_glyph` handles this by closing the quad stream,
uploading, and reopening it. Keep that if you touch the batch path.

Per-glyph colour rides on `gl_Color` (set with `glColor4f`, forwarded by the vertex
shader via `gl_FrontColor`), which is what lets one batch hold differently coloured
glyphs.

`pfonts_set_ortho_projection(w, h)` sets up a **top-left origin, Y-down** 2D projection.
This matters: stb_truetype's offsets are already Y-down, so they are added to the pen
position as they come, and the atlas bitmap's row 0 is its top row, so `v` grows
downwards like `y` — no flip anywhere. Any change to the projection breaks all glyph
placement.

Atlas textures are uploaded as single-channel `GL_LUMINANCE` with
`glPixelStorei(GL_UNPACK_ALIGNMENT, 1)` — required, since glyph widths are rarely
multiples of 4.

### Metrics

`pfonts_ceil_pixels()` exists because stb's scaling routinely lands a hair above a whole
pixel (10.000001 for a 10px advance), and a plain `ceilf()` then adds a full pixel to
every cell — a 10% wider grid from float noise. Use it for anything that rounds a scaled
font metric up to pixels.

A legacy fixed 16×16 grid bitmap font path (`pfonts_draw_char` + `pfonts_load_image_data`)
still exists for callers that supply their own font image. It shares no state with the
TTF path.

## Conventions

- Every public symbol is prefixed `pfonts_` (the one exception is `pfont_texture_id`).
- Types are `PFonts*`-prefixed structs typedef'd to their own name (`PFontsAtlas`,
  `PColor`), except `PColor`/`PUV`.
- State is file-scope globals (`pfonts_atlas`, `pfonts_shader`), exposed to other
  translation units via `extern` in the headers. There is no context parameter: calls act
  on the font currently in use, and `pfonts_load_font` on an already-loaded font swaps it
  and resets the atlas.
- The font buffer must outlive the font — stb keeps pointers into it. `pfonts_shutdown()`
  is what frees it.

## Pushing

Use `/scripts/push` (per the user's global setup) rather than raw `git push`.
