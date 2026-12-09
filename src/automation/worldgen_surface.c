#include "automation/worldgen_surface.h"
#include "core/fileio.h"
#include "persistence/world_save.h"
#include "platform/platform.h"
#include "third_party/cJSON.h"
#include "world/biome.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/climate.h"
#include "world/feature.h"
#include "world/prefab.h"
#include "world/surface_rules.h"
#include "world/terrain_shape.h"
#include "world/worldgen_column_cache.h"
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  SURFACE_TILE = 128,
  SURFACE_SPAN = 65536,
  SURFACE_SLOPE_BINS = 9,
  SURFACE_BANDS = 6,
  SURFACE_CLASSES = 3,
  // Ground height runs for the slope and curvature tests.
  SURFACE_SLOPE_RUN = 2,
  SURFACE_CURVATURE_RUN = 8,
  // Cubes generated below the lowest and above the highest preliminary
  // surface of a chunk column.
  SURFACE_CUBES_BELOW = 24,
  SURFACE_CUBES_ABOVE = 48,
  // A chunk column is skipped when every surface lies this far under water.
  SURFACE_LAND_MARGIN = 4,
  // Shore columns: water within this many blocks, ground at most this high
  // above it.
  SURFACE_SHORE_REACH = 3,
  SURFACE_SHORE_HEIGHT = 6,
  SURFACE_CELLS = SURFACE_TILE / SHAPE_LATTICE_STEP,
  // Lapse-corrected temperature bins of the curvature tally.
  SURFACE_TEMPERATURE_BINS = 20,
  // Mountainness bins of the snow tally, over [0, 1].
  SURFACE_MOUNTAIN_BINS = 10,
  // Clearings: the tile's tallied columns in cells of CLEARING_CELL blocks, a
  // cell open when at most one column in CLEARING_COVER_DIVISOR of its land
  // lies under a canopy; a clearing is a group of at least CLEARING_MIN_CELLS
  // open cells joined by their sides (the area of a disc 32 blocks across).
  CLEARING_CELL = 8,
  CLEARING_CELLS = (SURFACE_TILE / CLEARING_CELL) - 2,
  CLEARING_COVER_DIVISOR = 4,
  CLEARING_MIN_LAND = 48,
  CLEARING_MIN_CELLS = 13
};

// First temperature bin's lower edge and the bin width.
static const float TEMPERATURE_LOW = -0.1F;
static const float TEMPERATURE_STEP = 0.025F;

// Curvature (blocks) and ridge sign beyond which a column is a gully or a
// ridge, and the slope splitting gentle from steep shores and cover.
static const float CURVATURE_CLASS = 2.0F;
static const float RIDGE_CLASS = 0.25F;
static const float STEEP_SHORE = 1.0F;
// Slope below which ground counts as flat in the per-biome stone tally.
static const float FLAT_GROUND = 0.5F;
// Mountainness from which a column counts as mountain ground in the second
// curvature by temperature table.
static const float MOUNTAIN_GROUND = 0.2F;
// Lowland in the per-biome snow tally: mountainness below LOWLAND_MOUNTAIN
// and lapse-corrected temperature from LOWLAND_TEMPERATURE.
static const float LOWLAND_MOUNTAIN = 0.1F;
static const float LOWLAND_TEMPERATURE = 0.125F;
// Slope up to which a column counts as gentle enough to hold snow, and above
// which it is a cliff in the canopy and anchor tallies.
static const float SNOW_HOLDING_SLOPE = 1.4F;
// Mountainness from which a tree anchor counts as standing on a mountain.
static const float ANCHOR_MOUNTAIN = 0.3F;
// Samples of the curvature's mean height, and the open lower edge of the
// first height band in the report.
static const float CURVATURE_SAMPLES = 4.0F;
static const double BAND_OPEN_LOW = -1.0e9;

static const float SLOPE_EDGES[SURFACE_SLOPE_BINS + 1] = {
    0.0F, 0.25F, 0.5F, 0.75F, 1.0F, 1.4F, 2.0F, 3.0F, 5.0F, 1.0e9F};
static const int BAND_EDGES[SURFACE_BANDS + 1] = {INT_MIN, 100, 200,    300,
                                                  400,     500, INT_MAX};

typedef enum { CLASS_RIDGE = 0, CLASS_NEUTRAL, CLASS_GULLY } ShapeClass;

// Class of a value whose high side is High and whose low side is the other
// extreme class, beyond +-Limit.
static ShapeClass ClassOf(float Value, float Limit, ShapeClass High) {
  ShapeClass Low = (High == CLASS_GULLY) ? CLASS_RIDGE : CLASS_GULLY;
  if (Value > Limit) {
    return High;
  }
  if (Value < -Limit) {
    return Low;
  }
  return CLASS_NEUTRAL;
}

typedef struct {
  int Ground[SURFACE_TILE][SURFACE_TILE];
  BlockID GroundBlock[SURFACE_TILE][SURFACE_TILE];
  int LeafTop[SURFACE_TILE][SURFACE_TILE];
  int StructTop[SURFACE_TILE][SURFACE_TILE];
  int FloraY[SURFACE_TILE][SURFACE_TILE];
  // Lowest structure block of the column, and its ground cover zone.
  int FeatureLow[SURFACE_TILE][SURFACE_TILE];
  unsigned char Zone[SURFACE_TILE][SURFACE_TILE];
  int Water[SURFACE_TILE][SURFACE_TILE];
  unsigned char Biome[SURFACE_TILE][SURFACE_TILE];
  float Ridge[SURFACE_CELLS][SURFACE_CELLS];
  float Mountain[SURFACE_CELLS][SURFACE_CELLS];
  // The biome cell's climate temperature and the elevation it was taken at.
  float Temperature[SURFACE_CELLS][SURFACE_CELLS];
  float Elevation[SURFACE_CELLS][SURFACE_CELLS];
} SurfaceTile;

// Columns, snow and rock ground per curvature class and temperature bin.
typedef struct {
  long long Columns;
  long long Snow;
  long long Rock;
} ClimateClassTally;

