#include "world/world.h"
#include "voxel/chunk.h"

#define STB_DS_IMPLEMENTATION
#include "stb_ds.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "constants.h"
#include "raylib.h"
#include <raymath.h>
#include "rlgl.h"
#include "world/blocks.h"
#include "world/lighting.h"
#include "world/mesher.h"
#include "world/worldgen.h"
#include "profiling/profiler.h"

#ifndef WORLD_DEBUG_LOGS
#define WORLD_DEBUG_LOGS 0
#endif

#if WORLD_DEBUG_LOGS
#define WORLD_LOG(...) TraceLog(LOG_INFO, __VA_ARGS__)
#else
#define WORLD_LOG(...) ((void)0)
#endif

/*
 * Lighting scheduler tuning.
 *
 * Units:
 * - *_NODES_PER_TICK_*: max light nodes processed by Lighting_Process per tick.
 * - *_THRESHOLD: pending nodes currently in LightUpdateQueue.
 *
 * Behavior:
 * - When queue backlog is high, we process more light nodes and load fewer chunks.
 * - On direct block edits, we do a small immediate settle pass to reduce visible
 *   one-tick lighting artifacts around the edited block.
 */
#define WORLD_LIGHT_NODES_PER_TICK_BASE 50000
#define WORLD_LIGHT_NODES_PER_TICK_BACKLOG 90000
#define WORLD_LIGHT_NODES_PER_TICK_OVERLOAD 130000
#define WORLD_LIGHT_QUEUE_BACKLOG_THRESHOLD 550000
#define WORLD_LIGHT_QUEUE_OVERLOAD_THRESHOLD 700000
#define WORLD_LIGHT_QUEUE_CAPACITY_HEADROOM 65536
#define WORLD_LIGHT_NODES_ON_BLOCK_EDIT 4096
/* An edge/corner edit affects at most four chunks, including diagonal AO samples. */
#define WORLD_EDIT_MESH_BUDGET 4

typedef struct WorldChunkEntry {
  int64_t key;
  VoxelChunk *value;
  Model *models[CHUNK_PASS_COUNT];
} WorldChunkEntry;

typedef struct ChunkSortEntry {
  Model *model;
  Vector3 position;
  float dist_sq;
} ChunkSortEntry;

static ChunkSortEntry *draw_entries[CHUNK_PASS_COUNT];

static int floor_mod16(int x) { return (unsigned int)x & 15u; }

static WorldChunkEntry *world_find_chunk(WorldChunkEntry *chunks, int64_t key) {
  return chunks ? hmgetp_null(chunks, key) : NULL;
}

static void world_free_chunk(WorldChunkEntry *entry) {
  for (int pass = 0; pass < CHUNK_PASS_COUNT; pass++) {
    Mesher_UnloadModel(&entry->models[pass]);
  }
  VoxelChunk_Shutdown(entry->value);
  free(entry->value);
}

enum {
  WORLD_DIRTY_QUEUE_NORMAL = 1,
  WORLD_DIRTY_QUEUE_PRIORITY = 2,
};

static void world_mark_chunk_dirty(World *world, int cx, int cz, bool priority) {
  if (world->mode != WORLD_REPLICATED)
    return;

  int64_t key = make_chunk_key(cx, cz);
  WorldChunkEntry *entry = world_find_chunk(world->chunks, key);
  if (!entry)
    return;

  VoxelChunk_SetState(entry->value, DIRTY);
  unsigned char queued = hmget(world->dirty_chunk_key_set, key);
  unsigned char requested = priority ? WORLD_DIRTY_QUEUE_PRIORITY : WORLD_DIRTY_QUEUE_NORMAL;
  if (queued >= requested)
    return;

  hmput(world->dirty_chunk_key_set, key, requested);
  if (priority) {
    arrput(world->dirty_chunk_priority_keys, key);
  } else {
    arrput(world->dirty_chunk_keys, key);
  }
}

