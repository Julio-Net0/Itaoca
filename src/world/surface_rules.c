#include "world/surface_rules.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "core/noise_cdf.h"
#include "third_party/cJSON.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/climate.h"
#include "world/rivers.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  // Soil depth: the biome depth less Jitter times a column dither, Mountain
  // times mountainness and Slope times the squared slope, the last scaled by
  // 1 + Ridge times the ridge sign.
  float SoilJitter;
  float SoilMountain;
  float SoilSlope;
  float SoilRidge;
  // Ground keeps one block of soil below a slope that runs from FloorLowland
  // off the mountains (M = 0) to FloorSlope on them (M = 1): bare rock on a
  // moderate slope is alpine, a lowland hillside stays under its soil.
  float SoilFloorSlope;
  float SoilFloorLowland;
  // The mountain context M = smoothstep(MountainStart, MountainFull,
  // mountainness) of the soil floor and the snow.
  float MountainStart;
  float MountainFull;
  // Snow where Margin + M * (Gully * gully + Hollow * hollow + Dither *
  // (2u - 1)) - Fade * (Ridge * ridge + Slope * max(0, slope - SlopeStart))
  // > 0 and the slope is below MaxSlope, with
  //   Margin = Line + MountainLine * M - Teff,
  //   Fade = 1 - (1 - CoreKeep) * smoothstep(0, Core, Margin).
  // Off the mountains (M = 0) the snow follows the temperature alone; on them
  // the line stands higher, gullies and hollows carry snow below it, and the
  // ridge and slope warmth fades to CoreKeep in the cold core, Core above the
  // line, so the cap stays white and the rock shows in the transition band.
  float SnowLine;
  float SnowMountainLine;
  float SnowCore;
  float SnowCoreKeep;
  float SnowGully;
  float SnowRidge;
  // Per block the ground lies below (+) or above (-) the lattice Base, up to
  // HollowMax blocks.
  float SnowHollow;
  float SnowHollowMax;
  // Snow holds on steep ground (where rock would show) up to CouloirSlope in
  // hollows at least SteepHollow deep, the way it fills couloirs.
  float SnowSteepHollow;
  float SnowCouloirSlope;
  float SnowSlopeStart;
  float SnowSlope;
  float SnowMaxSlope;
  float SnowDither;
  // Sea shores: within ShoreCoast blocks of the coast and ShoreLow ..
  // ShoreHigh (dithered) blocks above the sea; ShoreSlope and steeper take
  // the slope block. River and lake banks up to BankLow .. BankHigh above
  // their water.
  float ShoreCoast;
  float ShoreLow;
  float ShoreHigh;
  float ShoreSlope;
  float BankLow;
  float BankHigh;
  // Patch edge dither, in patch noise units.
  float PatchDither;
  // Forest patches: the foliage field less FoliageMountain times the
  // mountainness, against 1 - forestShare, blended over FoliageRamp.
  float FoliageRamp;
  float FoliageMountain;
  // Half width, in foliage units, of the ground cover's edge zone.
  float FoliageEdge;
  // Trees thin out from TreeSlopeFade times the biome's treeMaxSlope to none
  // at that limit, on the steeper of the lattice and the block slope.
  float TreeSlopeFade;
  // The treeline acts in its own mountain context, smoothstep(TreelineStart,
  // TreelineFull, mountainness): there no tree stands on snow, and below the
  // mountain snow line the trees thin out over TreelineMargin of temperature.
  float TreelineStart;
  float TreelineFull;
  float TreelineMargin;
} SurfaceParams;

typedef struct {
  bool Loaded;
  SurfaceParams Params;
  int SnowBlockId;
  int ShoreSlopeBlockId;
  int SandBlockId;
  NoiseFieldDesc PatchDesc;
  NoiseField PatchFields[2];
  NoiseFieldDesc FoliageDesc;
  NoiseField FoliageField;
  // Maps the foliage noise to a uniform value, so a threshold is an area share.
  NoiseCdfTable FoliageCdf;
  // Mixed patches: field 0 decides the share, field 1 the block.
  NoiseFieldDesc MixDesc;
  NoiseField MixFields[2];
  NoiseCdfTable MixCdf;
  bool Underground[BIOME_REGISTRY_SIZE];
  // Per biome and patch slot: slot 0 above, slot 1 below the threshold of
  // patch noise A, slot 2 above that of patch noise B.
  float PatchThreshold[BIOME_REGISTRY_SIZE][MAX_BIOME_SURFACE_PATCHES];
} SurfaceState;