typedef struct {
  long long Land;
  long long Covered;
  long long Struct;
  long long Flora;
  long long Steep;
  long long SteepCovered;
  long long Patch;
  // Ground no steeper than STEEP_SHORE under the snow block, and under any
  // frozen block (snow or ice).
  long long GentleSnow;
  long long GentleFrozen;
  // Ground flatter than FLAT_GROUND, and the part of it under bare stone.
  long long Flat;
  long long FlatStone;
  // Warm lowland ground (LOWLAND_MOUNTAIN, LOWLAND_TEMPERATURE), and the part
  // of it under the snow block.
  long long Lowland;
  long long LowlandSnow;
  // Ground steeper than SNOW_HOLDING_SLOPE, and the part of it under a canopy.
  long long Cliff;
  long long CliffCovered;
  // Land columns inside clearings.
  long long Clearing;
  // Tree anchors (structures with a canopy) by the candidate's biome: all, on
  // the snow block, on mountain ground (ANCHOR_MOUNTAIN), on both, on bare
  // stone, on a cliff, and above the biome's tree slope limit on the lattice.
  long long Anchors;
  long long AnchorSnow;
  long long AnchorMountain;
  long long AnchorMountainSnow;
  long long AnchorRock;
  long long AnchorCliff;
  long long AnchorSteep;
  float AnchorMaxSlope;
  double MountainSum;
  // Per ground cover zone: columns the flora pass may grow on, those that
  // grew flora and those that grew a two-block plant.
  long long ZoneEligible[FLORA_ZONE_COUNT];
  long long ZoneFlora[FLORA_ZONE_COUNT];
  long long ZoneTall[FLORA_ZONE_COUNT];
  // Flora on rock and on the snow block.
  long long FloraRock;
  long long FloraSnow;
} BiomeTally;

typedef struct {
  BiomeTally Biomes[BIOME_REGISTRY_SIZE];
  long long Slope[SURFACE_SLOPE_BINS][BLOCK_REGISTRY_SIZE];
  long long SlopeCovered[SURFACE_SLOPE_BINS];
  long long Curvature[SURFACE_CLASSES][SURFACE_BANDS][BLOCK_REGISTRY_SIZE];
  long long GentleCurvature[SURFACE_CLASSES][SURFACE_BANDS]
                           [BLOCK_REGISTRY_SIZE];
  long long RidgeSign[SURFACE_CLASSES][SURFACE_BANDS][BLOCK_REGISTRY_SIZE];
  ClimateClassTally ByTemperature[SURFACE_CLASSES][SURFACE_TEMPERATURE_BINS];
  ClimateClassTally MountainByTemperature[SURFACE_CLASSES]
                                         [SURFACE_TEMPERATURE_BINS];
  ClimateClassTally ByMountain[SURFACE_MOUNTAIN_BINS][SURFACE_TEMPERATURE_BINS];
  long long Shore[2][BLOCK_REGISTRY_SIZE];
  long long RiverShore[2][BLOCK_REGISTRY_SIZE];
  double TerrainSeconds;
  double FeatureSeconds;
  double FloraSeconds;
  long long Cubes;
  long long LandColumns;
} SurfaceTotals;

typedef struct {
  SurfaceTile Tile;
  SurfaceTotals Totals;
  DenseBlockBuffer Terrain;
  DenseBlockBuffer Features;
  bool Leaf[BLOCK_REGISTRY_SIZE];
  bool Frozen[BLOCK_REGISTRY_SIZE];
} SurfaceWork;

static int FloorDiv(int Numerator, int Denominator) {
  int Quotient = Numerator / Denominator;
  if ((Numerator % Denominator != 0) &&
      ((Numerator < 0) != (Denominator < 0))) {
    Quotient--;
  }
  return Quotient;
}

static void SetError(char *Error, int ErrorSize, const char *Reason) {
  if (Error != NULL && ErrorSize > 0) {
    (void)snprintf(Error, (size_t)ErrorSize, "%s", Reason);
  }
}

static int BandOf(int Y) {
  for (int Band = 0; Band < SURFACE_BANDS - 1; Band++) {
    if (Y < BAND_EDGES[Band + 1]) {
      return Band;
    }
  }
  return SURFACE_BANDS - 1;
}

// Records the ground, canopy, structure and flora tops of one generated cube.
static void ScanCube(SurfaceWork *Work, const Chunk *Scratch, int Ox, int Oz) {
  SurfaceTile *T = &Work->Tile;
  int BaseY = Scratch->ChunkY * CHUNK_SIZE;
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      int Px = Ox + Lx;
      int Pz = Oz + Lz;
      for (int Ly = CHUNK_SIZE - 1; Ly >= 0; Ly--) {
        int Y = BaseY + Ly;
        BlockID Terrain = Work->Terrain[Lx][Ly][Lz];
        BlockID Feature = Work->Features[Lx][Ly][Lz];
        BlockID Final = (*Scratch->Blocks)[Lx][Ly][Lz];
        if (Terrain != 0 && Y > T->Ground[Px][Pz] &&
            GetBlockDef(Terrain)->IsSolid) {
          T->Ground[Px][Pz] = Y;
          T->GroundBlock[Px][Pz] = Terrain;
          T->Biome[Px][Pz] = GetChunkBiomeAtLocal(Scratch, Lx, Ly, Lz);
        }
        if (Feature != Terrain && Y > T->StructTop[Px][Pz]) {
          T->StructTop[Px][Pz] = Y;
        }
        if (Feature != Terrain && Y < T->FeatureLow[Px][Pz]) {
          T->FeatureLow[Px][Pz] = Y;
        }
        if (Feature != Terrain && Work->Leaf[Feature] &&
            Y > T->LeafTop[Px][Pz]) {
          T->LeafTop[Px][Pz] = Y;
        }
        if (Final != Feature && Y > T->FloraY[Px][Pz]) {
          T->FloraY[Px][Pz] = Y;
        }
      }
    }
  }
}

