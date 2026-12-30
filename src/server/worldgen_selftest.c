#include "server/worldgen_selftest.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "persistence/world_save.h"
#include "server/noise_selftest.h"
#include "world/cave_fields.h"
#include "world/chunk.h"
#include "world/coast_features.h"
#include "world/feature.h"
#include "world/rivers.h"
#include "world/block_system.h"
#include "world/shape_modifiers.h"
#include "world/stone_filler.h"
#include "world/surface.h"
#include "world/terrain_density.h"
#include "world/terrain_shape.h"
#include "world/worldgen_column_cache.h"
#include "world/worldgen_strata.h"
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
  // A 4x4 block of columns around the origin plus one far column, so surface
  // cubes cover both land and sea and the far column exercises a different
  // stretch of every noise field, plus one column under deep sea, where the
  // WATER short-circuit happens.
  TEST_COLUMN_MIN = -2,
  TEST_COLUMN_MAX = 1,
  FAR_COLUMN = 31,
  TEST_COLUMN_COUNT = ((TEST_COLUMN_MAX - TEST_COLUMN_MIN + 1) *
                       (TEST_COLUMN_MAX - TEST_COLUMN_MIN + 1)) + 2,
  // The sea column is searched for on a grid of this spacing and half-width,
  // in columns, so every seed finds one: its surface lies this deep or deeper,
  // which puts the test layers -1 and -2 under the shell.
  SEA_SEARCH_STEP = 32,
  SEA_SEARCH_REACH = 1024,
  SEA_COLUMN_MAX_SURFACE = -150
};

static int SeaColumnX;
static int SeaColumnZ;

// Nearest grid column (by search order) whose whole surface lies under deep
// sea. False when the seed has none in reach.
static bool FindSeaColumn(uint64_t Seed) {
  // Static: a column entry is too large to want on the stack.
  static ColumnEntry Entry;
  for (int Ring = 0; Ring <= SEA_SEARCH_REACH; Ring += SEA_SEARCH_STEP) {
    for (int Dx = -Ring; Dx <= Ring; Dx += SEA_SEARCH_STEP) {
      for (int Dz = -Ring; Dz <= Ring; Dz += SEA_SEARCH_STEP) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        ColumnEntryFill(&Entry, Dx, Dz, Seed);
        if (Entry.MaxSurface <= SEA_COLUMN_MAX_SURFACE) {
          SeaColumnX = Dx;
          SeaColumnZ = Dz;
          return true;
        }
      }
    }
  }
  return false;
}

// Cube layers chosen to hit every path: above the ceiling and just below it,
// around the surface, deep stone, the bedrock band and its overworld neighbour,
// and the reserved void below the floor.
static const int TEST_CHUNK_YS[] = {40, 39, 2, 1, 0, -1, -2, -10, -32, -33, -34};
static const char *const CLASS_NAMES[CUBE_CLASS_COUNT] = {"AIR", "SOLID",
                                                          "MIXED", "WATER"};

typedef struct {
  Chunk *Reference;
  Chunk *PerBlock;
  Chunk *Uncached;
  ColumnEntry *Fresh;
  // Interpolated density of the per-block run, compared against the probe.
  float *Density;
  int ClassCounts[CUBE_CLASS_COUNT];
  int ProbedBlocks;
  int NoiseSamples;
  float MaxNoise;
  int FluidProbes;
  int FloodedWater;
  int BiomeCells;
  int OreBlocks;
} SelfTestScratch;

// Largest weight change allowed between neighbouring lattice columns, measured
// at the biome-shape-modifiers group 3 gate with margin.
#define MODIFIER_MAX_WEIGHT_STEP 0.25F

enum {
  // Every Nth block of a MIXED cube is probed: a fixed, spread-out subset that
  // keeps the check fast while touching every cell of the cube.
  PROBE_STRIDE = 7
};

static void GetTestColumn(int Index, int *ColumnX, int *ColumnZ) {
  const int SIDE = TEST_COLUMN_MAX - TEST_COLUMN_MIN + 1;
  if (Index == TEST_COLUMN_COUNT - 2) {
    *ColumnX = FAR_COLUMN;
    *ColumnZ = FAR_COLUMN;
    return;
  }
  if (Index == TEST_COLUMN_COUNT - 1) {
    *ColumnX = SeaColumnX;
    *ColumnZ = SeaColumnZ;
    return;
  }
  *ColumnX = TEST_COLUMN_MIN + (Index % SIDE);
  *ColumnZ = TEST_COLUMN_MIN + (Index / SIDE);
}

// Climate values are compared exactly: the cache must store what the pure
// sampler returned, not something close to it.
static bool ClimateEqual(const ColumnEntry *Left, const ColumnEntry *Right) {
  for (int CellX = 0; CellX < BIOME_CELLS_PER_CHUNK; CellX++) {
    for (int CellZ = 0; CellZ < BIOME_CELLS_PER_CHUNK; CellZ++) {
      const BiomeClimate *A = &Left->Climate[CellX][CellZ];
      const BiomeClimate *B = &Right->Climate[CellX][CellZ];
      for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
        if (A->Axes[Axis] != B->Axes[Axis]) {
          return false;
        }
      }
      if (A->Depth != B->Depth ||
          Left->SurfaceBiome[CellX][CellZ] != Right->SurfaceBiome[CellX][CellZ] ||
          Left->CellFloor[CellX][CellZ] != Right->CellFloor[CellX][CellZ]) {
        return false;
      }
    }
  }
  return true;
}

static bool ShapeCornersEqual(const ColumnEntry *Left,
                              const ColumnEntry *Right) {
  for (int CornerX = 0; CornerX < COLUMN_SHAPE_CORNERS; CornerX++) {
    for (int CornerZ = 0; CornerZ < COLUMN_SHAPE_CORNERS; CornerZ++) {
      if (Left->CornerBase[CornerX][CornerZ] !=
              Right->CornerBase[CornerX][CornerZ] ||
          Left->CornerShell[CornerX][CornerZ] !=
              Right->CornerShell[CornerX][CornerZ] ||
          Left->CornerVariation[CornerX][CornerZ] !=
              Right->CornerVariation[CornerX][CornerZ]) {
        return false;
      }
    }
  }
  return Left->BoundHigh == Right->BoundHigh &&
         Left->BoundLow == Right->BoundLow &&
         memcmp(Left->CellWater, Right->CellWater, sizeof(Left->CellWater)) ==
             0 &&
         Left->MinWater == Right->MinWater && Left->MaxWater == Right->MaxWater;
}

// Every cached block-column surface and water level must equal the pure
// function, which reads the same corners through its own lookups.
static bool SurfacesMatchPure(const ColumnEntry *Entry, uint64_t Seed) {
  for (int LocalX = 0; LocalX < CHUNK_SIZE; LocalX++) {
    for (int LocalZ = 0; LocalZ < CHUNK_SIZE; LocalZ++) {
      int X = (Entry->ColumnX * CHUNK_SIZE) + LocalX;
      int Z = (Entry->ColumnZ * CHUNK_SIZE) + LocalZ;
      if (Entry->Surface[LocalX][LocalZ] != GetPreliminarySurface(X, Z, Seed) ||
          ColumnEntryWaterLevel(Entry, LocalX, LocalZ) !=
              GetColumnWaterLevel(X, Z, Seed)) {
        return false;
      }
    }
  }
  for (int CellX = 0; CellX < BIOME_CELLS_PER_CHUNK; CellX++) {
    for (int CellZ = 0; CellZ < BIOME_CELLS_PER_CHUNK; CellZ++) {
      int Center = BIOME_CELL_SIZE / 2;
      int Floor = GetPreliminaryFloor(
          (Entry->ColumnX * CHUNK_SIZE) + (CellX * BIOME_CELL_SIZE) + Center,
          (Entry->ColumnZ * CHUNK_SIZE) + (CellZ * BIOME_CELL_SIZE) + Center,
          Seed);
      if (Entry->CellFloor[CellX][CellZ] != Floor) {
        return false;
      }
    }
  }
  return true;
}

static bool EntriesEqual(const ColumnEntry *Left, const ColumnEntry *Right) {
  return ShapeCornersEqual(Left, Right) && Left->ColumnX == Right->ColumnX &&
         Left->ColumnZ == Right->ColumnZ &&
         Left->Seed == Right->Seed && Left->MinSurface == Right->MinSurface &&
         Left->MaxSurface == Right->MaxSurface &&
         memcmp(Left->Surface, Right->Surface, sizeof(Left->Surface)) == 0 &&
         ClimateEqual(Left, Right);
}

static bool ChunksMatch(const Chunk *Left, const Chunk *Right) {
  return Left->SolidBlockCount == Right->SolidBlockCount &&
         memcmp(*Left->Blocks, *Right->Blocks, sizeof(DenseBlockBuffer)) == 0 &&
         memcmp(Left->BiomeMap, Right->BiomeMap, sizeof(Left->BiomeMap)) == 0;
}

// The same steps a chunk worker runs on a freshly generated (not loaded) cube.
// Accelerated runs (Classify) also let the structure pass skip unreachable
// cubes; the per-block run disables both, so comparing them covers the skip.
static CubeClass GenerateCube(Chunk *Out, int ChunkX, int ChunkY, int ChunkZ,
                              const ColumnEntry *Column, bool Classify,
                              float *Density) {
  Out->ChunkX = ChunkX;
  Out->ChunkY = ChunkY;
  Out->ChunkZ = ChunkZ;

  // A private copy: the structure pass looks up neighbouring columns in the
  // main-thread cache, which may reuse the slot Column points into.
  static ColumnEntry SLocal;
  SLocal = *Column;

  const TerrainGenOptions OPTIONS = {.AllowClassification = Classify,
                                     .CountClasses = false,
                                     .DebugDensity = Density,
                                     .CornerRows = (CornerRowRing *)0};
  FillChunkBiomeMap(Out, &SLocal);
  CubeClass Class = GenerateChunkTerrainEx(Out, &SLocal, &OPTIONS);
  PlaceChunkFeatures(Out, GetColumnCache(COLUMN_CACHE_MAIN_SLOT), Classify);
  PlaceChunkFlora(Out, &SLocal);
  return Class;
}

// The pure probe must return exactly the float the generator interpolated.
static bool CheckProbe(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                       int ChunkZ, uint64_t Seed) {
  for (int Index = 0; Index < (int)CHUNK_VOLUME; Index += PROBE_STRIDE) {
    float Generated = Scratch->Density[Index];
    if (isnan(Generated)) {
      continue;
    }
    int LocalX = Index / (CHUNK_SIZE * CHUNK_SIZE);
    int LocalY = (Index / CHUNK_SIZE) % CHUNK_SIZE;
    int LocalZ = Index % CHUNK_SIZE;
    int X = (ChunkX * CHUNK_SIZE) + LocalX;
    int Y = (ChunkY * CHUNK_SIZE) + LocalY;
    int Z = (ChunkZ * CHUNK_SIZE) + LocalZ;
    float Probed = SampleTerrainDensity(X, Y, Z, Seed);
    if (Probed != Generated) {
      LogError("WORLDGEN_TEST: FAIL probe at (%d, %d, %d) gives %.9g, the "
               "generator interpolated %.9g",
               X, Y, Z, (double)Probed, (double)Generated);
      return false;
    }
    Scratch->ProbedBlocks++;
  }
  return true;
}

