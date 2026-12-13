#include "world/biome.h"
#include "world/block_system.h"
#include "world/climate.h"
#include "world/prefab.h"
#include "world/terrain_shape.h"
#include "third_party/cJSON.h"
#include "core/noise.h"
#include "core/fileio.h"
#include "core/log.h"
#include "core/utils.h"
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  MAX_FILES_LIMIT = 1024,
  RANGE_FIELD_COUNT = 2,
  COLOR_FIELD_COUNT = 3,
  COLOR_CHANNEL_MAX = 255,
  DEFAULT_WATER_TINT_R = 63,
  DEFAULT_WATER_TINT_G = 118,
  DEFAULT_WATER_TINT_B = 228
};

#define UNIT_MIN 0.0F
#define UNIT_MAX 1.0F
#define DEFAULT_TREE_MAX_SLOPE 1.2F

// Sentinel band for a range the definition leaves out: wide enough to contain
// any climate value, so an omitted axis simply does not constrain the biome.
#define RANGE_UNBOUNDED_MIN (-1.0e9F)
#define RANGE_UNBOUNDED_MAX (1.0e9F)

#define DEFAULT_SUBSURFACE_DEPTH 3
#define MIN_SUBSURFACE_DEPTH 1
#define MAX_SUBSURFACE_DEPTH 8

// JSON keys of the climate axes, in ClimateAxis order.
static const char *const CLIMATE_AXIS_KEYS[CLIMATE_AXIS_COUNT] = {
    "temperature", "humidity", "variant",  "elevation",
    "coast",       "mountain", "water",    "continent"};

static BiomeType *GetBiomeRegistry(void) {
  static BiomeType SBiomeRegistry[BIOME_REGISTRY_SIZE];
  return SBiomeRegistry;
}

// Parent names a sub-biome declared, kept until every definition is loaded and
// the names can resolve to ids (ResolveBiomeParents).
typedef struct {
  char Names[MAX_BIOME_PARENTS][MAX_BIOME_NAME_SIZE];
  int Count;
} PendingParents;

static PendingParents *GetPendingParents(void) {
  static PendingParents SPending[BIOME_REGISTRY_SIZE];
  return SPending;
}

static int *GetLoadedBiomesCountPtr(void) {
  static int SLoadedBiomesCount = 0;
  return &SLoadedBiomesCount;
}

static BiomeParams *GetParamsPtr(void) {
  static BiomeParams SParams;
  static bool SInitialized = false;
  if (!SInitialized) {
    // Elevation and coast are in blocks: a 100-block gap weighs like a full
    // unit of temperature. Water is a class, never traded for climate.
    const float BLOCK_AXIS_WEIGHT = 1.0e-4F;
    const float WATER_WEIGHT = 100.0F;
    const float STEEP_SLOPE = 1.4F;
    for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
      SParams.AxisWeights[Axis] = UNIT_MAX;
    }
    SParams.AxisWeights[CLIMATE_ELEVATION] = BLOCK_AXIS_WEIGHT;
    SParams.AxisWeights[CLIMATE_CONTINENT] = BLOCK_AXIS_WEIGHT;
    SParams.AxisWeights[CLIMATE_COAST] = BLOCK_AXIS_WEIGHT;
    SParams.AxisWeights[CLIMATE_WATER] = WATER_WEIGHT;
    SParams.SteepSlope = STEEP_SLOPE;
    SInitialized = true;
  }
  return &SParams;
}

const BiomeParams *GetBiomeParams(void) { return GetParamsPtr(); }

int GetLoadedBiomesCount(void) { return *GetLoadedBiomesCountPtr(); }

// Unloaded slots are included on purpose: GetBiomeDef can fall back to one, and
// its default subsurface depth is then the one generation uses.
int GetMaxBiomeSubsurfaceDepth(void) {
  const BiomeType *Registry = GetBiomeRegistry();
  int MaxDepth = 0;
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    if (Registry[Idx].SubsurfaceDepth > MaxDepth) {
      MaxDepth = Registry[Idx].SubsurfaceDepth;
    }
  }
  return MaxDepth;
}

// The surface depth band (see BiomeInSurfaceBand), recomputed after loading.
typedef struct {
  int Low;
  int High;
} DepthBand;

static DepthBand *GetSurfaceBand(void) {
  static DepthBand SBand = {INT_MIN, INT_MAX};
  return &SBand;
}

void InitBiomeRegistry(void) {
  BiomeType *Registry = GetBiomeRegistry();
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    Registry[Idx].Id = -1;
    Registry[Idx].Name[0] = '\0';
    Registry[Idx].Family[0] = '\0';
    for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
      Registry[Idx].Ranges[Axis] =
          (BiomeRange){RANGE_UNBOUNDED_MIN, RANGE_UNBOUNDED_MAX};
    }
    Registry[Idx].Depth = (BiomeRange){RANGE_UNBOUNDED_MIN, RANGE_UNBOUNDED_MAX};
    // White so an unloaded slot tints nothing rather than turning faces black.
    Registry[Idx].GrassTint = COLOR_WHITE;
    Registry[Idx].FoliageTint = COLOR_WHITE;
    Registry[Idx].WaterTint =
        (Color8){DEFAULT_WATER_TINT_R, DEFAULT_WATER_TINT_G,
                 DEFAULT_WATER_TINT_B, (unsigned char)COLOR_CHANNEL_MAX};
    Registry[Idx].PreviewColor = (Color8){0, 0, 0, 0};
    Registry[Idx].SurfaceBlockId = 0;
    Registry[Idx].SubsurfaceBlockId = 0;
    Registry[Idx].UnderwaterBlockId = 0;
    Registry[Idx].SubsurfaceDepth = DEFAULT_SUBSURFACE_DEPTH;
    Registry[Idx].SteepBlockId = -1;
    Registry[Idx].SnowMountain = 0.0F;
    Registry[Idx].FrozenWater = false;
    Registry[Idx].FloraCount = 0;
    Registry[Idx].FloraTotalWeight = 0;
    Registry[Idx].FloraDensity = 0.0F;
    for (int Zone = 0; Zone < FLORA_ZONE_COUNT; Zone++) {
      Registry[Idx].FloraZoneDensity[Zone] = 0.0F;
      Registry[Idx].FloraZoneWeight[Zone] = 0;
    }
    Registry[Idx].StructureCount = 0;
    Registry[Idx].StructureTotalWeight = 0;
    Registry[Idx].StructureDensity = 0.0F;
    Registry[Idx].TreeWeight = 0;
    Registry[Idx].HasForest = false;
    Registry[Idx].ForestShare = 0.0F;
    Registry[Idx].ForestDensity = 0.0F;
    Registry[Idx].ClearingDensity = 0.0F;
    Registry[Idx].TreeMaxSlope = DEFAULT_TREE_MAX_SLOPE;
    Registry[Idx].ParentCount = 0;
    GetPendingParents()[Idx].Count = 0;
  }
  *GetLoadedBiomesCountPtr() = 0;
  *GetSurfaceBand() = (DepthBand){INT_MIN, INT_MAX};

  // Defaults first, so climate sampling is defined even when no params file
  // loads; LoadBiomeParams redefines the same fields in place.
  ClimateInit();
}

const BiomeType *GetBiomeDef(int BiomeId) {
  BiomeType *Registry = GetBiomeRegistry();
  if (BiomeId < 0 || BiomeId >= BIOME_REGISTRY_SIZE) {
    return &Registry[BIOME_FALLBACK_ID];
  }
  if (Registry[BiomeId].Id == -1) {
    return &Registry[BIOME_FALLBACK_ID];
  }
  return &Registry[BiomeId];
}

// ---------------------------------------------------------------------------
// Climate sampling
// ---------------------------------------------------------------------------

int BiomeCellCenter(int Coord) {
  int Cell = Coord / BIOME_CELL_SIZE;
  if ((Coord % BIOME_CELL_SIZE != 0) && (Coord < 0)) {
    Cell--;
  }
  return (Cell * BIOME_CELL_SIZE) + (BIOME_CELL_SIZE / 2);
}

