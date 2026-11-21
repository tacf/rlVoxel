#ifndef RLVOXEL_RENDERER_H
#define RLVOXEL_RENDERER_H

#include <stdbool.h>

#include <raylib.h>

typedef struct Renderer {
  Shader fxaa;
  int fxaa_resolution_loc;
  RenderTexture2D target;
  bool pixelate_enabled;
  bool fxaa_enabled;
  int pixelate_downscale;
} Renderer;

bool Renderer_Init(Renderer *renderer);
void Renderer_Shutdown(Renderer *renderer);
void Renderer_SetPixelateEnabled(Renderer *renderer, bool enabled);
Shader Renderer_LoadShader(const char *vertex, const char *fragment);
bool Renderer_BeginWorld(Renderer *renderer, Camera3D camera, Color clear_color);
/* Ends world rendering and begins drawing to the window for overlays. */
void Renderer_PresentWorld(const Renderer *renderer, Color clear_color);

#endif