// Fluids of the classified run against the probe, and flooded cave water never
// beside dry air. A block a feature replaced is no longer a fluid and is
// skipped; so is anything outside the overworld layer.
static bool CheckFluids(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                        int ChunkZ, const ColumnEntry *Column) {
  const Chunk *Cube = Scratch->Reference;
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  BlockID Lava = TerrainFluidBlock(CAVE_FLUID_LAVA);
  const int STEP_X[4] = {1, -1, 0, 0};
  const int STEP_Z[4] = {0, 0, 1, -1};
  for (int Index = 0; Index < (int)CHUNK_VOLUME; Index++) {
    int LocalX = Index / (CHUNK_SIZE * CHUNK_SIZE);
    int LocalY = (Index / CHUNK_SIZE) % CHUNK_SIZE;
    int LocalZ = Index % CHUNK_SIZE;
    int Y = (ChunkY * CHUNK_SIZE) + LocalY;
    BlockID Block = (*Cube->Blocks)[LocalX][LocalY][LocalZ];
    bool IsFluid = Block == 0 || Block == Water || Block == Lava;
    if (!IsFluid || ResolveStratum(Y) != STRATUM_GEN_OVERWORLD ||
        Y >= GetGenerationCeiling() || !(Scratch->Density[Index] <= 0.0F)) {
      continue;
    }
    int X = (ChunkX * CHUNK_SIZE) + LocalX;
    int Z = (ChunkZ * CHUNK_SIZE) + LocalZ;
    if (Index % PROBE_STRIDE == 0) {
      BlockID Expected =
          TerrainFluidBlock((int)SampleTerrainFluid(X, Y, Z, Column->Seed));
      if (Expected != Block) {
        LogError("WORLDGEN_TEST: FAIL fluid at (%d, %d, %d) is block %d, the "
                 "probe gives %d",
                 X, Y, Z, (int)Block, (int)Expected);
        return false;
      }
      Scratch->FluidProbes++;
    }
    if (Block != Water ||
        !CaveFloodZone(Y, Column->Surface[LocalX][LocalZ])) {
      continue;
    }
    Scratch->FloodedWater++;
    for (int Side = 0; Side < 4; Side++) {
      int NearX = LocalX + STEP_X[Side];
      int NearZ = LocalZ + STEP_Z[Side];
      if (NearX < 0 || NearX >= CHUNK_SIZE || NearZ < 0 ||
          NearZ >= CHUNK_SIZE) {
        continue;
      }
      if ((*Cube->Blocks)[NearX][LocalY][NearZ] == 0) {
        LogError("WORLDGEN_TEST: FAIL flooded water at (%d, %d, %d) borders "
                 "dry air",
                 X, Y, Z);
        return false;
      }
    }
  }
  return true;
}

// Every biome map cell must be what the pure sampler gives anywhere in that
// cell, whether the generator copied the column's cached surface biome or
// resolved the cell itself.
static bool CheckBiomeMap(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                          int ChunkZ, uint64_t Seed) {
  for (int CellX = 0; CellX < BIOME_CELLS_PER_CHUNK; CellX++) {
    for (int CellY = 0; CellY < BIOME_CELLS_PER_CHUNK; CellY++) {
      for (int CellZ = 0; CellZ < BIOME_CELLS_PER_CHUNK; CellZ++) {
        int X = (ChunkX * CHUNK_SIZE) + (CellX * BIOME_CELL_SIZE);
        int Y = (ChunkY * CHUNK_SIZE) + (CellY * BIOME_CELL_SIZE) +
                (BIOME_CELL_SIZE - 1);
        int Z = (ChunkZ * CHUNK_SIZE) + (CellZ * BIOME_CELL_SIZE) + 1;
        int Pure = SampleBiomeAt(X, Y, Z, Seed, NULL);
        int Stored = Scratch->Reference->BiomeMap[CellX][CellY][CellZ];
        if (Pure != Stored) {
          LogError("WORLDGEN_TEST: FAIL biome cell at (%d, %d, %d) holds %d, "
                   "the pure sampler gives %d",
                   X, Y, Z, Stored, Pure);
          return false;
        }
        Scratch->BiomeCells++;
      }
    }
  }
  return true;
}

// Ore veins replace only deep filler: every ore block of the classified run is
// solid in the density field and has at least its biome's palette depth of
// solid density above it inside the cube (or a solid run reaching the cube top,
// which this cube cannot see past).
static bool CheckOrePlacement(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                              int ChunkZ) {
  const Chunk *Cube = Scratch->Reference;
  for (int Index = 0; Index < (int)CHUNK_VOLUME; Index++) {
    int LocalX = Index / (CHUNK_SIZE * CHUNK_SIZE);
    int LocalY = (Index / CHUNK_SIZE) % CHUNK_SIZE;
    int LocalZ = Index % CHUNK_SIZE;
    if (FillerOreKindOf((*Cube->Blocks)[LocalX][LocalY][LocalZ]) < 0) {
      continue;
    }
    int Palette =
        GetBiomeDef(GetChunkBiomeAtLocal(Cube, LocalX, LocalY, LocalZ))
            ->SubsurfaceDepth;
    bool Solid = Scratch->Density[Index] > 0.0F;
    int Above = 0;
    while (LocalY + Above + 1 < CHUNK_SIZE &&
           Scratch->Density[Index + ((Above + 1) * CHUNK_SIZE)] > 0.0F) {
      Above++;
    }
    bool ReachesTop = LocalY + Above + 1 == CHUNK_SIZE;
    if (!Solid || (Above < Palette && !ReachesTop)) {
      LogError("WORLDGEN_TEST: FAIL ore block at (%d, %d, %d) is not deep "
               "filler (solid %d, %d solid blocks above)",
               (ChunkX * CHUNK_SIZE) + LocalX, (ChunkY * CHUNK_SIZE) + LocalY,
               (ChunkZ * CHUNK_SIZE) + LocalZ, Solid ? 1 : 0, Above);
      return false;
    }
    Scratch->OreBlocks++;
  }
  return true;
}

// The bound tier of classification assumes |n3| <= TERRAIN_NOISE_BOUND; sample
// the 3D field at every grid corner of the cube to back that up.
static bool CheckNoiseBound(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                            int ChunkZ, uint64_t Seed) {
  for (int CornerX = 0; CornerX < DENSITY_CORNERS_XZ; CornerX++) {
    for (int CornerY = 0; CornerY < DENSITY_CORNERS_Y; CornerY++) {
      for (int CornerZ = 0; CornerZ < DENSITY_CORNERS_XZ; CornerZ++) {
        int X = (ChunkX * CHUNK_SIZE) + (CornerX * DENSITY_CELL_XZ);
        int Y = (ChunkY * CHUNK_SIZE) + (CornerY * DENSITY_CELL_Y);
        int Z = (ChunkZ * CHUNK_SIZE) + (CornerZ * DENSITY_CELL_XZ);
        float Noise = fabsf(SampleTerrainNoise3D(X, Y, Z, Seed));
        Scratch->NoiseSamples++;
        Scratch->MaxNoise = fmaxf(Scratch->MaxNoise, Noise);
        if (Noise > TERRAIN_NOISE_BOUND) {
          LogError("WORLDGEN_TEST: FAIL 3D terrain noise %.4f at (%d, %d, %d) "
                   "exceeds the classification bound %.2f",
                   (double)Noise, X, Y, Z, (double)TERRAIN_NOISE_BOUND);
          return false;
        }
      }
    }
  }
  return true;
}

static bool CheckCube(SelfTestScratch *Scratch, int ChunkX, int ChunkY,
                      int ChunkZ, const ColumnEntry *CachedEntry) {
  // Copied before the first run: its structure pass looks up neighbouring
  // columns, which may reuse the cache slot CachedEntry points into.
  static ColumnEntry SCached;
  SCached = *CachedEntry;
  const ColumnEntry *Cached = &SCached;

  CubeClass Class = GenerateCube(Scratch->Reference, ChunkX, ChunkY, ChunkZ,
                                 Cached, true, NULL);
  Scratch->ClassCounts[Class]++;
  if (!CheckBiomeMap(Scratch, ChunkX, ChunkY, ChunkZ, Cached->Seed)) {
    return false;
  }

  (void)GenerateCube(Scratch->PerBlock, ChunkX, ChunkY, ChunkZ, Cached, false,
                     Scratch->Density);
  if (!ChunksMatch(Scratch->Reference, Scratch->PerBlock)) {
    LogError("WORLDGEN_TEST: FAIL cube (%d, %d, %d) classified %s differs from "
             "the per-block path",
             ChunkX, ChunkY, ChunkZ, CLASS_NAMES[Class]);
    return false;
  }

  if (Class == CUBE_CLASS_MIXED &&
      (!CheckProbe(Scratch, ChunkX, ChunkY, ChunkZ, Cached->Seed) ||
       !CheckNoiseBound(Scratch, ChunkX, ChunkY, ChunkZ, Cached->Seed) ||
       !CheckFluids(Scratch, ChunkX, ChunkY, ChunkZ, Cached) ||
       !CheckOrePlacement(Scratch, ChunkX, ChunkY, ChunkZ))) {
    return false;
  }

  (void)GenerateCube(Scratch->Uncached, ChunkX, ChunkY, ChunkZ, Scratch->Fresh,
                     true, NULL);
  if (!ChunksMatch(Scratch->Reference, Scratch->Uncached)) {
    LogError("WORLDGEN_TEST: FAIL cube (%d, %d, %d) differs when its column "
             "entry is not cached",
             ChunkX, ChunkY, ChunkZ);
    return false;
  }
  return true;
}

static bool CheckColumn(SelfTestScratch *Scratch, int ColumnX, int ColumnZ,
                        uint64_t Seed) {
  const ColumnEntry *Cached = ColumnCacheLookup(
      GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ColumnX, ColumnZ, Seed);
  ColumnEntryFill(Scratch->Fresh, ColumnX, ColumnZ, Seed);
  if (!EntriesEqual(Cached, Scratch->Fresh) ||
      !SurfacesMatchPure(Cached, Seed)) {
    LogError("WORLDGEN_TEST: FAIL column (%d, %d) cache entry differs from the "
             "pure samplers",
             ColumnX, ColumnZ);
    return false;
  }
  float High = 0.0F;
  float Low = 0.0F;
  int WaterHigh = 0;
  ColumnDensityBounds(ColumnX, ColumnZ, Seed, &High, &Low, &WaterHigh);
  if (High != Scratch->Fresh->BoundHigh || Low != Scratch->Fresh->BoundLow ||
      WaterHigh != Scratch->Fresh->MaxWater) {
    LogError("WORLDGEN_TEST: FAIL column (%d, %d) density bounds differ from "
             "the cache entry's",
             ColumnX, ColumnZ);
    return false;
  }

  for (size_t Idx = 0; Idx < sizeof(TEST_CHUNK_YS) / sizeof(TEST_CHUNK_YS[0]);
       Idx++) {
    // Re-looked up per cube: a lookup must keep returning the same entry.
    Cached = ColumnCacheLookup(GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ColumnX,
                               ColumnZ, Seed);
    if (!CheckCube(Scratch, ColumnX, TEST_CHUNK_YS[Idx], ColumnZ, Cached)) {
      return false;
    }
  }

  LogInfo("WORLDGEN_TEST: ok column (%d, %d): cache entry matches the pure "
          "samplers; %d cubes identical with classification off and uncached",
          ColumnX, ColumnZ,
          (int)(sizeof(TEST_CHUNK_YS) / sizeof(TEST_CHUNK_YS[0])));
  return true;
}

static bool CheckSplines(void) {
  enum { FAILURE_CHARS = 160 };
  char Failure[FAILURE_CHARS] = {0};
  int Checked = 0;
  if (!TerrainShapeSelfCheck(Failure, (int)sizeof(Failure), &Checked)) {
    LogError("WORLDGEN_TEST: FAIL terrain shape %s", Failure);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok terrain shape splines reproduce %d control points "
          "and are continuous at each",
          Checked);
  return true;
}