BiomeClimate BiomeClimateFromTerrain(int X, int Z, float Elevation, float Coast,
                                     float Mountain, int Water, bool Dither,
                                     uint64_t Seed) {
  ClimateSample Sample = ClimateAt(X, Z, Elevation, Coast, Dither, Seed);
  BiomeClimate Climate;
  Climate.Axes[CLIMATE_TEMPERATURE] = Sample.Temperature;
  Climate.Axes[CLIMATE_HUMIDITY] = Sample.Humidity;
  Climate.Axes[CLIMATE_VARIANT] = Sample.Variant;
  Climate.Axes[CLIMATE_ELEVATION] = Elevation;
  Climate.Axes[CLIMATE_COAST] = Coast;
  Climate.Axes[CLIMATE_MOUNTAIN] = Mountain;
  Climate.Axes[CLIMATE_WATER] = (float)Water;
  Climate.Axes[CLIMATE_CONTINENT] = SampleContinentCoast(X, Z, Seed);
  Climate.Depth = 0.0F;
  return Climate;
}

static int FloorToLatticeStep(int Value) {
  int Quotient = Value / SHAPE_LATTICE_STEP;
  if ((Value % SHAPE_LATTICE_STEP != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient * SHAPE_LATTICE_STEP;
}

// The cell's water kind from its four lattice corners: a lake or river when at
// least half of them hold one, a lake before a river.
static int CellWaterKind(const ColumnShape Corners[4]) {
  const int MAJORITY = 2;
  int Lakes = 0;
  int Wet = 0;
  for (int Idx = 0; Idx < 4; Idx++) {
    Lakes += (Corners[Idx].WaterKind == COLUMN_WATER_LAKE) ? 1 : 0;
    Wet += (Corners[Idx].WaterKind != COLUMN_WATER_NONE) ? 1 : 0;
  }
  if (Lakes >= MAJORITY) {
    return COLUMN_WATER_LAKE;
  }
  return (Wet >= MAJORITY) ? COLUMN_WATER_RIVER : COLUMN_WATER_NONE;
}

BiomeClimate SampleColumnClimate(int X, int Z, uint64_t Seed) {
  int X0 = FloorToLatticeStep(X);
  int Z0 = FloorToLatticeStep(Z);
  float Fx = (float)(X - X0) / (float)SHAPE_LATTICE_STEP;
  float Fz = (float)(Z - Z0) / (float)SHAPE_LATTICE_STEP;
  ColumnShape Corners[4] = {
      EvaluateColumnShape(X0, Z0, Seed),
      EvaluateColumnShape(X0 + SHAPE_LATTICE_STEP, Z0, Seed),
      EvaluateColumnShape(X0, Z0 + SHAPE_LATTICE_STEP, Seed),
      EvaluateColumnShape(X0 + SHAPE_LATTICE_STEP, Z0 + SHAPE_LATTICE_STEP,
                          Seed)};
  float Elevation =
      ShapeBilinear(Corners[0].ClimateBase, Corners[1].ClimateBase,
                    Corners[2].ClimateBase, Corners[3].ClimateBase, Fx, Fz);
  float Coast = ShapeBilinear(Corners[0].Coast, Corners[1].Coast,
                              Corners[2].Coast, Corners[3].Coast, Fx, Fz);
  float Mountain =
      ShapeBilinear(Corners[0].Mountain, Corners[1].Mountain,
                    Corners[2].Mountain, Corners[3].Mountain, Fx, Fz);
  return BiomeClimateFromTerrain(X, Z, Elevation, Coast, Mountain,
                                 CellWaterKind(Corners), true, Seed);
}

static bool RangeContains(BiomeRange Range, float Value) {
  return Value >= Range.Min && Value <= Range.Max;
}

// Distance outside the range, 0 inside it.
static float RangeGap(BiomeRange Range, float Value) {
  if (Value < Range.Min) {
    return Range.Min - Value;
  }
  if (Value > Range.Max) {
    return Value - Range.Max;
  }
  return 0.0F;
}

// Weighted squared distance from Climate to Biome's ranges.
static float ClimateDistance(const BiomeType *Biome, const BiomeClimate *Climate) {
  const float *Weights = GetParamsPtr()->AxisWeights;
  float Distance = 0.0F;
  for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
    float Gap = RangeGap(Biome->Ranges[Axis], Climate->Axes[Axis]);
    Distance += Weights[Axis] * Gap * Gap;
  }
  return Distance;
}

// Every declared range of Biome contains the matching axis of Climate.
static bool ClimateInsideRanges(const BiomeType *Biome,
                                const BiomeClimate *Climate) {
  for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
    if (!RangeContains(Biome->Ranges[Axis], Climate->Axes[Axis])) {
      return false;
    }
  }
  return RangeContains(Biome->Depth, Climate->Depth);
}

static bool IsParentOf(const BiomeType *Child, int ParentId) {
  for (int Idx = 0; Idx < Child->ParentCount; Idx++) {
    if (Child->ParentIds[Idx] == ParentId) {
      return true;
    }
  }
  return false;
}

// The first sub-biome of ParentId, in id order, that claims Climate, or
// ParentId when none does.
static int ApplySubBiomes(int ParentId, const BiomeClimate *Climate) {
  const BiomeType *Registry = GetBiomeRegistry();
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    const BiomeType *Biome = &Registry[Idx];
    if (Biome->Id != -1 && Biome->ParentCount > 0 &&
        IsParentOf(Biome, ParentId) && ClimateInsideRanges(Biome, Climate)) {
      return Biome->Id;
    }
  }
  return ParentId;
}

int ResolveBiome(const BiomeClimate *Climate) {
  const BiomeType *Registry = GetBiomeRegistry();
  int BestId = BIOME_FALLBACK_ID;
  float BestDistance = 0.0F;
  bool Found = false;

  // Ascending ids with a strict comparison: equal distances keep the lower id.
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    const BiomeType *Biome = &Registry[Idx];
    if (Biome->Id == -1 || Biome->ParentCount > 0 ||
        !RangeContains(Biome->Depth, Climate->Depth)) {
      continue;
    }
    float Distance = ClimateDistance(Biome, Climate);
    if (!Found || Distance < BestDistance) {
      BestId = Biome->Id;
      BestDistance = Distance;
      Found = true;
    }
  }
  return Found ? ApplySubBiomes(BestId, Climate) : BestId;
}

float BiomeSelectionMargin(int BiomeId, const BiomeClimate *Climate) {
  const float NOT_ELIGIBLE = -1.0e9F;
  const BiomeType *Registry = GetBiomeRegistry();
  if (BiomeId < 0 || BiomeId >= BIOME_REGISTRY_SIZE ||
      Registry[BiomeId].Id == -1 ||
      !RangeContains(Registry[BiomeId].Depth, Climate->Depth)) {
    return NOT_ELIGIBLE;
  }
  if (Registry[BiomeId].ParentCount > 0) {
    return 0.0F;
  }
  float Own = ClimateDistance(&Registry[BiomeId], Climate);
  float Other = -1.0F;
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    const BiomeType *Biome = &Registry[Idx];
    if (Idx == BiomeId || Biome->Id == -1 || Biome->ParentCount > 0 ||
        !RangeContains(Biome->Depth, Climate->Depth)) {
      continue;
    }
    float Distance = ClimateDistance(Biome, Climate);
    if (Distance <= Own) {
      return 0.0F;
    }
    Other = (Other < 0.0F || Distance < Other) ? Distance : Other;
  }
  if (Other < 0.0F) {
    return -NOT_ELIGIBLE;
  }
  return sqrtf(Other) - sqrtf(Own);
}

int FindBiomeByName(const char *Name) {
  const BiomeType *Registry = GetBiomeRegistry();
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    if (Registry[Idx].Id != -1 && strcmp(Registry[Idx].Name, Name) == 0) {
      return Idx;
    }
  }
  return -1;
}

