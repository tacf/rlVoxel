#ifndef RLVOXEL_MESHER_H
#define RLVOXEL_MESHER_H

#include <stdbool.h>

#include <raylib.h>
#include <voxel/chunk.h>

struct World;

typedef enum ChunkRenderPass {
  CHUNK_PASS_SOLID,
  CHUNK_PASS_CUTOUT,
  CHUNK_PASS_TRANSLUCENT_SOLID,
  CHUNK_PASS_WATER,
  CHUNK_PASS_COUNT
} ChunkRenderPass;

void Mesher_RebuildChunk(struct World *world, const VoxelChunk *chunk,
                         Model *models[CHUNK_PASS_COUNT]);
void Mesher_UnloadModel(Model **model);
void Mesher_SetGeometryPixelSnapEnabled(bool enabled);
void Mesher_SetGeometryPixelSnapResolution(float width, float height);
void Mesher_Shutdown(void);

#endif