static int FloorDivChunk(int Value) {
  int Quotient = Value / CHUNK_SIZE;
  if ((Value % CHUNK_SIZE != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

// The fixed test columns need not contain a structure, which would leave the
// structure pass's skip and ground probe unexercised. This aims at the first
// structure the pass really places: the cubes around its anchor go through the
// same three-way comparison, and the anchor cube must hold the structure's base.
static bool CheckStructureAt(SelfTestScratch *Scratch, int X, int Y, int Z,
                             uint64_t Seed);

// The structure pass anchors at memoized terrain tops: a structure whose top
// the 3D terrain moved away from its preliminary surface must still match on
// every path, and the memo must agree with a fresh probe.
static bool CheckStructureRegion(SelfTestScratch *Scratch, uint64_t Seed) {
  enum { SEARCH_CELLS = 64, DISPLACED_CELLS = 256, MIN_GAP = 4 };
  int X = 0;
  int Y = 0;
  int Z = 0;
  if (!FindStructureAnchor(SEARCH_CELLS, Seed, &X, &Y, &Z)) {
    LogError("WORLDGEN_TEST: FAIL no structure within %d grid cells of the "
             "origin, so the structure pass went unchecked",
             SEARCH_CELLS);
    return false;
  }
  if (!CheckStructureAt(Scratch, X, Y, Z, Seed)) {
    return false;
  }
  if (!FindDisplacedStructureAnchor(DISPLACED_CELLS, MIN_GAP, Seed, &X, &Y,
                                    &Z)) {
    LogError("WORLDGEN_TEST: FAIL no structure anchored %d or more blocks from "
             "its preliminary surface within %d grid cells",
             MIN_GAP, DISPLACED_CELLS);
    return false;
  }
  int Memo = FeatureTerrainTop(X, Z, Seed);
  int Fresh = GetTerrainTop(X, Z, Seed);
  if (Memo != Fresh || Memo + 1 != Y) {
    LogError("WORLDGEN_TEST: FAIL terrain-top memo gives %d, a fresh probe %d, "
             "the anchor stamps at %d",
             Memo, Fresh, Y);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok displaced structure: terrain top %d is %d blocks "
          "from the preliminary surface",
          Memo, Memo - GetPreliminarySurface(X, Z, Seed));
  return CheckStructureAt(Scratch, X, Y, Z, Seed);
}

static bool CheckStructureAt(SelfTestScratch *Scratch, int X, int Y, int Z,
                             uint64_t Seed) {

  int AnchorChunkX = FloorDivChunk(X);
  int AnchorChunkY = FloorDivChunk(Y);
  int AnchorChunkZ = FloorDivChunk(Z);
  for (int Dx = -1; Dx <= 1; Dx++) {
    for (int Dz = -1; Dz <= 1; Dz++) {
      for (int Dy = 0; Dy <= 1; Dy++) {
        // The uncached run reads Fresh, so it must describe this column.
        ColumnEntryFill(Scratch->Fresh, AnchorChunkX + Dx, AnchorChunkZ + Dz,
                        Seed);
        const ColumnEntry *Entry = ColumnCacheLookup(
            GetColumnCache(COLUMN_CACHE_MAIN_SLOT), AnchorChunkX + Dx,
            AnchorChunkZ + Dz, Seed);
        if (!CheckCube(Scratch, AnchorChunkX + Dx, AnchorChunkY + Dy,
                       AnchorChunkZ + Dz, Entry)) {
          return false;
        }
      }
    }
  }

  const ColumnEntry *Anchor =
      ColumnCacheLookup(GetColumnCache(COLUMN_CACHE_MAIN_SLOT), AnchorChunkX,
                        AnchorChunkZ, Seed);
  static ColumnEntry SAnchor;
  SAnchor = *Anchor;
  (void)GenerateCube(Scratch->Reference, AnchorChunkX, AnchorChunkY,
                     AnchorChunkZ, &SAnchor, true, NULL);
  BlockID Base = (*Scratch->Reference->Blocks)[X - (AnchorChunkX * CHUNK_SIZE)]
                                         [Y - (AnchorChunkY * CHUNK_SIZE)]
                                         [Z - (AnchorChunkZ * CHUNK_SIZE)];
  if (Base == 0) {
    LogError("WORLDGEN_TEST: FAIL the structure anchored at (%d, %d, %d) left "
             "its base cell empty",
             X, Y, Z);
    return false;
  }

  LogInfo("WORLDGEN_TEST: ok structure at (%d, %d, %d): the 18 cubes around it "
          "are identical with the structure skip on and off",
          X, Y, Z);
  return true;
}

// The fixed test cubes need not reach a flooded cave. This walks cubes below
// the origin whose flood lattice point is well above the threshold until one
// really holds flooded water, so the fluid checks always see some.
static bool CheckFloodRegion(SelfTestScratch *Scratch, uint64_t Seed) {
  enum { SEARCH_RADIUS = 3, SEARCH_DEPTH = 28, MAX_CANDIDATES = 24 };
  const float MARGIN = 0.1F;
  float Wanted = GetCaveParams()->FloodThreshold + MARGIN;
  int Candidates = 0;
  int Before = Scratch->FloodedWater;
  for (int ChunkY = -2; ChunkY >= -SEARCH_DEPTH; ChunkY--) {
    for (int ChunkX = -SEARCH_RADIUS; ChunkX <= SEARCH_RADIUS; ChunkX++) {
      for (int ChunkZ = -SEARCH_RADIUS; ChunkZ <= SEARCH_RADIUS; ChunkZ++) {
        if (CaveFloodLattice(ChunkX * CHUNK_SIZE, ChunkY * CHUNK_SIZE,
                             ChunkZ * CHUNK_SIZE, Seed) < Wanted) {
          continue;
        }
        ColumnEntryFill(Scratch->Fresh, ChunkX, ChunkZ, Seed);
        const ColumnEntry *Entry = ColumnCacheLookup(
            GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, Seed);
        if (!CheckCube(Scratch, ChunkX, ChunkY, ChunkZ, Entry)) {
          return false;
        }
        if (Scratch->FloodedWater > Before) {
          LogInfo("WORLDGEN_TEST: ok flooded cube (%d, %d, %d) matches its "
                  "probe and has no water beside dry air",
                  ChunkX, ChunkY, ChunkZ);
          return true;
        }
        if (++Candidates >= MAX_CANDIDATES) {
          LogError("WORLDGEN_TEST: FAIL no flooded cave water in %d candidate "
                   "cubes, so the flood checks went unchecked",
                   MAX_CANDIDATES);
          return false;
        }
      }
    }
  }
  LogError("WORLDGEN_TEST: FAIL no flood candidate cube below the origin");
  return false;
}

// The fast SOLID fill must match the per-block filler where a pocket reaches
// the cube, and a cube crossing the stone-deepslate band must hold both. The
// fixed test cubes need not hit either case, so both are searched for.
static bool CheckFillerRegion(SelfTestScratch *Scratch, uint64_t Seed) {
  enum { SEARCH_RADIUS = 4, SHALLOWEST = -6, DEEPEST = -30, BAND_CHUNK_Y = -5 };
  bool FoundPocketSolid = false;
  bool FoundVeinSolid = false;
  bool Done = false;
  for (int ChunkY = SHALLOWEST; ChunkY >= DEEPEST && !Done; ChunkY--) {
    for (int ChunkX = -SEARCH_RADIUS; ChunkX <= SEARCH_RADIUS && !Done;
         ChunkX++) {
      for (int ChunkZ = -SEARCH_RADIUS; ChunkZ <= SEARCH_RADIUS && !Done;
           ChunkZ++) {
        FillerCube Filler;
        FillerCubeInit(&Filler, ChunkX, ChunkY, ChunkZ, Seed);
        bool WantsPocket = !FoundPocketSolid && Filler.PocketCount > 0;
        bool WantsVein = !FoundVeinSolid && Filler.VeinCount > 0;
        if (!WantsPocket && !WantsVein) {
          continue;
        }
        const ColumnEntry *Entry = ColumnCacheLookup(
            GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, Seed);
        static ColumnEntry SEntry;
        SEntry = *Entry;
        if (GenerateCube(Scratch->Reference, ChunkX, ChunkY, ChunkZ, &SEntry,
                         true, NULL) != CUBE_CLASS_SOLID) {
          continue;
        }
        ColumnEntryFill(Scratch->Fresh, ChunkX, ChunkZ, Seed);
        if (!CheckCube(Scratch, ChunkX, ChunkY, ChunkZ, &SEntry)) {
          return false;
        }
        LogInfo("WORLDGEN_TEST: ok SOLID cube (%d, %d, %d) with %d pocket(s) "
                "and %d ore vein(s) matches the per-block filler",
                ChunkX, ChunkY, ChunkZ, Filler.PocketCount, Filler.VeinCount);
        FoundPocketSolid |= Filler.PocketCount > 0;
        FoundVeinSolid |= Filler.VeinCount > 0;
        Done = FoundPocketSolid && FoundVeinSolid;
      }
    }
  }
  if (!FoundPocketSolid || !FoundVeinSolid) {
    LogError("WORLDGEN_TEST: FAIL no SOLID cube reached by a %s, so the fast "
             "filler fill went unchecked",
             FoundPocketSolid ? "vein" : "pocket");
    return false;
  }

  BlockID Stone = (BlockID)GetBlockIdByName("Stone");
  BlockID Deep = (BlockID)GetBlockIdByName("deepslate");
  for (int ChunkX = -SEARCH_RADIUS; ChunkX <= SEARCH_RADIUS; ChunkX++) {
    const ColumnEntry *Entry = ColumnCacheLookup(
        GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, 0, Seed);
    static ColumnEntry SEntry;
    SEntry = *Entry;
    (void)GenerateCube(Scratch->Reference, ChunkX, BAND_CHUNK_Y, 0, &SEntry,
                       true, NULL);
    int StoneCount = 0;
    int DeepCount = 0;
    for (size_t Idx = 0; Idx < CHUNK_VOLUME; Idx++) {
      BlockID Block = (&(*Scratch->Reference->Blocks)[0][0][0])[Idx];
      StoneCount += (Block == Stone) ? 1 : 0;
      DeepCount += (Block == Deep) ? 1 : 0;
    }
    if (StoneCount > 0 && DeepCount > 0) {
      LogInfo("WORLDGEN_TEST: ok band cube (%d, %d, 0) holds %d stone and %d "
              "deepslate blocks",
              ChunkX, BAND_CHUNK_Y, StoneCount, DeepCount);
      return true;
    }
  }
  LogError("WORLDGEN_TEST: FAIL no cube in the stone-deepslate band holds "
           "both blocks");
  return false;
}

// The climate weight on synthetic points: 1 inside every range, 0.5 halfway
// into a fade margin, 0 beyond it. And wherever no loaded modifier has weight,
// the column shape must equal the unmodified one bit for bit.
static bool CheckShapeModifiers(uint64_t Seed) {
  enum { GRID = 64, SPACING = 64 };
  const float HALF = 0.5F;
  const float TOLERANCE = 1.0e-4F;
  const float T_MIN = 0.4F;
  const float T_MAX = 0.6F;
  const float T_FADE = 0.1F;
  const float ELEVATION_MIN = 80.0F;
  const float ELEVATION_MAX = 240.0F;
  const float ELEVATION_FADE = 40.0F;
  ShapeModifier Test = {.Type = SHAPE_MODIFIER_SHATTERED};
  Test.Axes[MODIFIER_AXIS_TEMPERATURE] =
      (ModifierAxis){.Declared = true, .Min = T_MIN, .Max = T_MAX, .Fade = T_FADE};
  Test.Axes[MODIFIER_AXIS_ELEVATION] = (ModifierAxis){
      .Declared = true,
      .Min = ELEVATION_MIN,
      .Max = ELEVATION_MAX,
      .Fade = ELEVATION_FADE};
  // Temperature inside, halfway into its fade, and past it; elevation always
  // inside.
  float Climate[SHAPE_MODIFIER_AXES] = {0};
  Climate[MODIFIER_AXIS_ELEVATION] = (ELEVATION_MIN + ELEVATION_MAX) * HALF;
  Climate[MODIFIER_AXIS_TEMPERATURE] = (T_MIN + T_MAX) * HALF;
  float WInside = ShapeModifierWeightOf(&Test, Climate);
  Climate[MODIFIER_AXIS_TEMPERATURE] = T_MAX + (T_FADE * HALF);
  float WHalf = ShapeModifierWeightOf(&Test, Climate);
  Climate[MODIFIER_AXIS_TEMPERATURE] = T_MAX + T_FADE + T_FADE;
  float WBeyond = ShapeModifierWeightOf(&Test, Climate);
  if (WInside != 1.0F || fabsf(WHalf - HALF) > TOLERANCE || WBeyond != 0.0F) {
    LogError("WORLDGEN_TEST: FAIL modifier weight gives %.4f inside, %.4f at "
             "mid-fade, %.4f beyond (expected 1, 0.5, 0)",
             (double)WInside, (double)WHalf, (double)WBeyond);
    return false;
  }

  int Unweighted = 0;
  for (int Gx = 0; Gx < GRID; Gx++) {
    for (int Gz = 0; Gz < GRID; Gz++) {
      int X = (Gx - (GRID / 2)) * SPACING;
      int Z = (Gz - (GRID / 2)) * SPACING;
      ColumnShape Raw = EvaluateColumnShapeUnmodified(X, Z, Seed, NULL);
      bool Weighted = false;
      for (int Idx = 0; Idx < GetShapeModifierCount(); Idx++) {
        Weighted |= ShapeModifierWeightAt(Idx, X, Z, Seed) > 0.0F;
      }
      RiverColumn River =
          SampleRiverColumn(X, Z, Seed, SampleCoastDistance(X, Z, Seed));
      if (Weighted || River.Count > 0 || RiverColumnNearChannel(&River) ||
          River.Water != RIVER_NO_WATER || RiverVariationScale(&River) < 1.0F) {
        continue;
      }
      ColumnShape Shape = EvaluateColumnShape(X, Z, Seed);
      if (Shape.Base != Raw.Base || Shape.Variation != Raw.Variation ||
          Shape.ShellDepth != Raw.ShellDepth) {
        LogError("WORLDGEN_TEST: FAIL lattice column (%d, %d) has no modifier "
                 "weight but its shape differs from the unmodified one",
                 X, Z);
        return false;
      }
      Unweighted++;
    }
  }
  LogInfo("WORLDGEN_TEST: ok modifier weights (1, 0.5, 0) and %d unweighted "
          "lattice columns away from rivers equal their unmodified shape",
          Unweighted);
  return true;
}

// The largest weight change between neighbouring lattice columns along the
// row and the column through (X, Z), each 1024 blocks long: the weight must
// fade in, not jump, at the landform's edge.
static float MaxWeightStep(int Index, int X, int Z, uint64_t Seed) {
  enum { HALF_SPAN = 512 };
  float Largest = 0.0F;
  for (int Axis = 0; Axis < 2; Axis++) {
    float Previous = -1.0F;
    for (int Offset = -HALF_SPAN; Offset <= HALF_SPAN;
         Offset += SHAPE_LATTICE_STEP) {
      int Px = (Axis == 0) ? X + Offset : X;
      int Pz = (Axis == 0) ? Z : Z + Offset;
      float Weight = ShapeModifierWeightAt(Index, Px, Pz, Seed);
      if (Previous >= 0.0F) {
        Largest = fmaxf(Largest, fabsf(Weight - Previous));
      }
      Previous = Weight;
    }
  }
  return Largest;
}

// The fixed test columns need not cross any landform, so each loaded modifier
// is searched for: the nearest chunk column (on a coarse spiral) whose origin
// lattice column has full weight. The cubes around its surface go through the
// three-way comparison and, when MIXED, the probe and fluid checks.
static bool CheckModifierRegions(SelfTestScratch *Scratch, uint64_t Seed) {
  enum { SEARCH_CHUNKS = 1536, SEARCH_STEP = 12 };
  for (int Idx = 0; Idx < GetShapeModifierCount(); Idx++) {
    bool Found = false;
    for (int Ring = 0; Ring <= SEARCH_CHUNKS && !Found; Ring += SEARCH_STEP) {
      for (int Cx = -Ring; Cx <= Ring && !Found; Cx += SEARCH_STEP) {
        for (int Cz = -Ring; Cz <= Ring && !Found; Cz += SEARCH_STEP) {
          if (abs(Cx) != Ring && abs(Cz) != Ring) {
            continue;
          }
          int X = Cx * CHUNK_SIZE;
          int Z = Cz * CHUNK_SIZE;
          if (ShapeModifierWeightAt(Idx, X, Z, Seed) < 1.0F) {
            continue;
          }
          Found = true;
          int SurfaceChunk = FloorDivChunk(GetPreliminarySurface(X, Z, Seed));
          for (int Cy = SurfaceChunk - 1; Cy <= SurfaceChunk + 1; Cy++) {
            ColumnEntryFill(Scratch->Fresh, Cx, Cz, Seed);
            const ColumnEntry *Entry = ColumnCacheLookup(
                GetColumnCache(COLUMN_CACHE_MAIN_SLOT), Cx, Cz, Seed);
            if (!CheckCube(Scratch, Cx, Cy, Cz, Entry)) {
              return false;
            }
          }
          float Jump = MaxWeightStep(Idx, X, Z, Seed);
          if (Jump > MODIFIER_MAX_WEIGHT_STEP) {
            LogError("WORLDGEN_TEST: FAIL %s weight jumps by %.3f between "
                     "neighbouring lattice columns near (%d, %d)",
                     GetShapeModifier(Idx)->Biome, (double)Jump, X, Z);
            return false;
          }
          LogInfo("WORLDGEN_TEST: ok %s landform at (%d, %d), surface %d: "
                  "its surface cubes match the per-block path and the probe; "
                  "largest neighbour weight step %.3f",
                  GetShapeModifier(Idx)->Biome, X, Z,
                  GetPreliminarySurface(X, Z, Seed), (double)Jump);
        }
      }
    }
    if (!Found) {
      LogError("WORLDGEN_TEST: FAIL no full-weight column of modifier %d (%s) "
               "within %d chunks",
               Idx, GetShapeModifier(Idx)->Biome, SEARCH_CHUNKS);
      return false;
    }
  }
  return true;
}

// Bit patterns, not values: NAN marks unevaluated density and must match too.
static bool FloatsIdentical(const float *Left, const float *Right,
                            size_t Count) {
  for (size_t Idx = 0; Idx < Count; Idx++) {
    uint32_t LeftBits = 0;
    uint32_t RightBits = 0;
    memcpy(&LeftBits, &Left[Idx], sizeof(LeftBits));
    memcpy(&RightBits, &Right[Idx], sizeof(RightBits));
    if (LeftBits != RightBits) {
      return false;
    }
  }
  return true;
}

// The ring keeps a plane under its exact Y only: a lookup at another Y of the
// same row misses, and a reset forgets every plane.
static bool CheckCornerRingBasics(CornerRowRing *Ring) {
  const int PLANE_Y = -8;
  const float VALUE_OFFSET = 0.5F;
  const int ALIASED_Y = PLANE_Y + (CORNER_ROW_RING * DENSITY_CELL_Y);
  float Stored[COLUMN_SHAPE_CORNERS][COLUMN_SHAPE_CORNERS];
  float Loaded[COLUMN_SHAPE_CORNERS][COLUMN_SHAPE_CORNERS];
  for (int CornerX = 0; CornerX < COLUMN_SHAPE_CORNERS; CornerX++) {
    for (int CornerZ = 0; CornerZ < COLUMN_SHAPE_CORNERS; CornerZ++) {
      Stored[CornerX][CornerZ] =
          (float)((CornerX * COLUMN_SHAPE_CORNERS) + CornerZ) - VALUE_OFFSET;
    }
  }
  CornerRowRingReset(Ring);
  bool EmptyMisses = !CornerRowRingLoad(Ring, PLANE_Y, Loaded);
  CornerRowRingStore(Ring, PLANE_Y, Stored);
  bool StoredHits = CornerRowRingLoad(Ring, PLANE_Y, Loaded) &&
                    FloatsIdentical(&Loaded[0][0], &Stored[0][0],
                                    sizeof(Stored) / sizeof(float));
  bool AliasMisses = !CornerRowRingLoad(Ring, ALIASED_Y, Loaded);
  CornerRowRingReset(Ring);
  bool ResetMisses = !CornerRowRingLoad(Ring, PLANE_Y, Loaded);
  if (!EmptyMisses || !StoredHits || !AliasMisses || !ResetMisses) {
    LogError("WORLDGEN_TEST: FAIL corner ring (empty miss %d, stored hit %d, "
             "aliased miss %d, reset miss %d)",
             (int)EmptyMisses, (int)StoredHits, (int)AliasMisses,
             (int)ResetMisses);
    return false;
  }
  return true;
}

// Per-block run of one cube, with or without the column's corner ring.
static void GenerateCubeTerrain(Chunk *Out, int ChunkX, int ChunkY, int ChunkZ,
                                const ColumnEntry *Column, CornerRowRing *Ring,
                                float *Density) {
  Out->ChunkX = ChunkX;
  Out->ChunkY = ChunkY;
  Out->ChunkZ = ChunkZ;
  const TerrainGenOptions OPTIONS = {.AllowClassification = false,
                                     .CountClasses = false,
                                     .DebugDensity = Density,
                                     .CornerRows = Ring};
  FillChunkBiomeMap(Out, Column);
  (void)GenerateChunkTerrainEx(Out, Column, &OPTIONS);
}

// A stack of cubes through a column's surface, walked upward and then downward
// with an emptied ring each way, so planes are reused both from the cube below
// and from the cube above. Every cube must match the run without a ring in
// blocks and, bit for bit, in interpolated density.
static bool CheckCornerStack(SelfTestScratch *Scratch, CornerRowRing *Ring,
                             float *RingDensity, int ColumnX, int ColumnZ,
                             uint64_t Seed, int *OutReused) {
  enum { STACK_BELOW = 4, STACK_ABOVE = 2 };
  ColumnEntryFill(Scratch->Fresh, ColumnX, ColumnZ, Seed);
  const ColumnEntry *Column = Scratch->Fresh;
  int Lowest = FloorDivChunk(Column->MinSurface) - STACK_BELOW;
  int Highest = FloorDivChunk(Column->MaxSurface) + STACK_ABOVE;
  float Probe[COLUMN_SHAPE_CORNERS][COLUMN_SHAPE_CORNERS];
  for (int Pass = 0; Pass < 2; Pass++) {
    CornerRowRingReset(Ring);
    for (int Step = 0; Step <= Highest - Lowest; Step++) {
      int ChunkY = (Pass == 0) ? Lowest + Step : Highest - Step;
      // The two planes this cube shares with the previous one of the walk.
      int SharedY = (ChunkY * CHUNK_SIZE) + ((Pass == 0) ? 0 : CHUNK_SIZE);
      int Present = 0;
      for (int Plane = 0; Plane < 2; Plane++) {
        Present += CornerRowRingLoad(Ring, SharedY + (Plane * DENSITY_CELL_Y),
                                     Probe)
                       ? 1
                       : 0;
      }
      if (Present != ((Step > 0) ? 2 : 0)) {
        LogError("WORLDGEN_TEST: FAIL cube (%d, %d, %d) found %d of its shared "
                 "corner planes in the ring",
                 ColumnX, ChunkY, ColumnZ, Present);
        return false;
      }
      *OutReused += Present;
      GenerateCubeTerrain(Scratch->PerBlock, ColumnX, ChunkY, ColumnZ, Column,
                          Ring, RingDensity);
      GenerateCubeTerrain(Scratch->Uncached, ColumnX, ChunkY, ColumnZ, Column,
                          (CornerRowRing *)0, Scratch->Density);
      if (!ChunksMatch(Scratch->PerBlock, Scratch->Uncached) ||
          !FloatsIdentical(RingDensity, Scratch->Density, CHUNK_VOLUME)) {
        LogError("WORLDGEN_TEST: FAIL cube (%d, %d, %d) differs when its "
                 "corner planes come from the column ring (%s walk)",
                 ColumnX, ChunkY, ColumnZ, (Pass == 0) ? "upward" : "downward");
        return false;
      }
    }
  }
  return true;
}

static bool CheckCornerPlaneReuse(SelfTestScratch *Scratch, uint64_t Seed) {
  CornerRowRing *Ring = (CornerRowRing *)calloc(1, sizeof(CornerRowRing));
  float *RingDensity = (float *)calloc(CHUNK_VOLUME, sizeof(float));
  bool Passed = Ring != (CornerRowRing *)0 && RingDensity != (float *)0;
  if (!Passed) {
    LogError("WORLDGEN_TEST: FAIL out of memory allocating the corner ring");
  }
  Passed = Passed && CheckCornerRingBasics(Ring);
  int Reused = 0;
  for (int Index = 0; Passed && Index < TEST_COLUMN_COUNT; Index++) {
    int ColumnX = 0;
    int ColumnZ = 0;
    GetTestColumn(Index, &ColumnX, &ColumnZ);
    Passed = CheckCornerStack(Scratch, Ring, RingDensity, ColumnX, ColumnZ,
                              Seed, &Reused);
  }
  free(Ring);
  free(RingDensity);
  if (Passed) {
    LogInfo("WORLDGEN_TEST: ok %d corner planes reused from the column ring; "
            "every cube equals the ring-free run in blocks and density",
            Reused);
  }
  return Passed;
}

// The fluid ranges of one water level against CaveFluidAt: swept over surfaces
// from below the lava level to above the sea, around each one's shell, the
// water level and the lava level.
static bool CheckFluidRowsAt(int WaterLevel, int *Checked) {
  enum { SURFACE_LO = -600, SURFACE_HI = 700, SPAN = 24 };
  int LavaLevel = GetCaveParams()->LavaLevel;
  for (int Surface = SURFACE_LO; Surface <= SURFACE_HI; Surface++) {
    CaveFluidRows Rows = CaveUnfloodedFluidRows(Surface, WaterLevel);
    const int CENTERS[3] = {Rows.WaterLow, WaterLevel, LavaLevel};
    for (int Center = 0; Center < 3; Center++) {
      for (int Y = CENTERS[Center] - SPAN; Y <= CENTERS[Center] + SPAN; Y++) {
        CaveFluid Expected = CaveFluidAt(Y, Surface, WaterLevel, false);
        CaveFluid Ranged = CAVE_FLUID_AIR;
        if (Y >= Rows.WaterLow && Y <= Rows.WaterHigh) {
          Ranged = CAVE_FLUID_WATER;
        } else if (Y <= Rows.LavaHigh) {
          Ranged = CAVE_FLUID_LAVA;
        }
        if (Ranged != Expected) {
          LogError("WORLDGEN_TEST: FAIL fluid rows of surface %d, water level "
                   "%d give %d at Y %d, CaveFluidAt gives %d",
                   Surface, WaterLevel, (int)Ranged, Y, (int)Expected);
          return false;
        }
        (*Checked)++;
      }
    }
  }
  return true;
}

// The fluid ranges a column's open blocks are filled from must give exactly
// what CaveFluidAt gives each block, for water levels at, above and below the
// sea.
static bool CheckFluidRows(void) {
  const int WATER_LEVELS[] = {SEA_LEVEL, SEA_LEVEL + 83, SEA_LEVEL - 41};
  int Checked = 0;
  for (size_t Idx = 0; Idx < sizeof(WATER_LEVELS) / sizeof(WATER_LEVELS[0]);
       Idx++) {
    if (!CheckFluidRowsAt(WATER_LEVELS[Idx], &Checked)) {
      return false;
    }
  }
  LogInfo("WORLDGEN_TEST: ok fluid rows agree with CaveFluidAt at %d positions",
          Checked);
  return true;
}

// --- water containment ------------------------------------------------------
//
// No water cell may touch a non-solid, non-water cell on its own row: water
// with a level above the sea (rivers, lakes) relies on it, since the world has
// no fluid flow to hide a leak. Regions of columns are generated through the
// worker path, from below their shallowest water band to their highest water
// level, and every horizontal neighbour pair inside a region is checked. The
// regions are the deep sea column's and coasts found on a grid, where the
// water band meets cliffs, overhangs and caves.

enum {
  CONTAIN_REGION_SIDE = 4,
  CONTAIN_REGION_BLOCKS = CONTAIN_REGION_SIDE * CHUNK_SIZE,
  CONTAIN_MAX_CUBES_Y = 24,
  // The deep sea column's region, then coasts, then river channels.
  CONTAIN_REGION_COUNT = 16,
  CONTAIN_COAST_REGIONS = 4,
  // Lake regions straddle a sink lake's edge or a placed pond's rim.
  CONTAIN_LAKE_REGIONS = 4,
  CONTAIN_POND_REACH = 24,
  // River regions sit on links whose upstream level lies at least this far
  // above the sea, found on rings of river cells around the origin.
  CONTAIN_RIVER_MIN_LEVEL = 3,
  CONTAIN_RIVER_REACH = 48,
  CONTAIN_LOGGED_LEAKS = 6,
  // Coast search grid, in columns, and how far a column's surface must reach
  // below and above its water level to count as coast. Continent coasts are
  // gentle and lie far apart, so the grid reaches 32k blocks and only columns
  // within CONTAIN_COAST_BAND blocks of the continent coast are generated.
  CONTAIN_SEARCH_STEP = 24,
  CONTAIN_SEARCH_REACH = 2048,
  CONTAIN_COAST_MARGIN = 1,
  CONTAIN_COAST_BAND = 192
};

typedef struct {
  BlockID *Blocks;
  int CubeCount;
  int LowChunkY;
  int WaterCells;
  int Leaks;
  int UnderShellLeaks;
} ContainRegion;

static size_t ContainIndex(int X, int Y, int Z) {
  return ((((size_t)Y * CONTAIN_REGION_BLOCKS) + (size_t)X) *
          CONTAIN_REGION_BLOCKS) +
         (size_t)Z;
}

// The shore of a sink lake on the way from its node to a neighbour outside it:
// the first lattice column past the node's lake on that line, or the midpoint
// of the two nodes when the line never leaves the lake.
static void LakeShoreToward(const RiverNodeInfo *Node, const RiverNodeInfo *Near,
                            uint64_t Seed, int *OutX, int *OutZ) {
  *OutX = (Node->X + Near->X) / 2;
  *OutZ = (Node->Z + Near->Z) / 2;
  float Dx = (float)(Near->X - Node->X);
  float Dz = (float)(Near->Z - Node->Z);
  int Steps = (int)(sqrtf((Dx * Dx) + (Dz * Dz)) / (float)SHAPE_LATTICE_STEP);
  bool Wet = false;
  for (int Step = 0; Step <= Steps; Step++) {
    float T = (Steps > 0) ? (float)Step / (float)Steps : 0.0F;
    int X = Node->X + (int)lroundf(Dx * T);
    int Z = Node->Z + (int)lroundf(Dz * T);
    X -= ((X % SHAPE_LATTICE_STEP) + SHAPE_LATTICE_STEP) % SHAPE_LATTICE_STEP;
    Z -= ((Z % SHAPE_LATTICE_STEP) + SHAPE_LATTICE_STEP) % SHAPE_LATTICE_STEP;
    int Level = RIVER_NO_WATER;
    uint32_t Id = 0;
    bool InLake = RiverLakeAt(X, Z, Seed, &Level, &Id) && Level == Node->LakeLevel;
    if (Wet && !InLake) {
      *OutX = X;
      *OutZ = Z;
      return;
    }
    Wet = Wet || InLake;
  }
}

// Lower corner columns of the regions: the deep sea column's, then coast
// columns in grid search order. Returns how many were found.
static int FindContainRegions(uint64_t Seed,
                              int Origins[CONTAIN_REGION_COUNT][2]) {
  // Static: a column entry is too large to want on the stack.
  static ColumnEntry Entry;
  Origins[0][0] = SeaColumnX - (CONTAIN_REGION_SIDE / 2);
  Origins[0][1] = SeaColumnZ - (CONTAIN_REGION_SIDE / 2);
  int Found = 1;
  const int COAST_END = 1 + CONTAIN_COAST_REGIONS;
  for (int Ring = 0; Ring <= CONTAIN_SEARCH_REACH && Found < COAST_END;
       Ring += CONTAIN_SEARCH_STEP) {
    for (int Dx = -Ring; Dx <= Ring && Found < COAST_END;
         Dx += CONTAIN_SEARCH_STEP) {
      for (int Dz = -Ring; Dz <= Ring && Found < COAST_END;
           Dz += CONTAIN_SEARCH_STEP) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        int Centre = CHUNK_SIZE / 2;
        float Coast = SampleCoastDistance((Dx * CHUNK_SIZE) + Centre,
                                          (Dz * CHUNK_SIZE) + Centre, Seed);
        if (fabsf(Coast) > (float)CONTAIN_COAST_BAND) {
          continue;
        }
        ColumnEntryFill(&Entry, Dx, Dz, Seed);
        if (Entry.MinSurface <= Entry.MinWater - CONTAIN_COAST_MARGIN &&
            Entry.MaxSurface >= Entry.MaxWater + CONTAIN_COAST_MARGIN) {
          Origins[Found][0] = Dx - (CONTAIN_REGION_SIDE / 2);
          Origins[Found][1] = Dz - (CONTAIN_REGION_SIDE / 2);
          Found++;
        }
      }
    }
  }
  // Lakes: a placed pond's rim first, then sink lake shores (on the way from a
  // lake node to a neighbour outside that lake).
  const int LAKE_END = Found + CONTAIN_LAKE_REGIONS;
  for (int Ring = 0; Ring <= CONTAIN_POND_REACH && Found == COAST_END; Ring++) {
    for (int Dx = -Ring; Dx <= Ring && Found == COAST_END; Dx++) {
      for (int Dz = -Ring; Dz <= Ring && Found == COAST_END; Dz++) {
        int X = 0;
        int Z = 0;
        float Radius = 0.0F;
        if ((abs(Dx) == Ring || abs(Dz) == Ring) &&
            RiverPondAt(Dx, Dz, Seed, &X, &Z, &Radius)) {
          Origins[Found][0] = FloorDivChunk(X + (int)Radius) - (CONTAIN_REGION_SIDE / 2);
          Origins[Found][1] = FloorDivChunk(Z) - (CONTAIN_REGION_SIDE / 2);
          Found++;
        }
      }
    }
  }
  int Ponds = Found - COAST_END;
  for (int Ring = 0; Ring <= CONTAIN_RIVER_REACH && Found < LAKE_END; Ring++) {
    for (int Dx = -Ring; Dx <= Ring && Found < LAKE_END; Dx++) {
      for (int Dz = -Ring; Dz <= Ring && Found < LAKE_END; Dz++) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        RiverNodeInfo Node = RiverNodeAt(Dx, Dz, Seed);
        if (Node.LakeLevel == RIVER_NO_WATER) {
          continue;
        }
        for (int Side = 0; Side < 4; Side++) {
          const int SIDE_X[4] = {1, -1, 0, 0};
          const int SIDE_Z[4] = {0, 0, 1, -1};
          RiverNodeInfo Near = RiverNodeAt(Dx + SIDE_X[Side], Dz + SIDE_Z[Side], Seed);
          if (Near.Ocean || (Near.LakeCellX == Node.LakeCellX &&
                             Near.LakeCellZ == Node.LakeCellZ &&
                             Near.LakeLevel == Node.LakeLevel)) {
            continue;
          }
          int ShoreX = 0;
          int ShoreZ = 0;
          LakeShoreToward(&Node, &Near, Seed, &ShoreX, &ShoreZ);
          Origins[Found][0] = FloorDivChunk(ShoreX) - (CONTAIN_REGION_SIDE / 2);
          Origins[Found][1] = FloorDivChunk(ShoreZ) - (CONTAIN_REGION_SIDE / 2);
          Found++;
          break;
        }
      }
    }
  }
  LogInfo("WORLDGEN_TEST: containment regions: 1 deep sea, %d coast, %d lake "
          "(%d pond rim, %d sink lake shore), then rivers",
          COAST_END - 1, Found - COAST_END, Ponds, Found - COAST_END - Ponds);
  // River channels: the region centred on a link's via point, which lies on
  // the channel, every other river cell along the search rings so the
  // regions spread over different rivers, steps and confluences.
  int Skip = 0;
  for (int Ring = 0; Ring <= CONTAIN_RIVER_REACH && Found < CONTAIN_REGION_COUNT;
       Ring++) {
    for (int Dx = -Ring; Dx <= Ring && Found < CONTAIN_REGION_COUNT; Dx++) {
      for (int Dz = -Ring; Dz <= Ring && Found < CONTAIN_REGION_COUNT; Dz++) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        RiverNodeInfo Node = RiverNodeAt(Dx, Dz, Seed);
        if (Node.Ocean || !Node.HasDown ||
            Node.Accumulation < RiverSourceAccumulation() ||
            Node.Water < SEA_LEVEL + CONTAIN_RIVER_MIN_LEVEL || (Skip++ % 2) != 0) {
          continue;
        }
        Origins[Found][0] = FloorDivChunk(Node.ViaX) - (CONTAIN_REGION_SIDE / 2);
        Origins[Found][1] = FloorDivChunk(Node.ViaZ) - (CONTAIN_REGION_SIDE / 2);
        Found++;
      }
    }
  }
  return Found;
}