static void world_mark_neighbors_dirty(World *world, int cx, int cz) {
  world_mark_chunk_dirty(world, cx, cz, false);
  world_mark_chunk_dirty(world, cx + 1, cz, false);
  world_mark_chunk_dirty(world, cx - 1, cz, false);
  world_mark_chunk_dirty(world, cx, cz + 1, false);
  world_mark_chunk_dirty(world, cx, cz - 1, false);
}

static void world_compact_dirty_chunk_queue(int64_t **queue, ptrdiff_t *read_index) {
  ptrdiff_t len;

  len = arrlen(*queue);
  if (*read_index <= 0) {
    return;
  }

  if (*read_index >= len) {
    arrsetlen(*queue, 0);
    *read_index = 0;
    return;
  }

  if (*read_index > 1024 && *read_index * 2 >= len) {
    arrdeln(*queue, 0, *read_index);
    *read_index = 0;
  }
}

static bool world_dequeue_dirty_chunk(World *world, bool priority, int64_t *out_key) {
  int64_t *keys = priority ? world->dirty_chunk_priority_keys : world->dirty_chunk_keys;
  ptrdiff_t *read_index =
      priority ? &world->dirty_chunk_priority_read_index : &world->dirty_chunk_read_index;
  unsigned char expected = priority ? WORLD_DIRTY_QUEUE_PRIORITY : WORLD_DIRTY_QUEUE_NORMAL;
  while (*read_index < arrlen(keys)) {
    int64_t key = keys[(*read_index)++];
    /* Promotion leaves a stale entry in the normal queue. */
    if (hmget(world->dirty_chunk_key_set, key) == expected) {
      hmdel(world->dirty_chunk_key_set, key);
      *out_key = key;
      return true;
    }
  }
  return false;
}

static int world_rebuild_dirty_chunks(World *world, int budget, bool priority_only) {
  int rebuilt = 0;
  int64_t key;
  while (rebuilt < budget &&
         (world_dequeue_dirty_chunk(world, true, &key) ||
          (!priority_only && world_dequeue_dirty_chunk(world, false, &key)))) {
    WorldChunkEntry *entry = world_find_chunk(world->chunks, key);
    if (!entry || !VoxelChunk_HasState(entry->value, DIRTY))
      continue;
    VoxelChunk *chunk = entry->value;
    WORLD_LOG("Rebuilding chunk (%d, %d)", chunk->cx, chunk->cz);
    Mesher_RebuildChunk(world, chunk, entry->models);
    VoxelChunk_UnsetState(chunk, DIRTY);
    rebuilt++;
  }
  return rebuilt;
}

static void world_mark_block_edit_dirty(World *world, int cx, int cz, int lx, int lz) {
  if (world->mode != WORLD_REPLICATED)
    return;
  int dx = lx == 0 ? -1 : lx == WORLD_CHUNK_SIZE_X - 1 ? 1 : 0;
  int dz = lz == 0 ? -1 : lz == WORLD_CHUNK_SIZE_Z - 1 ? 1 : 0;
  world_mark_chunk_dirty(world, cx, cz, true);
  if (dx)
    world_mark_chunk_dirty(world, cx + dx, cz, true);
  if (dz)
    world_mark_chunk_dirty(world, cx, cz + dz, true);
  if (dx && dz)
    world_mark_chunk_dirty(world, cx + dx, cz + dz, true);
}

static void world_relight_columns_around(World *world, int x, int z, int radius) {
  for (int dz = -radius; dz <= radius; dz++) {
    for (int dx = -radius; dx <= radius; dx++) {
      Lighting_RelightColumn(world, x + dx, z + dz);
    }
  }
}

static VoxelChunk *world_get_chunk(const World *world, int cx, int cz) {
  WorldChunkEntry *entry = world_find_chunk(world->chunks, make_chunk_key(cx, cz));
  return entry ? entry->value : NULL;
}

