#include "gfx/renderer.h"

#include <stdio.h>
#include <string.h>

#include "profiling/profiler.h"
#include "raylib.h"

static const char *shader_primary_folder(void) {
#if defined(GRAPHICS_API_OPENGL_21)
  return "120";
#elif defined(GRAPHICS_API_OPENGL_ES2)
  return "100";
#elif defined(GRAPHICS_API_OPENGL_33) || defined(GRAPHICS_API_OPENGL_43)
  return "330";
#elif defined(PLATFORM_DESKTOP)
  return "330";
#else
  return "100";
#endif
}

static void resolve_shader_path(char *dst, size_t dst_size, const char *relative_path) {
  const char *folders[] = {
      shader_primary_folder(),
      "330",
      "120",
      "100",
  };
  const size_t folder_count = sizeof(folders) / sizeof(folders[0]);

  for (size_t i = 0; i < folder_count; i++) {
    if (i > 0 && strcmp(folders[i], folders[i - 1]) == 0) {
      continue;
    }

    snprintf(dst, dst_size, "assets/shaders/%s/%s", folders[i], relative_path);
    if (FileExists(dst)) {
      return;
    }
  }

  snprintf(dst, dst_size, "assets/shaders/%s", relative_path);
}

Shader Renderer_LoadShader(const char *vertex, const char *fragment) {
  char vertex_path[256];
  char fragment_path[256];
  if (vertex)
    resolve_shader_path(vertex_path, sizeof(vertex_path), vertex);
  if (fragment)
    resolve_shader_path(fragment_path, sizeof(fragment_path), fragment);
  return LoadShader(vertex ? vertex_path : NULL, fragment ? fragment_path : NULL);
}

static void renderer_update_resolution_uniform(Renderer *renderer) {
  if (renderer->fxaa.id == 0 || renderer->fxaa_resolution_loc < 0) {
    return;
  }

  Vector2 resolution = {(float)renderer->target.texture.width,
                        (float)renderer->target.texture.height};
  SetShaderValue(renderer->fxaa, renderer->fxaa_resolution_loc, &resolution, SHADER_UNIFORM_VEC2);
}

static bool renderer_ensure_target_size(Renderer *renderer) {
  int width = GetScreenWidth();
  int height = GetScreenHeight();
  int downscale = (renderer->pixelate_enabled && renderer->pixelate_downscale > 1)
                      ? renderer->pixelate_downscale
                      : 1;

  width = (width + downscale - 1) / downscale;
  height = (height + downscale - 1) / downscale;
  if (width <= 0 || height <= 0) {
    return false;
  }

  if (renderer->target.id != 0 && renderer->target.texture.width == width &&
      renderer->target.texture.height == height) {
    return true;
  }

  if (renderer->target.id != 0) {
    UnloadRenderTexture(renderer->target);
    renderer->target = (RenderTexture2D){0};
  }

  renderer->target = LoadRenderTexture(width, height);
  if (renderer->target.id == 0) {
    return false;
  }
  SetTextureFilter(renderer->target.texture,
                   renderer->pixelate_enabled ? TEXTURE_FILTER_POINT : TEXTURE_FILTER_BILINEAR);
  renderer_update_resolution_uniform(renderer);
  return true;
}

bool Renderer_Init(Renderer *renderer) {
  *renderer = (Renderer){0};

  renderer->fxaa = Renderer_LoadShader(NULL, "postprocessing/fxaa.fs");
  if (renderer->fxaa.id == 0) {
    return false;
  }

  renderer->fxaa_resolution_loc = GetShaderLocation(renderer->fxaa, "resolution");

  renderer->pixelate_enabled = false;
  renderer->fxaa_enabled = true;
  renderer->pixelate_downscale = 4;

  if (!renderer_ensure_target_size(renderer)) {
    Renderer_Shutdown(renderer);
    return false;
  }

  return true;
}

void Renderer_Shutdown(Renderer *renderer) {
  if (renderer->target.id != 0) {
    UnloadRenderTexture(renderer->target);
  }
  if (renderer->fxaa.id != 0) {
    UnloadShader(renderer->fxaa);
  }

  *renderer = (Renderer){0};
}

void Renderer_SetPixelateEnabled(Renderer *renderer, bool enabled) {
  if (renderer->pixelate_enabled == enabled) {
    return;
  }
  renderer->pixelate_enabled = enabled;
  if (renderer->target.id != 0) {
    UnloadRenderTexture(renderer->target);
    renderer->target = (RenderTexture2D){0};
  }
}

bool Renderer_BeginWorld(Renderer *renderer, Camera3D camera, Color clear_color) {
  if (!renderer_ensure_target_size(renderer)) {
    return false;
  }

  Profiler_BeginSection("WorldRender");
  BeginTextureMode(renderer->target);
  ClearBackground(clear_color);
  BeginMode3D(camera);
  return true;
}

void Renderer_PresentWorld(const Renderer *renderer, Color clear_color) {
  EndMode3D();
  EndTextureMode();
  Profiler_EndSection();

  Profiler_BeginSection("PostProcess");
  BeginDrawing();
  ClearBackground(clear_color);
  bool use_fxaa = !renderer->pixelate_enabled && renderer->fxaa_enabled && renderer->fxaa.id != 0;
  if (use_fxaa) {
    BeginShaderMode(renderer->fxaa);
  }
  DrawTexturePro(renderer->target.texture,
                 (Rectangle){0.0f, 0.0f, (float)renderer->target.texture.width,
                             (float)-renderer->target.texture.height},
                 (Rectangle){0.0f, 0.0f, (float)GetScreenWidth(), (float)GetScreenHeight()},
                 (Vector2){0.0f, 0.0f}, 0.0f, WHITE);
  if (use_fxaa) {
    EndShaderMode();
  }
  Profiler_EndSection();
}