bool BiomeInSurfaceBand(int Depth) {
  const DepthBand *Band = GetSurfaceBand();
  return Depth >= Band->Low && Depth <= Band->High;
}

// The band of integer depths around 0 where no biome's depth range starts or
// ends: inside it, depth-eligibility equals eligibility at depth 0.
static void ComputeSurfaceBand(void) {
  const BiomeType *Registry = GetBiomeRegistry();
  DepthBand Band = {INT_MIN, INT_MAX};
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    const BiomeType *Biome = &Registry[Idx];
    if (Biome->Id == -1) {
      continue;
    }
    float Min = Biome->Depth.Min;
    float Max = Biome->Depth.Max;
    if (RangeContains(Biome->Depth, 0.0F)) {
      if (Min > (float)Band.Low) {
        Band.Low = (int)ceilf(Min);
      }
      if (Max < (float)Band.High) {
        Band.High = (int)floorf(Max);
      }
    } else if (Max < 0.0F) {
      Band.Low = ((int)floorf(Max) + 1 > Band.Low) ? (int)floorf(Max) + 1
                                                   : Band.Low;
    } else {
      Band.High = ((int)ceilf(Min) - 1 < Band.High) ? (int)ceilf(Min) - 1
                                                    : Band.High;
    }
  }
  *GetSurfaceBand() = Band;
}

int SampleBiomeAt(int X, int Y, int Z, uint64_t Seed, BiomeClimate *OutClimate) {
  int CenterX = BiomeCellCenter(X);
  int CenterY = BiomeCellCenter(Y);
  int CenterZ = BiomeCellCenter(Z);
  BiomeClimate Climate = SampleColumnClimate(CenterX, CenterZ, Seed);
  Climate.Depth =
      (float)(GetPreliminaryFloor(CenterX, CenterZ, Seed) - CenterY);
  if (OutClimate != NULL) {
    *OutClimate = Climate;
  }
  return ResolveBiome(&Climate);
}

Color8 GetBiomeTint(int BiomeId, TintSource Source) {
  if (Source == TINT_NONE) {
    return COLOR_WHITE;
  }

  const BiomeType *Biome = GetBiomeDef(BiomeId);
  if (Biome->Id == -1) {
    return COLOR_WHITE;
  }

  switch (Source) {
  case TINT_GRASS:
    return Biome->GrassTint;
  case TINT_FOLIAGE:
    return Biome->FoliageTint;
  case TINT_WATER:
    return Biome->WaterTint;
  case TINT_NONE:
  default:
    return COLOR_WHITE;
  }
}

void BlendBiomeTints(const unsigned char *Ids, int Width, int Depth,
                     TintSource Source, Color8 *Out) {
  enum { CHANNELS = 3, MAX = BIOME_TINT_BLEND_MAX_GRID };
  const int SIDE = BIOME_TINT_BLEND_SIDE;
  const int AREA = SIDE * SIDE;
  int OutDepth = Depth - (2 * BIOME_TINT_BLEND_RADIUS);
  int OutWidth = Width - (2 * BIOME_TINT_BLEND_RADIUS);
  // One biome over the whole grid, the usual case away from borders: every
  // window's mean is its tint.
  bool Uniform = true;
  for (int Idx = 1; Idx < Width * Depth && Uniform; Idx++) {
    Uniform = Ids[Idx] == Ids[0];
  }
  if (Uniform) {
    Color8 Tint = GetBiomeTint(Ids[0], Source);
    Tint.A = (unsigned char)COLOR_CHANNEL_MAX;
    for (int Idx = 0; Idx < OutWidth * OutDepth; Idx++) {
      Out[Idx] = Tint;
    }
    return;
  }
  // Window sums along Z first, then along X.
  int RowSums[MAX][MAX][CHANNELS] = {{{0}}};
  for (int X = 0; X < Width; X++) {
    Color8 Tints[MAX] = {{0}};
    for (int Z = 0; Z < Depth; Z++) {
      Tints[Z] = GetBiomeTint(Ids[(X * Depth) + Z], Source);
    }
    for (int Z = 0; Z < OutDepth; Z++) {
      int Sum[CHANNELS] = {0, 0, 0};
      for (int K = 0; K < SIDE; K++) {
        Sum[0] += Tints[Z + K].R;
        Sum[1] += Tints[Z + K].G;
        Sum[2] += Tints[Z + K].B;
      }
      for (int C = 0; C < CHANNELS; C++) {
        RowSums[X][Z][C] = Sum[C];
      }
    }
  }
  for (int X = 0; X < OutWidth; X++) {
    for (int Z = 0; Z < OutDepth; Z++) {
      int Sum[CHANNELS] = {0, 0, 0};
      for (int K = 0; K < SIDE; K++) {
        for (int C = 0; C < CHANNELS; C++) {
          Sum[C] += RowSums[X + K][Z][C];
        }
      }
      Color8 *Mean = &Out[(X * OutDepth) + Z];
      Mean->R = (unsigned char)((Sum[0] + (AREA / 2)) / AREA);
      Mean->G = (unsigned char)((Sum[1] + (AREA / 2)) / AREA);
      Mean->B = (unsigned char)((Sum[2] + (AREA / 2)) / AREA);
      Mean->A = (unsigned char)COLOR_CHANNEL_MAX;
    }
  }
}

// Biome search tuning. The search scans square rings around the start with a
// step that widens with distance: every LOCATE_STEP_FINE blocks out to
// LOCATE_FINE_REACH, every LOCATE_STEP_MID out to LOCATE_MID_REACH, then every
// LOCATE_STEP_COARSE. A ring sample is a candidate when the target wins on its
// cheap climate (SearchCheapWins); a candidate is refined towards the start on
// grids a quarter as wide, down to one sample per biome cell, and only the
// last grid resolves the real biome, confirmed with SampleBiomeAt. The fine
// rings catch the thin biomes (rivers, lakes, shores) near the start; the
// coarse ones reach the 1.5-3k climate biomes far away at a bounded cost.
enum {
  LOCATE_STEP_FINE = 16,
  LOCATE_FINE_REACH = 512,
  LOCATE_STEP_MID = 64,
  LOCATE_MID_REACH = 2048,
  LOCATE_STEP_COARSE = 256,
  LOCATE_REFINE_DIVISOR = 4,
  // Candidates one search may refine; each costs two cheap 9 x 9 windows and
  // one resolved one at most.
  LOCATE_MAX_REFINES = 64,
  // How far below the surface an underground biome is sampled.
  LOCATE_UNDERGROUND_DEPTH = 25,
};

typedef struct {
  const BiomeType *Target;
  int BiomeId;
  int StartX;
  int StartZ;
  bool Underground;
  // The target needs river or lake water, which only the resolved sample
  // knows; its candidates are resolved at once.
  bool NeedsWater;
  uint64_t Seed;
  bool Found;
  float BestDist;
  int BestX;
  int BestZ;
  int Refines;
} BiomeSearch;

static float SearchDepth(const BiomeSearch *Search) {
  return Search->Underground ? (float)LOCATE_UNDERGROUND_DEPTH : 0.0F;
}

// The resolved biome of the cell holding (X, Z) at the search depth: the
// surface, or LOCATE_UNDERGROUND_DEPTH below it. Equal to SampleBiomeAt at that
// depth without evaluating the column's floor.
static int SearchResolve(const BiomeSearch *Search, int X, int Z) {
  BiomeClimate Climate =
      SampleColumnClimate(BiomeCellCenter(X), BiomeCellCenter(Z), Search->Seed);
  Climate.Depth = SearchDepth(Search);
  return ResolveBiome(&Climate);
}