VoxelChunk *World_GetChunk(World *world, int cx, int cz) { return world_get_chunk(world, cx, cz); }

const VoxelChunk *World_GetChunkConst(const World *world, int cx, int cz) {
  return world_get_chunk(world, cx, cz);
}

VoxelChunk *World_GetOrCreateChunk(World *world, int cx, int cz) {
  VoxelChunk *existing = World_GetChunk(world, cx, cz);
  if (existing != NULL) {
    return existing;
  }

  VoxelChunk *chunk = (VoxelChunk *)calloc(1, sizeof(VoxelChunk));
  if (!chunk)
    return NULL;

  VoxelChunk_Init(chunk, cx, cz);
  if (world->mode == WORLD_SERVER) {
    WorldSaveLoadResult loaded =
        world->save_directory[0]
            ? WorldSave_ReadChunk(world->save_directory, chunk, world->storage_error)
            : WORLD_SAVE_MISSING;
    if (loaded == WORLD_SAVE_ERROR) {
      world->storage_load_failed = true;
      VoxelChunk_Shutdown(chunk);
      free(chunk);
      return NULL;
    }
    if (loaded == WORLD_SAVE_MISSING)
      WorldGen_GenerateChunk(&world->generator, chunk);
    else
      VoxelChunk_SetState(chunk, GENERATED);
    Lighting_InitializeChunkSkylight(world, chunk);
  } else {
    VoxelChunk_SetState(chunk, GENERATED);
  }

  hmputs(world->chunks, ((WorldChunkEntry){.key = make_chunk_key(cx, cz), .value = chunk}));

  if (world->mode == WORLD_REPLICATED) {
    world_mark_neighbors_dirty(world, cx, cz);
  }

  return chunk;
}

uint8_t World_GetBlock(const World *world, int x, int y, int z) {
  if (y < 0 || y >= WORLD_MAX_HEIGHT) {
    return BLOCK_AIR;
  }

  int cx = floor_div16(x);
  int cz = floor_div16(z);

  const VoxelChunk *chunk = World_GetChunkConst(world, cx, cz);
  if (chunk == NULL) {
    return BLOCK_AIR;
  }

  int lx = floor_mod16(x);
  int lz = floor_mod16(z);

  return VoxelChunk_GetBlock(chunk, lx, y, lz);
}

bool World_SetBlock(World *world, int x, int y, int z, uint8_t block_id) {
  if (y < 0 || y >= WORLD_MAX_HEIGHT) {
    return false;
  }

  int cx = floor_div16(x);
  int cz = floor_div16(z);
  int lx = floor_mod16(x);
  int lz = floor_mod16(z);

  VoxelChunk *chunk = World_GetChunk(world, cx, cz);
  if (chunk == NULL) {
    return false;
  }

  uint8_t existing = VoxelChunk_GetBlock(chunk, lx, y, lz);
  if (existing == block_id) {
    return false;
  }

  VoxelChunk_SetBlock(chunk, lx, y, lz, block_id);
  VoxelChunk_RecomputeHeightColumn(chunk, lx, lz, Block_Opacity);

  world_mark_block_edit_dirty(world, cx, cz, lx, lz);

  if (world->mode == WORLD_SERVER) {
    /* Relight nearby columns so edited block faces pick up skylight promptly. */
    world_relight_columns_around(world, x, z, 1);
    Lighting_QueueAround(world, x, y, z);
    Lighting_Process(world, WORLD_LIGHT_NODES_ON_BLOCK_EDIT);
  }
  return true;
}

int World_GetTopY(const World *world, int x, int z) {
  int cx = floor_div16(x);
  int cz = floor_div16(z);

  const VoxelChunk *chunk = World_GetChunkConst(world, cx, cz);
  if (chunk == NULL) {
    return 64;
  }

  int lx = floor_mod16(x);
  int lz = floor_mod16(z);
  return VoxelChunk_GetHeight(chunk, lx, lz);
}