static void GenerateChunkColumn(SurfaceWork *Work, Chunk *Scratch, int TileX,
                                int TileZ, int ChunkX, int ChunkZ) {
  uint64_t Seed = GetWorldSeed();
  ColumnCache *Cache = GetColumnCache(COLUMN_CACHE_MAIN_SLOT);
  const ColumnEntry *Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
  int Ox = (ChunkX * CHUNK_SIZE) - TileX;
  int Oz = (ChunkZ * CHUNK_SIZE) - TileZ;
  bool AnyLand = false;
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      int Water = ColumnEntryWaterLevel(Column, Lx, Lz);
      Work->Tile.Water[Ox + Lx][Oz + Lz] = Water;
      if (Lx % SHAPE_LATTICE_STEP == 0 && Lz % SHAPE_LATTICE_STEP == 0) {
        const BiomeClimate *Climate =
            &Column->Climate[Lx / BIOME_CELL_SIZE][Lz / BIOME_CELL_SIZE];
        int Cx = (Ox + Lx) / SHAPE_LATTICE_STEP;
        int Cz = (Oz + Lz) / SHAPE_LATTICE_STEP;
        Work->Tile.Temperature[Cx][Cz] = Climate->Axes[CLIMATE_TEMPERATURE];
        Work->Tile.Elevation[Cx][Cz] = Climate->Axes[CLIMATE_ELEVATION];
      }
      AnyLand =
          AnyLand || (Column->Surface[Lx][Lz] > Water - SURFACE_LAND_MARGIN);
    }
  }
  if (!AnyLand) {
    return;
  }
  int Low = FloorDiv(Column->MinSurface - SURFACE_CUBES_BELOW, CHUNK_SIZE);
  int High = FloorDiv(Column->MaxSurface + SURFACE_CUBES_ABOVE, CHUNK_SIZE);
  SurfaceTotals *Tot = &Work->Totals;
  for (int ChunkY = High; ChunkY >= Low; ChunkY--) {
    Scratch->ChunkX = ChunkX;
    Scratch->ChunkY = ChunkY;
    Scratch->ChunkZ = ChunkZ;
    double Start = PlatformGetTime();
    Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
    FillChunkBiomeMap(Scratch, Column);
    GenerateChunkTerrain(Scratch, Column);
    double TerrainEnd = PlatformGetTime();
    memcpy(Work->Terrain, *Scratch->Blocks, sizeof(Work->Terrain));
    PlaceChunkFeatures(Scratch, Cache, true);
    double FeatureEnd = PlatformGetTime();
    memcpy(Work->Features, *Scratch->Blocks, sizeof(Work->Features));
    Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
    PlaceChunkFlora(Scratch, Column);
    double FloraEnd = PlatformGetTime();
    Tot->TerrainSeconds += TerrainEnd - Start;
    Tot->FeatureSeconds += FeatureEnd - TerrainEnd;
    Tot->FloraSeconds += FloraEnd - FeatureEnd;
    Tot->Cubes++;
    ScanCube(Work, Scratch, Ox, Oz);
  }
  Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
  FloraFoliage Foliage = {.Ready = false};
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      if (Work->Tile.Ground[Ox + Lx][Oz + Lz] != INT_MIN) {
        Work->Tile.Zone[Ox + Lx][Oz + Lz] = (unsigned char)FeatureFloraZone(
            GetBiomeDef(Work->Tile.Biome[Ox + Lx][Oz + Lz]), Column, &Foliage,
            ChunkX, ChunkZ, Lx, Lz);
      }
    }
  }
}

// -1 when no water lies within SURFACE_SHORE_REACH blocks, 0 for the sea,
// 1 for a river or lake.
static int ShoreKind(const SurfaceTile *T, int X, int Z) {
  for (int Dx = -SURFACE_SHORE_REACH; Dx <= SURFACE_SHORE_REACH; Dx++) {
    for (int Dz = -SURFACE_SHORE_REACH; Dz <= SURFACE_SHORE_REACH; Dz++) {
      int Ground = T->Ground[X + Dx][Z + Dz];
      int Water = T->Water[X + Dx][Z + Dz];
      if (Ground != INT_MIN && Ground <= Water) {
        return (Water == SEA_LEVEL) ? 0 : 1;
      }
    }
  }
  return -1;
}

