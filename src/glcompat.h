#pragma once

#ifdef __EMSCRIPTEN__
  #include <GLES3/gl3.h>
  #include <GLES2/gl2ext.h>
  #include <emscripten/html5.h>

  #define GLEW_OK 0
  static GLboolean glewExperimental = GL_FALSE;
  static inline int glewInit() { return GLEW_OK; }
  static inline const char* glewGetErrorString(int) { return "no GLEW (WebGL2)"; }
#else
  #ifndef GLEW_STATIC
  #define GLEW_STATIC
  #endif
  #include <GL/glew.h>
#endif