int World_GetSkyLight(const World *world, int x, int y, int z) {
  if (y < 0) {
    return 0;
  }
  if (y >= WORLD_MAX_HEIGHT) {
    return 15;
  }

  int cx = floor_div16(x);
  int cz = floor_div16(z);

  const VoxelChunk *chunk = World_GetChunkConst(world, cx, cz);
  if (chunk == NULL) {
    return (y >= 64) ? 15 : 0;
  }

  int lx = floor_mod16(x);
  int lz = floor_mod16(z);
  return VoxelChunk_GetSkyLight(chunk, lx, y, lz);
}

void World_SetSkyLight(World *world, int x, int y, int z, int value) {
  if (y < 0 || y >= WORLD_MAX_HEIGHT) {
    return;
  }

  int cx = floor_div16(x);
  int cz = floor_div16(z);

  VoxelChunk *chunk = World_GetChunk(world, cx, cz);
  if (chunk == NULL) {
    return;
  }

  int lx = floor_mod16(x);
  int lz = floor_mod16(z);
  VoxelChunk_SetSkyLight(chunk, lx, y, lz, value);
  world_mark_chunk_dirty(world, cx, cz, false);
}

bool World_IsSolidAt(const World *world, int x, int y, int z) {
  uint8_t block_id = World_GetBlock(world, x, y, z);
  return Block_IsSolid(block_id);
}

bool World_CheckAABB(const World *world, BoundingBox box) {
  int min_x = (int)floorf(box.min.x + PHYSICS_EPSILON);
  int max_x = (int)floorf(box.max.x - PHYSICS_EPSILON);
  int min_y = (int)floorf(box.min.y + PHYSICS_EPSILON);
  int max_y = (int)floorf(box.max.y - PHYSICS_EPSILON);
  int min_z = (int)floorf(box.min.z + PHYSICS_EPSILON);
  int max_z = (int)floorf(box.max.z - PHYSICS_EPSILON);

  for (int x = min_x; x <= max_x; x++) {
    for (int y = min_y; y <= max_y; y++) {
      for (int z = min_z; z <= max_z; z++) {
        if (World_IsSolidAt(world, x, y, z)) {
          return true;
        }
      }
    }
  }

  return false;
}

bool World_CheckAABBForBlock(const World *world, BoundingBox box, uint8_t block_id) {
  int min_x = (int)floorf(box.min.x + PHYSICS_EPSILON);
  int max_x = (int)floorf(box.max.x - PHYSICS_EPSILON);
  int min_y = (int)floorf(box.min.y + PHYSICS_EPSILON);
  int max_y = (int)floorf(box.max.y - PHYSICS_EPSILON);
  int min_z = (int)floorf(box.min.z + PHYSICS_EPSILON);
  int max_z = (int)floorf(box.max.z - PHYSICS_EPSILON);

  for (int x = min_x; x <= max_x; x++) {
    for (int y = min_y; y <= max_y; y++) {
      for (int z = min_z; z <= max_z; z++) {
        if (World_GetBlock(world, x, y, z) == block_id) {
          return true;
        }
      }
    }
  }

  return false;
}

static BoundingBox liquid_query_box(BoundingBox box) {
  BoundingBox query = box;
  query.min.y += 0.4f;
  query.max.y -= 0.4f;
  return query;
}

bool World_IsAABBInWater(const World *world, BoundingBox box) {
  BoundingBox query = liquid_query_box(box);
  if (query.max.y <= query.min.y) {
    return false;
  }

  return World_CheckAABBForBlock(world, query, BLOCK_WATER);
}

bool World_IsAABBInLava(const World *world, BoundingBox box) {
  BoundingBox query = liquid_query_box(box);
  if (query.max.y <= query.min.y) {
    return false;
  }

  return World_CheckAABBForBlock(world, query, BLOCK_LAVA);
}