// Whether the target wins the selection on the cheap climate at (X, Z): the
// nearest lattice column before landforms and rivers, and the climate without
// the rain shadow's upwind terrain samples. The shadow only lowers humidity,
// by at most ClimateRainShadowMax() of it, so on land the test tries the
// unshadowed humidity, the fully shadowed one and their middle. A water
// target is tested as if its water were there; the resolved sample decides
// whether it is.
static bool SearchCheapWins(const BiomeSearch *Search, int X, int Z) {
  ColumnShape Column = EvaluateColumnShapeUnmodified(
      FloorToLatticeStep(X + (SHAPE_LATTICE_STEP / 2)),
      FloorToLatticeStep(Z + (SHAPE_LATTICE_STEP / 2)), Search->Seed, NULL);
  int Water = Search->NeedsWater ? (int)Search->Target->Ranges[CLIMATE_WATER].Min
                                 : COLUMN_WATER_NONE;
  ClimateSample Sample = ClimateAtUnshadowed(X, Z, Column.ClimateBase, Column.Coast,
                                             true, Search->Seed);
  BiomeClimate Climate;
  Climate.Axes[CLIMATE_TEMPERATURE] = Sample.Temperature;
  Climate.Axes[CLIMATE_HUMIDITY] = Sample.Humidity;
  Climate.Axes[CLIMATE_VARIANT] = Sample.Variant;
  Climate.Axes[CLIMATE_ELEVATION] = Column.ClimateBase;
  Climate.Axes[CLIMATE_COAST] = Column.Coast;
  Climate.Axes[CLIMATE_MOUNTAIN] = Column.Mountain;
  Climate.Axes[CLIMATE_WATER] = (float)Water;
  Climate.Axes[CLIMATE_CONTINENT] = SampleContinentCoast(X, Z, Search->Seed);
  Climate.Depth = SearchDepth(Search);

  float Shadow = (Column.Coast > 0.0F) ? ClimateRainShadowMax() : 0.0F;
  int Tries = (Shadow > 0.0F) ? 3 : 1;
  for (int Try = 0; Try < Tries; Try++) {
    float Share = (Tries > 1) ? Shadow * (float)Try / (float)(Tries - 1) : 0.0F;
    Climate.Axes[CLIMATE_HUMIDITY] = Sample.Humidity * (1.0F - Share);
    if (ResolveBiome(&Climate) == Search->BiomeId) {
      return true;
    }
  }
  return false;
}

// A candidate: the target wins on the cheap climate, and a water target is
// already resolved, since rivers and lakes are too thin for the cheap climate
// to see.
static bool SearchCandidate(const BiomeSearch *Search, int X, int Z) {
  if (!SearchCheapWins(Search, X, Z)) {
    return false;
  }
  return !Search->NeedsWater || SearchResolve(Search, X, Z) == Search->BiomeId;
}

static float SearchDistance(const BiomeSearch *Search, int X, int Z) {
  float Dx = (float)(X - Search->StartX);
  float Dz = (float)(Z - Search->StartZ);
  return sqrtf((Dx * Dx) + (Dz * Dz));
}

// Walks from a candidate at (X, Z) found on a Step grid towards the start:
// each pass scans the previous grid's window around the current point on a
// grid a quarter as wide and keeps the passing sample nearest the start. The
// passes test candidates; the last one, on biome cells, resolves the biome,
// and its point is confirmed with SampleBiomeAt before it may become the
// result. A pass with no passing sample drops the candidate.
static void SearchRefine(BiomeSearch *Search, int X, int Z, int Step) {
  int CurX = X;
  int CurZ = Z;
  for (int Span = Step; Span > 0; Span /= LOCATE_REFINE_DIVISOR) {
    int Fine = Span / LOCATE_REFINE_DIVISOR;
    bool Last = (Fine <= BIOME_CELL_SIZE);
    if (Last) {
      Fine = BIOME_CELL_SIZE;
    }
    bool Hit = false;
    int NextX = CurX;
    int NextZ = CurZ;
    float NextDist = 0.0F;
    for (int Dz = -Span; Dz <= Span; Dz += Fine) {
      for (int Dx = -Span; Dx <= Span; Dx += Fine) {
        int PosX = CurX + Dx;
        int PosZ = CurZ + Dz;
        float Dist = SearchDistance(Search, PosX, PosZ);
        if (Hit && Dist >= NextDist) {
          continue;
        }
        bool Pass = Last ? (SearchResolve(Search, PosX, PosZ) == Search->BiomeId)
                         : SearchCandidate(Search, PosX, PosZ);
        if (Pass) {
          Hit = true;
          NextX = PosX;
          NextZ = PosZ;
          NextDist = Dist;
        }
      }
    }
    if (!Hit) {
      return;
    }
    CurX = NextX;
    CurZ = NextZ;
    if (Last) {
      break;
    }
  }

  int SurfaceY = GetPreliminaryFloor(CurX, CurZ, Search->Seed);
  int SampleY = Search->Underground ? SurfaceY - LOCATE_UNDERGROUND_DEPTH : SurfaceY;
  if (SampleBiomeAt(CurX, SampleY, CurZ, Search->Seed, NULL) != Search->BiomeId) {
    return;
  }
  float Dist = SearchDistance(Search, CurX, CurZ);
  if (!Search->Found || Dist < Search->BestDist) {
    Search->Found = true;
    Search->BestDist = Dist;
    Search->BestX = CurX;
    Search->BestZ = CurZ;
  }
}

// Scans the square rings FirstRing..LastRing of a Step grid around the start,
// nearest first. Stops once a ring cannot hold a point nearer than the best
// confirmed hit: a sample on ring R lies at least R * Step from the start, and
// its refinement moves at most about a Step nearer. Returns true when that
// bound ended the search.
static bool SearchRings(BiomeSearch *Search, int Step, int FirstRing, int LastRing) {
  static const int DIR_X[4] = {1, 0, -1, 0};
  static const int DIR_Z[4] = {0, 1, 0, -1};
  for (int Ring = FirstRing; Ring <= LastRing; Ring++) {
    if (Search->Found && (float)((Ring - 1) * Step) > Search->BestDist) {
      return true;
    }
    int PosX = Search->StartX - (Ring * Step);
    int PosZ = Search->StartZ - (Ring * Step);
    for (int Edge = 0; Edge < 4; Edge++) {
      for (int Idx = 0; Idx < 2 * Ring; Idx++) {
        float Dist = SearchDistance(Search, PosX, PosZ);
        bool MayBeNearer =
            !Search->Found || Dist - (float)(2 * Step) < Search->BestDist;
        if (MayBeNearer && Search->Refines < LOCATE_MAX_REFINES &&
            SearchCandidate(Search, PosX, PosZ)) {
          Search->Refines++;
          SearchRefine(Search, PosX, PosZ, Step);
        }
        PosX += DIR_X[Edge] * Step;
        PosZ += DIR_Z[Edge] * Step;
      }
    }
  }
  return false;
}

bool FindBiomeLocation(int BiomeId, int StartX, int StartZ, int MaxRadius,
                       uint64_t Seed, int *OutX, int *OutZ, float *OutDistance) {
  const BiomeType *Target = GetBiomeDef(BiomeId);
  if (Target == NULL || Target->Id == -1) {
    return false;
  }

  BiomeSearch Search = {
      .Target = Target,
      .BiomeId = BiomeId,
      .StartX = StartX,
      .StartZ = StartZ,
      .Underground = (strcmp(Target->Family, "underground") == 0),
      .NeedsWater =
          !RangeContains(Target->Ranges[CLIMATE_WATER], (float)COLUMN_WATER_NONE),
      .Seed = Seed,
      .BestDist = RANGE_UNBOUNDED_MAX,
  };
  if (!RangeContains(Target->Depth, SearchDepth(&Search))) {
    return false;
  }
  if (SearchResolve(&Search, StartX, StartZ) == BiomeId) {
    SearchRefine(&Search, StartX, StartZ, BIOME_CELL_SIZE);
  }

  // Each band starts on the first ring past the previous band's reach.
  static const int STEPS[3] = {LOCATE_STEP_FINE, LOCATE_STEP_MID, LOCATE_STEP_COARSE};
  static const int REACH[3] = {LOCATE_FINE_REACH, LOCATE_MID_REACH, INT_MAX};
  int Covered = 0;
  for (int Band = 0; Band < 3 && Covered < MaxRadius; Band++) {
    int Reach = (REACH[Band] < MaxRadius) ? REACH[Band] : MaxRadius;
    int FirstRing = (Covered / STEPS[Band]) + 1;
    int LastRing = Reach / STEPS[Band];
    if (LastRing < FirstRing) {
      LastRing = FirstRing;
    }
    if (SearchRings(&Search, STEPS[Band], FirstRing, LastRing)) {
      break;
    }
    Covered = LastRing * STEPS[Band];
  }

  if (!Search.Found) {
    return false;
  }
  if (OutX != NULL) {
    *OutX = Search.BestX;
  }
  if (OutZ != NULL) {
    *OutZ = Search.BestZ;
  }
  if (OutDistance != NULL) {
    *OutDistance = Search.BestDist;
  }
  return true;
}

