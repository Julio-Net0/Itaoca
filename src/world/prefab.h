#ifndef PREFAB_H
#define PREFAB_H

#include "core/vecmath.h"
#include "world/block_id.h"
#include <stdbool.h>
#include <stdint.h>

struct World;
struct Chunk;

enum {
  MAX_PREFAB_NAME_SIZE = 32,
  MAX_PREFABS = 256,
  // Largest X or Z size a prefab may have; see the structure pass in feature.c.
  MAX_PREFAB_FOOTPRINT = 16
};

// One occupied block of a prefab. Positions are local to the prefab origin and
// the block id is already resolved from the palette at load time. Air cells are
// not stored (the format is sparse), so a prefab holds exactly CellCount of
// these. Byte positions keep the packed array tight; prefab axes stay well under
// 256 blocks.
typedef struct {
  unsigned char X;
  unsigned char Y;
  unsigned char Z;
  // Root legs (prefab "rootBlocks", lowest cell of its column): how far the
  // leg reaches down to the ground; 0 for every other cell.
  unsigned char RootDepth;
  BlockID BlockId;
  // Written instead of BlockId over water (prefab "underwater").
  BlockID WetBlockId;
} PrefabCell;

// What far-away terrain needs to know of a prefab's leaves, measured once at
// load time. Heights are relative to the stamp anchor's cell, distances to the
// anchor column; all fields are 0 unless HasCanopy.
enum { PREFAB_CANOPY_HEIGHTS = 32 };

typedef struct {
  // Most frequent leaf block, and the most frequent block of the trunk.
  BlockID CanopyBlock;
  BlockID TrunkBlock;
  // Farthest column of the tree along either axis: its reach around the anchor.
  int16_t CanopyRadius;
  // Block columns with a leaf at height N or above: the ground the crown shades
  // where terrain hides what is below.
  int16_t CanopyColumnsAbove[PREFAB_CANOPY_HEIGHTS];
  int16_t CanopyLeafCount;
  bool HasCanopy;
} PrefabCanopy;

// One voxel column of a tree as the LOD shows it at level 1 (2x2x2 blocks),
// standing alone and thinned by the rule of world/lod/lod_canopy.h: bit N is N
// voxels above the one holding the anchor's cell, X and Z count voxels from it
// in the prefab's own axes. Voxels the ground under the anchor reaches into are
// left out: they stay ground. So are the blocks above the last row, which
// registering warns about.
enum {
  PREFAB_CROWN_ROWS = 32,
  // How the anchor's cell can lie in its voxel: one bit per axis.
  PREFAB_CROWN_PHASES = 8
};

typedef struct {
  uint32_t Leaves;
  uint32_t Wood;
  int8_t X;
  int8_t Z;
} PrefabCrownColumn;

// Compiled, renderer-free prefab: dimensions plus a flat heap array of occupied
// cells. No palette strings or cJSON nodes are retained after load.
//
// Never written once registered, so chunk and LOD workers read it without a
// lock: registering the name again publishes a new Prefab at the same index and
// keeps this one, which a worker may still be stamping, valid and unchanged.
typedef struct Prefab {
  // Place in the registry, shared by every version of the prefab.
  int Index;
  // The version this one took the place of, NULL for the first.
  struct Prefab *Replaced;
  char Name[MAX_PREFAB_NAME_SIZE];
  int SizeX;
  int SizeY;
  int SizeZ;
  // Optional stamp anchor, local to the prefab. Valid only when HasOrigin is
  // set; otherwise stamping uses the default horizontal-center / base placement.
  int OriginX;
  int OriginY;
  int OriginZ;
  PrefabCell *Cells;
  int CellCount;
  bool HasOrigin;
  // Orientation eligibility for the feature pass, both default true. When
  // AllowRotation is false the prefab is locked to its canonical Y-axis
  // rotation; when AllowMirror is false it is never horizontally mirrored.
  bool AllowRotation;
  bool AllowMirror;
  // Water blocks above the ground the anchor may stand under (prefab
  // "maxWaterDepth"); a prefab with one stamps over water too. 0 keeps the
  // anchor above the water level. MinWaterDepth ("minWaterDepth") is the
  // least water it needs over the ground, 0 for none.
  int MaxWaterDepth;
  int MinWaterDepth;
  // Deepest root leg (PrefabCell RootDepth); 0 without "rootBlocks".
  int RootDepth;
  PrefabCanopy Canopy;
  // The voxel columns of a prefab with a canopy, NULL without one: those of
  // phase P (PrefabCrownPhase) from CrownStart[P] up to CrownStart[P + 1].
  PrefabCrownColumn *Crown;
  int CrownStart[PREFAB_CROWN_PHASES + 1];
} Prefab;