// The cubes from below the lowest water band (surface minus shell) of the
// region's columns to the cube holding their highest water level, generated
// into Region->Blocks. False when out of memory.
static bool GenerateContainRegion(SelfTestScratch *Scratch, int BaseColumnX,
                                  int BaseColumnZ, uint64_t Seed,
                                  ContainRegion *Region) {
  ColumnCache *Cache = GetColumnCache(COLUMN_CACHE_MAIN_SLOT);
  int LowY = 0;
  int HighY = 0;
  for (int Cx = 0; Cx < CONTAIN_REGION_SIDE; Cx++) {
    for (int Cz = 0; Cz < CONTAIN_REGION_SIDE; Cz++) {
      const ColumnEntry *Entry =
          ColumnCacheLookup(Cache, BaseColumnX + Cx, BaseColumnZ + Cz, Seed);
      int Low = (int)floorf((float)Entry->MinSurface -
                            GetCaveParams()->ShellBase) -
                1;
      bool First = Cx == 0 && Cz == 0;
      LowY = (First || Low < LowY) ? Low : LowY;
      HighY = (First || Entry->MaxWater > HighY) ? Entry->MaxWater : HighY;
    }
  }
  int HighChunkY = FloorDivChunk(HighY);
  int LowChunkY = FloorDivChunk(LowY);
  if (LowChunkY < HighChunkY - CONTAIN_MAX_CUBES_Y + 1) {
    LowChunkY = HighChunkY - CONTAIN_MAX_CUBES_Y + 1;
  }
  Region->LowChunkY = LowChunkY;
  Region->CubeCount = (LowChunkY <= HighChunkY) ? HighChunkY - LowChunkY + 1 : 0;
  if (Region->CubeCount == 0) {
    return true;
  }
  Region->Blocks = (BlockID *)malloc(
      sizeof(BlockID) * ContainIndex(0, Region->CubeCount * CHUNK_SIZE, 0));
  if (Region->Blocks == (BlockID *)0) {
    return false;
  }
  for (int CubeY = 0; CubeY < Region->CubeCount; CubeY++) {
    for (int Cx = 0; Cx < CONTAIN_REGION_SIDE; Cx++) {
      for (int Cz = 0; Cz < CONTAIN_REGION_SIDE; Cz++) {
        const ColumnEntry *Entry =
            ColumnCacheLookup(Cache, BaseColumnX + Cx, BaseColumnZ + Cz, Seed);
        Chunk *Cube = Scratch->Reference;
        (void)GenerateCube(Cube, BaseColumnX + Cx, LowChunkY + CubeY,
                           BaseColumnZ + Cz, Entry, true, (float *)0);
        for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
          for (int Ly = 0; Ly < CHUNK_SIZE; Ly++) {
            for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
              Region->Blocks[ContainIndex((Cx * CHUNK_SIZE) + Lx,
                                          (CubeY * CHUNK_SIZE) + Ly,
                                          (Cz * CHUNK_SIZE) + Lz)] =
                  ChunkGetLocal(Cube, Lx, Ly, Lz);
            }
          }
        }
      }
    }
  }
  return true;
}

