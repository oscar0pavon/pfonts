# pfonts

## OpenGL Unicode text rendering

--------------------
Small C static library that draws Unicode text with OpenGL from a TrueType font.
Glyphs are rasterized at runtime with `stb_truetype` and cached in a texture
atlas as they are first used, so any codepoint the font covers can be drawn
without declaring it up front.

There is no window and no GL context here — the host application owns both.


Requirements
------------
An OpenGL 2.1 driver (the shader is GLSL `#version 120`) and its headers.
`./configure` downloads `stb_truetype.h`, so the first build needs network
access and `wget`.


Build
------------

    ./configure
    make
    sudo make install

Installs `libpfonts.a` into `/usr/local/lib` and the headers into
`/usr/local/include/pfonts`. Link the consuming application with
`-lpfonts -lGL -lm`.


Usage
------------
Loading is two steps. `pfonts_load_font()` only reads the file and works out
the metrics, so the cell size can be asked for before there is a window to put
the text in. `pfonts_init()` builds the shader and the atlas texture and needs
a current GL context.

```c
#include <pfonts/pfonts.h>

if (!pfonts_load_font("/usr/share/fonts/FiraCode-Regular.ttf", 18))
    return 1;

/* size the window from the font, then create it and its GL context */
float cell_w = pfonts_get_cell_width();
float cell_h = pfonts_get_cell_height();

create_my_window(80 * cell_w, 24 * cell_h);

pfonts_init();

/* 0,0 is the top left corner, y grows downwards */
pfonts_set_ortho_projection(window_width, window_height);

PColor white = { 1.f, 1.f, 1.f };

pfonts_draw_text("Hello ── αβγ Привет",
                 white, 10, pfonts_get_ascent());

pfonts_shutdown();
```

`x` is the pen position and `y` is the **baseline**, so the top of a row at
`row_y` is drawn with `row_y + pfonts_get_ascent()`.

Drawing many glyphs one at a time re-binds the shader and the atlas every time.
Wrap them instead, and the whole lot becomes a single quad stream:

```c
pfonts_begin_text();

for (int row = 0; row < rows; row++)
    for (int col = 0; col < cols; col++)
        pfonts_draw_glyph(text[row][col], white,
                          col * cell_w,
                          row * cell_h + pfonts_get_ascent());

pfonts_end_text();
```


Notes
------------
Glyphs are rasterized as antialiased coverage at the size they are drawn, so
text is as sharp as the font allows. The shader applies a gamma of 1.8 to the
coverage, because `stb_truetype` does not hint and unhinted text otherwise looks
washed out — and its partial-coverage pixels pick up the hue of whatever they are
drawn over; override `PFONTS_TEXT_GAMMA` at build time to taste.

The block elements `U+2580..U+259F` are drawn as rectangles snapped to the cell
rather than from the font's outlines — no font inks a full block exactly one
cell wide, so tiled blocks would otherwise show a seam at every join.

Drawing is deliberately fixed function (`glBegin`/`glEnd`, `glOrtho`), not
VAO/VBO.

A glyph is rasterized at the size it is drawn at, so a second size is a
second font rather than the same one scaled up:

```c
PFontsFont* title = pfonts_open_font(path, 34);

PFontsFont* previous = pfonts_use_font(title);
pfonts_draw_text("Title", white, 10, pfonts_get_ascent());
pfonts_use_font(previous);
```

Every drawing and metrics call reads whichever font is in use, so the cell
size, advances and ascent follow the switch. `pfonts_load_font()` fills a
built-in default font, so a caller that needs only one size never touches a
handle.

A fixed 16x16 grid bitmap font path (`pfonts_load_image_data` and
`pfonts_draw_char`) is still there for callers that supply their own font
image. It shares nothing with the TrueType path.


Credits
-------
Glyph rasterization by Sean Barrett's `stb_truetype.h`