// Width of the signed dither (2u - 1) made from a jitter u in [0, 1).
static const float DITHER_SPAN = 2.0F;

static const uint64_t PATCH_SALTS[2] = {0x5C2FACE000000001ULL,
                                        0x5C2FACE000000002ULL};
#define FOLIAGE_SALT 0x5C2FACE000000003ULL
static const uint64_t MIX_SALTS[2] = {0x5C2FACE000000004ULL,
                                      0x5C2FACE000000005ULL};
#define DITHER_SALT 0x5C2FACED17E20001ULL
#define DITHER_MASK 0xFFFFULL
#define DITHER_SCALE 65536.0F

static SurfaceState *GetSurfaceState(void) {
  static SurfaceState SState;
  return &SState;
}

static void DefinePatchFields(SurfaceState *State) {
  for (int Idx = 0; Idx < 2; Idx++) {
    if (!NoiseFieldDefine(&State->PatchFields[Idx], &State->PatchDesc,
                          PATCH_SALTS[Idx])) {
      LogError("SURFACE: noise field table is full; patch noise samples as 0");
    }
  }
}

static void DefineMixFields(SurfaceState *State) {
  for (int Idx = 0; Idx < 2; Idx++) {
    if (!NoiseFieldDefine(&State->MixFields[Idx], &State->MixDesc,
                          MIX_SALTS[Idx])) {
      LogError("SURFACE: noise field table is full; mix noise samples as 0");
    }
  }
}

static void DefineFoliageField(SurfaceState *State) {
  if (!NoiseFieldDefine(&State->FoliageField, &State->FoliageDesc,
                        FOLIAGE_SALT)) {
    LogError("SURFACE: noise field table is full; foliage noise samples as 0");
  }
}

void InitSurfaceRules(void) {
  const int PATCH_WAVELENGTH = 32;
  const int FOLIAGE_WAVELENGTH = 384;
  const int FOLIAGE_OCTAVES = 3;
  const int MIX_WAVELENGTH = 10;
  SurfaceState *State = GetSurfaceState();
  State->Loaded = false;
  State->SnowBlockId = -1;
  State->ShoreSlopeBlockId = -1;
  State->SandBlockId = -1;
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  Desc.Kind = NOISE_KIND_GRADIENT;
  Desc.Fractal = NOISE_FRACTAL_FBM;
  Desc.Octaves = 2;
  Desc.Wavelength = PATCH_WAVELENGTH;
  State->PatchDesc = Desc;
  State->PatchFields[0] = NOISE_FIELD_INVALID;
  State->PatchFields[1] = NOISE_FIELD_INVALID;
  DefinePatchFields(State);
  Desc.Wavelength = MIX_WAVELENGTH;
  State->MixDesc = Desc;
  State->MixFields[0] = NOISE_FIELD_INVALID;
  State->MixFields[1] = NOISE_FIELD_INVALID;
  DefineMixFields(State);
  Desc.Octaves = FOLIAGE_OCTAVES;
  Desc.Wavelength = FOLIAGE_WAVELENGTH;
  State->FoliageDesc = Desc;
  State->FoliageField = NOISE_FIELD_INVALID;
  DefineFoliageField(State);
}

static float ReadNumber(const cJSON *Object, const char *Key, float Fallback) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  return (cJSON_IsNumber(Item) != 0) ? (float)Item->valuedouble : Fallback;
}

static int ReadBlock(const cJSON *Object, const char *Key, const char *Fallback,
                     const char *FilePath) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  const char *Name = (cJSON_IsString(Item) != 0) ? Item->valuestring : Fallback;
  int BlockId = GetBlockIdByName(Name);
  if (BlockId < 0) {
    LogError("SURFACE: %s: block '%s' is not loaded", FilePath, Name);
  }
  return BlockId;
}