float World_GetAmbientMultiplier(const World *world) {
  float t = fmodf(world->world_time, 24000.0f) / 24000.0f;
  float sky = cosf((t - 0.25f) * 6.28318530718f) * 0.5f + 0.5f;
  return Clamp(0.22f + sky * 0.78f, 0.12f, 1.0f);
}

static bool generate_next_chunk(World *world, int center_cx, int center_cz) {
  int rd = world->render_distance;

  for (int dist = 0; dist <= rd; dist++) {
    if (dist == 0) {
      if (World_GetChunk(world, center_cx, center_cz) == NULL) {
        World_GetOrCreateChunk(world, center_cx, center_cz);
        return true;
      }
      continue;
    }

    for (int dx = -dist; dx <= dist; dx++) {
      int x = center_cx + dx;

      int z0 = center_cz - dist;
      if (World_GetChunk(world, x, z0) == NULL) {
        World_GetOrCreateChunk(world, x, z0);
        return true;
      }

      int z1 = center_cz + dist;
      if (World_GetChunk(world, x, z1) == NULL) {
        World_GetOrCreateChunk(world, x, z1);
        return true;
      }
    }

    for (int dz = -dist + 1; dz <= dist - 1; dz++) {
      int z = center_cz + dz;

      int x0 = center_cx - dist;
      if (World_GetChunk(world, x0, z) == NULL) {
        World_GetOrCreateChunk(world, x0, z);
        return true;
      }

      int x1 = center_cx + dist;
      if (World_GetChunk(world, x1, z) == NULL) {
        World_GetOrCreateChunk(world, x1, z);
        return true;
      }
    }
  }

  return false;
}

static int world_chunk_generation_budget(const World *world) {
  if (world->light_queue->count >= WORLD_LIGHT_QUEUE_OVERLOAD_THRESHOLD) {
    return 0;
  }
  if (world->light_queue->count >= WORLD_LIGHT_QUEUE_BACKLOG_THRESHOLD) {
    return 1;
  }
  return 2;
}

static int world_lighting_budget(const World *world) {
  if (world->light_queue->count >= WORLD_LIGHT_QUEUE_OVERLOAD_THRESHOLD) {
    return WORLD_LIGHT_NODES_PER_TICK_OVERLOAD;
  }
  if (world->light_queue->count >= WORLD_LIGHT_QUEUE_BACKLOG_THRESHOLD) {
    return WORLD_LIGHT_NODES_PER_TICK_BACKLOG;
  }
  return WORLD_LIGHT_NODES_PER_TICK_BASE;
}

static void unload_far_chunks(World *world, int center_cx, int center_cz) {
  ptrdiff_t count = hmlen(world->chunks);
  if (count == 0)
    return;

  int64_t *keys_to_remove = NULL;

  for (ptrdiff_t i = 0; i < count; i++) {
    const VoxelChunk *chunk = world->chunks[i].value;
    int cx = chunk->cx;
    int cz = chunk->cz;

    int dx = cx - center_cx;
    int dz = cz - center_cz;
    int chebyshev_dist = (abs(dx) > abs(dz)) ? abs(dx) : abs(dz); /* max(|dx|, |dz|) */
    int unload_dist = world->render_distance + 2;

    if (chebyshev_dist > unload_dist) {
      WORLD_LOG("Marking chunk (%d, %d) for unload (chebyshev=%d, threshold=%d)", cx, cz,
                chebyshev_dist, unload_dist);
      arrput(keys_to_remove, world->chunks[i].key);
    }
  }

  ptrdiff_t remove_count = arrlen(keys_to_remove);
  if (remove_count > 0) {
    WORLD_LOG("Unloading %td chunks", remove_count);
  }

  for (ptrdiff_t i = 0; i < remove_count; i++) {
    WorldChunkEntry *entry = world_find_chunk(world->chunks, keys_to_remove[i]);
    /* Keep the chunk resident when saving fails. */
    if (world->save_directory[0] &&
        !WorldSave_WriteChunk(world->save_directory, entry->value, world->storage_error))
      continue;
    world_free_chunk(entry);
    hmdel(world->chunks, keys_to_remove[i]);
  }

  arrfree(keys_to_remove);
}