// Empties the registry and frees every prefab, replaced ones included: only
// while no chunk worker runs.
void InitPrefabRegistry(void);
void LoadAllPrefabs(const char *DirectoryPath);

// Parse, compile, and register a single prefab JSON file into the runtime
// registry. Replaces an existing prefab of the same name in place, otherwise
// appends a new entry. Returns true on success; on failure the registry is as
// it was. Safe while workers read the registry, but only one thread at a time
// may register.
bool RegisterPrefabFile(const char *FilePath);
const Prefab *GetPrefab(const char *Name);
const Prefab *GetPrefabByIndex(int Index);

// Resolve a prefab name to its registry index, or -1 when the name is NULL or
// matches no loaded prefab. Lets data-driven tables (e.g. biome structure sets)
// store a stable index at load time and skip string compares during generation.
int GetPrefabIndexByName(const char *Name);

int GetLoadedPrefabsCount(void);

// Write each packed cell of Prefab into the world at Origin plus the cell's
// local offset, routing through SetBlockInWorld so affected chunks are marked
// dirty for remeshing.
void StampPrefab(struct World *World, const Prefab *Prefab, Vec3 Origin);

// Write Prefab into a single chunk's block data at the given world origin,
// clipped to that chunk: cells mapping outside the chunk are skipped, and a cell
// is written only over air, updating SolidBlockCount. The world origin is the
// stamp anchor — the prefab's declared origin is subtracted when set, otherwise
// the prefab is horizontally centered with its base at Y so the trunk lands on
// the chosen column. Unlike StampPrefab this never routes through the world or
// render layers, so it is safe on the chunk a worker thread already owns.
//
// Orientation is a 0-7 code applied to each cell's horizontal offset from the
// anchor column, leaving heights untouched: bits 0-1 select a Y-axis rotation
// (0/90/180/270 degrees) and bit 2 selects a horizontal mirror applied before
// the rotation. Code 0 is the canonical, untransformed placement. The anchor
// column stays fixed under any orientation, so the trunk lands on the chosen
// column and chunks re-deriving an overhanging structure stamp complementary
// fragments.
void StampPrefabIntoChunk(struct Chunk *ChunkVal, const Prefab *PrefabVal,
                          int WorldOriginX, int WorldOriginY, int WorldOriginZ,
                          int Orientation);

// Offset of cell Index of a prefab from the cell it is stamped at, under
// Orientation (as StampPrefabIntoChunk places it).
void PrefabCellOffset(const Prefab *PrefabVal, int Index, int Orientation,
                      int *OutDx, int *OutDy, int *OutDz);

// The phase of the Crown of a prefab whose anchor cell lies at world block
// (AnchorX, AnchorY, AnchorZ) under Orientation.
int PrefabCrownPhase(int Orientation, int AnchorX, int AnchorY, int AnchorZ);

// Level-1 voxels from the anchor's to a column of that phase, under Orientation.
void PrefabCrownOffset(const PrefabCrownColumn *Column, int Orientation, int *OutDx,
                       int *OutDz);

// Whether a prefab may be anchored on ground whose top is Surface under a
// column whose water level is WaterLevel.
bool PrefabAnchorTakesWater(const Prefab *PrefabVal, int Surface,
                            int WaterLevel);

// The terrain top of block column (X, Z), for root legs.
typedef int (*PrefabTopFn)(int X, int Z, void *Context);

// Extends the root legs of a prefab stamped as by StampPrefabIntoChunk down to
// the ground: from below each leg standing above its column's terrain top
// (TopAt), at most the leg's RootDepth blocks, over air and water.
void StampPrefabRoots(struct Chunk *ChunkVal, const Prefab *PrefabVal,
                      int WorldOriginX, int WorldOriginY, int WorldOriginZ,
                      int Orientation, PrefabTopFn TopAt, void *Context);

#endif
