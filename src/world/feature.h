#ifndef FEATURE_H
#define FEATURE_H

#include "world/biome.h"
#include "world/chunk.h"
#include "world/prefab.h"
#include "world/surface_rules.h"
#include <stdbool.h>
#include <stdint.h>

// Deterministic, renderer-free pass that stamps prefab structures into a freshly
// generated chunk. The prefab for each candidate column is drawn from the
// weighted structure set of the biome resolved at that column, so a bare biome
// places nothing. It reads only seed-based global helpers and the read-only
// biome/prefab registries and writes the passed chunk's own block data, so it is
// thread-safe by construction. Must run after GenerateChunkTerrain and never
// after a disk load.
//
// Cross-chunk structures are resolved by overlap-scan: every chunk independently
// re-derives each structure whose bounding box reaches into it and clips the
// stamp to its own bounds, so adjacent chunks produce complementary fragments
// with no seam and no dependence on load order. See design.md for the full
// contract.
// Candidate surfaces come from Cache (the generating thread's column cache).
// AllowSkip lets the pass return early for a cube no candidate can reach; only
// the self-test turns it off, to prove skipping changes nothing.
// Reach of every loaded prefab around its anchor column: horizontally the widest
// footprint, vertically how far it extends below and above the cell it is
// stamped at. A candidate's prefab is unknown until its biome resolves, so these
// are upper bounds over all prefabs.
typedef struct {
  int Footprint;
  int Below;
  int Above;
  // Deepest water any canopy prefab anchors under (Prefab MaxWaterDepth).
  int WaterDepth;
} PrefabReach;

PrefabReach MaxPrefabReach(void);

enum {
  // World space is tiled into FEATURE_GRID_CELL_SIZE^2 columns; each cell
  // yields at most one structure candidate.
  FEATURE_GRID_CELL_SIZE = 6
};

// The candidate column of grid cell (CellX, CellZ): a hash-jittered column
// inside the cell. Pure and thread-safe.
void FeatureCellCandidate(int CellX, int CellZ, uint64_t Seed, int *OutX,
                          int *OutZ);

// The ground under a candidate column: its surface rule inputs, its terrain
// top, its water level and the terrain slope at the top block.
typedef struct {
  const SurfaceColumn *Column;
  int Surface;
  int WaterLevel;
  float Slope;
} FeatureGround;

// The structure the feature pass would stamp at candidate column (WorldX,
// WorldZ) if Biome is the column's surface biome and its terrain qualifies:
// the pass's own density and weighted prefab rolls, a tree taking the forest
// density of its place (SurfaceTreeDensity) and the ground a tree stands on
// (SurfaceTreeGround). NULL when the density roll misses, the biome places
// nothing or the ground rejects the tree. The other terrain checks (sea
// level, ground thickness) are the caller's. Pure and thread-safe.
const Prefab *FeatureRollStructure(int WorldX, int WorldZ,
                                   const BiomeType *Biome,
                                   const FeatureGround *Ground, uint64_t Seed);

// The orientation code the pass stamps Structure with at anchor column
// (WorldX, WorldZ).
int FeatureOrientation(const Prefab *Structure, int WorldX, int WorldZ,
                       uint64_t Seed);

struct ColumnCache;
void PlaceChunkFeatures(Chunk *ChunkVal, struct ColumnCache *Cache,
                        bool AllowSkip);

// First structure the pass would place, scanning grid cells within CellRadius
// of the origin in a fixed order; its stamp origin (the cell above the anchor
// surface) is returned. Lets tests aim at a cube that really holds a structure.
bool FindStructureAnchor(int CellRadius, uint64_t Seed, int *OutX, int *OutY,
                         int *OutZ);

// Like FindStructureAnchor, but only accepts a structure whose terrain-top
// anchor lies at least MinGap blocks from its column's preliminary surface, so
// tests can aim at one the 3D terrain displaced.
bool FindDisplacedStructureAnchor(int CellRadius, int MinGap, uint64_t Seed,
                                  int *OutX, int *OutY, int *OutZ);

// The structure the pass would place for the grid cell containing column
// (WorldX, WorldZ), from the pure path: false when the cell places nothing.
// For tools that tally vegetation by biome without generating chunks.
bool ResolveStructureAt(int WorldX, int WorldZ, uint64_t Seed, int *OutBiomeId,
                        const char **OutPrefabName);

// The terrain top the structure pass anchors at, through its per-thread memo.
int FeatureTerrainTop(int WorldX, int WorldZ, uint64_t Seed);

// Invalidates every memoised grid cell resolution, the one all threads share
// and each thread's own. Call it once before the chunk workers start and
// whenever a registry the resolution reads changes.
void FeatureMemoNewEpoch(void);

// What the pass stamps for grid cell (CellX, CellZ), from the pure path: the
// anchor column, its terrain top, the prefab and its orientation code. False
// when the cell places nothing.
typedef struct {
  int WorldX;
  int WorldZ;
  int Surface;
  int Orientation;
  const Prefab *Structure;
} FeaturePlacement;

bool FeatureCellPlacement(int CellX, int CellZ, uint64_t Seed,
                          FeaturePlacement *Out);

// Scatter single-block, biome-driven flora across this chunk's surface. Like
// PlaceChunkFeatures it is deterministic in (worldX, worldZ, seed), writes only
// this chunk's block data over air, and must run on the generate-only path. A
// flora block is placed one voxel above the surface when the biome declares a
// flora set, the surface is above its column's water level and is the biome's
// own surface block, and both the surface and the voxel above it lie inside
// this chunk; a two-block plant also needs the voxel above that, else it grows
// its one-block fallback. Column is the cache entry for this chunk's column;
// the water levels come from it.
void PlaceChunkFlora(Chunk *ChunkVal, const struct ColumnEntry *Column);

// The foliage field on a chunk column's lattice corners, sampled on first use:
// the ground cover zone interpolates it, so a cube pays FLORA_GRID^2 samples
// instead of one per block column.
enum {
  FLORA_GRID = (CHUNK_SIZE / SHAPE_LATTICE_STEP) + 1
};

typedef struct {
  float Foliage[FLORA_GRID][FLORA_GRID];
  bool Ready;
} FloraFoliage;

// The ground cover zone of block column (Lx, Lz) of chunk column (ChunkX,
// ChunkZ), whose surface biome is Biome. Foliage starts with Ready false and
// is filled on the first call that needs it.
FloraZone FeatureFloraZone(const BiomeType *Biome,
                           const struct ColumnEntry *Column,
                           FloraFoliage *Foliage, int ChunkX, int ChunkZ,
                           int Lx, int Lz);

// Finds the nearest placed structure whose prefab name matches PrefabName
// within MaxRadius blocks of (StartX, StartZ), searching in concentric rings of
// grid cells. Returns the stamp origin (OutX, OutY, OutZ) and Euclidean distance.
bool FindStructureByName(const char *PrefabName, int StartX, int StartZ,
                         int MaxRadius, uint64_t Seed, int *OutX, int *OutY,
                         int *OutZ, float *OutDistance);

#endif
