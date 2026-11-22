#include "world/blocks.h"

#include <cJSON.h>
#include <limits.h>
#include <pthread.h>
#include <raylib.h>
#include <stdio.h>
#include <string.h>

#define BLOCK_DATA_DIR "assets/blocks"

typedef struct BlockProperties {
  char namespace_name[64];
  char name[64];
  char display_name[128];
  int durability;
  bool liquid;
  bool replaceable;
} BlockProperties;

static const BlockId builtin_ids[] = {
    BLOCK_AIR,    BLOCK_STONE,     BLOCK_GRASS,      BLOCK_DIRT,   BLOCK_BEDROCK,
    BLOCK_WATER,  BLOCK_LAVA,      BLOCK_SAND,       BLOCK_GRAVEL, BLOCK_LOG,
    BLOCK_LEAVES, BLOCK_SANDSTONE, BLOCK_TALL_GRASS, BLOCK_ICE,
};

static VoxelBlockDef block_defs[256];
static BlockProperties block_properties[256];
VoxelBlockRegistry g_block_registry = {
    .blocks = block_defs,
    .count = sizeof(block_defs) / sizeof(block_defs[0]),
};

static bool read_string(const cJSON *item, char *out, size_t capacity) {
  const char *value = cJSON_GetStringValue(item);
  if (!value || !value[0] || strlen(value) >= capacity)
    return false;
  strcpy(out, value);
  return true;
}

static bool read_bool(const cJSON *item, bool *out) {
  if (!cJSON_IsBool(item))
    return false;
  *out = cJSON_IsTrue(item);
  return true;
}

static bool read_int(const cJSON *item, int max, int *out) {
  if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint || item->valueint < 0 ||
      item->valueint > max)
    return false;
  *out = item->valueint;
  return true;
}

static bool read_block(const cJSON *root, VoxelBlockDef *def, BlockProperties *properties,
                       int *id) {
  if (!cJSON_IsObject(root) ||
      !read_int(cJSON_GetObjectItemCaseSensitive(root, "id"), UINT8_MAX, id) ||
      !read_string(cJSON_GetObjectItemCaseSensitive(root, "namespace"), properties->namespace_name,
                   sizeof(properties->namespace_name)) ||
      !read_string(cJSON_GetObjectItemCaseSensitive(root, "name"), properties->name,
                   sizeof(properties->name)) ||
      !read_string(cJSON_GetObjectItemCaseSensitive(root, "display_name"), properties->display_name,
                   sizeof(properties->display_name)) ||
      !read_bool(cJSON_GetObjectItemCaseSensitive(root, "solid"), &def->solid) ||
      !read_bool(cJSON_GetObjectItemCaseSensitive(root, "opaque"), &def->opaque) ||
      !read_bool(cJSON_GetObjectItemCaseSensitive(root, "translucent"), &def->translucent) ||
      !read_bool(cJSON_GetObjectItemCaseSensitive(root, "liquid"), &properties->liquid) ||
      !read_bool(cJSON_GetObjectItemCaseSensitive(root, "replaceable"), &properties->replaceable) ||
      !read_int(cJSON_GetObjectItemCaseSensitive(root, "opacity"), 15, &def->opacity) ||
      !read_int(cJSON_GetObjectItemCaseSensitive(root, "durability"), INT_MAX,
                &properties->durability))
    return false;

  const cJSON *textures = cJSON_GetObjectItemCaseSensitive(root, "textures");
  const cJSON *tint = cJSON_GetObjectItemCaseSensitive(root, "tint");
  if (!cJSON_IsArray(textures) || cJSON_GetArraySize(textures) != 6 || !cJSON_IsArray(tint) ||
      cJSON_GetArraySize(tint) != 6)
    return false;

  for (int face = 0; face < 6; face++) {
    const cJSON *rgb = cJSON_GetArrayItem(tint, face);
    if (!read_int(cJSON_GetArrayItem(textures, face), 255, &def->textures[face]) ||
        !cJSON_IsArray(rgb) || cJSON_GetArraySize(rgb) != 3)
      return false;

    for (int channel = 0; channel < 3; channel++) {
      int component;
      if (!read_int(cJSON_GetArrayItem(rgb, channel), 255, &component))
        return false;
      def->tint[face][channel] = (uint8_t)component;
    }
  }
  return true;
}

static bool load_block_file(const char *path, VoxelBlockDef defs[256],
                            BlockProperties properties[256]) {
  char *text = LoadFileText(path);
  cJSON *root = text ? cJSON_ParseWithOpts(text, NULL, true) : NULL;
  VoxelBlockDef def = {0};
  BlockProperties block = {0};
  int id;
  bool valid = read_block(root, &def, &block, &id);
  cJSON_Delete(root);
  UnloadFileText(text);

  if (!valid) {
    fprintf(stderr, "Invalid block definition in %s\n", path);
    return false;
  }
  if (properties[id].name[0]) {
    fprintf(stderr, "Duplicate block ID %d in %s\n", id, path);
    return false;
  }
  for (int i = 0; i < 256; i++) {
    if (strcmp(properties[i].name, block.name) == 0 &&
        strcmp(properties[i].namespace_name, block.namespace_name) == 0) {
      fprintf(stderr, "Duplicate block name %s:%s in %s\n", block.namespace_name, block.name, path);
      return false;
    }
  }
  defs[id] = def;
  properties[id] = block;
  return true;
}

static bool load_blocks(void) {
  VoxelBlockDef defs[256] = {0};
  BlockProperties properties[256] = {0};
  FilePathList files = LoadDirectoryFilesEx(BLOCK_DATA_DIR, ".json", false);
  bool valid = true;
  for (unsigned int i = 0; i < files.count && valid; i++)
    valid = load_block_file(files.paths[i], defs, properties);

  for (size_t i = 0; i < sizeof(builtin_ids) / sizeof(builtin_ids[0]) && valid; i++) {
    BlockId id = builtin_ids[i];
    if (!properties[id].name[0]) {
      fprintf(stderr, "Missing definition for block ID %d in %s\n", id, BLOCK_DATA_DIR);
      valid = false;
    }
  }
  if (valid && files.count != sizeof(builtin_ids) / sizeof(builtin_ids[0])) {
    fprintf(stderr, "Unexpected block IDs in %s\n", BLOCK_DATA_DIR);
    valid = false;
  }
  UnloadDirectoryFiles(files);

  if (valid) {
    memcpy(block_defs, defs, sizeof(block_defs));
    memcpy(block_properties, properties, sizeof(block_properties));
  }
  return valid;
}

bool Blocks_Init(void) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static bool loaded = false;

  pthread_mutex_lock(&lock);
  if (!loaded)
    loaded = load_blocks();
  bool success = loaded;
  pthread_mutex_unlock(&lock);
  return success;
}

const char *Block_GetDisplayName(uint8_t block_id) {
  const char *name = block_properties[block_id].display_name;
  return name[0] ? name : "Unknown block";
}

int Block_GetDurability(uint8_t block_id) { return block_properties[block_id].durability; }

bool Block_IsLiquid(uint8_t block_id) { return block_properties[block_id].liquid; }

bool Block_IsReplaceable(uint8_t block_id) { return block_properties[block_id].replaceable; }