// Whether Block may stand beside water: water itself or anything solid.
static bool BlockBoundsWater(BlockID Block, BlockID Water) {
  if (Block == Water) {
    return true;
  }
  if (Block == 0) {
    return false;
  }
  const BlockType *Def = GetBlockDef((int)Block);
  return Def != (const BlockType *)0 && Def->IsSolid;
}

// Counts the region's leaks, logging the first few with what lies under the
// dry neighbour: below its surface minus the shell, only cave or overhang air
// can be dry beside the sea's water band.
static void CountContainLeaks(int BaseColumnX, int BaseColumnZ, uint64_t Seed,
                              ContainRegion *Region, int *Logged) {
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  const int STEP_X[2] = {1, 0};
  const int STEP_Z[2] = {0, 1};
  int Height = Region->CubeCount * CHUNK_SIZE;
  for (int Y = 0; Y < Height; Y++) {
    for (int X = 0; X < CONTAIN_REGION_BLOCKS; X++) {
      for (int Z = 0; Z < CONTAIN_REGION_BLOCKS; Z++) {
        BlockID Here = Region->Blocks[ContainIndex(X, Y, Z)];
        Region->WaterCells += (Here == Water) ? 1 : 0;
        for (int Side = 0; Side < 2; Side++) {
          int NearX = X + STEP_X[Side];
          int NearZ = Z + STEP_Z[Side];
          if (NearX >= CONTAIN_REGION_BLOCKS || NearZ >= CONTAIN_REGION_BLOCKS) {
            continue;
          }
          BlockID Near = Region->Blocks[ContainIndex(NearX, Y, NearZ)];
          if ((Here == Water) == (Near == Water)) {
            continue;
          }
          BlockID Other = (Here == Water) ? Near : Here;
          if (BlockBoundsWater(Other, Water)) {
            continue;
          }
          int DryX = (BaseColumnX * CHUNK_SIZE) + ((Here == Water) ? NearX : X);
          int DryZ = (BaseColumnZ * CHUNK_SIZE) + ((Here == Water) ? NearZ : Z);
          int GlobalY = (Region->LowChunkY * CHUNK_SIZE) + Y;
          int DrySurface = GetPreliminarySurface(DryX, DryZ, Seed);
          bool UnderShell =
              (float)GlobalY < (float)DrySurface - GetCaveParams()->ShellBase;
          Region->Leaks++;
          Region->UnderShellLeaks += UnderShell ? 1 : 0;
          if (*Logged < CONTAIN_LOGGED_LEAKS) {
            (*Logged)++;
            int DryWater = GetColumnWaterLevel(DryX, DryZ, Seed);
            const char *Cause = "inside its water band";
            if (GlobalY > DryWater) {
              Cause = "above its water level (no bank)";
            } else if (UnderShell) {
              Cause = "under the shell (cave or overhang air)";
            }
            LogInfo("WORLDGEN_TEST: water leak: block %d at (%d, %d, %d) beside "
                    "water; its surface %d, water level %d, %s",
                    (int)Other, DryX, GlobalY, DryZ, DrySurface, DryWater,
                    Cause);
          }
        }
      }
    }
  }
}