static bool world_init(World *world, int render_distance, WorldMode mode) {
  memset(world, 0, sizeof(*world));
  if (!Blocks_Init()) {
    snprintf(world->storage_error, sizeof(world->storage_error),
             "Could not load block definitions from assets/blocks.");
    return false;
  }
  world->mode = mode;
  world->render_distance = (int)Clamp((float)render_distance, 2.0f, 12.0f);
  world->world_time = 6000.0f;
  return true;
}

bool World_InitServer(World *world, int64_t seed, int render_distance, const char *save_directory) {
  if (!world_init(world, render_distance, WORLD_SERVER))
    return false;
  if (save_directory)
    snprintf(world->save_directory, sizeof(world->save_directory), "%s", save_directory);

  WorldGen_Init(&world->generator, seed);
  world->light_queue = malloc(sizeof(*world->light_queue));
  LightQueue_Init(world->light_queue,
                  WORLD_LIGHT_QUEUE_OVERLOAD_THRESHOLD + WORLD_LIGHT_QUEUE_CAPACITY_HEADROOM);

  for (int cz = -1; cz <= 1; cz++) {
    for (int cx = -1; cx <= 1; cx++) {
      World_GetOrCreateChunk(world, cx, cz);
    }
  }

  for (int i = 0; i < 12 && world->light_queue->count > 0; i++) {
    Lighting_Process(world, world_lighting_budget(world));
  }
  return true;
}

bool World_InitReplicated(World *world, int render_distance, Texture2D terrain_texture) {
  if (!world_init(world, render_distance, WORLD_REPLICATED))
    return false;
  world->terrain_texture = terrain_texture;

  const float offset = 0.05f;
  for (int i = 0; i <= 15; i++) {
    float factor = 1.0f - (float)i / 15.0f;
    world->light_lut[i] = (1.0f - factor) / (factor * 3.0f + 1.0f) * (1.0f - offset) + offset;
  }
  return true;
}

bool World_SaveChunks(World *world) {
  if (!world->save_directory[0])
    return true;
  if (world->storage_load_failed)
    return false;
  ptrdiff_t count = hmlen(world->chunks);
  for (ptrdiff_t i = 0; i < count; i++) {
    const VoxelChunk *chunk = world->chunks[i].value;
    if (!WorldSave_WriteChunk(world->save_directory, chunk, world->storage_error))
      return false;
  }
  world->storage_error[0] = '\0';
  return true;
}

void World_Shutdown(World *world) {
  ptrdiff_t count = hmlen(world->chunks);
  for (ptrdiff_t i = 0; i < count; i++) {
    world_free_chunk(&world->chunks[i]);
  }
  hmfree(world->chunks);
  arrfree(world->dirty_chunk_priority_keys);
  world->dirty_chunk_priority_read_index = 0;
  arrfree(world->dirty_chunk_keys);
  world->dirty_chunk_read_index = 0;
  hmfree(world->dirty_chunk_key_set);
  if (world->mode == WORLD_REPLICATED) {
    for (int pass = 0; pass < CHUNK_PASS_COUNT; pass++) {
      arrfree(draw_entries[pass]);
    }
    Mesher_Shutdown();
  }

  if (world->light_queue != NULL) {
    LightQueue_Shutdown(world->light_queue);
    free(world->light_queue);
    world->light_queue = NULL;
  }

  if (world->mode == WORLD_SERVER) {
    WorldGen_Shutdown(&world->generator);
  }
}