// ---------------------------------------------------------------------------
// JSON loading
// ---------------------------------------------------------------------------

// Optional [Min, Max] array. An absent or malformed range leaves Out at the
// caller's default rather than failing the biome: an unconstrained axis is a
// meaningful thing for a definition to want.
static void ParseRange(const cJSON *Json, const char *Key, BiomeRange *Out) {
  cJSON *Item = cJSON_GetObjectItemCaseSensitive(Json, Key);
  if (cJSON_IsArray(Item) == 0 ||
      cJSON_GetArraySize(Item) != RANGE_FIELD_COUNT) {
    return;
  }

  cJSON *MinItem = cJSON_GetArrayItem(Item, 0);
  cJSON *MaxItem = cJSON_GetArrayItem(Item, 1);
  if (cJSON_IsNumber(MinItem) == 0 || cJSON_IsNumber(MaxItem) == 0) {
    return;
  }

  Out->Min = (float)MinItem->valuedouble;
  Out->Max = (float)MaxItem->valuedouble;
}

// Optional [R, G, B] array. An absent or malformed color leaves Out at white,
// which multiplies to no tint at all.
static void ParseTint(const cJSON *Json, const char *Key, Color8 *Out) {
  cJSON *Item = cJSON_GetObjectItemCaseSensitive(Json, Key);
  if (cJSON_IsArray(Item) == 0 ||
      cJSON_GetArraySize(Item) != COLOR_FIELD_COUNT) {
    return;
  }

  unsigned char Channels[COLOR_FIELD_COUNT];
  for (int Idx = 0; Idx < COLOR_FIELD_COUNT; Idx++) {
    cJSON *Channel = cJSON_GetArrayItem(Item, Idx);
    if (cJSON_IsNumber(Channel) == 0) {
      return;
    }
    int Value = Channel->valueint;
    if (Value < 0) {
      Value = 0;
    }
    if (Value > COLOR_CHANNEL_MAX) {
      Value = COLOR_CHANNEL_MAX;
    }
    Channels[Idx] = (unsigned char)Value;
  }

  Out->R = Channels[0];
  Out->G = Channels[1];
  Out->B = Channels[2];
  Out->A = (unsigned char)COLOR_CHANNEL_MAX;
}

// Resolve a palette block name to its registry id at load time, so sampling and
// generation never compare strings. Returns -1 and reports when the name is
// missing or matches no loaded block.
static int ParseBlockRef(const cJSON *Json, const char *Key,
                         const char *FilePath) {
  cJSON *Item = cJSON_GetObjectItemCaseSensitive(Json, Key);
  if (cJSON_IsString(Item) == 0) {
    LogError("BIOME: %s missing a valid '%s'", FilePath, Key);
    return -1;
  }

  int BlockId = GetBlockIdByName(Item->valuestring);
  if (BlockId < 0) {
    LogError("BIOME: %s '%s' names '%s', which is not a loaded block", FilePath,
             Key, Item->valuestring);
    return -1;
  }

  return BlockId;
}

// Optional weighted flora set: "flora": [{ "block": "TallGrass", "weight": N }]
// plus "floraDensity" in [0, 1]. Unresolved block names and non-positive weights
// are skipped; an absent set leaves the biome bare.
static const char *const FLORA_ZONE_NAMES[FLORA_ZONE_COUNT] = {
    "any", "clearing", "edge", "forest"};

static float ClampUnit(float Value) {
  if (Value < UNIT_MIN) {
    return UNIT_MIN;
  }
  return (Value > UNIT_MAX) ? UNIT_MAX : Value;
}

static FloraZone ParseFloraZone(const cJSON *Item, const char *FilePath) {
  if (cJSON_IsString(Item) == 0) {
    return FLORA_ZONE_ANY;
  }
  for (int Zone = 0; Zone < FLORA_ZONE_COUNT; Zone++) {
    if (strcmp(Item->valuestring, FLORA_ZONE_NAMES[Zone]) == 0) {
      return (FloraZone)Zone;
    }
  }
  LogWarn("BIOME: %s flora zone '%s' is unknown, using any", FilePath,
          Item->valuestring);
  return FLORA_ZONE_ANY;
}

// An optional block name of a flora entry: -1 when absent or not loaded.
static int ParseFloraBlock(const cJSON *Entry, const char *Key,
                           const char *FilePath) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Entry, Key);
  if (cJSON_IsString(Item) == 0) {
    return -1;
  }
  int BlockId = GetBlockIdByName(Item->valuestring);
  if (BlockId < 0) {
    LogWarn("BIOME: %s flora %s '%s' is not a loaded block", FilePath, Key,
            Item->valuestring);
  }
  return BlockId;
}

// Zone densities default to floraDensity; "floraZones": { "clearing": 0.6,
// "edge": 0.4, "forest": 0.3 } overrides them. The weight of a zone sums the
// kinds limited to it and the kinds that grow anywhere.
static void FinishFloraZones(const cJSON *Json, BiomeType *Biome) {
  const cJSON *Zones = cJSON_GetObjectItemCaseSensitive(Json, "floraZones");
  for (int Zone = 0; Zone < FLORA_ZONE_COUNT; Zone++) {
    Biome->FloraZoneDensity[Zone] = Biome->FloraDensity;
    const cJSON *Item =
        cJSON_GetObjectItemCaseSensitive(Zones, FLORA_ZONE_NAMES[Zone]);
    if (Zone != FLORA_ZONE_ANY && cJSON_IsNumber(Item) != 0) {
      Biome->FloraZoneDensity[Zone] = ClampUnit((float)Item->valuedouble);
    }
    Biome->FloraZoneWeight[Zone] = 0;
    for (int Idx = 0; Idx < Biome->FloraCount; Idx++) {
      const BiomeFloraEntry *Entry = &Biome->Flora[Idx];
      if (Zone == FLORA_ZONE_ANY || Entry->Zone == FLORA_ZONE_ANY ||
          Entry->Zone == (FloraZone)Zone) {
        Biome->FloraZoneWeight[Zone] += Entry->Weight;
      }
    }
  }
}

static void ParseFlora(const cJSON *Json, const char *FilePath,
                       BiomeType *Biome) {
  Biome->FloraCount = 0;
  Biome->FloraTotalWeight = 0;
  Biome->FloraDensity = 0.0F;

  cJSON *DensityItem = cJSON_GetObjectItemCaseSensitive(Json, "floraDensity");
  if (cJSON_IsNumber(DensityItem) != 0) {
    Biome->FloraDensity = ClampUnit((float)DensityItem->valuedouble);
  }

  cJSON *FloraItem = cJSON_GetObjectItemCaseSensitive(Json, "flora");
  if (cJSON_IsArray(FloraItem) == 0) {
    FinishFloraZones(Json, Biome);
    return;
  }

  int Count = cJSON_GetArraySize(FloraItem);
  for (int Idx = 0; Idx < Count && Biome->FloraCount < MAX_BIOME_FLORA; Idx++) {
    cJSON *Entry = cJSON_GetArrayItem(FloraItem, Idx);
    cJSON *BlockItem = cJSON_GetObjectItemCaseSensitive(Entry, "block");
    cJSON *WeightItem = cJSON_GetObjectItemCaseSensitive(Entry, "weight");
    if (cJSON_IsString(BlockItem) == 0) {
      continue;
    }

    int BlockId = GetBlockIdByName(BlockItem->valuestring);
    if (BlockId < 0) {
      LogWarn("BIOME: %s flora '%s' is not a loaded block, skipping", FilePath,
              BlockItem->valuestring);
      continue;
    }

    int Weight = (cJSON_IsNumber(WeightItem) != 0) ? WeightItem->valueint : 1;
    if (Weight <= 0) {
      continue;
    }

    BiomeFloraEntry *Flora = &Biome->Flora[Biome->FloraCount];
    Flora->BlockId = BlockId;
    Flora->TopId = ParseFloraBlock(Entry, "top", FilePath);
    Flora->FallbackId = ParseFloraBlock(Entry, "fallback", FilePath);
    Flora->Weight = Weight;
    Flora->Zone = ParseFloraZone(
        cJSON_GetObjectItemCaseSensitive(Entry, "where"), FilePath);
    Biome->FloraCount++;
    Biome->FloraTotalWeight += Weight;
  }
  FinishFloraZones(Json, Biome);
}