// ---- River network purity -------------------------------------------------
//
// Every node of the river network must be the same whichever order or thread
// asks for it: the shared tables are emptied, the same cells are evaluated in
// row order, in a shuffled order, and by several threads at once in different
// shuffled orders, and every result must match. The same holds for the river
// columns built from them. Also reports how many nodes a single column query
// evaluates from cold tables.

enum {
  PURITY_SIDE = 10,
  PURITY_CELLS = PURITY_SIDE * PURITY_SIDE,
  PURITY_COLUMNS = 64,
  PURITY_THREADS = 4,
  PURITY_COLD_QUERIES = 6
};

typedef struct {
  int OriginX;
  int OriginZ;
  uint64_t Seed;
  uint64_t Shuffle;
  RiverNodeInfo Nodes[PURITY_CELLS];
  RiverColumn Columns[PURITY_COLUMNS];
} PurityRun;

static bool SameNode(const RiverNodeInfo *A, const RiverNodeInfo *B) {
  return A->X == B->X && A->Z == B->Z && A->Base == B->Base &&
         A->Coast == B->Coast && A->Ocean == B->Ocean && A->Routed == B->Routed &&
         A->HasDown == B->HasDown && A->DownCellX == B->DownCellX &&
         A->DownCellZ == B->DownCellZ && A->ViaX == B->ViaX && A->ViaZ == B->ViaZ &&
         A->Shore == B->Shore && A->Drains == B->Drains &&
         A->Accumulation == B->Accumulation && A->Water == B->Water &&
         A->RouteLake == B->RouteLake && A->LakeLevel == B->LakeLevel &&
         A->LakeCellX == B->LakeCellX && A->LakeCellZ == B->LakeCellZ;
}

static bool SameColumn(const RiverColumn *A, const RiverColumn *B) {
  if (A->Water != B->Water || A->Edge != B->Edge || A->Count != B->Count ||
      A->Bed != B->Bed || A->Lake != B->Lake || A->LakeId != B->LakeId ||
      A->LakeEdge != B->LakeEdge) {
    return false;
  }
  for (int Idx = 0; Idx < A->Count; Idx++) {
    const RiverChannel *Ca = &A->Channels[Idx];
    const RiverChannel *Cb = &B->Channels[Idx];
    if (Ca->Edge != Cb->Edge || Ca->HalfWidth != Cb->HalfWidth ||
        Ca->Depth != Cb->Depth || Ca->Water != Cb->Water) {
      return false;
    }
  }
  return true;
}

// The order the run visits its cells: identity for Shuffle 0, otherwise a
// Fisher-Yates shuffle driven by SplitMix64.
static void PurityOrder(uint64_t Shuffle, int *Order, int Count) {
  for (int Idx = 0; Idx < Count; Idx++) {
    Order[Idx] = Idx;
  }
  uint64_t State = Shuffle;
  for (int Idx = Count - 1; Shuffle != 0U && Idx > 0; Idx--) {
    State = SplitMix64(State);
    int Pick = (int)(State % (uint64_t)(Idx + 1));
    int Keep = Order[Idx];
    Order[Idx] = Order[Pick];
    Order[Pick] = Keep;
  }
}

static void *RunPurity(void *Arg) {
  PurityRun *Run = (PurityRun *)Arg;
  int Order[PURITY_CELLS];
  PurityOrder(Run->Shuffle, Order, PURITY_CELLS);
  for (int Idx = 0; Idx < PURITY_CELLS; Idx++) {
    int Cell = Order[Idx];
    Run->Nodes[Cell] = RiverNodeAt(Run->OriginX + (Cell % PURITY_SIDE),
                                   Run->OriginZ + (Cell / PURITY_SIDE), Run->Seed);
  }
  int Columns[PURITY_COLUMNS];
  PurityOrder(Run->Shuffle, Columns, PURITY_COLUMNS);
  int Span = PURITY_SIDE * RiverCellSize();
  int Spacing = Span / PURITY_COLUMNS;
  for (int Idx = 0; Idx < PURITY_COLUMNS; Idx++) {
    int Column = Columns[Idx];
    // A diagonal of lattice columns across the cells.
    int X = (Run->OriginX * RiverCellSize()) + (Column * Spacing);
    int Z = (Run->OriginZ * RiverCellSize()) + (Column * Spacing);
    X -= X % SHAPE_LATTICE_STEP;
    Z -= Z % SHAPE_LATTICE_STEP;
    Run->Columns[Column] =
        SampleRiverColumn(X, Z, Run->Seed, SampleCoastDistance(X, Z, Run->Seed));
  }
  return NULL;
}

static bool SameRun(const PurityRun *A, const PurityRun *B, const char *What) {
  for (int Cell = 0; Cell < PURITY_CELLS; Cell++) {
    if (!SameNode(&A->Nodes[Cell], &B->Nodes[Cell])) {
      LogError("WORLDGEN_TEST: FAIL river node (%d, %d) differs %s",
               A->OriginX + (Cell % PURITY_SIDE), A->OriginZ + (Cell / PURITY_SIDE),
               What);
      return false;
    }
  }
  for (int Column = 0; Column < PURITY_COLUMNS; Column++) {
    if (!SameColumn(&A->Columns[Column], &B->Columns[Column])) {
      LogError("WORLDGEN_TEST: FAIL river column %d differs %s", Column, What);
      return false;
    }
  }
  return true;
}

static bool CheckRiverPurity(uint64_t Seed) {
  if (!RiversLoaded()) {
    LogError("WORLDGEN_TEST: FAIL assets/worldgen/rivers.json was not accepted, "
             "so the world has no rivers");
    return false;
  }
  static PurityRun SRuns[PURITY_THREADS + 2];
  const uint64_t SHUFFLE = 0x5EED0000B3A00001ULL;
  // Cells around the river node nearest the origin, so links, sinks and
  // levels are all exercised.
  int OriginX = -(PURITY_SIDE / 2);
  int OriginZ = -(PURITY_SIDE / 2);
  bool Placed = false;
  for (int Ring = 0; Ring <= CONTAIN_RIVER_REACH && !Placed; Ring++) {
    for (int Dx = -Ring; Dx <= Ring && !Placed; Dx++) {
      for (int Dz = -Ring; Dz <= Ring && !Placed; Dz++) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        RiverNodeInfo Node = RiverNodeAt(Dx, Dz, Seed);
        if (!Node.Ocean && Node.HasDown &&
            Node.Accumulation >= RiverSourceAccumulation()) {
          OriginX = Dx - (PURITY_SIDE / 2);
          OriginZ = Dz - (PURITY_SIDE / 2);
          Placed = true;
        }
      }
    }
  }
  for (int Run = 0; Run < PURITY_THREADS + 2; Run++) {
    SRuns[Run] = (PurityRun){.OriginX = OriginX,
                             .OriginZ = OriginZ,
                             .Seed = Seed,
                             .Shuffle = (Run == 0) ? 0U : SHUFFLE + (uint64_t)Run};
  }
  RiverResetCaches();
  (void)RunPurity(&SRuns[0]);
  RiverResetCaches();
  (void)RunPurity(&SRuns[1]);
  if (!SameRun(&SRuns[0], &SRuns[1], "between row order and shuffled order")) {
    return false;
  }
  RiverResetCaches();
  pthread_t Threads[PURITY_THREADS];
  bool Started[PURITY_THREADS];
  for (int Idx = 0; Idx < PURITY_THREADS; Idx++) {
    Started[Idx] =
        pthread_create(&Threads[Idx], NULL, RunPurity, &SRuns[Idx + 2]) == 0;
    if (!Started[Idx]) {
      (void)RunPurity(&SRuns[Idx + 2]);
    }
  }
  for (int Idx = 0; Idx < PURITY_THREADS; Idx++) {
    if (Started[Idx]) {
      (void)pthread_join(Threads[Idx], NULL);
    }
  }
  for (int Idx = 0; Idx < PURITY_THREADS; Idx++) {
    if (!SameRun(&SRuns[0], &SRuns[Idx + 2], "between threads")) {
      return false;
    }
  }
  int Rivers = 0;
  for (int Cell = 0; Cell < PURITY_CELLS; Cell++) {
    Rivers += (SRuns[0].Nodes[Cell].Accumulation >= RiverSourceAccumulation()) ? 1 : 0;
  }

  // Cold cost: nodes one column query evaluates from empty tables.
  uint64_t Worst = 0;
  for (int Query = 0; Query < PURITY_COLD_QUERIES; Query++) {
    const RiverNodeInfo *Node = &SRuns[0].Nodes[(Query * PURITY_CELLS) /
                                                PURITY_COLD_QUERIES];
    int X = Node->ViaX - (Node->ViaX % SHAPE_LATTICE_STEP);
    int Z = Node->ViaZ - (Node->ViaZ % SHAPE_LATTICE_STEP);
    RiverResetCaches();
    uint64_t Before = RiverNodeEvaluations();
    (void)SampleRiverColumn(X, Z, Seed, SampleCoastDistance(X, Z, Seed));
    uint64_t Touched = RiverNodeEvaluations() - Before;
    Worst = (Touched > Worst) ? Touched : Worst;
  }
  RiverResetCaches();
  LogInfo("WORLDGEN_TEST: ok river network pure over %d nodes (%d rivers) and "
          "%d columns: row order, shuffled, %d threads agree; a cold column "
          "query evaluates at most %llu nodes",
          PURITY_CELLS, Rivers, PURITY_COLUMNS, PURITY_THREADS,
          (unsigned long long)Worst);
  return true;
}

