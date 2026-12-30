#ifndef BLOCK_SYSTEM_H
#define BLOCK_SYSTEM_H

#include <stdint.h>
#include "core/color.h"
#include "core/tint.h"
#include "world/block_id.h"
#include <stdbool.h>

#define BLOCK_REGISTRY_SIZE 4096
#define MAX_BLOCK_NAME_SIZE 48
// Matches the 12-bit texture layer field of the packed chunk vertex.
#define MAX_BLOCK_TEXTURES 4096
#define MAX_TEXTURE_NAME_SIZE 64

// Side overlays reach the shader through a small slot table rather than a full
// layer index per vertex: slot 0 means "no overlay" and slots 1..15 map to a
// texture layer. 4 bits of the packed vertex carry the slot.
#define OVERLAY_SLOT_COUNT 16
#define NO_OVERLAY_SLOT 0

// Sentinel for "this block has no side overlay". Negative so it can never
// collide with a real texture array layer, and so the shader can test for it.
#define NO_TEXTURE_OVERLAY (-1)

// How a block's geometry is meshed. CUBE is the default six-faced box; CROSS is
// a non-cube billboard (two intersecting diagonal quads) used by flora and other
// thin decorations. A CROSS block is always non-solid and non-occluding.
typedef enum {
  BLOCK_RENDER_CUBE = 0,
  BLOCK_RENDER_CROSS
} BlockRenderType;

// Creative inventory tab a block is listed under, from the optional "category"
// property. BLOCK_CATEGORY_NONE keeps a block out of every tab.
typedef enum {
  BLOCK_CATEGORY_BUILDING = 0,
  BLOCK_CATEGORY_COLORED,
  BLOCK_CATEGORY_NATURAL,
  BLOCK_CATEGORY_NONE,
  BLOCK_CATEGORY_COUNT
} BlockCategory;

typedef struct {
  int TexTop;
  int TexSide;
  int TexBottom;
  int Id;

  // Optional second texture layer composited over the side faces, from
  // "texSideOverlay". Its alpha selects which texels belong to the overlay, and
  // only those take the biome tint — the base side texture never does. This is
  // what lets a grass block tint its grass fringe while the dirt under it keeps
  // its own colour. NO_TEXTURE_OVERLAY when the block declares none.
  int TexSideOverlay;

  // Overlay slot (1..OVERLAY_SLOT_COUNT-1) the mesher packs for side faces, or
  // NO_OVERLAY_SLOT when TexSideOverlay is NO_TEXTURE_OVERLAY.
  int SideOverlaySlot;

  // Which biome palette this block's faces are multiplied by, from the optional
  // "tint" property. TINT_NONE leaves the block at its texture's own colors.
  TintSource Tint;
  // The colour a TINT_CONSTANT block is multiplied by, from "#RRGGBB".
  Color8 TintColor;

  // Geometry kind, from the optional "render" property. CROSS forces the block
  // non-solid and non-occluding so it never culls neighbors or casts AO.
  BlockRenderType RenderType;

  BlockCategory Category;

  bool IsTransparent;
  bool IsSolid;
  // From the optional "sideCap" (default: true when "texSideOverlay" is set).
  // The side texture is a one-block cap over TexBottom, like grass over dirt:
  // a face taller than one block shows the cap only along its top block and
  // TexBottom below it, instead of repeating the cap.
  bool SideCap;
  // From the optional "submerged": the cell also holds water (FluidId), which
  // culls faces and carries sky light as water does and stays when the block
  // is broken.
  bool IsSubmerged;
  // From the optional "ambientOcclusion", default true: false gives the
  // block's own faces no ambient occlusion, as for leaves, so neighbouring
  // faces of it merge. The block still occludes the faces of others.
  bool AmbientOcclusion;
  int FluidId;

  // The names go last: the mesher reads every field above for each face, and
  // keeping them ahead of the 96 name bytes keeps them in one cache line.
  // Reference key used by biomes, prefabs and GetBlockIdByName.
  char Name[MAX_BLOCK_NAME_SIZE];
  // Label shown to the player, from the optional "displayName"; equals Name
  // when the definition declares none.
  char DisplayName[MAX_BLOCK_NAME_SIZE];
} BlockType;

// Leaves: see-through solid cubes without ambient occlusion of their own,
// which sets them apart from glass, ice and roots.
static inline bool BlockIsFoliage(const BlockType *Def) {
  return Def->RenderType == BLOCK_RENDER_CUBE && Def->IsTransparent && Def->IsSolid &&
         !Def->AmbientOcclusion;
}

BlockType *GetBlockRegistry(void);

void InitBlockRegistry(void);
void LoadAllBlockDefinitions(const char *DirectoryPath);
BlockType *GetBlockDef(int Id);
int GetBlockIdByName(const char *Name);
int GetLoadedBlocksCount(void);
// The fluid a cell holding Id also holds: FluidId of a submerged block, air
// otherwise.
BlockID BlockSubmergedFluid(BlockID Id);
// FNV-1a over every registered block's id and name: equal for registries that
// map the same names to the same ids, so data stored by block id (the LOD disk
// cache) can tell when it no longer means the same blocks.
uint64_t GetBlockRegistryHash(void);
int GetBlockTextureCount(void);
const char *GetBlockTextureName(int Index);
// Slot -> texture layer table with OVERLAY_SLOT_COUNT entries. Entry 0 and
// unused slots hold NO_TEXTURE_OVERLAY.
const int *GetOverlaySlotLayers(void);

// Side-cap triples, one per distinct side texture layer of a SideCap block
// whose side and bottom textures differ: entry 3i is the side layer, 3i + 1
// the block's top layer and 3i + 2 its bottom layer, drawn under the cap. At
// most SIDE_CAP_MAX triples.
#define SIDE_CAP_MAX 16
const int *GetSideCapTriples(void);
int GetSideCapCount(void);

#endif
