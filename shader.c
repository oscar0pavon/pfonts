#include "shader.h"
#include <GL/glext.h>
#include <stddef.h>
#include <stdio.h>
#include "pfonts.h"

#ifndef PFONTS_TEXT_GAMMA
#define PFONTS_TEXT_GAMMA "1.45"
#endif

GLuint pfonts_shader;

/* gl_Color carries the per glyph colour set with glColor4f, so a whole screen
 * of differently coloured glyphs still fits in one quad stream. */
static const char * pfonts_vertex_shader = 
"#version 120\n"
"void main() {\n"
"    gl_TexCoord[0] = gl_MultiTexCoord0;\n"
"    gl_FrontColor = gl_Color;\n"
"    gl_Position = ftransform();\n"
"}";


/* The atlas holds antialiased coverage rasterized at the size it is drawn at,
 * so the texel is essentially the alpha already: there is nothing to threshold
 * or smooth, and doing so would only blur and fatten the glyph.
 *
 * The gamma is the one adjustment. stb_truetype does not hint, so a stem that
 * is 1.3 pixels wide is spread over two pixels at about 65% each instead of
 * being snapped to one solid pixel the way a hinting rasterizer would, and the
 * text comes out looking washed out. Pulling the midtones up restores the
 * weight. Below 1.0 would thin the text out again. */
static const char * pfonts_fragment_shader = 
"#version 120\n"
"uniform sampler2D u_texture;\n"
"const float gamma = " PFONTS_TEXT_GAMMA ";\n"
"void main() {\n"
"    float coverage = texture2D(u_texture, gl_TexCoord[0].st).r;\n"
"    coverage = pow(coverage, 1.0 / gamma);\n"
"    gl_FragColor = vec4(gl_Color.rgb, gl_Color.a * coverage);\n"
"}";

void pfonts_create_shaders(){
  GLint success;
  char infoLog[512];

  if (pfonts_shader)
    return;

  GLuint vertex = glCreateShader(GL_VERTEX_SHADER);
  GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);


  glShaderSource(vertex, 1, &pfonts_vertex_shader, NULL);

  glShaderSource(fragment, 1, &pfonts_fragment_shader, NULL);

  glCompileShader(vertex);
  glGetShaderiv(vertex, GL_COMPILE_STATUS, &success);
  if (!success) {
      glGetShaderInfoLog(vertex, 512, NULL, infoLog);
      printf("ERROR::VERTEX_SHADER_COMPILATION_FAILED\n%s\n", infoLog);
  }

  glCompileShader(fragment);
  glGetShaderiv(fragment, GL_COMPILE_STATUS, &success);
  if (!success) {
      glGetShaderInfoLog(fragment, 512, NULL, infoLog);
      printf("ERROR::FRAGMENT_SHADER_COMPILATION_FAILED\n%s\n", infoLog);
  }

  pfonts_shader = glCreateProgram(); 

  glAttachShader(pfonts_shader, vertex);
  glAttachShader(pfonts_shader, fragment);

  glLinkProgram(pfonts_shader);

  glGetProgramiv(pfonts_shader, GL_LINK_STATUS, &success);
  if (!success) {
      glGetProgramInfoLog(pfonts_shader, 512, NULL, infoLog);
      printf("ERROR::SHADER_PROGRAM_LINK_FAILED\n%s\n", infoLog);
  }

  glDeleteShader(vertex);
  glDeleteShader(fragment);
}