static bool CheckWaterContainment(SelfTestScratch *Scratch, uint64_t Seed) {
  int Origins[CONTAIN_REGION_COUNT][2];
  int RegionCount = FindContainRegions(Seed, Origins);
  int TotalWater = 0;
  int TotalLeaks = 0;
  int TotalUnderShell = 0;
  int Logged = 0;
  for (int Index = 0; Index < RegionCount; Index++) {
    int BaseX = Origins[Index][0];
    int BaseZ = Origins[Index][1];
    ContainRegion Region = {.Blocks = (BlockID *)0};
    if (!GenerateContainRegion(Scratch, BaseX, BaseZ, Seed, &Region)) {
      LogError("WORLDGEN_TEST: FAIL out of memory for water containment");
      return false;
    }
    if (Region.Blocks != (BlockID *)0) {
      CountContainLeaks(BaseX, BaseZ, Seed, &Region, &Logged);
      free(Region.Blocks);
    }
    LogInfo("WORLDGEN_TEST: water containment region %d at column (%d, %d), "
            "cubes Y %d..%d: %d water cells, %d leaks (%d under the shell)",
            Index, BaseX, BaseZ, Region.LowChunkY,
            Region.LowChunkY + Region.CubeCount - 1, Region.WaterCells,
            Region.Leaks, Region.UnderShellLeaks);
    TotalWater += Region.WaterCells;
    TotalLeaks += Region.Leaks;
    TotalUnderShell += Region.UnderShellLeaks;
  }
  if (RegionCount < CONTAIN_REGION_COUNT || TotalWater == 0) {
    LogError("WORLDGEN_TEST: FAIL only %d of %d containment regions found, "
             "holding %d water cells",
             RegionCount, CONTAIN_REGION_COUNT, TotalWater);
    return false;
  }
  if (TotalLeaks > 0) {
    LogError("WORLDGEN_TEST: FAIL %d water cells beside non-solid, non-water "
             "blocks (%d under the shell)",
             TotalLeaks, TotalUnderShell);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok water containment: %d water cells in %d regions, "
          "none beside a non-solid, non-water block",
          TotalWater, RegionCount);
  return true;
}

// Oceans cover about two thirds of the world, so the spawn search has to leave
// the origin: every one of SPAWN_TEST_SEEDS seeds must spawn on dry land.
static bool CheckSpawnOnLand(void) {
  enum { SPAWN_TEST_SEEDS = 20 };
  const uint64_t FIRST_SEED = 0x5EED0000B1A00001ULL;
  int FarthestX = 0;
  int FarthestZ = 0;
  for (int Index = 0; Index < SPAWN_TEST_SEEDS; Index++) {
    uint64_t Seed = FIRST_SEED + (uint64_t)Index;
    SpawnPoint Spawn = FindSpawnColumn(Seed);
    int WaterLevel = GetColumnWaterLevel(Spawn.X, Spawn.Z, Seed);
    if (Spawn.Surface <= WaterLevel) {
      LogError("WORLDGEN_TEST: FAIL seed %llu spawns at (%d, %d) with terrain "
               "top %d at or under water level %d",
               (unsigned long long)Seed, Spawn.X, Spawn.Z, Spawn.Surface,
               WaterLevel);
      return false;
    }
    if (abs(Spawn.X) + abs(Spawn.Z) > abs(FarthestX) + abs(FarthestZ)) {
      FarthestX = Spawn.X;
      FarthestZ = Spawn.Z;
    }
  }
  // The cache now holds a test seed; the world seed's spawn is searched again
  // on its next request.
  LogInfo("WORLDGEN_TEST: ok %d seeds spawn on dry land (farthest spawn at "
          "(%d, %d))",
          SPAWN_TEST_SEEDS, FarthestX, FarthestZ);
  return true;
}

// Trees with root legs (prefab "rootBlocks"): every one anchors under water no
// deeper than its prefab allows, and every leg standing above the ground
// reaches it, read from generated cubes.
enum {
  ROOT_SEARCH_RADIUS = 32768,
  ROOT_CELL_REACH = 24,
  ROOT_MAX_TREES = 24
};

typedef struct {
  int Trees;
  int Wet;
  int Legs;
  int Grounded;
  int Floating;
} RootTally;

static int FindRootBiome(void) {
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    const BiomeType *Biome = GetBiomeDef(Id);
    for (int Idx = 0; Biome != NULL && Biome->Id == Id &&
                      Idx < Biome->StructureCount && Idx < MAX_BIOME_STRUCTURES;
         Idx++) {
      const Prefab *PrefabVal =
          GetPrefabByIndex(Biome->Structures[Idx].PrefabIndex);
      if (PrefabVal != NULL && PrefabVal->RootDepth > 0) {
        return Id;
      }
    }
  }
  return -1;
}

static BlockID BlockAtWorld(SelfTestScratch *Scratch, int X, int Y, int Z,
                            uint64_t Seed) {
  int ChunkX = FloorDivChunk(X);
  int ChunkY = FloorDivChunk(Y);
  int ChunkZ = FloorDivChunk(Z);
  Chunk *Cube = Scratch->Uncached;
  if (Cube->ChunkX != ChunkX || Cube->ChunkY != ChunkY ||
      Cube->ChunkZ != ChunkZ) {
    const ColumnEntry *Entry = ColumnCacheLookup(
        GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, Seed);
    (void)GenerateCube(Cube, ChunkX, ChunkY, ChunkZ, Entry, true, (float *)0);
  }
  return ChunkGetLocal(Cube, X - (ChunkX * CHUNK_SIZE),
                       Y - (ChunkY * CHUNK_SIZE), Z - (ChunkZ * CHUNK_SIZE));
}

// Follows a leg down from LegY through its root blocks: grounded when the
// first other block is neither air nor water (a leg inside the ground counts
// too).
static void CheckLeg(SelfTestScratch *Scratch, const PrefabCell *Cell, int X,
                     int LegY, int Z, uint64_t Seed, RootTally *Tally) {
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  int Y = LegY;
  BlockID Block = BlockAtWorld(Scratch, X, Y, Z, Seed);
  while ((Block == Cell->BlockId || Block == Cell->WetBlockId) &&
         Y > LegY - Cell->RootDepth - 1) {
    Y--;
    Block = BlockAtWorld(Scratch, X, Y, Z, Seed);
  }
  Tally->Legs++;
  if (Block != BLOCK_ID_AIR && Block != Water) {
    Tally->Grounded++;
  } else {
    Tally->Floating++;
    LogError("WORLDGEN_TEST: root leg at (%d, %d, %d) ends over %s at y %d", X,
             LegY, Z, (Block == Water) ? "water" : "air", Y);
  }
}

static bool CheckRootTree(SelfTestScratch *Scratch,
                          const FeaturePlacement *Place, uint64_t Seed,
                          RootTally *Tally) {
  const Prefab *Tree = Place->Structure;
  int Water = GetColumnWaterLevel(Place->WorldX, Place->WorldZ, Seed);
  if (Water - Place->Surface > Tree->MaxWaterDepth) {
    LogError("WORLDGEN_TEST: FAIL %s at (%d, %d) anchors %d blocks under "
             "water, deeper than %d",
             Tree->Name, Place->WorldX, Place->WorldZ, Water - Place->Surface,
             Tree->MaxWaterDepth);
    return false;
  }
  Tally->Trees++;
  Tally->Wet += (Water - Place->Surface >= 1) ? 1 : 0;
  for (int Idx = 0; Idx < Tree->CellCount; Idx++) {
    if (Tree->Cells[Idx].RootDepth == 0) {
      continue;
    }
    int Dx = 0;
    int Dy = 0;
    int Dz = 0;
    PrefabCellOffset(Tree, Idx, Place->Orientation, &Dx, &Dy, &Dz);
    CheckLeg(Scratch, &Tree->Cells[Idx], Place->WorldX + Dx,
             Place->Surface + 1 + Dy, Place->WorldZ + Dz, Seed, Tally);
  }
  return true;
}

// A rooted prefab stamped into a synthetic cube of stone up to WET_GROUND,
// water up to WET_LEVEL and air above, anchored WET_LIFT blocks above the
// ground: it replaces the water it stands in, with its wet blocks, and its
// legs reach down to the stone.
enum {
  WET_GROUND = 1,
  WET_LEVEL = 5,
  WET_LIFT = 3,
  WET_ANCHOR = CHUNK_SIZE / 2
};

static int WetTopAt(int X, int Z, void *Context) {
  (void)X;
  (void)Z;
  (void)Context;
  return WET_GROUND;
}

static const Prefab *FindRootPrefab(void) {
  for (int Idx = 0; Idx < GetLoadedPrefabsCount(); Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Idx);
    if (PrefabVal != NULL && PrefabVal->RootDepth > WET_LIFT &&
        PrefabVal->MaxWaterDepth > 0) {
      return PrefabVal;
    }
  }
  return NULL;
}

static bool CheckWetStamp(SelfTestScratch *Scratch) {
  const Prefab *Tree = FindRootPrefab();
  if (Tree == NULL) {
    LogInfo("WORLDGEN_TEST: no prefab stands in water, wet stamping unchecked");
    return true;
  }
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  Chunk *Cube = Scratch->PerBlock;
  Cube->ChunkX = 0;
  Cube->ChunkY = 0;
  Cube->ChunkZ = 0;
  Cube->SolidBlockCount = 0;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        BlockID Block = (Y <= WET_LEVEL) ? Water : BLOCK_ID_AIR;
        if (Y <= WET_GROUND) {
          Block = TerrainStoneBlockId();
        }
        (*Cube->Blocks)[X][Y][Z] = Block;
        Cube->SolidBlockCount += (Block != BLOCK_ID_AIR) ? 1 : 0;
      }
    }
  }
  int AnchorY = WET_GROUND + 1 + WET_LIFT;
  StampPrefabIntoChunk(Cube, Tree, WET_ANCHOR, AnchorY, WET_ANCHOR, 0);
  StampPrefabRoots(Cube, Tree, WET_ANCHOR, AnchorY, WET_ANCHOR, 0, WetTopAt,
                   NULL);
  int Wet = 0;
  int Legs = 0;
  for (int Idx = 0; Idx < Tree->CellCount; Idx++) {
    const PrefabCell *Cell = &Tree->Cells[Idx];
    int Dx = 0;
    int Dy = 0;
    int Dz = 0;
    PrefabCellOffset(Tree, Idx, 0, &Dx, &Dy, &Dz);
    int X = WET_ANCHOR + Dx;
    int Y = AnchorY + Dy;
    int Z = WET_ANCHOR + Dz;
    if (X < 0 || X >= CHUNK_SIZE || Y < 0 || Y >= CHUNK_SIZE || Z < 0 ||
        Z >= CHUNK_SIZE || Y > WET_LEVEL) {
      continue;
    }
    if (ChunkGetLocal(Cube, X, Y, Z) != Cell->WetBlockId) {
      LogError("WORLDGEN_TEST: FAIL %s cell (%d, %d, %d) under water holds "
               "block %d, not its wet block %d",
               Tree->Name, X, Y, Z, ChunkGetLocal(Cube, X, Y, Z),
               Cell->WetBlockId);
      return false;
    }
    Wet++;
    for (int Down = Y - 1; Cell->RootDepth > 0 && Down > WET_GROUND; Down--) {
      if (ChunkGetLocal(Cube, X, Down, Z) != Cell->WetBlockId) {
        LogError("WORLDGEN_TEST: FAIL %s leg at (%d, %d, %d) stops above the "
                 "ground at y %d",
                 Tree->Name, X, Y, Z, Down);
        return false;
      }
    }
    Legs += (Cell->RootDepth > 0) ? 1 : 0;
  }
  if (Wet == 0 || Legs == 0) {
    LogError("WORLDGEN_TEST: FAIL %s stamped no cell under water", Tree->Name);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok %s stamped %d cells over water as wet blocks and "
          "%d legs down to the ground",
          Tree->Name, Wet, Legs);
  return true;
}