static void ParseParams(const cJSON *Json, SurfaceParams *Out) {
  const cJSON *Soil = cJSON_GetObjectItemCaseSensitive(Json, "soil");
  const cJSON *Snow = cJSON_GetObjectItemCaseSensitive(Json, "snow");
  const cJSON *Shore = cJSON_GetObjectItemCaseSensitive(Json, "shore");
  const cJSON *Mountain = cJSON_GetObjectItemCaseSensitive(Json, "mountain");
  const cJSON *Foliage = cJSON_GetObjectItemCaseSensitive(Json, "foliage");
  const cJSON *Treeline = cJSON_GetObjectItemCaseSensitive(Json, "treeline");
  *Out = (SurfaceParams){
      .SoilJitter = ReadNumber(Soil, "jitter", 0.0F),
      .SoilMountain = ReadNumber(Soil, "mountain", 0.0F),
      .SoilSlope = ReadNumber(Soil, "slope", 0.0F),
      .SoilRidge = ReadNumber(Soil, "ridge", 0.0F),
      .SoilFloorSlope = ReadNumber(Soil, "floorSlope", 0.0F),
      .SoilFloorLowland = ReadNumber(Soil, "floorLowland", 0.0F),
      .MountainStart = ReadNumber(Mountain, "start", 0.0F),
      .MountainFull = ReadNumber(Mountain, "full", 0.0F),
      .SnowLine = ReadNumber(Snow, "line", 0.0F),
      .SnowMountainLine = ReadNumber(Snow, "mountainLine", 0.0F),
      .SnowCore = ReadNumber(Snow, "core", 0.0F),
      .SnowCoreKeep = ReadNumber(Snow, "coreKeep", 1.0F),
      .SnowGully = ReadNumber(Snow, "gully", 0.0F),
      .SnowRidge = ReadNumber(Snow, "ridge", 0.0F),
      .SnowHollow = ReadNumber(Snow, "hollow", 0.0F),
      .SnowHollowMax = ReadNumber(Snow, "hollowMax", 0.0F),
      .SnowSteepHollow = ReadNumber(Snow, "steepHollow", FLT_MAX),
      .SnowCouloirSlope = ReadNumber(Snow, "couloirSlope", 0.0F),
      .SnowSlopeStart = ReadNumber(Snow, "slopeStart", 0.0F),
      .SnowSlope = ReadNumber(Snow, "slope", 0.0F),
      .SnowMaxSlope = ReadNumber(Snow, "maxSlope", 0.0F),
      .SnowDither = ReadNumber(Snow, "dither", 0.0F),
      .ShoreCoast = ReadNumber(Shore, "coast", 0.0F),
      .ShoreLow = ReadNumber(Shore, "low", 0.0F),
      .ShoreHigh = ReadNumber(Shore, "high", 0.0F),
      .ShoreSlope = ReadNumber(Shore, "slope", 0.0F),
      .BankLow = ReadNumber(Shore, "bankLow", 0.0F),
      .BankHigh = ReadNumber(Shore, "bankHigh", 0.0F),
      .PatchDither = ReadNumber(Json, "patchDither", 0.0F),
      .FoliageRamp = ReadNumber(Foliage, "ramp", 0.0F),
      .FoliageMountain = ReadNumber(Foliage, "mountain", 0.0F),
      .FoliageEdge = ReadNumber(Foliage, "edge", 0.0F),
      .TreeSlopeFade = ReadNumber(Foliage, "slopeFade", 1.0F),
      .TreelineStart = ReadNumber(Treeline, "start", 0.0F),
      .TreelineFull = ReadNumber(Treeline, "full", 0.0F),
      .TreelineMargin = ReadNumber(Treeline, "margin", 0.0F)};
}

// Sampling of the value distributions the shares are read through.
static NoiseCdfSampling ShareSampling(void) {
  const int CDF_SEEDS = 4;
  const int CDF_SAMPLES = 16384;
  const int64_t CDF_SPAN = 1 << 20;
  return (NoiseCdfSampling){.FirstSeed = 1,
                            .Seeds = CDF_SEEDS,
                            .SamplesPerSeed = CDF_SAMPLES,
                            .Span = CDF_SPAN};
}