void World_Update(World *world, Vector3 player_pos, float dt) {
  Profiler_BeginSection("WorldUpdate");

  if (world->mode == WORLD_SERVER) {
    world->world_time += dt * 20.0f;
    int player_cx = floor_div16((int)floorf(player_pos.x));
    int player_cz = floor_div16((int)floorf(player_pos.z));

    Profiler_BeginSection("ChunkLoading");
    unload_far_chunks(world, player_cx, player_cz);

    int chunk_generation_budget = world_chunk_generation_budget(world);
    for (int i = 0; i < chunk_generation_budget; i++) {
      if (!generate_next_chunk(world, player_cx, player_cz)) {
        break;
      }
    }
    Profiler_EndSection();

    Profiler_BeginSection("Lighting");
    Lighting_Process(world, world_lighting_budget(world));
    Profiler_EndSection();
  } else if (world->mode == WORLD_REPLICATED) {
    Profiler_BeginSection("ChunkMeshing");
    /* Edits bypass the streaming throttle. Rebuild their boundary dependencies
     * together before rendering, and defer background work on edit ticks. */
    int rebuilt = world_rebuild_dirty_chunks(world, WORLD_EDIT_MESH_BUDGET, true);
    if (rebuilt > 0) {
      world->replicated_mesh_skip_ticks = 1;
    } else if (world->replicated_mesh_skip_ticks > 0) {
      world->replicated_mesh_skip_ticks--;
    } else {
      rebuilt = world_rebuild_dirty_chunks(world, 1, false);
      world->replicated_mesh_skip_ticks = 1;
    }
    world_compact_dirty_chunk_queue(&world->dirty_chunk_priority_keys,
                                    &world->dirty_chunk_priority_read_index);
    world_compact_dirty_chunk_queue(&world->dirty_chunk_keys, &world->dirty_chunk_read_index);

    if (rebuilt > 0) {
      WORLD_LOG("Total rebuilt: %d chunks", rebuilt);
    }
    Profiler_EndSection();
  }

  Profiler_EndSection(); // WorldUpdate
}

static int compare_front_to_back(const void *a, const void *b) {
  const ChunkSortEntry *left = a;
  const ChunkSortEntry *right = b;
  if (left->dist_sq < right->dist_sq)
    return -1;
  if (left->dist_sq > right->dist_sq)
    return 1;
  return 0;
}

static int compare_back_to_front(const void *a, const void *b) {
  return compare_front_to_back(b, a);
}

static void collect_visible_chunks(const World *world, Vector3 camera_position) {
  int cam_cx = floor_div16((int)floorf(camera_position.x));
  int cam_cz = floor_div16((int)floorf(camera_position.z));
  int rd = world->render_distance + 1;

  for (int pass = 0; pass < CHUNK_PASS_COUNT; pass++) {
    arrsetlen(draw_entries[pass], 0);
  }

  for (ptrdiff_t i = 0; i < hmlen(world->chunks); i++) {
    const WorldChunkEntry *entry = &world->chunks[i];
    const VoxelChunk *chunk = entry->value;
    if (abs(chunk->cx - cam_cx) > rd || abs(chunk->cz - cam_cz) > rd)
      continue;

    Vector3 position = {(float)(chunk->cx * WORLD_CHUNK_SIZE_X), 0.0f,
                        (float)(chunk->cz * WORLD_CHUNK_SIZE_Z)};
    float dx = position.x + WORLD_CHUNK_SIZE_X * 0.5f - camera_position.x;
    float dz = position.z + WORLD_CHUNK_SIZE_Z * 0.5f - camera_position.z;
    float distance_sq = dx * dx + dz * dz;
    for (int pass = 0; pass < CHUNK_PASS_COUNT; pass++) {
      if (entry->models[pass]) {
        arrput(draw_entries[pass], ((ChunkSortEntry){entry->models[pass], position, distance_sq}));
      }
    }
  }
}

static void draw_pass(ChunkRenderPass pass, bool front_to_back, Color tint) {
  ChunkSortEntry *entries = draw_entries[pass];
  ptrdiff_t count = arrlen(entries);
  if (count > 1) {
    qsort(entries, (size_t)count, sizeof(*entries),
          front_to_back ? compare_front_to_back : compare_back_to_front);
  }
  for (ptrdiff_t i = 0; i < count; i++) {
    DrawModel(*entries[i].model, entries[i].position, 1.0f, tint);
  }
}