// The "blocks" of a mixed patch: [{ "block": name, "weight": n }]. Returns
// the kinds kept; unresolved names and non-positive weights are skipped.
static int ParsePatchMix(const cJSON *Blocks, const char *FilePath,
                         BiomeSurfacePatch *Patch) {
  Patch->MixCount = 0;
  int Total = 0;
  int Count = cJSON_GetArraySize(Blocks);
  for (int Idx = 0; Idx < Count && Patch->MixCount < MAX_PATCH_MIX; Idx++) {
    const cJSON *Entry = cJSON_GetArrayItem(Blocks, Idx);
    const cJSON *BlockItem = cJSON_GetObjectItemCaseSensitive(Entry, "block");
    const cJSON *WeightItem = cJSON_GetObjectItemCaseSensitive(Entry, "weight");
    int BlockId = (cJSON_IsString(BlockItem) != 0)
                      ? GetBlockIdByName(BlockItem->valuestring)
                      : -1;
    int Weight = (cJSON_IsNumber(WeightItem) != 0) ? WeightItem->valueint : 1;
    if (BlockId < 0 || Weight <= 0) {
      LogWarn("BIOME: %s mixed patch entry %d is not a loaded block with a "
              "positive weight, skipping",
              FilePath, Idx);
      continue;
    }
    Total += Weight;
    Patch->MixIds[Patch->MixCount] = BlockId;
    Patch->MixWeights[Patch->MixCount] = Total;
    Patch->MixCount++;
  }
  return Patch->MixCount;
}

// Optional surface patches: "surfacePatches": [{ "block": "coarse_dirt",
// "coverage": 0.15 }], at most MAX_BIOME_SURFACE_PATCHES, coverage in (0, 1);
// "blocks" in place of "block" makes a mixed patch. Unresolved block names
// and empty coverages are skipped. "underwaterPatches": true lays them on the
// floor under water too.
static void ParseSurfacePatches(const cJSON *Json, const char *FilePath,
                                BiomeType *Biome) {
  Biome->PatchCount = 0;
  Biome->UnderwaterPatches = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
                                 Json, "underwaterPatches")) != 0;
  cJSON *PatchItem = cJSON_GetObjectItemCaseSensitive(Json, "surfacePatches");
  if (cJSON_IsArray(PatchItem) == 0) {
    return;
  }
  int Count = cJSON_GetArraySize(PatchItem);
  for (int Idx = 0; Idx < Count && Biome->PatchCount < MAX_BIOME_SURFACE_PATCHES;
       Idx++) {
    cJSON *Entry = cJSON_GetArrayItem(PatchItem, Idx);
    cJSON *BlockItem = cJSON_GetObjectItemCaseSensitive(Entry, "block");
    cJSON *MixItem = cJSON_GetObjectItemCaseSensitive(Entry, "blocks");
    cJSON *CoverageItem = cJSON_GetObjectItemCaseSensitive(Entry, "coverage");
    BiomeSurfacePatch *Patch = &Biome->Patches[Biome->PatchCount];
    Patch->MixCount = 0;
    int BlockId = -1;
    if (cJSON_IsArray(MixItem) != 0) {
      BlockId = (ParsePatchMix(MixItem, FilePath, Patch) > 0) ? Patch->MixIds[0]
                                                               : -1;
    } else if (cJSON_IsString(BlockItem) != 0) {
      BlockId = GetBlockIdByName(BlockItem->valuestring);
    }
    float Coverage = (cJSON_IsNumber(CoverageItem) != 0)
                         ? (float)CoverageItem->valuedouble
                         : 0.0F;
    if (BlockId < 0 || !(Coverage > UNIT_MIN) || !(Coverage < UNIT_MAX)) {
      LogWarn("BIOME: %s surface patch %d has no loaded block or no "
              "coverage in (0, 1), skipping",
              FilePath, Idx);
      continue;
    }
    Patch->BlockId = BlockId;
    Patch->Coverage = Coverage;
    Biome->PatchCount++;
  }
}

// Optional underwater flora: "underwaterFlora": [{ "block": name, "weight":
// n }], "underwaterFloraDensity" in [0, 1] and "underwaterFloraMinDepth"
// (blocks of water over the floor, default 1). Only submerged blocks are
// kept: anything else would replace the water it grows in.
static void ParseUnderwaterFlora(const cJSON *Json, const char *FilePath,
                                 BiomeType *Biome) {
  Biome->UnderwaterFloraCount = 0;
  Biome->UnderwaterFloraTotalWeight = 0;
  const cJSON *Density =
      cJSON_GetObjectItemCaseSensitive(Json, "underwaterFloraDensity");
  Biome->UnderwaterFloraDensity =
      (cJSON_IsNumber(Density) != 0) ? ClampUnit((float)Density->valuedouble)
                                     : 0.0F;
  const cJSON *MinDepth =
      cJSON_GetObjectItemCaseSensitive(Json, "underwaterFloraMinDepth");
  Biome->UnderwaterFloraMinDepth =
      (cJSON_IsNumber(MinDepth) != 0 && MinDepth->valueint > 1) ? MinDepth->valueint
                                                                : 1;
  const cJSON *Items = cJSON_GetObjectItemCaseSensitive(Json, "underwaterFlora");
  int Count = cJSON_GetArraySize(Items);
  for (int Idx = 0; Idx < Count && Biome->UnderwaterFloraCount < MAX_BIOME_FLORA;
       Idx++) {
    const cJSON *Entry = cJSON_GetArrayItem(Items, Idx);
    const cJSON *BlockItem = cJSON_GetObjectItemCaseSensitive(Entry, "block");
    const cJSON *WeightItem = cJSON_GetObjectItemCaseSensitive(Entry, "weight");
    int BlockId = (cJSON_IsString(BlockItem) != 0)
                      ? GetBlockIdByName(BlockItem->valuestring)
                      : -1;
    int Weight = (cJSON_IsNumber(WeightItem) != 0) ? WeightItem->valueint : 1;
    if (BlockId < 0 || Weight <= 0 ||
        BlockSubmergedFluid((BlockID)BlockId) == BLOCK_ID_AIR) {
      LogWarn("BIOME: %s underwater flora entry %d is not a loaded submerged "
              "block with a positive weight, skipping",
              FilePath, Idx);
      continue;
    }
    BiomeFloraEntry *Flora = &Biome->UnderwaterFlora[Biome->UnderwaterFloraCount];
    *Flora = (BiomeFloraEntry){.BlockId = BlockId,
                               .TopId = -1,
                               .FallbackId = -1,
                               .Weight = Weight,
                               .Zone = FLORA_ZONE_ANY};
    Biome->UnderwaterFloraCount++;
    Biome->UnderwaterFloraTotalWeight += Weight;
  }
}