// Patch thresholds from each biome's declared shares, through the patch
// noise's value distribution.
static bool BuildPatchThresholds(SurfaceState *State) {
  NoiseCdfSampling Sampling = ShareSampling();
  NoiseCdfTable *Table = (NoiseCdfTable *)malloc(sizeof(NoiseCdfTable));
  if (Table == NULL || !NoiseCdfBuild(Table, &State->PatchDesc, &Sampling)) {
    free(Table);
    return false;
  }
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    const BiomeType *Biome = GetBiomeDef(Id);
    State->Underground[Id] =
        Biome->Id == Id && strcmp(Biome->Family, "underground") == 0;
    for (int Slot = 0; Slot < MAX_BIOME_SURFACE_PATCHES; Slot++) {
      float Share = (Biome->Id == Id && Slot < Biome->PatchCount)
                        ? Biome->Patches[Slot].Coverage
                        : 0.0F;
      // Slot 1 takes the low tail of noise A, the others the high tail.
      double Quantile = (Slot == 1) ? (double)Share : 1.0 - (double)Share;
      State->PatchThreshold[Id][Slot] =
          (float)NoiseCdfQuantile(Table, Quantile);
    }
  }
  free(Table);
  return true;
}

void LoadSurfaceRules(const char *FilePath) {
  SurfaceState *State = GetSurfaceState();
  State->Loaded = false;
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogError("SURFACE: could not read %s; the palette stays per biome",
             FilePath);
    return;
  }
  ParseParams(Json, &State->Params);
  const cJSON *Noise = cJSON_GetObjectItemCaseSensitive(Json, "patchNoise");
  if (cJSON_IsObject(Noise) != 0) {
    ReadNoiseFieldDesc(Noise, &State->PatchDesc, FilePath);
    DefinePatchFields(State);
  }
  const cJSON *Mix = cJSON_GetObjectItemCaseSensitive(Json, "mixNoise");
  if (cJSON_IsObject(Mix) != 0) {
    ReadNoiseFieldDesc(Mix, &State->MixDesc, FilePath);
    DefineMixFields(State);
  }
  const cJSON *Foliage = cJSON_GetObjectItemCaseSensitive(
      cJSON_GetObjectItemCaseSensitive(Json, "foliage"), "noise");
  if (cJSON_IsObject(Foliage) != 0) {
    ReadNoiseFieldDesc(Foliage, &State->FoliageDesc, FilePath);
    DefineFoliageField(State);
  }
  State->SnowBlockId = ReadBlock(Json, "snowBlock", "snow_block", FilePath);
  State->ShoreSlopeBlockId =
      ReadBlock(Json, "shoreSlopeBlock", "gravel", FilePath);
  State->SandBlockId = ReadBlock(Json, "bankBlock", "Sand", FilePath);
  cJSON_Delete(Json);
  NoiseCdfSampling Sampling = ShareSampling();
  if (State->SnowBlockId < 0 || State->ShoreSlopeBlockId < 0 ||
      State->SandBlockId < 0 || !BuildPatchThresholds(State) ||
      !NoiseCdfBuild(&State->FoliageCdf, &State->FoliageDesc, &Sampling) ||
      !NoiseCdfBuild(&State->MixCdf, &State->MixDesc, &Sampling)) {
    LogError("SURFACE: %s rejected; the palette stays per biome", FilePath);
    return;
  }
  State->Loaded = true;
}

SurfaceCorner SurfaceCornerAt(const ColumnShape *Shape, int X, int Z,
                              uint64_t Seed) {
  const SurfaceState *State = GetSurfaceState();
  return (SurfaceCorner){
      .Base = Shape->Base,
      .Ridge = Shape->Ridge,
      .Mountain = Shape->Mountain,
      .PatchA =
          (float)NoiseSampleGrad2D(State->PatchFields[0], Seed, X, Z, 0.0, 0.0)
              .Value,
      .PatchB =
          (float)NoiseSampleGrad2D(State->PatchFields[1], Seed, X, Z, 0.0, 0.0)
              .Value};
}

int SurfaceCellBed(const float Water[4], const int Bed[4], int CellWater) {
  for (int Corner = 0; Corner < 4; Corner++) {
    if ((int)floorf(Water[Corner]) == CellWater) {
      return Bed[Corner];
    }
  }
  return RIVER_BED_NONE;
}

static float DitherUnit(uint64_t Hash, unsigned Index) {
  const unsigned BITS = 16U;
  return (float)((Hash >> (BITS * Index)) & DITHER_MASK) / DITHER_SCALE;
}