void World_Draw(World *world, const Camera3D *camera, float ambient_multiplier) {
  if (world->mode != WORLD_REPLICATED) {
    return;
  }

  collect_visible_chunks(world, camera->position);
  unsigned char a = (unsigned char)(Clamp(ambient_multiplier, 0.15f, 1.0f) * 255.0f);
  Color opaque_tint = {a, a, a, 255};
  Color water_tint = {a, a, a, 180};

  draw_pass(CHUNK_PASS_SOLID, true, opaque_tint);
  rlDisableBackfaceCulling();
  draw_pass(CHUNK_PASS_CUTOUT, false, opaque_tint);
  draw_pass(CHUNK_PASS_TRANSLUCENT_SOLID, true, opaque_tint);
  rlDisableDepthMask();
  draw_pass(CHUNK_PASS_WATER, false, water_tint);
  rlEnableDepthMask();
  rlEnableBackfaceCulling();
}

bool World_ApplyChunkData(World *world, int cx, int cz, const uint8_t *blocks, size_t blocks_size,
                          const uint8_t *skylight, size_t skylight_size, const uint8_t *heightmap,
                          size_t heightmap_size) {
  VoxelChunk *chunk;

  if (blocks_size != WORLD_CHUNK_VOLUME || skylight_size != WORLD_CHUNK_LIGHT_BYTES ||
      heightmap_size != (WORLD_CHUNK_SIZE_X * WORLD_CHUNK_SIZE_Z)) {
    return false;
  }

  chunk = World_GetChunk(world, cx, cz);
  if (chunk == NULL) {
    chunk = (VoxelChunk *)calloc(1, sizeof(VoxelChunk));
    if (chunk == NULL) {
      return false;
    }
    VoxelChunk_Init(chunk, cx, cz);
    hmputs(world->chunks, ((WorldChunkEntry){.key = make_chunk_key(cx, cz), .value = chunk}));
  }

  memcpy(chunk->blocks, blocks, blocks_size);
  memcpy(chunk->skylight, skylight, skylight_size);
  memcpy(chunk->heightmap, heightmap, heightmap_size);

  VoxelChunk_SetState(chunk, GENERATED);
  VoxelChunk_UnsetState(chunk, LIGHTDIRTY);
  if (world->mode == WORLD_REPLICATED) {
    world_mark_neighbors_dirty(world, cx, cz);
  } else {
    VoxelChunk_UnsetState(chunk, DIRTY);
  }

  return true;
}

bool World_ApplyBlockDelta(World *world, int x, int y, int z, uint8_t block_id, uint8_t skylight) {
  int cx, cz, lx, lz;
  VoxelChunk *chunk;

  if (y < 0 || y >= WORLD_MAX_HEIGHT) {
    return false;
  }

  cx = floor_div16(x);
  cz = floor_div16(z);
  lx = floor_mod16(x);
  lz = floor_mod16(z);
  chunk = World_GetChunk(world, cx, cz);
  if (chunk == NULL) {
    return false;
  }

  VoxelChunk_SetBlock(chunk, lx, y, lz, block_id);
  VoxelChunk_SetSkyLight(chunk, lx, y, lz, skylight);
  VoxelChunk_RecomputeHeightColumn(chunk, lx, lz, Block_Opacity);

  world_mark_block_edit_dirty(world, cx, cz, lx, lz);

  return true;
}

bool World_RemoveChunk(World *world, int cx, int cz) {
  int64_t key = make_chunk_key(cx, cz);
  WorldChunkEntry *entry = world_find_chunk(world->chunks, key);
  if (!entry)
    return false;

  world_free_chunk(entry);
  hmdel(world->chunks, key);
  return true;
}

void World_SetTime(World *world, float world_time) { world->world_time = world_time; }