// Optional weighted structure set: "structures": [{ "prefab": "oak_small",
// "weight": N }] plus "structureDensity" in [0, 1]. Prefab names resolve to
// registry indices at load; unknown names and non-positive weights are skipped;
// an absent set leaves the biome bare.
static void ParseStructures(const cJSON *Json, const char *FilePath,
                           BiomeType *Biome) {
  Biome->StructureCount = 0;
  Biome->StructureTotalWeight = 0;
  Biome->StructureDensity = 0.0F;
  Biome->TreeWeight = 0;

  cJSON *DensityItem =
      cJSON_GetObjectItemCaseSensitive(Json, "structureDensity");
  if (cJSON_IsNumber(DensityItem) != 0) {
    float Density = (float)DensityItem->valuedouble;
    if (Density < UNIT_MIN) {
      Density = UNIT_MIN;
    }
    if (Density > UNIT_MAX) {
      Density = UNIT_MAX;
    }
    Biome->StructureDensity = Density;
  }

  cJSON *StructuresItem = cJSON_GetObjectItemCaseSensitive(Json, "structures");
  if (cJSON_IsArray(StructuresItem) == 0) {
    return;
  }

  int Count = cJSON_GetArraySize(StructuresItem);
  for (int Idx = 0;
       Idx < Count && Biome->StructureCount < MAX_BIOME_STRUCTURES; Idx++) {
    cJSON *Entry = cJSON_GetArrayItem(StructuresItem, Idx);
    cJSON *PrefabItem = cJSON_GetObjectItemCaseSensitive(Entry, "prefab");
    cJSON *WeightItem = cJSON_GetObjectItemCaseSensitive(Entry, "weight");
    if (cJSON_IsString(PrefabItem) == 0) {
      continue;
    }

    int PrefabIndex = GetPrefabIndexByName(PrefabItem->valuestring);
    if (PrefabIndex < 0) {
      LogWarn("BIOME: %s structure '%s' is not a loaded prefab, skipping",
              FilePath, PrefabItem->valuestring);
      continue;
    }

    int Weight = (cJSON_IsNumber(WeightItem) != 0) ? WeightItem->valueint : 1;
    if (Weight <= 0) {
      continue;
    }

    const Prefab *PrefabVal = GetPrefabByIndex(PrefabIndex);
    bool Tree = PrefabVal != NULL && PrefabVal->Canopy.HasCanopy;
    Biome->Structures[Biome->StructureCount].PrefabIndex = PrefabIndex;
    Biome->Structures[Biome->StructureCount].Weight = Weight;
    Biome->Structures[Biome->StructureCount].Tree = Tree;
    Biome->StructureCount++;
    Biome->StructureTotalWeight += Weight;
    Biome->TreeWeight += Tree ? Weight : 0;
  }
}

// A number key of the biome clamped to [0, 1], Fallback when absent.
static float ReadUnit(const cJSON *Json, const char *Key, float Fallback,
                      const char *FilePath) {
  cJSON *Item = cJSON_GetObjectItemCaseSensitive(Json, Key);
  if (cJSON_IsNumber(Item) == 0) {
    return Fallback;
  }
  float Value = (float)Item->valuedouble;
  float Unit = fminf(fmaxf(Value, UNIT_MIN), UNIT_MAX);
  if (Unit != Value) {
    LogWarn("BIOME: %s %s %g is outside 0..1, using %g", FilePath, Key,
            (double)Value, (double)Unit);
  }
  return Unit;
}

// Optional forest keys: "forestShare" (which turns them on), "forestDensity",
// "clearingDensity" in [0, 1] and "treeMaxSlope".
static void ParseForest(const cJSON *Json, const char *FilePath,
                        BiomeType *Biome) {
  cJSON *ShareItem = cJSON_GetObjectItemCaseSensitive(Json, "forestShare");
  Biome->HasForest = cJSON_IsNumber(ShareItem) != 0;
  Biome->ForestShare = ReadUnit(Json, "forestShare", 0.0F, FilePath);
  Biome->ForestDensity = ReadUnit(Json, "forestDensity", UNIT_MAX, FilePath);
  Biome->ClearingDensity = ReadUnit(Json, "clearingDensity", 0.0F, FilePath);
  if (Biome->HasForest && Biome->TreeWeight == 0) {
    LogWarn("BIOME: %s has forestShare but no tree in its structures",
            FilePath);
    Biome->HasForest = false;
  }
  cJSON *SlopeItem = cJSON_GetObjectItemCaseSensitive(Json, "treeMaxSlope");
  Biome->TreeMaxSlope = DEFAULT_TREE_MAX_SLOPE;
  if (cJSON_IsNumber(SlopeItem) != 0 && SlopeItem->valuedouble >= 0.0) {
    Biome->TreeMaxSlope = (float)SlopeItem->valuedouble;
  }
}

// Keeps the names of the "parents" array for ResolveBiomeParents.
static void ParseParents(const cJSON *Json, const char *FilePath, int BiomeId) {
  PendingParents *Pending = &GetPendingParents()[BiomeId];
  Pending->Count = 0;
  const cJSON *Parents = cJSON_GetObjectItemCaseSensitive(Json, "parents");
  if (Parents == NULL) {
    return;
  }
  if (cJSON_IsArray(Parents) == 0) {
    LogWarn("BIOME: %s 'parents' is not an array, ignored", FilePath);
    return;
  }
  const cJSON *Item = NULL;
  cJSON_ArrayForEach(Item, Parents) {
    if (cJSON_IsString(Item) == 0) {
      LogWarn("BIOME: %s has a parent that is not a name, ignored", FilePath);
      continue;
    }
    if (Pending->Count == MAX_BIOME_PARENTS) {
      LogWarn("BIOME: %s declares more than %d parents, the rest are ignored",
              FilePath, MAX_BIOME_PARENTS);
      break;
    }
    SafeStrncpy(Pending->Names[Pending->Count], Item->valuestring,
                MAX_BIOME_NAME_SIZE);
    Pending->Count++;
  }
}

// Turns the parent names of every loaded sub-biome into registry ids. A name
// that is not loaded, or names another sub-biome, is dropped with an error; a
// sub-biome left without parents is never selected.
static void ResolveBiomeParents(void) {
  BiomeType *Registry = GetBiomeRegistry();
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    Registry[Idx].ParentCount = 0;
  }
  for (int Idx = 0; Idx < BIOME_REGISTRY_SIZE; Idx++) {
    const PendingParents *Pending = &GetPendingParents()[Idx];
    BiomeType *Biome = &Registry[Idx];
    if (Biome->Id == -1 || Pending->Count == 0) {
      continue;
    }
    for (int Name = 0; Name < Pending->Count; Name++) {
      int ParentId = FindBiomeByName(Pending->Names[Name]);
      if (ParentId < 0 || ParentId == Idx ||
          GetPendingParents()[ParentId].Count > 0) {
        LogError("BIOME: %s parent '%s' is not a loaded top-level biome",
                 Biome->Name, Pending->Names[Name]);
        continue;
      }
      Biome->ParentIds[Biome->ParentCount] = ParentId;
      Biome->ParentCount++;
    }
    if (Biome->ParentCount == 0) {
      // Still a sub-biome, so it never competes; with no parent it never wins.
      LogError("BIOME: %s has no valid parent and is never selected",
               Biome->Name);
      Biome->ParentIds[0] = -1;
      Biome->ParentCount = 1;
    }
  }
}