SurfaceColumn SurfaceColumnFromCorners(const SurfaceCorner Corners[4], float Fx,
                                       float Fz, const BiomeClimate *Climate,
                                       int Bed, int X, int Z, uint64_t Seed) {
  const unsigned HALF_BITS = 32U;
  const SurfaceCorner *C = Corners;
  float Gx = (((1.0F - Fz) * (C[1].Base - C[0].Base)) +
              (Fz * (C[3].Base - C[2].Base))) /
             (float)SHAPE_LATTICE_STEP;
  float Gz = (((1.0F - Fx) * (C[2].Base - C[0].Base)) +
              (Fx * (C[3].Base - C[1].Base))) /
             (float)SHAPE_LATTICE_STEP;
  uint64_t Key = ((uint64_t)(uint32_t)X << HALF_BITS) | (uint64_t)(uint32_t)Z;
  uint64_t Hash = SplitMix64(Key ^ Seed ^ DITHER_SALT);
  return (SurfaceColumn){
      .Slope = sqrtf((Gx * Gx) + (Gz * Gz)),
      .Base = ShapeBilinear(C[0].Base, C[1].Base, C[2].Base, C[3].Base, Fx, Fz),
      .Ridge =
          ShapeBilinear(C[0].Ridge, C[1].Ridge, C[2].Ridge, C[3].Ridge, Fx, Fz),
      .Mountain = ShapeBilinear(C[0].Mountain, C[1].Mountain, C[2].Mountain,
                                C[3].Mountain, Fx, Fz),
      .PatchA = ShapeBilinear(C[0].PatchA, C[1].PatchA, C[2].PatchA,
                              C[3].PatchA, Fx, Fz),
      .PatchB = ShapeBilinear(C[0].PatchB, C[1].PatchB, C[2].PatchB,
                              C[3].PatchB, Fx, Fz),
      .Temperature = Climate->Axes[CLIMATE_TEMPERATURE],
      .Elevation = Climate->Axes[CLIMATE_ELEVATION],
      .Coast = Climate->Axes[CLIMATE_COAST],
      .SoilJitter = DitherUnit(Hash, 0U),
      .SnowJitter = DitherUnit(Hash, 1U),
      .ShoreJitter = DitherUnit(Hash, 2U),
      .PatchJitter = DitherUnit(Hash, 3U),
      .Bed = Bed,
      .X = X,
      .Z = Z,
      .Seed = Seed};
}