static bool CheckRootLegs(SelfTestScratch *Scratch, uint64_t Seed) {
  int BiomeId = FindRootBiome();
  int FoundX = 0;
  int FoundZ = 0;
  float Distance = 0.0F;
  if (BiomeId < 0 || !FindBiomeLocation(BiomeId, 0, 0, ROOT_SEARCH_RADIUS,
                                         Seed, &FoundX, &FoundZ, &Distance)) {
    LogInfo("WORLDGEN_TEST: no biome with rooted trees within %d blocks, root "
            "legs unchecked",
            ROOT_SEARCH_RADIUS);
    return true;
  }
  RootTally Tally = {0, 0, 0, 0, 0};
  int CellX = FoundX / FEATURE_GRID_CELL_SIZE;
  int CellZ = FoundZ / FEATURE_GRID_CELL_SIZE;
  Scratch->Uncached->ChunkY = INT_MIN;
  for (int Dx = -ROOT_CELL_REACH; Dx <= ROOT_CELL_REACH; Dx++) {
    for (int Dz = -ROOT_CELL_REACH;
         Dz <= ROOT_CELL_REACH && Tally.Trees < ROOT_MAX_TREES; Dz++) {
      FeaturePlacement Place;
      if (!FeatureCellPlacement(CellX + Dx, CellZ + Dz, Seed, &Place) ||
          Place.Structure->RootDepth == 0) {
        continue;
      }
      if (!CheckRootTree(Scratch, &Place, Seed, &Tally)) {
        return false;
      }
    }
  }
  if (Tally.Trees == 0 || Tally.Floating > 0) {
    LogError("WORLDGEN_TEST: FAIL rooted trees near %s (%d, %d): %d trees, %d "
             "of %d legs floating",
             GetBiomeDef(BiomeId)->Name, FoundX, FoundZ, Tally.Trees,
             Tally.Floating, Tally.Legs);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok %d rooted trees near %s (%d, %d), %d under "
          "water, %d legs all on the ground",
          Tally.Trees, GetBiomeDef(BiomeId)->Name, FoundX, FoundZ, Tally.Wet,
          Tally.Legs);
  return true;
}

// Coral reef plants (submerged blocks): around a Coral Reef found from the
// origin, every plant stands with no air beside it inside its cube, under at
// least its biome's minimum depth of water.
enum {
  REEF_SEARCH_RADIUS = 32768,
  REEF_COLUMN_REACH = 2,
  REEF_CUBE_MARGIN = 16,
  REEF_FACES = 6
};

typedef struct {
  int Plants;
  int AirBeside;
  int Shallow;
} ReefTally;

static void TallyReefCube(const Chunk *Cube, const ColumnEntry *Column,
                          ReefTally *Tally) {
  static const int OFFSETS[REEF_FACES][3] = {{1, 0, 0},  {-1, 0, 0},
                                             {0, 1, 0},  {0, -1, 0},
                                             {0, 0, 1},  {0, 0, -1}};
  int BaseY = Cube->ChunkY * CHUNK_SIZE;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        BlockID Id = (*Cube->Blocks)[X][Y][Z];
        if (BlockSubmergedFluid(Id) == (BlockID)BLOCK_ID_AIR) {
          continue;
        }
        Tally->Plants++;
        for (int Face = 0; Face < REEF_FACES; Face++) {
          int Nx = X + OFFSETS[Face][0];
          int Ny = Y + OFFSETS[Face][1];
          int Nz = Z + OFFSETS[Face][2];
          if (Nx >= 0 && Ny >= 0 && Nz >= 0 && Nx < CHUNK_SIZE &&
              Ny < CHUNK_SIZE && Nz < CHUNK_SIZE &&
              (*Cube->Blocks)[Nx][Ny][Nz] == (BlockID)BLOCK_ID_AIR) {
            Tally->AirBeside++;
          }
        }
        const BiomeType *Biome =
            GetBiomeDef(GetChunkBiomeAtLocal(Cube, X, Y, Z));
        int Ground = BaseY + Y - 1;
        if (ColumnEntryWaterLevel(Column, X, Z) - Ground <
            Biome->UnderwaterFloraMinDepth) {
          Tally->Shallow++;
        }
      }
    }
  }
}

static bool CheckReefPlants(SelfTestScratch *Scratch, uint64_t Seed) {
  int BiomeId = FindBiomeByName("Coral Reef");
  int FoundX = 0;
  int FoundZ = 0;
  float Distance = 0.0F;
  if (BiomeId < 0 || GetBiomeDef(BiomeId)->UnderwaterFloraCount == 0 ||
      !FindBiomeLocation(BiomeId, 0, 0, REEF_SEARCH_RADIUS, Seed, &FoundX,
                         &FoundZ, &Distance)) {
    LogInfo("WORLDGEN_TEST: no Coral Reef with underwater flora within %d "
            "blocks, reef plants unchecked",
            REEF_SEARCH_RADIUS);
    return true;
  }
  ReefTally Tally = {0, 0, 0};
  int CenterX = FloorDivChunk(FoundX);
  int CenterZ = FloorDivChunk(FoundZ);
  static ColumnEntry SEntry;
  for (int Cx = CenterX - REEF_COLUMN_REACH; Cx <= CenterX + REEF_COLUMN_REACH;
       Cx++) {
    for (int Cz = CenterZ - REEF_COLUMN_REACH;
         Cz <= CenterZ + REEF_COLUMN_REACH; Cz++) {
      SEntry = *ColumnCacheLookup(GetColumnCache(COLUMN_CACHE_MAIN_SLOT), Cx,
                                  Cz, Seed);
      int Low = FloorDivChunk(SEntry.MinSurface - REEF_CUBE_MARGIN);
      int High = FloorDivChunk(SEntry.MaxWater);
      for (int Cy = Low; Cy <= High; Cy++) {
        (void)GenerateCube(Scratch->Reference, Cx, Cy, Cz, &SEntry, true, NULL);
        if (Scratch->Reference->Blocks != NULL) {
          TallyReefCube(Scratch->Reference, &SEntry, &Tally);
        }
      }
    }
  }
  if (Tally.Plants == 0 || Tally.AirBeside > 0 || Tally.Shallow > 0) {
    LogError("WORLDGEN_TEST: FAIL reef plants near (%d, %d): %d plants, %d "
             "air cells beside them, %d too shallow",
             FoundX, FoundZ, Tally.Plants, Tally.AirBeside, Tally.Shallow);
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok %d reef plants near (%d, %d), no air beside "
          "them and none too shallow",
          Tally.Plants, FoundX, FoundZ);
  return true;
}

static bool RunChecks(SelfTestScratch *Scratch) {
  enum { PREPARED_SAMPLES = 512 };
  // Every group runs, so that one failure does not hide the next. Only a failure
  // of what the later groups are built on ends the run: the coast features, the
  // prepared noise fields and the sea test column.
  bool Passed = RunNoiseChecks();
  Passed = CheckSplines() && Passed;
  Passed = CheckShapeModifiers(GetWorldSeed()) && Passed;
  Passed = CheckFluidRows() && Passed;
  Passed = CheckSpawnOnLand() && Passed;
  if (!CoastFeaturesLoaded()) {
    LogError("WORLDGEN_TEST: FAIL assets/worldgen/coast.json was not accepted, "
             "so the world has plain coasts and no islands");
    return false;
  }
  if (!NoisePreparedMatches(PREPARED_SAMPLES)) {
    LogError("WORLDGEN_TEST: FAIL a noise field prepared for the world seed "
             "samples differently from one prepared afresh");
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok prepared noise fields match fresh preparation at "
          "%d samples each",
          PREPARED_SAMPLES);

  uint64_t Seed = GetWorldSeed();
  if (!FindSeaColumn(Seed)) {
    LogError("WORLDGEN_TEST: FAIL no column within %d columns of the origin "
             "lies under sea deeper than %d",
             SEA_SEARCH_REACH, SEA_COLUMN_MAX_SURFACE);
    return false;
  }
  LogInfo("WORLDGEN_TEST: sea test column (%d, %d)", SeaColumnX, SeaColumnZ);
  for (int Index = 0; Index < TEST_COLUMN_COUNT; Index++) {
    int ColumnX = 0;
    int ColumnZ = 0;
    GetTestColumn(Index, &ColumnX, &ColumnZ);
    Passed = CheckColumn(Scratch, ColumnX, ColumnZ, Seed) && Passed;
  }

  Passed = CheckRiverPurity(Seed) && Passed;
  Passed = CheckWaterContainment(Scratch, Seed) && Passed;
  Passed = CheckStructureRegion(Scratch, Seed) && Passed;
  Passed = CheckFloodRegion(Scratch, Seed) && Passed;
  Passed = CheckFillerRegion(Scratch, Seed) && Passed;
  Passed = CheckModifierRegions(Scratch, Seed) && Passed;
  Passed = CheckCornerPlaneReuse(Scratch, Seed) && Passed;
  Passed = CheckWetStamp(Scratch) && Passed;
  Passed = CheckRootLegs(Scratch, Seed) && Passed;
  Passed = CheckReefPlants(Scratch, Seed) && Passed;

  bool Covered = true;
  for (int Class = 0; Class < CUBE_CLASS_COUNT; Class++) {
    if (Scratch->ClassCounts[Class] == 0) {
      LogError("WORLDGEN_TEST: FAIL no test cube was classified %s, so its "
               "short-circuit went unchecked",
               CLASS_NAMES[Class]);
      Covered = false;
    }
  }
  if (Covered) {
    LogInfo("WORLDGEN_TEST: ok every class exercised (AIR=%d SOLID=%d MIXED=%d "
            "WATER=%d)",
            Scratch->ClassCounts[CUBE_CLASS_AIR],
            Scratch->ClassCounts[CUBE_CLASS_SOLID],
            Scratch->ClassCounts[CUBE_CLASS_MIXED],
            Scratch->ClassCounts[CUBE_CLASS_WATER]);
  }

  if (Scratch->ProbedBlocks == 0) {
    LogError("WORLDGEN_TEST: FAIL no block was probed, so probe equality went "
             "unchecked");
    Covered = false;
  }
  // The totals below speak for all groups, so they hold only if all passed.
  if (!Passed || !Covered) {
    return false;
  }
  LogInfo("WORLDGEN_TEST: ok density probe equals the generator at %d blocks",
          Scratch->ProbedBlocks);
  LogInfo("WORLDGEN_TEST: ok %d biome map cells equal the pure sampler",
          Scratch->BiomeCells);
  LogInfo("WORLDGEN_TEST: ok %d ore blocks, all in deep filler",
          Scratch->OreBlocks);
  LogInfo("WORLDGEN_TEST: ok fluids match the probe at %d blocks; %d flooded "
          "water blocks, none beside dry air",
          Scratch->FluidProbes, Scratch->FloodedWater);
  LogInfo("WORLDGEN_TEST: ok 3D terrain noise within bound at %d corners (max "
          "|n3| = %.4f, bound %.2f)",
          Scratch->NoiseSamples, (double)Scratch->MaxNoise,
          (double)TERRAIN_NOISE_BOUND);
  return true;
}

bool RunWorldgenSelfTest(void) {
  SelfTestScratch Scratch = {
      .Reference = ChunkCreateStandalone(),
      .PerBlock = ChunkCreateStandalone(),
      .Uncached = ChunkCreateStandalone(),
      .Fresh = (ColumnEntry *)calloc(1, sizeof(ColumnEntry)),
      .Density = (float *)calloc(CHUNK_VOLUME, sizeof(float)),
      .ClassCounts = {0},
      .ProbedBlocks = 0,
      .NoiseSamples = 0,
      .MaxNoise = 0.0F,
      .FluidProbes = 0,
      .FloodedWater = 0,
      .BiomeCells = 0,
      .OreBlocks = 0};

  bool Passed = false;
  if (Scratch.Reference == NULL || Scratch.PerBlock == NULL ||
      Scratch.Uncached == NULL || Scratch.Fresh == NULL ||
      Scratch.Density == NULL) {
    LogError("WORLDGEN_TEST: FAIL out of memory allocating scratch chunks");
  } else {
    Passed = RunChecks(&Scratch);
  }

  ChunkFreeStandalone(Scratch.Reference);
  ChunkFreeStandalone(Scratch.PerBlock);
  ChunkFreeStandalone(Scratch.Uncached);
  free(Scratch.Fresh);
  free(Scratch.Density);
  return Passed;
}