static void ParseBiomeFile(const char *FilePath) {
  char *FileContent = ReadTextFile(FilePath);
  if (FileContent == NULL) {
    LogError("BIOME: failed to read file: %s", FilePath);
    return;
  }

  cJSON *Json = cJSON_Parse(FileContent);
  if (Json == NULL) {
    LogError("BIOME: JSON syntax error in %s before: %s", FilePath,
             cJSON_GetErrorPtr());
    free(FileContent);
    return;
  }

  cJSON *IdItem = cJSON_GetObjectItemCaseSensitive(Json, "id");
  if (cJSON_IsNumber(IdItem) == 0) {
    LogError("BIOME: %s does not have a valid 'id'", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return;
  }

  int ParsedId = IdItem->valueint;
  if (ParsedId < 0 || ParsedId >= BIOME_REGISTRY_SIZE) {
    LogError("BIOME: id %d from %s is out of the allowed range (0-%d)",
             ParsedId, FilePath, BIOME_REGISTRY_SIZE - 1);
    cJSON_Delete(Json);
    free(FileContent);
    return;
  }

  int SurfaceId = ParseBlockRef(Json, "surfaceBlock", FilePath);
  int SubsurfaceId = ParseBlockRef(Json, "subsurfaceBlock", FilePath);
  int UnderwaterId = ParseBlockRef(Json, "underwaterBlock", FilePath);
  if (SurfaceId < 0 || SubsurfaceId < 0 || UnderwaterId < 0) {
    LogError("BIOME: skipping %s, its palette does not resolve", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return;
  }

  BiomeType *Registry = GetBiomeRegistry();
  BiomeType *Biome = &Registry[ParsedId];
  bool IsNewEntry = (Biome->Id == -1);
  Biome->Id = ParsedId;
  Biome->SurfaceBlockId = SurfaceId;
  Biome->SubsurfaceBlockId = SubsurfaceId;
  Biome->UnderwaterBlockId = UnderwaterId;

  cJSON *NameItem = cJSON_GetObjectItemCaseSensitive(Json, "name");
  if (cJSON_IsString(NameItem) != 0) {
    SafeStrncpy(Biome->Name, NameItem->valuestring, MAX_BIOME_NAME_SIZE);
  }
  cJSON *FamilyItem = cJSON_GetObjectItemCaseSensitive(Json, "family");
  if (cJSON_IsString(FamilyItem) != 0) {
    SafeStrncpy(Biome->Family, FamilyItem->valuestring, MAX_BIOME_FAMILY_SIZE);
  }

  for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
    ParseRange(Json, CLIMATE_AXIS_KEYS[Axis], &Biome->Ranges[Axis]);
  }
  ParseRange(Json, "depth", &Biome->Depth);

  ParseTint(Json, "grassTint", &Biome->GrassTint);
  ParseTint(Json, "foliageTint", &Biome->FoliageTint);
  ParseTint(Json, "waterTint", &Biome->WaterTint);
  ParseTint(Json, "previewColor", &Biome->PreviewColor);

  cJSON *SubsurfaceDepthItem =
      cJSON_GetObjectItemCaseSensitive(Json, "subsurfaceDepth");
  if (cJSON_IsNumber(SubsurfaceDepthItem) != 0) {
    Biome->SubsurfaceDepth = SubsurfaceDepthItem->valueint;
  }
  // Terrain generation sees at most 8 blocks above a cube to decide palette
  // layers, so a deeper layer could not be rendered consistently.
  if (Biome->SubsurfaceDepth < MIN_SUBSURFACE_DEPTH ||
      Biome->SubsurfaceDepth > MAX_SUBSURFACE_DEPTH) {
    int Clamped = (Biome->SubsurfaceDepth < MIN_SUBSURFACE_DEPTH)
                      ? MIN_SUBSURFACE_DEPTH
                      : MAX_SUBSURFACE_DEPTH;
    LogWarn("BIOME: %s subsurfaceDepth %d is outside %d..%d, using %d",
            FilePath, Biome->SubsurfaceDepth, MIN_SUBSURFACE_DEPTH,
            MAX_SUBSURFACE_DEPTH, Clamped);
    Biome->SubsurfaceDepth = Clamped;
  }

  if (cJSON_GetObjectItemCaseSensitive(Json, "priority") != NULL) {
    LogWarn("BIOME: %s declares 'priority', which is ignored: the nearest "
            "climate ranges decide",
            FilePath);
  }

  Biome->SteepBlockId = -1;
  if (cJSON_GetObjectItemCaseSensitive(Json, "steepBlock") != NULL) {
    Biome->SteepBlockId = ParseBlockRef(Json, "steepBlock", FilePath);
  }
  Biome->FrozenWater =
      cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(Json, "frozenWater")) != 0;
  cJSON *SnowMountainItem =
      cJSON_GetObjectItemCaseSensitive(Json, "snowMountain");
  Biome->SnowMountain = 0.0F;
  if (cJSON_IsNumber(SnowMountainItem) != 0) {
    float Floor = (float)SnowMountainItem->valuedouble;
    Biome->SnowMountain = fminf(fmaxf(Floor, 0.0F), 1.0F);
    if (Biome->SnowMountain != Floor) {
      LogWarn("BIOME: %s snowMountain %g is outside 0..1, using %g", FilePath,
              (double)Floor, (double)Biome->SnowMountain);
    }
  }

  ParseFlora(Json, FilePath, Biome);
  ParseSurfacePatches(Json, FilePath, Biome);
  ParseUnderwaterFlora(Json, FilePath, Biome);
  ParseStructures(Json, FilePath, Biome);
  ParseForest(Json, FilePath, Biome);
  ParseParents(Json, FilePath, ParsedId);

  if (IsNewEntry) {
    (*GetLoadedBiomesCountPtr())++;
  }

  LogInfo("BIOME: Loaded [%d] %s (depth %.0f..%.0f)", ParsedId, Biome->Name,
          (double)Biome->Depth.Min, (double)Biome->Depth.Max);

  cJSON_Delete(Json);
  free(FileContent);
}

void LoadBiomeParams(const char *FilePath) {
  char *FileContent = ReadTextFile(FilePath);
  if (FileContent == NULL) {
    LogWarn("BIOME: no params at %s, keeping built-in noise defaults",
            FilePath);
    return;
  }

  cJSON *Json = cJSON_Parse(FileContent);
  if (Json == NULL) {
    LogError("BIOME: JSON syntax error in %s before: %s, keeping defaults",
             FilePath, cJSON_GetErrorPtr());
    free(FileContent);
    return;
  }

  BiomeParams *Params = GetParamsPtr();

  const cJSON *Weights = cJSON_GetObjectItemCaseSensitive(Json, "axisWeights");
  for (int Axis = 0; Axis < CLIMATE_AXIS_COUNT; Axis++) {
    const cJSON *Weight =
        cJSON_GetObjectItemCaseSensitive(Weights, CLIMATE_AXIS_KEYS[Axis]);
    if (cJSON_IsNumber(Weight) != 0 && Weight->valuedouble >= 0.0) {
      Params->AxisWeights[Axis] = (float)Weight->valuedouble;
    }
  }

  const cJSON *Steep = cJSON_GetObjectItemCaseSensitive(Json, "steepSlope");
  if (cJSON_IsNumber(Steep) != 0) {
    Params->SteepSlope = (float)Steep->valuedouble;
  }
  LogInfo("BIOME: steep slope %.2f", (double)Params->SteepSlope);

  ClimateLoad(Json, FilePath);

  cJSON_Delete(Json);
  free(FileContent);
}

void LoadAllBiomeDefinitions(const char *DirectoryPath) {
  char Path[FILEIO_MAX_PATH];
  snprintf(Path, sizeof(Path), "./%s", DirectoryPath);

  LogInfo("BIOME: Attempting to load from: %s", Path);

  static char FilePaths[MAX_FILES_LIMIT][FILEIO_MAX_PATH];
  int FilesCount = ListDirectoryFiles(Path, FilePaths, MAX_FILES_LIMIT);
  if (FilesCount == 0) {
    LogWarn("BIOME: Directory not found or empty %s", Path);
    return;
  }

  for (int Idx = 0; Idx < FilesCount; Idx++) {
    if (HasFileExtension(FilePaths[Idx], ".json")) {
      ParseBiomeFile(FilePaths[Idx]);
    }
  }

  ResolveBiomeParents();
  ComputeSurfaceBand();
  LogInfo("BIOME: surface depth band %d..%d resolves once per cell column",
          GetSurfaceBand()->Low, GetSurfaceBand()->High);
  int LoadedCount = GetLoadedBiomesCount();
  if (LoadedCount == 0) {
    LogWarn("BIOME: No valid biome loaded from %s", Path);
  } else {
    LogInfo("BIOME: Loaded %d biome definitions", LoadedCount);
  }
}