static int FloorToStep(int Value) {
  int Quotient = Value / SHAPE_LATTICE_STEP;
  if ((Value % SHAPE_LATTICE_STEP != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient * SHAPE_LATTICE_STEP;
}

SurfaceColumn SurfaceColumnSample(int X, int Z, uint64_t Seed,
                                  const BiomeClimate *Climate) {
  int X0 = FloorToStep(X);
  int Z0 = FloorToStep(Z);
  SurfaceCorner Corners[4];
  float Water[4];
  int Bed[4];
  for (int Corner = 0; Corner < 4; Corner++) {
    int Cx = X0 + ((Corner & 1) * SHAPE_LATTICE_STEP);
    int Cz = Z0 + ((Corner >> 1) * SHAPE_LATTICE_STEP);
    ColumnShape Shape = EvaluateColumnShape(Cx, Cz, Seed);
    Corners[Corner] = SurfaceCornerAt(&Shape, Cx, Cz, Seed);
    Water[Corner] = Shape.WaterLevel;
    Bed[Corner] = Shape.Bed;
  }
  int CellWater =
      ColumnWaterLevelFromCorners(Water[0], Water[1], Water[2], Water[3]);
  float Fx = (float)(X - X0) / (float)SHAPE_LATTICE_STEP;
  float Fz = (float)(Z - Z0) / (float)SHAPE_LATTICE_STEP;
  return SurfaceColumnFromCorners(Corners, Fx, Fz, Climate,
                                  SurfaceCellBed(Water, Bed, CellWater), X, Z,
                                  Seed);
}

// 0 at or below Low, 1 at or above High, a smooth step between; a step at
// Low when the edges coincide.
static float SmoothStep(float Low, float High, float Value) {
  const float THREE = 3.0F;
  const float TWO = 2.0F;
  if (Value <= Low) {
    return 0.0F;
  }
  if (Value >= High) {
    return 1.0F;
  }
  float Unit = (Value - Low) / (High - Low);
  return Unit * Unit * (THREE - (TWO * Unit));
}

static float MountainFactor(const SurfaceParams *P,
                            const SurfaceColumn *Column) {
  return SmoothStep(P->MountainStart, P->MountainFull, Column->Mountain);
}

static int SoilDepth(const SurfaceParams *P, const BiomeType *Biome,
                     const SurfaceColumn *Column, float BlockSlope) {
  float RidgeScale = fmaxf(0.0F, 1.0F + (P->SoilRidge * Column->Ridge));
  float Slope = fmaxf(Column->Slope, BlockSlope);
  float Depth = (float)(Biome->SubsurfaceDepth + 1) -
                (P->SoilJitter * Column->SoilJitter) -
                (P->SoilMountain * Column->Mountain) -
                (P->SoilSlope * Slope * Slope * RidgeScale);
  int Soil = (int)floorf(Depth);
  float FloorSlope =
      P->SoilFloorLowland + ((P->SoilFloorSlope - P->SoilFloorLowland) *
                             MountainFactor(P, Column));
  int Floor = (Slope < FloorSlope && Biome->SubsurfaceDepth > 0) ? 1 : 0;
  if (Soil < Floor) {
    return Floor;
  }
  return (Soil > Biome->SubsurfaceDepth) ? Biome->SubsurfaceDepth : Soil;
}

// The cell temperature moved by the lapse to the block's height.
static float TemperatureAt(const SurfaceColumn *Column, int SurfaceY) {
  return Column->Temperature + ClimateLapseDrop(Column->Elevation) -
         ClimateLapseDrop((float)SurfaceY);
}

// Slope is the ground's slope there: the steeper of the lattice and the block.
static bool SnowAt(const SurfaceParams *P, const BiomeType *Biome,
                   const SurfaceColumn *Column, int SurfaceY, float Slope) {
  if (Slope >= P->SnowMaxSlope) {
    return false;
  }
  float Temperature = TemperatureAt(Column, SurfaceY);
  float Mountain = fmaxf(MountainFactor(P, Column), Biome->SnowMountain);
  float Margin =
      P->SnowLine + (P->SnowMountainLine * Mountain) - Temperature;
  float Hollow = fminf(fmaxf(Column->Base - (float)SurfaceY, -P->SnowHollowMax),
                       P->SnowHollowMax);
  float Relief = (P->SnowHollow * Hollow) +
                 (P->SnowGully * fmaxf(0.0F, -Column->Ridge)) +
                 (P->SnowDither * ((DITHER_SPAN * Column->SnowJitter) - 1.0F));
  float Warmth = (P->SnowRidge * fmaxf(0.0F, Column->Ridge)) +
                 (P->SnowSlope * fmaxf(0.0F, Slope - P->SnowSlopeStart));
  float Fade = 1.0F - ((1.0F - P->SnowCoreKeep) *
                       SmoothStep(0.0F, P->SnowCore, Margin));
  return Margin + (Mountain * Relief) - (Fade * Warmth) > 0.0F;
}

static float MixUnit(const SurfaceState *State, int Field,
                     const SurfaceColumn *Column) {
  double Value = NoiseSampleGrad2D(State->MixFields[Field], Column->Seed,
                                   Column->X, Column->Z, 0.0, 0.0)
                     .Value;
  return (float)NoiseCdfToUniform(&State->MixCdf, Value);
}

// A mixed patch's block at the column, or -1 outside its share.
static int MixedPatchBlock(const SurfaceState *State,
                           const BiomeSurfacePatch *Patch,
                           const SurfaceColumn *Column) {
  if (MixUnit(State, 0, Column) <= 1.0F - Patch->Coverage) {
    return -1;
  }
  int Total = Patch->MixWeights[Patch->MixCount - 1];
  int Pick = (int)(MixUnit(State, 1, Column) * (float)Total);
  for (int Idx = 0; Idx < Patch->MixCount - 1; Idx++) {
    if (Pick < Patch->MixWeights[Idx]) {
      return Patch->MixIds[Idx];
    }
  }
  return Patch->MixIds[Patch->MixCount - 1];
}

// The patch block at the column, or Plain outside every patch.
static int PatchBlock(const SurfaceState *State, const BiomeType *Biome,
                      const SurfaceColumn *Column, int Plain) {
  float Dither =
      State->Params.PatchDither * ((DITHER_SPAN * Column->PatchJitter) - 1.0F);
  const float *Threshold = State->PatchThreshold[Biome->Id];
  for (int Slot = 0; Slot < Biome->PatchCount; Slot++) {
    const BiomeSurfacePatch *Patch = &Biome->Patches[Slot];
    if (Patch->MixCount > 0) {
      int Mixed = MixedPatchBlock(State, Patch, Column);
      if (Mixed >= 0) {
        return Mixed;
      }
      continue;
    }
    bool Inside = false;
    switch (Slot) {
    case 0:
      Inside = Column->PatchA + Dither > Threshold[0];
      break;
    case 1:
      Inside = Column->PatchA + Dither < Threshold[1];
      break;
    default:
      Inside = Column->PatchB + Dither > Threshold[2];
      break;
    }
    if (Inside) {
      return Patch->BlockId;
    }
  }
  return Plain;
}

// The shore block of a dry surface block Height blocks above its water, or
// -1 off the shore.
static int ShoreBlock(const SurfaceState *State, const BiomeType *Biome,
                      const SurfaceColumn *Column, int Height, int WaterLevel) {
  const SurfaceParams *P = &State->Params;
  if (WaterLevel == SEA_LEVEL) {
    float Band =
        P->ShoreLow + ((P->ShoreHigh - P->ShoreLow) * Column->ShoreJitter);
    if (Column->Coast >= P->ShoreCoast || (float)Height > Band) {
      return -1;
    }
    return (Column->Slope >= P->ShoreSlope) ? State->ShoreSlopeBlockId
                                            : Biome->UnderwaterBlockId;
  }
  float Band = P->BankLow + ((P->BankHigh - P->BankLow) * Column->ShoreJitter);
  if ((float)Height > Band || Column->Slope >= P->ShoreSlope) {
    return -1;
  }
  return (Column->Bed != RIVER_BED_NONE)
             ? (int)TerrainRiverBedBlock(Column->Bed)
             : State->SandBlockId;
}

int SurfaceRuleWetBlock(const BiomeType *Biome, float Slope) {
  const SurfaceState *State = GetSurfaceState();
  if (!State->Loaded || State->Underground[Biome->Id]) {
    return SURFACE_RULE_DEFAULT;
  }
  return (Slope > GetBiomeParams()->SteepSlope) ? SURFACE_RULE_ROCK
                                                : SURFACE_RULE_DEFAULT;
}

int SurfaceRuleBlock(const BiomeType *Biome, const SurfaceColumn *Column,
                     int Depth, int GlobalY, int WaterLevel, float Slope) {
  const SurfaceState *State = GetSurfaceState();
  if (!State->Loaded || State->Underground[Biome->Id]) {
    return SURFACE_RULE_DEFAULT;
  }
  const SurfaceParams *P = &State->Params;
  int SurfaceY = GlobalY + Depth;
  bool Dry = SurfaceY > WaterLevel + 1;
  if (Slope > GetBiomeParams()->SteepSlope) {
    bool Couloir = Dry && Depth == 0 && Slope < P->SnowCouloirSlope &&
                   Column->Base - (float)SurfaceY >= P->SnowSteepHollow &&
                   SnowAt(P, Biome, Column, SurfaceY, Column->Slope);
    return Couloir ? State->SnowBlockId : SURFACE_RULE_ROCK;
  }
  if (!Dry) {
    // Only a floor with water over it on a plain bed takes underwater patches.
    bool Floor = Depth == 0 && SurfaceY < WaterLevel &&
                 Column->Bed == RIVER_BED_NONE && Biome->UnderwaterPatches;
    return Floor ? PatchBlock(State, Biome, Column, SURFACE_RULE_DEFAULT)
                 : SURFACE_RULE_DEFAULT;
  }
  int Soil = SoilDepth(P, Biome, Column, Slope);
  if (Depth > 0) {
    return (Depth >= Soil) ? SURFACE_RULE_ROCK : Biome->SubsurfaceBlockId;
  }
  if (SnowAt(P, Biome, Column, SurfaceY, fmaxf(Column->Slope, Slope))) {
    return State->SnowBlockId;
  }
  int Shore =
      ShoreBlock(State, Biome, Column, SurfaceY - WaterLevel, WaterLevel);
  if (Shore >= 0) {
    return Shore;
  }
  if (Soil == 0) {
    return SURFACE_RULE_ROCK;
  }
  return Biome->UnderwaterPatches
             ? Biome->SurfaceBlockId
             : PatchBlock(State, Biome, Column, Biome->SurfaceBlockId);
}

bool SurfaceIsPatchBlock(const BiomeType *Biome, int BlockId) {
  for (int Slot = 0; Slot < Biome->PatchCount; Slot++) {
    const BiomeSurfacePatch *Patch = &Biome->Patches[Slot];
    if (Patch->BlockId == BlockId) {
      return true;
    }
    for (int Idx = 0; Idx < Patch->MixCount; Idx++) {
      if (Patch->MixIds[Idx] == BlockId) {
        return true;
      }
    }
  }
  return false;
}

int SurfaceSnowBlockId(void) { return GetSurfaceState()->SnowBlockId; }

float SurfaceFoliage(int X, int Z, uint64_t Seed) {
  const SurfaceState *State = GetSurfaceState();
  double Value =
      NoiseSampleGrad2D(State->FoliageField, Seed, X, Z, 0.0, 0.0).Value;
  return (float)NoiseCdfToUniform(&State->FoliageCdf, Value);
}

FloraZone SurfaceFloraZone(const BiomeType *Biome, float Foliage,
                           float Mountain) {
  const SurfaceState *State = GetSurfaceState();
  if (!Biome->HasForest || !State->Loaded) {
    return FLORA_ZONE_ANY;
  }
  const SurfaceParams *P = &State->Params;
  float Inside = Foliage - (P->FoliageMountain * Mountain) -
                 (1.0F - Biome->ForestShare);
  if (Inside > P->FoliageEdge) {
    return FLORA_ZONE_FOREST;
  }
  return (Inside < -P->FoliageEdge) ? FLORA_ZONE_CLEARING : FLORA_ZONE_EDGE;
}

float SurfaceTreeDensity(const BiomeType *Biome, const SurfaceColumn *Column,
                         int X, int Z, uint64_t Seed) {
  const float HALF = 0.5F;
  if (Biome->TreeWeight <= 0) {
    return 0.0F;
  }
  const SurfaceState *State = GetSurfaceState();
  if (!Biome->HasForest || !State->Loaded) {
    return Biome->StructureDensity * (float)Biome->TreeWeight /
           (float)Biome->StructureTotalWeight;
  }
  const SurfaceParams *P = &State->Params;
  float Foliage =
      SurfaceFoliage(X, Z, Seed) - (P->FoliageMountain * Column->Mountain);
  float Edge = 1.0F - Biome->ForestShare;
  float Forest = SmoothStep(Edge - (HALF * P->FoliageRamp),
                            Edge + (HALF * P->FoliageRamp), Foliage);
  return Biome->ClearingDensity +
         ((Biome->ForestDensity - Biome->ClearingDensity) * Forest);
}

float SurfaceTreeKeep(const BiomeType *Biome, const SurfaceColumn *Column,
                      int SurfaceY, int WaterLevel, float Slope) {
  if (Column->Slope > Biome->TreeMaxSlope ||
      Slope > GetBiomeParams()->SteepSlope) {
    return 0.0F;
  }
  const SurfaceState *State = GetSurfaceState();
  if (!State->Loaded || State->Underground[Biome->Id]) {
    return 1.0F;
  }
  int Block = SurfaceRuleBlock(Biome, Column, 0, SurfaceY, WaterLevel, Slope);
  if (Block == SURFACE_RULE_ROCK) {
    return 0.0F;
  }
  // The mountainness alone, without the biome's snow floor: a snowy forest
  // off the mountains keeps its trees.
  const SurfaceParams *P = &State->Params;
  float Mountain =
      SmoothStep(P->TreelineStart, P->TreelineFull, Column->Mountain);
  float Thin = 1.0F;
  if (Block != State->SnowBlockId) {
    float Line =
        P->SnowLine + (P->SnowMountainLine * MountainFactor(P, Column));
    Thin = SmoothStep(0.0F, P->TreelineMargin,
                      Line + P->TreelineMargin - TemperatureAt(Column, SurfaceY));
  }
  float Hillside = SmoothStep(P->TreeSlopeFade * Biome->TreeMaxSlope,
                              Biome->TreeMaxSlope, fmaxf(Column->Slope, Slope));
  return (1.0F - Hillside) * (1.0F - (Mountain * Thin));
}

bool SurfaceTreeGround(const BiomeType *Biome, const SurfaceColumn *Column,
                       int SurfaceY, int WaterLevel, float Slope, float Roll) {
  return Roll < SurfaceTreeKeep(Biome, Column, SurfaceY, WaterLevel, Slope);
}