static bool NeighboursKnown(const SurfaceTile *T, int X, int Z) {
  const int OFFSETS[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  for (int Idx = 0; Idx < 4; Idx++) {
    int Dx = OFFSETS[Idx][0];
    int Dz = OFFSETS[Idx][1];
    if (T->Ground[X + (SURFACE_SLOPE_RUN * Dx)][Z + (SURFACE_SLOPE_RUN * Dz)] ==
            INT_MIN ||
        T->Ground[X + (SURFACE_CURVATURE_RUN * Dx)]
                 [Z + (SURFACE_CURVATURE_RUN * Dz)] == INT_MIN) {
      return false;
    }
  }
  return true;
}

// Snow by lapse-corrected temperature, per curvature class and per
// mountainness bin.
static void TallyClimate(SurfaceWork *Work, int X, int Z,
                         ShapeClass CurvatureClass) {
  const SurfaceTile *T = &Work->Tile;
  SurfaceTotals *Tot = &Work->Totals;
  int Ground = T->Ground[X][Z];
  BlockID Block = T->GroundBlock[X][Z];
  int Cx = X / SHAPE_LATTICE_STEP;
  int Cz = Z / SHAPE_LATTICE_STEP;
  float Temperature = T->Temperature[Cx][Cz] +
                      ClimateLapseDrop(T->Elevation[Cx][Cz]) -
                      ClimateLapseDrop((float)Ground);
  int TemperatureBin =
      (int)floorf((Temperature - TEMPERATURE_LOW) / TEMPERATURE_STEP);
  if (TemperatureBin < 0 || TemperatureBin >= SURFACE_TEMPERATURE_BINS) {
    return;
  }
  bool Snow = Block == (BlockID)SurfaceSnowBlockId();
  if (T->Mountain[Cx][Cz] < LOWLAND_MOUNTAIN &&
      Temperature >= LOWLAND_TEMPERATURE) {
    BiomeTally *Biome = &Tot->Biomes[T->Biome[X][Z]];
    Biome->Lowland++;
    Biome->LowlandSnow += Snow ? 1 : 0;
  }
  ClimateClassTally *Cell = &Tot->ByTemperature[CurvatureClass][TemperatureBin];
  Cell->Columns++;
  Cell->Snow += Snow ? 1 : 0;
  Cell->Rock += (Block == TerrainStoneBlockId()) ? 1 : 0;
  if (T->Mountain[Cx][Cz] >= MOUNTAIN_GROUND) {
    Cell = &Tot->MountainByTemperature[CurvatureClass][TemperatureBin];
    Cell->Columns++;
    Cell->Snow += Snow ? 1 : 0;
    Cell->Rock += (Block == TerrainStoneBlockId()) ? 1 : 0;
  }
  int MountainBin = (int)floorf(T->Mountain[Cx][Cz] * SURFACE_MOUNTAIN_BINS);
  MountainBin = (MountainBin < 0) ? 0 : MountainBin;
  MountainBin = (MountainBin < SURFACE_MOUNTAIN_BINS)
                    ? MountainBin
                    : SURFACE_MOUNTAIN_BINS - 1;
  Cell = &Tot->ByMountain[MountainBin][TemperatureBin];
  Cell->Columns++;
  Cell->Snow += Snow ? 1 : 0;
}

// Slope of the ground at a tile column, from the heights SURFACE_SLOPE_RUN
// blocks away.
static float GroundSlope(const SurfaceTile *T, int X, int Z) {
  const int RUN = SURFACE_SLOPE_RUN;
  float Gx =
      (float)(T->Ground[X + RUN][Z] - T->Ground[X - RUN][Z]) / (float)(2 * RUN);
  float Gz =
      (float)(T->Ground[X][Z + RUN] - T->Ground[X][Z - RUN]) / (float)(2 * RUN);
  return hypotf(Gx, Gz);
}

// The ground cover tallies of a land column, against the flora pass's rules:
// the biome's surface or patch block with room above it inside its cube.
static void TallyFlora(const SurfaceTile *T, BiomeTally *Biome,
                       const BiomeType *Def, int X, int Z) {
  int Ground = T->Ground[X][Z];
  BlockID Block = T->GroundBlock[X][Z];
  bool Flora = T->FloraY[X][Z] == Ground + 1 || T->FloraY[X][Z] == Ground + 2;
  bool Own = Block == (BlockID)Def->SurfaceBlockId ||
             SurfaceIsPatchBlock(Def, Block);
  // Rock is the stone filler or the biome's steep block where it is not one
  // of the biome's own ground blocks; snow is the rule's snow off the biomes
  // whose surface it is.
  if (Flora && (Block == TerrainStoneBlockId() ||
                (!Own && Def->SteepBlockId >= 0 &&
                 Block == Def->SteepBlockId))) {
    Biome->FloraRock++;
  }
  if (Flora && !Own && Block == (BlockID)SurfaceSnowBlockId()) {
    Biome->FloraSnow++;
  }
  if (!Own || (Ground & (CHUNK_SIZE - 1)) == CHUNK_SIZE - 1 ||
      T->FeatureLow[X][Z] == Ground + 1 ||
      strcmp(Def->Family, "underground") == 0) {
    return;
  }
  int Zone = T->Zone[X][Z];
  Biome->ZoneEligible[Zone]++;
  Biome->ZoneFlora[Zone] += Flora ? 1 : 0;
  Biome->ZoneTall[Zone] += (T->FloraY[X][Z] == Ground + 2) ? 1 : 0;
}

static void TallyColumn(SurfaceWork *Work, int X, int Z) {
  const SurfaceTile *T = &Work->Tile;
  SurfaceTotals *Tot = &Work->Totals;
  int Ground = T->Ground[X][Z];
  const int FAR = SURFACE_CURVATURE_RUN;
  float Slope = GroundSlope(T, X, Z);
  int Bin = 0;
  while (Bin < SURFACE_SLOPE_BINS - 1 && Slope >= SLOPE_EDGES[Bin + 1]) {
    Bin++;
  }
  float Mean = (float)(T->Ground[X + FAR][Z] + T->Ground[X - FAR][Z] +
                       T->Ground[X][Z + FAR] + T->Ground[X][Z - FAR]) /
               CURVATURE_SAMPLES;
  float Curvature = Mean - (float)Ground;
  ShapeClass CurvatureClass = ClassOf(Curvature, CURVATURE_CLASS, CLASS_GULLY);
  float Ridge = T->Ridge[X / SHAPE_LATTICE_STEP][Z / SHAPE_LATTICE_STEP];
  ShapeClass RidgeClass = ClassOf(Ridge, RIDGE_CLASS, CLASS_RIDGE);
  int Band = BandOf(Ground);
  BlockID Block = T->GroundBlock[X][Z];
  int BiomeId = T->Biome[X][Z];
  BiomeTally *Biome = &Tot->Biomes[BiomeId];
  bool Covered = T->LeafTop[X][Z] > Ground;
  Tot->LandColumns++;
  Biome->Land++;
  Biome->Covered += Covered ? 1 : 0;
  Biome->Struct += (T->StructTop[X][Z] > Ground) ? 1 : 0;
  Biome->Flora += (T->FloraY[X][Z] == Ground + 1 ||
                    T->FloraY[X][Z] == Ground + 2)
                       ? 1
                       : 0;
  TallyFlora(T, Biome, GetBiomeDef(BiomeId), X, Z);
  Biome->Patch += SurfaceIsPatchBlock(GetBiomeDef(BiomeId), Block) ? 1 : 0;
  Biome->MountainSum +=
      (double)T->Mountain[X / SHAPE_LATTICE_STEP][Z / SHAPE_LATTICE_STEP];
  if (Slope < FLAT_GROUND) {
    Biome->Flat++;
    Biome->FlatStone += (Block == TerrainStoneBlockId()) ? 1 : 0;
  }
  if (Slope > SNOW_HOLDING_SLOPE) {
    Biome->Cliff++;
    Biome->CliffCovered += Covered ? 1 : 0;
  }
  if (Slope > STEEP_SHORE) {
    Biome->Steep++;
    Biome->SteepCovered += Covered ? 1 : 0;
  } else {
    Biome->GentleSnow += (Block == (BlockID)SurfaceSnowBlockId()) ? 1 : 0;
    Biome->GentleFrozen += Work->Frozen[Block] ? 1 : 0;
  }
  int Shore = ShoreKind(T, X, Z);
  int Steep = (Slope > STEEP_SHORE) ? 1 : 0;
  if (Shore >= 0 && Ground <= T->Water[X][Z] + SURFACE_SHORE_HEIGHT) {
    if (Shore == 0) {
      Tot->Shore[Steep][Block]++;
    } else {
      Tot->RiverShore[Steep][Block]++;
    }
  }
  Tot->Slope[Bin][Block]++;
  Tot->SlopeCovered[Bin] += Covered ? 1 : 0;
  Tot->Curvature[CurvatureClass][Band][Block]++;
  if (Slope <= SNOW_HOLDING_SLOPE) {
    Tot->GentleCurvature[CurvatureClass][Band][Block]++;
  }
  TallyClimate(Work, X, Z, CurvatureClass);
  Tot->RidgeSign[RidgeClass][Band][Block]++;
}

static bool TalliedColumn(const SurfaceTile *T, int X, int Z) {
  const int BORDER = SURFACE_CURVATURE_RUN;
  if (X < BORDER || X >= SURFACE_TILE - BORDER || Z < BORDER ||
      Z >= SURFACE_TILE - BORDER) {
    return false;
  }
  int Ground = T->Ground[X][Z];
  return Ground != INT_MIN && Ground > T->Water[X][Z] &&
         NeighboursKnown(T, X, Z);
}

// The tree the structure pass anchors at a tile column, through its pure
// path.
static void TallyAnchor(SurfaceWork *Work, int X, int Z, int BiomeId,
                        float LatticeSlope) {
  const SurfaceTile *T = &Work->Tile;
  const BiomeType *Def = GetBiomeDef(BiomeId);
  BiomeTally *Biome = &Work->Totals.Biomes[BiomeId];
  BlockID Block = T->GroundBlock[X][Z];
  bool Snow = Block == (BlockID)SurfaceSnowBlockId();
  bool Mountain = T->Mountain[X / SHAPE_LATTICE_STEP][Z / SHAPE_LATTICE_STEP] >=
                  ANCHOR_MOUNTAIN;
  Biome->Anchors++;
  Biome->AnchorSnow += Snow ? 1 : 0;
  Biome->AnchorMountain += Mountain ? 1 : 0;
  Biome->AnchorMountainSnow += (Snow && Mountain) ? 1 : 0;
  Biome->AnchorRock += (Block == TerrainStoneBlockId() ||
                        (int)Block == Def->SteepBlockId)
                           ? 1
                           : 0;
  Biome->AnchorCliff += (GroundSlope(T, X, Z) > SNOW_HOLDING_SLOPE) ? 1 : 0;
  Biome->AnchorSteep += (LatticeSlope > Def->TreeMaxSlope) ? 1 : 0;
  Biome->AnchorMaxSlope = fmaxf(Biome->AnchorMaxSlope, LatticeSlope);
}

static void TallyAnchors(SurfaceWork *Work, int TileX, int TileZ,
                         uint64_t Seed) {
  const SurfaceTile *T = &Work->Tile;
  int CellMinX = FloorDiv(TileX, FEATURE_GRID_CELL_SIZE);
  int CellMaxX = FloorDiv(TileX + SURFACE_TILE - 1, FEATURE_GRID_CELL_SIZE);
  int CellMinZ = FloorDiv(TileZ, FEATURE_GRID_CELL_SIZE);
  int CellMaxZ = FloorDiv(TileZ + SURFACE_TILE - 1, FEATURE_GRID_CELL_SIZE);
  BiomeClimate NoClimate = {0};
  for (int CellX = CellMinX; CellX <= CellMaxX; CellX++) {
    for (int CellZ = CellMinZ; CellZ <= CellMaxZ; CellZ++) {
      int WorldX = 0;
      int WorldZ = 0;
      FeatureCellCandidate(CellX, CellZ, Seed, &WorldX, &WorldZ);
      int BiomeId = 0;
      const char *Name = NULL;
      if (!TalliedColumn(T, WorldX - TileX, WorldZ - TileZ) ||
          !ResolveStructureAt(WorldX, WorldZ, Seed, &BiomeId, &Name)) {
        continue;
      }
      const Prefab *Tree = GetPrefab(Name);
      if (Tree == NULL || !Tree->Canopy.HasCanopy) {
        continue;
      }
      SurfaceColumn Column =
          SurfaceColumnSample(WorldX, WorldZ, Seed, &NoClimate);
      TallyAnchor(Work, WorldX - TileX, WorldZ - TileZ, BiomeId, Column.Slope);
    }
  }
}

// Marks the open cells joined by their sides to (Cx, Cz) with Group and
// returns how many they are.
static int FloodOpen(int Group[CLEARING_CELLS][CLEARING_CELLS], int Cx, int Cz,
                     int Id) {
  static const int OFFSETS[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  int Stack[CLEARING_CELLS * CLEARING_CELLS];
  int Depth = 0;
  int Count = 0;
  Group[Cx][Cz] = Id;
  Stack[Depth++] = (Cx * CLEARING_CELLS) + Cz;
  while (Depth > 0) {
    int Cell = Stack[--Depth];
    Count++;
    for (int Idx = 0; Idx < 4; Idx++) {
      int Nx = (Cell / CLEARING_CELLS) + OFFSETS[Idx][0];
      int Nz = (Cell % CLEARING_CELLS) + OFFSETS[Idx][1];
      if (Nx < 0 || Nx >= CLEARING_CELLS || Nz < 0 || Nz >= CLEARING_CELLS ||
          Group[Nx][Nz] != 0) {
        continue;
      }
      Group[Nx][Nz] = Id;
      Stack[Depth++] = (Nx * CLEARING_CELLS) + Nz;
    }
  }
  return Count;
}

// Land columns in clearings, per biome. Group holds 0 for an open cell not
// yet visited, -1 for a closed one, else the id of its group.
static void TallyClearings(SurfaceWork *Work) {
  const SurfaceTile *T = &Work->Tile;
  int Group[CLEARING_CELLS][CLEARING_CELLS];
  int GroupCells[(CLEARING_CELLS * CLEARING_CELLS) + 1] = {0};
  for (int Cx = 0; Cx < CLEARING_CELLS; Cx++) {
    for (int Cz = 0; Cz < CLEARING_CELLS; Cz++) {
      int Land = 0;
      int Covered = 0;
      for (int Dx = 0; Dx < CLEARING_CELL; Dx++) {
        for (int Dz = 0; Dz < CLEARING_CELL; Dz++) {
          int X = ((Cx + 1) * CLEARING_CELL) + Dx;
          int Z = ((Cz + 1) * CLEARING_CELL) + Dz;
          if (!TalliedColumn(T, X, Z)) {
            continue;
          }
          Land++;
          Covered += (T->LeafTop[X][Z] > T->Ground[X][Z]) ? 1 : 0;
        }
      }
      bool Open = Land >= CLEARING_MIN_LAND &&
                  Covered * CLEARING_COVER_DIVISOR <= Land;
      Group[Cx][Cz] = Open ? 0 : -1;
    }
  }
  int Groups = 0;
  for (int Cx = 0; Cx < CLEARING_CELLS; Cx++) {
    for (int Cz = 0; Cz < CLEARING_CELLS; Cz++) {
      if (Group[Cx][Cz] == 0) {
        Groups++;
        GroupCells[Groups] = FloodOpen(Group, Cx, Cz, Groups);
      }
    }
  }
  for (int Cx = 0; Cx < CLEARING_CELLS; Cx++) {
    for (int Cz = 0; Cz < CLEARING_CELLS; Cz++) {
      if (Group[Cx][Cz] <= 0 ||
          GroupCells[Group[Cx][Cz]] < CLEARING_MIN_CELLS) {
        continue;
      }
      for (int Dx = 0; Dx < CLEARING_CELL; Dx++) {
        for (int Dz = 0; Dz < CLEARING_CELL; Dz++) {
          int X = ((Cx + 1) * CLEARING_CELL) + Dx;
          int Z = ((Cz + 1) * CLEARING_CELL) + Dz;
          if (TalliedColumn(T, X, Z)) {
            Work->Totals.Biomes[T->Biome[X][Z]].Clearing++;
          }
        }
      }
    }
  }
}

static void TallyTile(SurfaceWork *Work, int TileX, int TileZ, uint64_t Seed) {
  const SurfaceTile *T = &Work->Tile;
  for (int X = 0; X < SURFACE_TILE; X++) {
    for (int Z = 0; Z < SURFACE_TILE; Z++) {
      if (TalliedColumn(T, X, Z)) {
        TallyColumn(Work, X, Z);
      }
    }
  }
  TallyAnchors(Work, TileX, TileZ, Seed);
  TallyClearings(Work);
}

static void ResetTile(SurfaceTile *T, int TileX, int TileZ, uint64_t Seed) {
  for (int X = 0; X < SURFACE_TILE; X++) {
    for (int Z = 0; Z < SURFACE_TILE; Z++) {
      T->Ground[X][Z] = INT_MIN;
      T->LeafTop[X][Z] = INT_MIN;
      T->StructTop[X][Z] = INT_MIN;
      T->FloraY[X][Z] = INT_MIN;
      T->FeatureLow[X][Z] = INT_MAX;
    }
  }
  for (int X = 0; X < SURFACE_CELLS; X++) {
    for (int Z = 0; Z < SURFACE_CELLS; Z++) {
      ColumnShape Shape =
          EvaluateColumnShape(TileX + (X * SHAPE_LATTICE_STEP),
                              TileZ + (Z * SHAPE_LATTICE_STEP), Seed);
      T->Ridge[X][Z] = Shape.Ridge;
      T->Mountain[X][Z] = Shape.Mountain;
    }
  }
}

static bool RunTiles(SurfaceWork *Work, int CenterX, int CenterZ, int Tiles) {
  Chunk *Scratch = (Chunk *)calloc(1, sizeof(Chunk));
  DenseBlockBuffer *Blocks =
      (DenseBlockBuffer *)calloc(1, sizeof(DenseBlockBuffer));
  if (Scratch == NULL || Blocks == NULL) {
    free(Scratch);
    free(Blocks);
    return false;
  }
  ChunkAttachBuffer(Scratch, Blocks);
  uint64_t Seed = GetWorldSeed();
  int Spacing = SURFACE_SPAN / Tiles;
  for (int Ti = 0; Ti < Tiles; Ti++) {
    for (int Tk = 0; Tk < Tiles; Tk++) {
      int Inset = (Spacing - SURFACE_TILE) / 2;
      int TileX = CenterX - (SURFACE_SPAN / 2) + (Ti * Spacing) + Inset;
      int TileZ = CenterZ - (SURFACE_SPAN / 2) + (Tk * Spacing) + Inset;
      TileX = FloorDiv(TileX, CHUNK_SIZE) * CHUNK_SIZE;
      TileZ = FloorDiv(TileZ, CHUNK_SIZE) * CHUNK_SIZE;
      ResetTile(&Work->Tile, TileX, TileZ, Seed);
      for (int Cx = 0; Cx < SURFACE_TILE / CHUNK_SIZE; Cx++) {
        for (int Cz = 0; Cz < SURFACE_TILE / CHUNK_SIZE; Cz++) {
          GenerateChunkColumn(Work, Scratch, TileX, TileZ,
                              (TileX / CHUNK_SIZE) + Cx,
                              (TileZ / CHUNK_SIZE) + Cz);
        }
      }
      TallyTile(Work, TileX, TileZ, Seed);
    }
  }
  free(Scratch);
  free(Blocks);
  return true;
}

static cJSON *BlockCounts(const long long *Counts) {
  cJSON *Object = cJSON_CreateObject();
  for (int Id = 0; Object != NULL && Id < BLOCK_REGISTRY_SIZE; Id++) {
    if (Counts[Id] > 0) {
      cJSON_AddNumberToObject(Object, GetBlockDef(Id)->Name,
                              (double)Counts[Id]);
    }
  }
  return Object;
}

static double MeanMicros(double Seconds, long long Count) {
  const double MICROS_PER_SECOND = 1000000.0;
  return (Count > 0) ? (Seconds * MICROS_PER_SECOND) / (double)Count : 0.0;
}

static cJSON *BiomeArray(const SurfaceTotals *Tot) {
  cJSON *Array = cJSON_CreateArray();
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    const BiomeTally *B = &Tot->Biomes[Id];
    if (B->Land == 0) {
      continue;
    }
    cJSON *Entry = cJSON_CreateObject();
    cJSON_AddStringToObject(Entry, "name", GetBiomeDef(Id)->Name);
    cJSON_AddNumberToObject(Entry, "land", (double)B->Land);
    cJSON_AddNumberToObject(Entry, "covered", (double)B->Covered);
    cJSON_AddNumberToObject(Entry, "struct", (double)B->Struct);
    cJSON_AddNumberToObject(Entry, "flora", (double)B->Flora);
    cJSON_AddNumberToObject(Entry, "steep", (double)B->Steep);
    cJSON_AddNumberToObject(Entry, "steepCovered", (double)B->SteepCovered);
    cJSON_AddNumberToObject(Entry, "patch", (double)B->Patch);
    cJSON_AddNumberToObject(Entry, "gentleSnow", (double)B->GentleSnow);
    cJSON_AddNumberToObject(Entry, "gentleFrozen", (double)B->GentleFrozen);
    cJSON_AddNumberToObject(Entry, "flat", (double)B->Flat);
    cJSON_AddNumberToObject(Entry, "flatStone", (double)B->FlatStone);
    cJSON_AddNumberToObject(Entry, "lowland", (double)B->Lowland);
    cJSON_AddNumberToObject(Entry, "lowlandSnow", (double)B->LowlandSnow);
    cJSON_AddNumberToObject(Entry, "snowMountain",
                            (double)GetBiomeDef(Id)->SnowMountain);
    cJSON_AddNumberToObject(Entry, "cliff", (double)B->Cliff);
    cJSON_AddNumberToObject(Entry, "cliffCovered", (double)B->CliffCovered);
    cJSON_AddNumberToObject(Entry, "clearing", (double)B->Clearing);
    cJSON_AddNumberToObject(Entry, "anchors", (double)B->Anchors);
    cJSON_AddNumberToObject(Entry, "anchorSnow", (double)B->AnchorSnow);
    cJSON_AddNumberToObject(Entry, "anchorMountain", (double)B->AnchorMountain);
    cJSON_AddNumberToObject(Entry, "anchorMountainSnow",
                            (double)B->AnchorMountainSnow);
    cJSON_AddNumberToObject(Entry, "anchorRock", (double)B->AnchorRock);
    cJSON_AddNumberToObject(Entry, "anchorCliff", (double)B->AnchorCliff);
    cJSON_AddNumberToObject(Entry, "anchorSteep", (double)B->AnchorSteep);
    cJSON_AddNumberToObject(Entry, "anchorMaxSlope", (double)B->AnchorMaxSlope);
    cJSON_AddNumberToObject(Entry, "mountain",
                            B->MountainSum / (double)B->Land);
    cJSON_AddNumberToObject(Entry, "floraRock", (double)B->FloraRock);
    cJSON_AddNumberToObject(Entry, "floraSnow", (double)B->FloraSnow);
    cJSON *Zones = cJSON_AddArrayToObject(Entry, "zones");
    for (int Zone = 0; Zones != NULL && Zone < FLORA_ZONE_COUNT; Zone++) {
      cJSON *Item = cJSON_CreateObject();
      cJSON_AddNumberToObject(Item, "eligible", (double)B->ZoneEligible[Zone]);
      cJSON_AddNumberToObject(Item, "flora", (double)B->ZoneFlora[Zone]);
      cJSON_AddNumberToObject(Item, "tall", (double)B->ZoneTall[Zone]);
      cJSON_AddNumberToObject(Item, "target",
                              (double)GetBiomeDef(Id)->FloraZoneDensity[Zone]);
      cJSON_AddItemToArray(Zones, Item);
    }
    cJSON_AddItemToArray(Array, Entry);
  }
  return Array;
}

static cJSON *ClassArray(const long long Counts[SURFACE_CLASSES][SURFACE_BANDS]
                                               [BLOCK_REGISTRY_SIZE]) {
  static const char *const CLASS_NAMES[SURFACE_CLASSES] = {"ridge", "neutral",
                                                           "gully"};
  cJSON *Array = cJSON_CreateArray();
  for (int Class = 0; Class < SURFACE_CLASSES; Class++) {
    for (int Band = 0; Band < SURFACE_BANDS; Band++) {
      cJSON *Entry = cJSON_CreateObject();
      cJSON_AddStringToObject(Entry, "class", CLASS_NAMES[Class]);
      cJSON_AddNumberToObject(Entry, "bandLo",
                              (Band == 0) ? BAND_OPEN_LOW
                                          : (double)BAND_EDGES[Band]);
      cJSON_AddItemToObject(Entry, "blocks", BlockCounts(Counts[Class][Band]));
      cJSON_AddItemToArray(Array, Entry);
    }
  }
  return Array;
}

static cJSON *TemperatureArray(
    const ClimateClassTally Cells[SURFACE_CLASSES][SURFACE_TEMPERATURE_BINS]) {
  static const char *const CLASS_NAMES[SURFACE_CLASSES] = {"ridge", "neutral",
                                                           "gully"};
  cJSON *Array = cJSON_CreateArray();
  for (int Class = 0; Class < SURFACE_CLASSES; Class++) {
    for (int Bin = 0; Bin < SURFACE_TEMPERATURE_BINS; Bin++) {
      const ClimateClassTally *Cell = &Cells[Class][Bin];
      cJSON *Entry = cJSON_CreateObject();
      cJSON_AddStringToObject(Entry, "class", CLASS_NAMES[Class]);
      cJSON_AddNumberToObject(
          Entry, "temperatureLo",
          (double)(TEMPERATURE_LOW + ((float)Bin * TEMPERATURE_STEP)));
      cJSON_AddNumberToObject(Entry, "columns", (double)Cell->Columns);
      cJSON_AddNumberToObject(Entry, "snow", (double)Cell->Snow);
      cJSON_AddNumberToObject(Entry, "stone", (double)Cell->Rock);
      cJSON_AddItemToArray(Array, Entry);
    }
  }
  return Array;
}

// Columns and snow per mountainness and temperature bin; empty bins are left
// out.
static cJSON *MountainArray(const SurfaceTotals *Tot) {
  cJSON *Array = cJSON_CreateArray();
  for (int Mountain = 0; Mountain < SURFACE_MOUNTAIN_BINS; Mountain++) {
    for (int Bin = 0; Bin < SURFACE_TEMPERATURE_BINS; Bin++) {
      const ClimateClassTally *Cell = &Tot->ByMountain[Mountain][Bin];
      if (Cell->Columns == 0) {
        continue;
      }
      cJSON *Entry = cJSON_CreateObject();
      cJSON_AddNumberToObject(
          Entry, "mountainLo",
          (double)Mountain / (double)SURFACE_MOUNTAIN_BINS);
      cJSON_AddNumberToObject(
          Entry, "temperatureLo",
          (double)(TEMPERATURE_LOW + ((float)Bin * TEMPERATURE_STEP)));
      cJSON_AddNumberToObject(Entry, "columns", (double)Cell->Columns);
      cJSON_AddNumberToObject(Entry, "snow", (double)Cell->Snow);
      cJSON_AddItemToArray(Array, Entry);
    }
  }
  return Array;
}

static cJSON *BuildReport(const SurfaceTotals *Tot, int Tiles,
                          double WallSeconds) {
  cJSON *Root = cJSON_CreateObject();
  cJSON_AddNumberToObject(Root, "generatorVersion", WORLDGEN_VERSION);
  cJSON_AddNumberToObject(Root, "tiles", Tiles);
  cJSON_AddNumberToObject(Root, "wallSeconds", WallSeconds);
  cJSON_AddNumberToObject(Root, "landColumns", (double)Tot->LandColumns);
  cJSON_AddNumberToObject(Root, "cubes", (double)Tot->Cubes);
  cJSON_AddNumberToObject(Root, "terrainUsPerCube",
                          MeanMicros(Tot->TerrainSeconds, Tot->Cubes));
  cJSON_AddNumberToObject(Root, "featureUsPerCube",
                          MeanMicros(Tot->FeatureSeconds, Tot->Cubes));
  cJSON_AddNumberToObject(Root, "floraUsPerCube",
                          MeanMicros(Tot->FloraSeconds, Tot->Cubes));
  cJSON_AddItemToObject(Root, "biomes", BiomeArray(Tot));
  cJSON *Slopes = cJSON_CreateArray();
  for (int Bin = 0; Bin < SURFACE_SLOPE_BINS; Bin++) {
    cJSON *Entry = cJSON_CreateObject();
    cJSON_AddNumberToObject(Entry, "lo", SLOPE_EDGES[Bin]);
    cJSON_AddItemToObject(Entry, "blocks", BlockCounts(Tot->Slope[Bin]));
    cJSON_AddNumberToObject(Entry, "covered", (double)Tot->SlopeCovered[Bin]);
    cJSON_AddItemToArray(Slopes, Entry);
  }
  cJSON_AddItemToObject(Root, "slope", Slopes);
  cJSON_AddItemToObject(Root, "curvature", ClassArray(Tot->Curvature));
  cJSON_AddItemToObject(Root, "gentleCurvature",
                        ClassArray(Tot->GentleCurvature));
  cJSON_AddItemToObject(Root, "ridgeSign", ClassArray(Tot->RidgeSign));
  cJSON_AddItemToObject(Root, "curvatureByTemperature",
                        TemperatureArray(Tot->ByTemperature));
  cJSON_AddItemToObject(Root, "mountainCurvatureByTemperature",
                        TemperatureArray(Tot->MountainByTemperature));
  cJSON_AddItemToObject(Root, "snowByMountain", MountainArray(Tot));
  cJSON_AddItemToObject(Root, "shoreFlat", BlockCounts(Tot->Shore[0]));
  cJSON_AddItemToObject(Root, "shoreSteep", BlockCounts(Tot->Shore[1]));
  cJSON_AddItemToObject(Root, "riverShoreFlat",
                        BlockCounts(Tot->RiverShore[0]));
  cJSON_AddItemToObject(Root, "riverShoreSteep",
                        BlockCounts(Tot->RiverShore[1]));
  return Root;
}

static bool WriteReport(const char *OutDir, const char *Name, cJSON *Root) {
  char *Text = cJSON_Print(Root);
  if (Text == NULL) {
    return false;
  }
  char Path[FILEIO_MAX_PATH];
  (void)snprintf(Path, sizeof(Path), "%s/%s_surface.json", OutDir, Name);
  FILE *File = fopen(Path, "wb");
  bool Ok = File != NULL && fputs(Text, File) >= 0;
  if (File != NULL) {
    Ok = (fclose(File) == 0) && Ok;
  }
  cJSON_free(Text);
  return Ok;
}

bool WorldgenSurfaceWrite(const char *OutDir, const char *Name, int CenterX,
                          int CenterZ, int Tiles, char *Error, int ErrorSize) {
  if (Tiles < WORLDGEN_SURFACE_MIN_TILES ||
      Tiles > WORLDGEN_SURFACE_MAX_TILES) {
    SetError(Error, ErrorSize, "tile count out of range");
    return false;
  }
  SurfaceWork *Work = (SurfaceWork *)calloc(1, sizeof(SurfaceWork));
  if (Work == NULL) {
    SetError(Error, ErrorSize, "out of memory");
    return false;
  }
  for (int Idx = 0; Idx < GetLoadedPrefabsCount(); Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Idx);
    if (PrefabVal != NULL && PrefabVal->Canopy.HasCanopy &&
        PrefabVal->Canopy.CanopyBlock < BLOCK_REGISTRY_SIZE) {
      Work->Leaf[PrefabVal->Canopy.CanopyBlock] = true;
    }
  }
  static const char *const FROZEN_BLOCKS[] = {"packed_ice", "ice", "blue_ice",
                                              "powder_snow"};
  if (SurfaceSnowBlockId() >= 0) {
    Work->Frozen[SurfaceSnowBlockId()] = true;
  }
  for (size_t Idx = 0; Idx < sizeof(FROZEN_BLOCKS) / sizeof(FROZEN_BLOCKS[0]);
       Idx++) {
    int Id = GetBlockIdByName(FROZEN_BLOCKS[Idx]);
    if (Id >= 0) {
      Work->Frozen[Id] = true;
    }
  }
  double Start = PlatformGetTime();
  bool Ok = RunTiles(Work, CenterX, CenterZ, Tiles);
  cJSON *Root =
      Ok ? BuildReport(&Work->Totals, Tiles, PlatformGetTime() - Start) : NULL;
  free(Work);
  if (Root == NULL) {
    SetError(Error, ErrorSize, "generation scratch allocation failed");
    return false;
  }
  Ok = WriteReport(OutDir, Name, Root);
  cJSON_Delete(Root);
  if (!Ok) {
    SetError(Error, ErrorSize, "could not write the report");
  }
  return Ok;
}
