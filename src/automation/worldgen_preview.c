#include "automation/worldgen_preview.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "persistence/world_save.h"
#include "platform/os_limits.h"
#include "platform/platform.h"
#include "third_party/cJSON.h"
#include "third_party/png_write.h"
#include "world/biome.h"
#include "world/cave_fields.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/climate.h"
#include "world/feature.h"
#include "world/prefab.h"
#include "world/relief.h"
#include "world/rivers.h"
#include "world/shape_modifiers.h"
#include "world/stone_filler.h"
#include "world/surface.h"
#include "world/terrain_shape.h"
#include "world/worldgen_column_cache.h"
#include "world/worldgen_strata.h"
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  RGB_CHANNELS = 3,
  DEFAULT_BEDROCK_FLOOR = -516,
  LAND_SHADE_MIN = 40,
  LAND_SHADE_RANGE = 215,
  HASH_COLOR_FLOOR = 64,
  HASH_COLOR_RANGE = 192,
  BITS_PER_BYTE = 8
};

typedef struct {
  unsigned char R;
  unsigned char G;
  unsigned char B;
} PreviewColor;

// Fixed colors for the blocks a slice is mostly made of, so the layout reads at
// a glance; every other block gets a stable color hashed from its id.
typedef struct {
  int StoneId;
  int WaterId;
  int BedrockId;
  int GrassId;
  int DirtId;
  int SandId;
  int LavaId;
  int DeepslateId;
} PreviewPalette;

enum {
  CAVE_BAND_HEIGHT = 64,
  CAVE_BAND_COUNT = 9
};

typedef struct {
  int AirCubes;
  int SolidCubes;
  int MixedCubes;
  int GeneratedCubes;
  double GenerationSeconds;
  double AirSeconds;
  double SolidSeconds;
  double MixedSeconds;
  // Biome map plus terrain, without the structure and flora passes.
  double TerrainSeconds;
  double MixedTerrainSeconds;
  bool BedrockFloorComplete;
  int SolidAboveCeiling;
  // Per 64-block band from the overworld floor up to sea level: positions
  // deeper than the cave shell below the preliminary surface, and how many of
  // them are open (air, water, or lava).
  int CaveBandTotal[CAVE_BAND_COUNT];
  int CaveBandOpen[CAVE_BAND_COUNT];
  int CaveBandMinY;
  int WaterBlocks;
  // Water below the ocean band: flooded caves.
  int CaveWaterBlocks;
  int LavaBlocks;
  int DeepslateBlocks;
  int PocketBlocks;
  // Blocks the structure and flora passes changed in the slice cubes.
  int StructureBlocks;
  int FloraBlocks;
  int OreBlocks[FILLER_MAX_ORE_KINDS];
} SliceStats;

static int FloorDiv(int Numerator, int Denominator) {
  int Quotient = Numerator / Denominator;
  if ((Numerator % Denominator != 0) && ((Numerator < 0) != (Denominator < 0))) {
    Quotient--;
  }
  return Quotient;
}

static void SetError(char *Error, int ErrorSize, const char *Reason,
                     const char *Detail) {
  if (Error == (char *)0 || ErrorSize <= 0) {
    return;
  }
  (void)snprintf(Error, (size_t)ErrorSize, "%s%s", Reason, Detail);
}

static PreviewColor HashColor(uint64_t Value) {
  uint64_t Hash = SplitMix64(Value);
  PreviewColor Color = {
      (unsigned char)(HASH_COLOR_FLOOR + (int)(Hash % HASH_COLOR_RANGE)),
      (unsigned char)(HASH_COLOR_FLOOR +
                      (int)((Hash >> BITS_PER_BYTE) % HASH_COLOR_RANGE)),
      (unsigned char)(HASH_COLOR_FLOOR +
                      (int)((Hash >> (2 * BITS_PER_BYTE)) % HASH_COLOR_RANGE))};
  return Color;
}

static PreviewColor BlockColor(const PreviewPalette *Palette, int BlockId) {
  const PreviewColor SKY = {150, 200, 255};
  const PreviewColor STONE = {125, 125, 125};
  const PreviewColor WATER = {40, 80, 200};
  const PreviewColor BEDROCK = {30, 30, 30};
  const PreviewColor GRASS = {90, 160, 60};
  const PreviewColor DIRT = {130, 90, 50};
  const PreviewColor SAND = {220, 210, 150};
  const PreviewColor LAVA = {230, 90, 20};
  const PreviewColor DEEPSLATE = {70, 70, 82};

  if (BlockId == 0) {
    return SKY;
  }
  if (BlockId == Palette->StoneId) {
    return STONE;
  }
  if (BlockId == Palette->WaterId) {
    return WATER;
  }
  if (BlockId == Palette->BedrockId) {
    return BEDROCK;
  }
  if (BlockId == Palette->GrassId) {
    return GRASS;
  }
  if (BlockId == Palette->DirtId) {
    return DIRT;
  }
  if (BlockId == Palette->LavaId) {
    return LAVA;
  }
  if (BlockId == Palette->DeepslateId) {
    return DEEPSLATE;
  }
  if (BlockId == Palette->SandId) {
    return SAND;
  }
  return HashColor((uint64_t)(uint32_t)BlockId);
}

static void PutPixel(unsigned char *Pixels, int Width, int X, int Y,
                     PreviewColor Color) {
  size_t Offset = (((size_t)Y * (size_t)Width) + (size_t)X) * RGB_CHANNELS;
  Pixels[Offset] = Color.R;
  Pixels[Offset + 1] = Color.G;
  Pixels[Offset + 2] = Color.B;
}

static bool WritePng(const char *OutDir, const char *Name, const char *Suffix,
                     int Width, int Height, const unsigned char *Pixels) {
  char Path[FILEIO_MAX_PATH];
  int Written =
      snprintf(Path, sizeof(Path), "%s/%s_%s.png", OutDir, Name, Suffix);
  if (Written < 0 || (size_t)Written >= sizeof(Path)) {
    return false;
  }
  return StbWritePng(Path, Width, Height, RGB_CHANNELS, Pixels,
                     Width * RGB_CHANNELS);
}

// The biome's declared preview color, or a stable hash color when it has none.
static PreviewColor BiomePreviewColor(int BiomeId) {
  Color8 Declared = GetBiomeDef(BiomeId)->PreviewColor;
  if (Declared.A == 0) {
    return HashColor((uint64_t)BiomeId);
  }
  return (PreviewColor){Declared.R, Declared.G, Declared.B};
}

// Height and biome maps come from the pure samplers: they are 2D by definition
// and need no chunk.
static bool WriteSurfaceMaps(const char *OutDir, const char *Name, int OriginX,
                             int OriginZ, int Size, int *SurfaceMin,
                             int *SurfaceMax) {
  uint64_t Seed = GetWorldSeed();
  size_t Count = (size_t)Size * (size_t)Size;
  int *Surfaces = (int *)malloc(Count * sizeof(int));
  unsigned char *Height = (unsigned char *)malloc(Count * RGB_CHANNELS);
  unsigned char *Biomes = (unsigned char *)malloc(Count * RGB_CHANNELS);
  bool Ok = (Surfaces != NULL) && (Height != NULL) && (Biomes != NULL);

  if (Ok) {
    int LandMin = 0;
    int LandMax = 0;
    bool AnyLand = false;
    for (int Pz = 0; Pz < Size; Pz++) {
      for (int Px = 0; Px < Size; Px++) {
        int Surface = GetPreliminarySurface(OriginX + Px, OriginZ + Pz, Seed);
        Surfaces[((size_t)Pz * (size_t)Size) + (size_t)Px] = Surface;
        if (Px == 0 && Pz == 0) {
          *SurfaceMin = Surface;
          *SurfaceMax = Surface;
        }
        *SurfaceMin = (Surface < *SurfaceMin) ? Surface : *SurfaceMin;
        *SurfaceMax = (Surface > *SurfaceMax) ? Surface : *SurfaceMax;
        if (Surface > SEA_LEVEL) {
          LandMin = (!AnyLand || Surface < LandMin) ? Surface : LandMin;
          LandMax = (!AnyLand || Surface > LandMax) ? Surface : LandMax;
          AnyLand = true;
        }
      }
    }

    int LandSpan = (LandMax > LandMin) ? (LandMax - LandMin) : 1;
    for (int Pz = 0; Pz < Size; Pz++) {
      for (int Px = 0; Px < Size; Px++) {
        int Surface = Surfaces[((size_t)Pz * (size_t)Size) + (size_t)Px];
        PreviewColor Shade;
        if (Surface > SEA_LEVEL) {
          int Value =
              LAND_SHADE_MIN + ((Surface - LandMin) * LAND_SHADE_RANGE / LandSpan);
          Shade = (PreviewColor){(unsigned char)Value, (unsigned char)Value,
                                 (unsigned char)Value};
        } else {
          const PreviewColor SEA = {20, 60, 160};
          Shade = SEA;
        }
        PutPixel(Height, Size, Px, Pz, Shade);

        int BiomeId =
            SampleBiomeAt(OriginX + Px, Surface, OriginZ + Pz, Seed, NULL);
        PutPixel(Biomes, Size, Px, Pz, BiomePreviewColor(BiomeId));
      }
    }

    Ok = WritePng(OutDir, Name, "height", Size, Size, Height) &&
         WritePng(OutDir, Name, "biome", Size, Size, Biomes);
  }

  free(Surfaces);
  free(Height);
  free(Biomes);
  return Ok;
}

// Classified by content, not by the path generation took, so these counts stay
// comparable whether or not the generator short-circuits a cube.
static void CountCubeClass(const Chunk *Scratch, double Seconds,
                           SliceStats *Stats) {
  if (Scratch->SolidBlockCount == 0) {
    Stats->AirCubes++;
    Stats->AirSeconds += Seconds;
  } else if (Scratch->SolidBlockCount == (int)CHUNK_VOLUME) {
    Stats->SolidCubes++;
    Stats->SolidSeconds += Seconds;
  } else {
    Stats->MixedCubes++;
    Stats->MixedSeconds += Seconds;
  }
}

static int CountChanged(const DenseBlockBuffer *Before, const Chunk *After) {
  int Changed = 0;
  const BlockID *Old = &(*Before)[0][0][0];
  const BlockID *New = &(*After->Blocks)[0][0][0];
  for (size_t Idx = 0; Idx < CHUNK_VOLUME; Idx++) {
    Changed += (Old[Idx] != New[Idx]) ? 1 : 0;
  }
  return Changed;
}

// Generates one scratch cube exactly as a chunk worker would on a fresh
// (not disk-loaded) chunk, and times it.
static void GenerateScratch(Chunk *Scratch, int ChunkX, int ChunkY, int ChunkZ,
                            SliceStats *Stats) {
  Scratch->ChunkX = ChunkX;
  Scratch->ChunkY = ChunkY;
  Scratch->ChunkZ = ChunkZ;

  double Start = PlatformGetTime();
  const ColumnEntry *Column = ColumnCacheLookup(
      GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, GetWorldSeed());
  FillChunkBiomeMap(Scratch, Column);
  GenerateChunkTerrain(Scratch, Column);
  double TerrainEnd = PlatformGetTime();
  // Snapshots between passes are taken outside the timed spans.
  static DenseBlockBuffer SBefore;
  memcpy(SBefore, *Scratch->Blocks, sizeof(SBefore));
  double FeatureStart = PlatformGetTime();
  ColumnCache *Cache = GetColumnCache(COLUMN_CACHE_MAIN_SLOT);
  PlaceChunkFeatures(Scratch, Cache, true);
  double FeatureEnd = PlatformGetTime();
  Stats->StructureBlocks += CountChanged(&SBefore, Scratch);
  memcpy(SBefore, *Scratch->Blocks, sizeof(SBefore));
  double FloraStart = PlatformGetTime();
  // The structure pass may have reused this column's cache slot.
  Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, GetWorldSeed());
  PlaceChunkFlora(Scratch, Column);
  double FloraEnd = PlatformGetTime();
  Stats->FloraBlocks += CountChanged(&SBefore, Scratch);
  double Seconds = (TerrainEnd - Start) + (FeatureEnd - FeatureStart) +
                   (FloraEnd - FloraStart);
  Stats->TerrainSeconds += TerrainEnd - Start;
  if (Scratch->SolidBlockCount != 0 &&
      Scratch->SolidBlockCount != (int)CHUNK_VOLUME) {
    Stats->MixedTerrainSeconds += TerrainEnd - Start;
  }
  Stats->GenerationSeconds += Seconds;
  Stats->GeneratedCubes++;
  CountCubeClass(Scratch, Seconds, Stats);
}

static void ResolvePalette(PreviewPalette *Palette) {
  Palette->StoneId = GetBlockIdByName("Stone");
  Palette->WaterId = GetBlockIdByName("Water");
  Palette->BedrockId = GetBlockIdByName("bedrock");
  Palette->GrassId = GetBlockIdByName("Grass");
  Palette->DirtId = GetBlockIdByName("Dirt");
  Palette->SandId = GetBlockIdByName("Sand");
  Palette->LavaId = GetBlockIdByName("Lava");
  Palette->DeepslateId = GetBlockIdByName("deepslate");
}

static bool WriteSlice(const char *OutDir, const char *Name, int OriginX,
                       int CenterZ, int Size, int FloorY, int CeilingY,
                       SliceStats *Stats) {
  PreviewPalette Palette;
  ResolvePalette(&Palette);

  int Height = CeilingY - FloorY + 1;
  unsigned char *Pixels =
      (unsigned char *)malloc((size_t)Size * (size_t)Height * RGB_CHANNELS);
  Chunk *Scratch = (Chunk *)calloc(1, sizeof(Chunk));
  DenseBlockBuffer *ScratchBlocks =
      (DenseBlockBuffer *)calloc(1, sizeof(DenseBlockBuffer));
  if (Pixels == NULL || Scratch == NULL || ScratchBlocks == NULL) {
    free(Pixels);
    free(Scratch);
    free(ScratchBlocks);
    return false;
  }
  ChunkAttachBuffer(Scratch, ScratchBlocks);

  int ChunkZ = FloorDiv(CenterZ, CHUNK_SIZE);
  int LocalZ = CenterZ - (ChunkZ * CHUNK_SIZE);
  uint64_t Seed = GetWorldSeed();
  int ShellBase = (int)GetCaveParams()->ShellBase;
  int OverworldFloor = FloorY;
  int OverworldTop = 0;
  (void)GetStratumRange(STRATUM_GEN_OVERWORLD, &OverworldFloor, &OverworldTop);
  Stats->CaveBandMinY = OverworldFloor;
  int FirstChunkX = FloorDiv(OriginX, CHUNK_SIZE);
  int LastChunkX = FloorDiv(OriginX + Size - 1, CHUNK_SIZE);
  int FirstChunkY = FloorDiv(FloorY, CHUNK_SIZE);
  int LastChunkY = FloorDiv(CeilingY, CHUNK_SIZE);

  Stats->BedrockFloorComplete = true;
  for (int ChunkX = FirstChunkX; ChunkX <= LastChunkX; ChunkX++) {
    for (int ChunkY = FirstChunkY; ChunkY <= LastChunkY; ChunkY++) {
      GenerateScratch(Scratch, ChunkX, ChunkY, ChunkZ, Stats);

      for (int LocalX = 0; LocalX < CHUNK_SIZE; LocalX++) {
        int Px = (ChunkX * CHUNK_SIZE) + LocalX - OriginX;
        if (Px < 0 || Px >= Size) {
          continue;
        }
        int CaveTop = GetPreliminarySurface((ChunkX * CHUNK_SIZE) + LocalX,
                                            CenterZ, Seed) -
                      ShellBase;
        for (int LocalY = 0; LocalY < CHUNK_SIZE; LocalY++) {
          int GlobalY = (ChunkY * CHUNK_SIZE) + LocalY;
          if (GlobalY < FloorY || GlobalY > CeilingY) {
            continue;
          }
          int BlockId = (int)(*Scratch->Blocks)[LocalX][LocalY][LocalZ];
          if (GlobalY == FloorY && BlockId != Palette.BedrockId) {
            Stats->BedrockFloorComplete = false;
          }
          if (GlobalY >= CeilingY && BlockId != 0) {
            Stats->SolidAboveCeiling++;
          }
          Stats->WaterBlocks += (BlockId == Palette.WaterId) ? 1 : 0;
          Stats->LavaBlocks += (BlockId == Palette.LavaId) ? 1 : 0;
          Stats->DeepslateBlocks += (BlockId == Palette.DeepslateId) ? 1 : 0;
          Stats->PocketBlocks +=
              (BlockId != 0 && FillerIsPocketBlock((BlockID)BlockId)) ? 1 : 0;
          int OreKind = FillerOreKindOf((BlockID)BlockId);
          if (OreKind >= 0) {
            Stats->OreBlocks[OreKind]++;
          }
          Stats->CaveWaterBlocks +=
              (BlockId == Palette.WaterId && GlobalY < CaveTop) ? 1 : 0;
          int Band = (GlobalY - OverworldFloor) / CAVE_BAND_HEIGHT;
          if (GlobalY >= OverworldFloor && GlobalY < CaveTop &&
              GlobalY <= SEA_LEVEL && Band < CAVE_BAND_COUNT) {
            bool Open = BlockId == 0 || BlockId == Palette.WaterId ||
                        BlockId == Palette.LavaId;
            Stats->CaveBandTotal[Band]++;
            Stats->CaveBandOpen[Band] += Open ? 1 : 0;
          }
          PutPixel(Pixels, Size, Px, CeilingY - GlobalY,
                   BlockColor(&Palette, BlockId));
        }
      }
    }
  }

  bool Ok = WritePng(OutDir, Name, "slice", Size, Height, Pixels);
  free(Pixels);
  free(Scratch);
  free(ScratchBlocks);
  return Ok;
}

static void AddCaveSummary(cJSON *Root, const SliceStats *Stats) {
  cJSON *Bands = cJSON_CreateArray();
  for (int Band = 0; Bands != NULL && Band < CAVE_BAND_COUNT; Band++) {
    if (Stats->CaveBandTotal[Band] == 0) {
      continue;
    }
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Entry, "minY",
                            Stats->CaveBandMinY + (Band * CAVE_BAND_HEIGHT));
    cJSON_AddNumberToObject(Entry, "fraction",
                            (double)Stats->CaveBandOpen[Band] /
                                (double)Stats->CaveBandTotal[Band]);
    cJSON_AddItemToArray(Bands, Entry);
  }
  cJSON_AddItemToObject(Root, "caveOpenByBand", Bands);
  cJSON_AddNumberToObject(Root, "waterBlocks", Stats->WaterBlocks);
  cJSON_AddNumberToObject(Root, "caveWaterBlocks", Stats->CaveWaterBlocks);
  cJSON_AddNumberToObject(Root, "lavaBlocks", Stats->LavaBlocks);
  cJSON_AddNumberToObject(Root, "deepslateBlocks", Stats->DeepslateBlocks);
  cJSON_AddNumberToObject(Root, "pocketBlocks", Stats->PocketBlocks);
  cJSON *Ores = cJSON_CreateObject();
  for (int Kind = 0; Ores != NULL && Kind < FillerOreKindCount(); Kind++) {
    cJSON_AddNumberToObject(Ores, FillerOreKindName(Kind),
                            Stats->OreBlocks[Kind]);
  }
  cJSON_AddItemToObject(Root, "oreBlocks", Ores);
  cJSON_AddNumberToObject(Root, "structureBlocks", Stats->StructureBlocks);
  cJSON_AddNumberToObject(Root, "floraBlocks", Stats->FloraBlocks);
}

static double MeanMicros(double Seconds, int Count) {
  const double MICROS_PER_SECOND = 1000000.0;
  return (Count > 0) ? (Seconds * MICROS_PER_SECOND) / (double)Count : 0.0;
}

enum {
  SHAPE_QUANTILE_COUNT = 5
};

static const float SHAPE_QUANTILES[SHAPE_QUANTILE_COUNT] = {0.05F, 0.25F, 0.5F,
                                                            0.75F, 0.95F};
static const char *const SHAPE_COORD_KEYS[SHAPE_COORD_COUNT] = {
    "weirdness", "coast", "relief", "ruggedness", "mountain", "ridge"};

typedef struct {
  float Quantiles[SHAPE_COORD_COUNT][SHAPE_QUANTILE_COUNT];
  float BaseQuantiles[SHAPE_QUANTILE_COUNT];
} ShapeSummary;

static int CompareFloats(const void *Left, const void *Right) {
  float A = *(const float *)Left;
  float B = *(const float *)Right;
  return (A > B) - (A < B);
}

static void FillQuantiles(float *Values, int Count, float *Out) {
  qsort(Values, (size_t)Count, sizeof(float), CompareFloats);
  for (int Idx = 0; Idx < SHAPE_QUANTILE_COUNT; Idx++) {
    int Rank = (int)(SHAPE_QUANTILES[Idx] * (float)(Count - 1));
    Out[Idx] = Values[Rank];
  }
}

// Maps [-1, 1] to [0, 255], clamping outliers.
static unsigned char UnitToByte(float Value) {
  const float BYTE_MAX_F = 255.0F;
  const float HALF = 0.5F;
  float Unit = fminf(fmaxf((Value + 1.0F) * HALF, 0.0F), 1.0F);
  return (unsigned char)(Unit * BYTE_MAX_F);
}

// Shape fields at lattice resolution: red the coast distance (+-4000 blocks),
// green ruggedness, blue mountainness, each mapped to [-1, 1] first. Their quantiles go into the
// statistics, which is what spline locations are tuned against.
static bool WriteShapeMap(const char *OutDir, const char *Name, int OriginX,
                          int OriginZ, int Size, ShapeSummary *Summary) {
  uint64_t Seed = GetWorldSeed();
  int Side = (Size + SHAPE_LATTICE_STEP - 1) / SHAPE_LATTICE_STEP;
  size_t Count = (size_t)Side * (size_t)Side;
  unsigned char *Pixels = (unsigned char *)malloc(Count * RGB_CHANNELS);
  float *Samples = (float *)malloc(Count * sizeof(float) * (SHAPE_COORD_COUNT + 1));
  if (Pixels == NULL || Samples == NULL) {
    free(Pixels);
    free(Samples);
    return false;
  }

  for (int Pz = 0; Pz < Side; Pz++) {
    for (int Px = 0; Px < Side; Px++) {
      int X = OriginX + (Px * SHAPE_LATTICE_STEP);
      int Z = OriginZ + (Pz * SHAPE_LATTICE_STEP);
      ShapeCoords Coords = SampleShapeCoords(X, Z, Seed);
      size_t Cell = ((size_t)Pz * (size_t)Side) + (size_t)Px;
      for (int Coord = 0; Coord < SHAPE_COORD_COUNT; Coord++) {
        Samples[((size_t)Coord * Count) + Cell] = Coords.Values[Coord];
      }
      Samples[((size_t)SHAPE_COORD_COUNT * Count) + Cell] =
          EvaluateColumnShape(X, Z, Seed).Base;
      // UnitToByte maps [-1, 1]; ruggedness and mountain are in [0, 1].
      const float COAST_SCALE = 1.0F / 4000.0F;
      const float UNIT_SPAN = 2.0F;
      PreviewColor Color = {
          UnitToByte(Coords.Values[SHAPE_COORD_COAST] * COAST_SCALE),
          UnitToByte((UNIT_SPAN * Coords.Values[SHAPE_COORD_RUGGEDNESS]) - 1.0F),
          UnitToByte((UNIT_SPAN * Coords.Values[SHAPE_COORD_MOUNTAIN]) - 1.0F)};
      PutPixel(Pixels, Side, Px, Pz, Color);
    }
  }

  for (int Coord = 0; Coord < SHAPE_COORD_COUNT; Coord++) {
    FillQuantiles(&Samples[(size_t)Coord * Count], (int)Count,
                  Summary->Quantiles[Coord]);
  }
  FillQuantiles(&Samples[(size_t)SHAPE_COORD_COUNT * Count], (int)Count,
                Summary->BaseQuantiles);

  bool Ok = WritePng(OutDir, Name, "shape", Side, Side, Pixels);
  free(Pixels);
  free(Samples);
  return Ok;
}

static cJSON *QuantileArray(const float *Values) {
  cJSON *Array = cJSON_CreateArray();
  for (int Idx = 0; Array != NULL && Idx < SHAPE_QUANTILE_COUNT; Idx++) {
    cJSON_AddItemToArray(Array, cJSON_CreateNumber((double)Values[Idx]));
  }
  return Array;
}

static void AddShapeSummary(cJSON *Root, const ShapeSummary *Summary) {
  cJSON *Node = cJSON_CreateObject();
  if (Node == NULL) {
    return;
  }
  cJSON_AddItemToObject(Node, "quantiles", QuantileArray(SHAPE_QUANTILES));
  for (int Coord = 0; Coord < SHAPE_COORD_COUNT; Coord++) {
    cJSON_AddItemToObject(Node, SHAPE_COORD_KEYS[Coord],
                          QuantileArray(Summary->Quantiles[Coord]));
  }
  cJSON_AddItemToObject(Node, "base", QuantileArray(Summary->BaseQuantiles));
  cJSON_AddItemToObject(Root, "shape", Node);
}

static bool WriteStats(const char *OutDir, const char *Name, int SurfaceMin,
                       int SurfaceMax, const SliceStats *Stats,
                       const ShapeSummary *Summary) {
  cJSON *Root = cJSON_CreateObject();
  if (Root == NULL) {
    return false;
  }

  double MeanUs = MeanMicros(Stats->GenerationSeconds, Stats->GeneratedCubes);

  cJSON_AddNumberToObject(Root, "generatorVersion", WORLDGEN_VERSION);
  cJSON_AddNumberToObject(Root, "surfaceMin", SurfaceMin);
  cJSON_AddNumberToObject(Root, "surfaceMax", SurfaceMax);
  cJSON_AddNumberToObject(Root, "generationCeiling", GetGenerationCeiling());
  cJSON_AddNumberToObject(Root, "airCubes", Stats->AirCubes);
  cJSON_AddNumberToObject(Root, "solidCubes", Stats->SolidCubes);
  cJSON_AddNumberToObject(Root, "mixedCubes", Stats->MixedCubes);
  cJSON_AddNumberToObject(Root, "generatedCubes", Stats->GeneratedCubes);
  cJSON_AddNumberToObject(Root, "meanGenerationUs", MeanUs);
  cJSON_AddNumberToObject(Root, "meanAirUs",
                          MeanMicros(Stats->AirSeconds, Stats->AirCubes));
  cJSON_AddNumberToObject(Root, "meanSolidUs",
                          MeanMicros(Stats->SolidSeconds, Stats->SolidCubes));
  cJSON_AddNumberToObject(Root, "meanTerrainUs",
                          MeanMicros(Stats->TerrainSeconds, Stats->GeneratedCubes));
  cJSON_AddNumberToObject(
      Root, "meanMixedTerrainUs",
      MeanMicros(Stats->MixedTerrainSeconds, Stats->MixedCubes));
  cJSON_AddNumberToObject(Root, "meanMixedUs",
                          MeanMicros(Stats->MixedSeconds, Stats->MixedCubes));
  cJSON_AddBoolToObject(Root, "bedrockFloorComplete",
                        Stats->BedrockFloorComplete);
  cJSON_AddNumberToObject(Root, "solidAboveCeiling", Stats->SolidAboveCeiling);
  AddShapeSummary(Root, Summary);
  AddCaveSummary(Root, Stats);

  char *Text = cJSON_Print(Root);
  cJSON_Delete(Root);
  if (Text == NULL) {
    return false;
  }

  char Path[FILEIO_MAX_PATH];
  int Written =
      snprintf(Path, sizeof(Path), "%s/%s_worldgen.json", OutDir, Name);
  bool Ok = false;
  if (Written >= 0 && (size_t)Written < sizeof(Path)) {
    FILE *File = fopen(Path, "wb");
    if (File != NULL) {
      Ok = fputs(Text, File) >= 0;
      Ok = (fclose(File) == 0) && Ok;
    }
  }
  cJSON_free(Text);
  return Ok;
}

bool WorldgenPreviewWrite(const char *OutDir, const char *Name, int CenterX,
                          int CenterZ, int Size, char *Error, int ErrorSize) {
  if (Size < WORLDGEN_PREVIEW_MIN_SIZE || Size > WORLDGEN_PREVIEW_MAX_SIZE) {
    SetError(Error, ErrorSize, "size out of range", "");
    return false;
  }

  int OriginX = CenterX - (Size / 2);
  int OriginZ = CenterZ - (Size / 2);

  int SurfaceMin = 0;
  int SurfaceMax = 0;
  if (!WriteSurfaceMaps(OutDir, Name, OriginX, OriginZ, Size, &SurfaceMin,
                        &SurfaceMax)) {
    SetError(Error, ErrorSize, "could not write the height or biome map for ",
             Name);
    return false;
  }

  int FloorY = DEFAULT_BEDROCK_FLOOR;
  int BandMaxY = 0;
  (void)GetStratumRange(STRATUM_GEN_BEDROCK_BAND, &FloorY, &BandMaxY);

  SliceStats Stats = {0};
  if (!WriteSlice(OutDir, Name, OriginX, CenterZ, Size, FloorY,
                  GetGenerationCeiling(), &Stats)) {
    SetError(Error, ErrorSize, "could not write the slice for ", Name);
    return false;
  }

  ShapeSummary Summary = {0};
  if (!WriteShapeMap(OutDir, Name, OriginX, OriginZ, Size, &Summary)) {
    SetError(Error, ErrorSize, "could not write the shape map for ", Name);
    return false;
  }

  if (!WriteStats(OutDir, Name, SurfaceMin, SurfaceMax, &Stats, &Summary)) {
    SetError(Error, ErrorSize, "could not write the statistics for ", Name);
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Row threads
// ---------------------------------------------------------------------------

enum {
  PREVIEW_MAX_THREADS = 16
};

// One thread per usable logical processor, at most PREVIEW_MAX_THREADS and at
// most one per row.
static int PreviewThreadCount(int Rows) {
  int Threads = OsGetUsableLogicalProcessors();
  Threads = (Threads > PREVIEW_MAX_THREADS) ? PREVIEW_MAX_THREADS : Threads;
  Threads = (Threads > Rows) ? Rows : Threads;
  return (Threads < 1) ? 1 : Threads;
}

// Runs Run once per worker, Count workers of WorkerSize bytes each in Workers,
// each on a thread of its own; a worker whose thread does not start runs on
// the calling thread instead, so every worker has run when this returns.
static void PreviewRunThreads(void *Workers, size_t WorkerSize, int Count,
                              void *(*Run)(void *)) {
  unsigned char *Base = (unsigned char *)Workers;
  pthread_t Handles[PREVIEW_MAX_THREADS];
  bool Started[PREVIEW_MAX_THREADS] = {false};
  for (int Idx = 0; Idx < Count; Idx++) {
    Started[Idx] = pthread_create(&Handles[Idx], NULL, Run,
                                  Base + ((size_t)Idx * WorkerSize)) == 0;
  }
  for (int Idx = 0; Idx < Count; Idx++) {
    if (Started[Idx]) {
      (void)pthread_join(Handles[Idx], NULL);
    } else {
      (void)Run(Base + ((size_t)Idx * WorkerSize));
    }
  }
}

// ---------------------------------------------------------------------------
// Large biome map
// ---------------------------------------------------------------------------

enum {
  TREE_TALLY_PREFABS = 32
};

typedef struct {
  int Cells[BIOME_REGISTRY_SIZE];
  int LandCells[BIOME_REGISTRY_SIZE];
  int TotalCells;
  int TotalLand;
  int OceanCells;
  int OceanWet;
  int PeakCells;
  int PeakHigh;
  // Per landform modifier: samples with positive and with full weight, the
  // full-weight samples a river or lake biome covers, and the dry full-weight
  // samples whose biome is the modifier's own.
  // Structures the pass would place at the sampled grid cells, per biome and
  // prefab index.
  int Trees[BIOME_REGISTRY_SIZE][TREE_TALLY_PREFABS];
  int ModifierPositive[SHAPE_MODIFIER_MAX];
  int ModifierFull[SHAPE_MODIFIER_MAX];
  int ModifierWater[SHAPE_MODIFIER_MAX];
  int ModifierAgree[SHAPE_MODIFIER_MAX];
} BiomeCoverage;

// Weights at the lattice column under the sample, as EvaluateColumnShape
// computes them. A landform is keyed to the dry climate: a river or lake cell
// over it takes the water biome on top, so it counts apart from the agreement.
static void CountModifiers(BiomeCoverage *Coverage, int X, int Z, int BiomeId,
                           uint64_t Seed) {
  int Count = GetShapeModifierCount();
  if (Count == 0) {
    return;
  }
  int LatticeX = FloorDiv(X, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  int LatticeZ = FloorDiv(Z, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  const char *BiomeName = GetBiomeDef(BiomeId)->Name;
  bool Water = strcmp(GetBiomeDef(BiomeId)->Family, "water") == 0;
  for (int Idx = 0; Idx < Count; Idx++) {
    float Weight = ShapeModifierWeightAt(Idx, LatticeX, LatticeZ, Seed);
    Coverage->ModifierPositive[Idx] += (Weight > 0.0F) ? 1 : 0;
    if (Weight >= 1.0F && Water) {
      Coverage->ModifierWater[Idx]++;
    } else if (Weight >= 1.0F) {
      Coverage->ModifierFull[Idx]++;
      Coverage->ModifierAgree[Idx] +=
          (strcmp(GetShapeModifier(Idx)->Biome, BiomeName) == 0) ? 1 : 0;
    }
  }
}

static bool FamilyIs(const BiomeType *Biome, const char *Family) {
  return strcmp(Biome->Family, Family) == 0;
}

static void CountCoverage(BiomeCoverage *Coverage, int BiomeId, int Surface) {
  const int PEAK_HEIGHT = 64;
  const BiomeType *Biome = GetBiomeDef(BiomeId);
  bool Land = Surface > SEA_LEVEL;
  Coverage->Cells[BiomeId]++;
  Coverage->LandCells[BiomeId] += Land ? 1 : 0;
  Coverage->TotalCells++;
  Coverage->TotalLand += Land ? 1 : 0;
  if (FamilyIs(Biome, "ocean")) {
    Coverage->OceanCells++;
    Coverage->OceanWet += (Surface <= SEA_LEVEL) ? 1 : 0;
  }
  if (FamilyIs(Biome, "peak")) {
    Coverage->PeakCells++;
    Coverage->PeakHigh += (Surface > SEA_LEVEL + PEAK_HEIGHT) ? 1 : 0;
  }
}

static void CountTree(BiomeCoverage *Coverage, int X, int Z, uint64_t Seed) {
  int TreeBiome = 0;
  const char *PrefabName = NULL;
  if (!ResolveStructureAt(X, Z, Seed, &TreeBiome, &PrefabName)) {
    return;
  }
  int PrefabIdx = GetPrefabIndexByName(PrefabName);
  if (PrefabIdx >= 0 && PrefabIdx < TREE_TALLY_PREFABS && TreeBiome >= 0 &&
      TreeBiome < BIOME_REGISTRY_SIZE) {
    Coverage->Trees[TreeBiome][PrefabIdx]++;
  }
}

// Every field is a count, so the sum of per-thread coverages is the coverage
// of the whole map whatever the order or the thread count.
static void MergeCoverage(BiomeCoverage *Into, const BiomeCoverage *From) {
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    Into->Cells[Id] += From->Cells[Id];
    Into->LandCells[Id] += From->LandCells[Id];
    for (int PrefabIdx = 0; PrefabIdx < TREE_TALLY_PREFABS; PrefabIdx++) {
      Into->Trees[Id][PrefabIdx] += From->Trees[Id][PrefabIdx];
    }
  }
  Into->TotalCells += From->TotalCells;
  Into->TotalLand += From->TotalLand;
  Into->OceanCells += From->OceanCells;
  Into->OceanWet += From->OceanWet;
  Into->PeakCells += From->PeakCells;
  Into->PeakHigh += From->PeakHigh;
  for (int Idx = 0; Idx < SHAPE_MODIFIER_MAX; Idx++) {
    Into->ModifierPositive[Idx] += From->ModifierPositive[Idx];
    Into->ModifierFull[Idx] += From->ModifierFull[Idx];
    Into->ModifierWater[Idx] += From->ModifierWater[Idx];
    Into->ModifierAgree[Idx] += From->ModifierAgree[Idx];
  }
}

static void AddTreeTally(cJSON *Root, const BiomeCoverage *Coverage) {
  cJSON *Trees = cJSON_CreateArray();
  for (int Biome = 0; Trees != NULL && Biome < BIOME_REGISTRY_SIZE; Biome++) {
    for (int PrefabIdx = 0; PrefabIdx < TREE_TALLY_PREFABS; PrefabIdx++) {
      int Count = Coverage->Trees[Biome][PrefabIdx];
      const Prefab *Shape = GetPrefabByIndex(PrefabIdx);
      if (Count == 0 || Shape == NULL) {
        continue;
      }
      cJSON *Entry = cJSON_CreateObject();
      if (Entry == NULL) {
        continue;
      }
      cJSON_AddStringToObject(Entry, "biome", GetBiomeDef(Biome)->Name);
      cJSON_AddStringToObject(Entry, "prefab", Shape->Name);
      cJSON_AddNumberToObject(Entry, "count", Count);
      cJSON_AddItemToArray(Trees, Entry);
    }
  }
  cJSON_AddItemToObject(Root, "trees", Trees);
}

static double Fraction(int Part, int Whole) {
  return (Whole > 0) ? (double)Part / (double)Whole : 0.0;
}

static bool WriteCoverage(const char *OutDir, const char *Name,
                          const BiomeCoverage *Coverage) {
  cJSON *Root = cJSON_CreateObject();
  cJSON *Biomes = cJSON_CreateArray();
  if (Root == NULL || Biomes == NULL) {
    cJSON_Delete(Root);
    cJSON_Delete(Biomes);
    return false;
  }
  int Distinct = 0;
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    if (Coverage->Cells[Id] == 0) {
      continue;
    }
    Distinct++;
    const BiomeType *Biome = GetBiomeDef(Id);
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Entry, "id", Id);
    cJSON_AddStringToObject(Entry, "name", Biome->Name);
    cJSON_AddStringToObject(Entry, "family", Biome->Family);
    cJSON_AddNumberToObject(Entry, "fraction",
                            Fraction(Coverage->Cells[Id], Coverage->TotalCells));
    cJSON_AddNumberToObject(
        Entry, "landFraction",
        Fraction(Coverage->LandCells[Id], Coverage->TotalLand));
    cJSON_AddItemToArray(Biomes, Entry);
  }
  cJSON_AddItemToObject(Root, "biomes", Biomes);
  cJSON_AddNumberToObject(Root, "distinctBiomes", Distinct);
  cJSON_AddNumberToObject(Root, "landFraction",
                          Fraction(Coverage->TotalLand, Coverage->TotalCells));
  cJSON_AddNumberToObject(Root, "oceanWetFraction",
                          Fraction(Coverage->OceanWet, Coverage->OceanCells));
  cJSON_AddNumberToObject(Root, "peakHighFraction",
                          Fraction(Coverage->PeakHigh, Coverage->PeakCells));

  cJSON *Modifiers = cJSON_CreateArray();
  for (int Idx = 0; Modifiers != NULL && Idx < GetShapeModifierCount(); Idx++) {
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddStringToObject(Entry, "biome", GetShapeModifier(Idx)->Biome);
    cJSON_AddNumberToObject(Entry, "type", (double)GetShapeModifier(Idx)->Type);
    cJSON_AddNumberToObject(
        Entry, "positiveFraction",
        Fraction(Coverage->ModifierPositive[Idx], Coverage->TotalCells));
    cJSON_AddNumberToObject(
        Entry, "fullFraction",
        Fraction(Coverage->ModifierFull[Idx] + Coverage->ModifierWater[Idx],
                 Coverage->TotalCells));
    cJSON_AddNumberToObject(
        Entry, "fullWaterFraction",
        Fraction(Coverage->ModifierWater[Idx],
                 Coverage->ModifierFull[Idx] + Coverage->ModifierWater[Idx]));
    cJSON_AddNumberToObject(
        Entry, "biomeAgreement",
        Fraction(Coverage->ModifierAgree[Idx], Coverage->ModifierFull[Idx]));
    cJSON_AddItemToArray(Modifiers, Entry);
  }
  cJSON_AddItemToObject(Root, "modifiers", Modifiers);
  AddTreeTally(Root, Coverage);

  char *Text = cJSON_Print(Root);
  cJSON_Delete(Root);
  if (Text == NULL) {
    return false;
  }
  char Path[FILEIO_MAX_PATH];
  int Written = snprintf(Path, sizeof(Path), "%s/%s_biomes.json", OutDir, Name);
  bool Ok = false;
  if (Written >= 0 && (size_t)Written < sizeof(Path)) {
    FILE *File = fopen(Path, "wb");
    if (File != NULL) {
      Ok = fputs(Text, File) >= 0;
      Ok = (fclose(File) == 0) && Ok;
    }
  }
  cJSON_free(Text);
  return Ok;
}

typedef struct {
  unsigned char *Pixels;
  BiomeCoverage *Coverage;
  int Side;
  int Step;
  int OriginX;
  int OriginZ;
  uint64_t Seed;
  int FirstRow;
  int RowStride;
} BiomeMapWorker;

// Rows FirstRow, FirstRow + RowStride, ...: every pixel depends only on its own
// column, and the rows of the workers are disjoint.
static void *BiomeMapRows(void *Arg) {
  const BiomeMapWorker *Worker = (const BiomeMapWorker *)Arg;
  for (int Pz = Worker->FirstRow; Pz < Worker->Side; Pz += Worker->RowStride) {
    int Z = Worker->OriginZ + (Pz * Worker->Step) + (Worker->Step / 2);
    for (int Px = 0; Px < Worker->Side; Px++) {
      int X = Worker->OriginX + (Px * Worker->Step) + (Worker->Step / 2);
      int Surface = GetPreliminarySurface(BiomeCellCenter(X),
                                          BiomeCellCenter(Z), Worker->Seed);
      int BiomeId = SampleBiomeAt(X, Surface, Z, Worker->Seed, NULL);
      PutPixel(Worker->Pixels, Worker->Side, Px, Pz,
               BiomePreviewColor(BiomeId));
      CountCoverage(Worker->Coverage, BiomeId, Surface);
      CountModifiers(Worker->Coverage, X, Z, BiomeId, Worker->Seed);
      CountTree(Worker->Coverage, X, Z, Worker->Seed);
    }
  }
  return NULL;
}

bool WorldgenBiomeMapWrite(const char *OutDir, const char *Name, int CenterX,
                           int CenterZ, int Size, int Step, char *Error,
                           int ErrorSize) {
  if (Size <= 0 || Step <= 0 || Size % Step != 0 ||
      Size / Step > WORLDGEN_PREVIEW_MAX_SIZE) {
    SetError(Error, ErrorSize, "size must be a positive multiple of step with "
                               "at most 1024 samples per side", "");
    return false;
  }
  int Side = Size / Step;
  int OriginX = CenterX - (Size / 2);
  int OriginZ = CenterZ - (Size / 2);
  uint64_t Seed = GetWorldSeed();

  int Threads = PreviewThreadCount(Side);

  unsigned char *Pixels =
      (unsigned char *)malloc((size_t)Side * (size_t)Side * RGB_CHANNELS);
  // One coverage per thread, merged in thread order after the join.
  BiomeCoverage *Coverage =
      (BiomeCoverage *)calloc((size_t)Threads, sizeof(BiomeCoverage));
  bool Ok = (Pixels != NULL) && (Coverage != NULL);
  if (Ok) {
    BiomeMapWorker Workers[PREVIEW_MAX_THREADS];
    for (int Idx = 0; Idx < Threads; Idx++) {
      Workers[Idx] = (BiomeMapWorker){.Pixels = Pixels,
                                      .Coverage = &Coverage[Idx],
                                      .Side = Side,
                                      .Step = Step,
                                      .OriginX = OriginX,
                                      .OriginZ = OriginZ,
                                      .Seed = Seed,
                                      .FirstRow = Idx,
                                      .RowStride = Threads};
    }
    PreviewRunThreads(Workers, sizeof(Workers[0]), Threads, BiomeMapRows);
    for (int Idx = 1; Idx < Threads; Idx++) {
      MergeCoverage(&Coverage[0], &Coverage[Idx]);
    }
  }
  Ok = Ok && WritePng(OutDir, Name, "biomes", Side, Side, Pixels) &&
       WriteCoverage(OutDir, Name, Coverage);
  free(Pixels);
  free(Coverage);
  if (!Ok) {
    SetError(Error, ErrorSize, "could not write the biome map for ", Name);
  }
  return Ok;
}

// ---------------------------------------------------------------------------
// World atlas
// ---------------------------------------------------------------------------

enum {
  ATLAS_EDGE_NEIGHBORS = 4,
  ATLAS_ALL_NEIGHBORS = 8,
  // Surfaces are binned per block over [-ATLAS_HEIGHT_OFFSET,
  // ATLAS_HEIGHT_OFFSET), wide enough for the bedrock floor and the ceiling.
  ATLAS_HEIGHT_OFFSET = 1024,
  ATLAS_HEIGHT_BINS = 2 * ATLAS_HEIGHT_OFFSET,
  ATLAS_HISTOGRAM_STEP = 32,
  // Fine slope bins of ATLAS_SLOPE_BIN_WIDTH; the last one takes the overflow.
  ATLAS_SLOPE_FINE_BINS = 1000,
  ATLAS_SLOPE_COARSE_BINS = 10,
  ATLAS_ISLAND_BINS = 5,
  // Continents beyond this many are left out of the gap measurement.
  ATLAS_GAP_MAX_CONTINENTS = 256,
  ATLAS_NO_SITE = -1,
  ATLAS_SEED_CHARS = 32,
  ATLAS_HYPSO_STOPS = 5,
  ATLAS_BATHY_STOPS = 4,
  // Islands per 64k x 64k blocks.
  ATLAS_DENSITY_SIDE = 65536,
  ATLAS_INITIAL_COMPONENTS = 1024,
  ATLAS_RUGGED_STOPS = 4,
  // River layer classes, and the flood's level buckets above the sea.
  ATLAS_RIVER_NONE = 0,
  ATLAS_RIVER_DRAINS = 1,
  ATLAS_RIVER_ENDORHEIC = 2,
  ATLAS_RIVER_LAKE = 3,
  // Kinds of dry lake columns.
  ATLAS_LAKE_SILL = 1,
  ATLAS_LAKE_DRY_BED = 2,
  // Lake columns the levee survey checks around each lake, in blocks.
  ATLAS_LEVEE_MARGIN = 32,
  ATLAS_RIDGE_KINDS = 3,
  ATLAS_RIVER_LEVELS = 1024,
  // Coarser passes skip the river network; finer ones also measure ridges.
  ATLAS_RIVER_MAX_STEP = 256,
  ATLAS_RIDGE_MAX_STEP = 32,
  ATLAS_EXAMPLE_LARGEST = 0,
  ATLAS_EXAMPLE_FALL = 1,
  ATLAS_EXAMPLE_MOUTH = 2,
  ATLAS_EXAMPLE_HIGHEST = 3,
  ATLAS_RIVER_EXAMPLES = 4
};

static const double ATLAS_PI = 3.14159265358979323846;
// Spacing in blocks of the level checks and ridge samples along a river link,
// and the ridge crossing reported as notable.
static const double ATLAS_RIVER_SAMPLE = 4.0;
static const double ATLAS_RIDGE_SAMPLE = 16.0;
static const double ATLAS_RIDGE_LIMIT = 16.0;
// Lake components at least this wide (equivalent diameter, blocks) count as
// lakes; smaller ones as fragments of a lake's shore.
static const double ATLAS_LAKE_MIN_DIAMETER = 64.0;
static const float ATLAS_SLOPE_BIN_WIDTH = 0.01F;
static const float ATLAS_SLOPE_COARSE_EDGES[ATLAS_SLOPE_COARSE_BINS] = {
    0.0F, 0.05F, 0.1F, 0.2F, 0.35F, 0.5F, 0.7F, 1.0F, 1.4F, 2.0F};
// Land components at least this wide (equivalent diameter, blocks) count as
// continents; smaller ones are islands. Checked at the B1 tuning: 3000 and
// 4000 moved the continent gap by under 10%.
static const double ATLAS_CONTINENT_DIAMETER = 2000.0;
static const double ATLAS_ISLAND_EDGES[ATLAS_ISLAND_BINS + 1] = {
    0.0, 100.0, 300.0, 700.0, 1500.0, 2000.0};
static const double ATLAS_ISLAND_GATE_MIN = 100.0;
static const double ATLAS_ISLAND_GATE_MAX = 1500.0;
// Biome patches narrower than this (equivalent diameter, blocks) are speckle.
static const double ATLAS_SPECKLE_DIAMETER = 64.0;
static const double ATLAS_P10 = 0.1;
static const double ATLAS_P50 = 0.5;
static const double ATLAS_P90 = 0.9;
static const double ATLAS_P95 = 0.95;
static const double ATLAS_P99 = 0.99;
static const double ATLAS_MICROS_PER_SECOND = 1000000.0;
// Relief metrics: land above this height (blocks), plains below the first
// ruggedness, mountain belts at or above the second, and belts narrower than
// the minimum equivalent diameter (blocks) left out of the belt quantiles.
static const int ATLAS_HIGH_LAND = 200;
// The top of the land histogram, in finer bins, where a height cap would show
// as a pile-up.
static const int ATLAS_TOP_BAND_FROM = 380;
static const int ATLAS_TOP_BAND_BIN = 8;
static const float ATLAS_PLAINS_RUGGEDNESS = 0.05F;
static const float ATLAS_BELT_RUGGEDNESS = 0.5F;
static const double ATLAS_BELT_MIN_DIAMETER = 1000.0;

static const char *const ATLAS_OCEAN_DEFINITION =
    "preliminary surface <= SEA_LEVEL at the biome-cell centre of the pixel";

typedef struct {
  int OriginX;
  int OriginZ;
  int Side;
  int Step;
  uint64_t Seed;
  bool Biomes;
  int *Surface;
  // Signed coast distance of the continent field at the sampled column.
  float *Coast;
  // Ruggedness G (before the land ramp) at the sampled column.
  float *Rugged;
  unsigned char *Land;
  unsigned char *Biome;
  // Climate of each biome pixel's cell in bytes (0-255 for 0-1): temperature,
  // humidity and the rain shadow factor (0 at sea and with the shadow off).
  unsigned char *Temperature;
  unsigned char *Humidity;
  unsigned char *Shadow;
  // River layer (ATLAS_RIVER_*) and the level of each river pixel.
  unsigned char *River;
  int16_t *RiverWater;
  // The lake level and id of each pixel's column (RIVER_NO_WATER and 0 off
  // lakes), sampled with the rest when rivers are rasterised.
  int16_t *LakeWater;
  uint32_t *LakeId;
  // Whether the lattice column a lake claims stands at or above its level:
  // ATLAS_LAKE_SILL where the bank rule raised it over higher water nearby,
  // ATLAS_LAKE_DRY_BED otherwise.
  unsigned char *LakeDry;
  bool RiversRasterised;
  struct AtlasRiverStats *Rivers;
} AtlasGrid;

typedef struct {
  int Area;
  int MinX;
  int MaxX;
  int MinZ;
  int MaxZ;
  bool Border;
} AtlasComponent;

typedef struct {
  AtlasComponent *Items;
  int Count;
  int Capacity;
} AtlasComponents;

typedef struct {
  double Diameter;
  double Area;
} AtlasPatch;

// One PNG per entry. Later steps add their layers (rivers, climate) here.
typedef struct {
  const char *Suffix;
  bool NeedsBiomes;
  PreviewColor (*Color)(const AtlasGrid *Grid, int Px, int Pz);
} AtlasLayer;

// One JSON object per entry, under the entry's key.
typedef struct {
  const char *Key;
  bool NeedsBiomes;
  bool (*Add)(cJSON *Node, const AtlasGrid *Grid);
} AtlasMetric;

typedef struct {
  AtlasGrid *Grid;
  int FirstRow;
  int RowStride;
  double Seconds;
} AtlasWorker;

static size_t AtlasCell(const AtlasGrid *Grid, int Px, int Pz) {
  return ((size_t)Pz * (size_t)Grid->Side) + (size_t)Px;
}

static int ClampInt(int Value, int Low, int High) {
  if (Value < Low) {
    return Low;
  }
  return (Value > High) ? High : Value;
}

static int AtlasSurfaceClamped(const AtlasGrid *Grid, int Px, int Pz) {
  int X = ClampInt(Px, 0, Grid->Side - 1);
  int Z = ClampInt(Pz, 0, Grid->Side - 1);
  return Grid->Surface[AtlasCell(Grid, X, Z)];
}

static unsigned char AtlasUnitByte(float Value) {
  const float BYTE_MAX_F = 255.0F;
  const float ROUND_HALF = 0.5F;
  float Clamped = fminf(fmaxf(Value, 0.0F), 1.0F);
  return (unsigned char)((Clamped * BYTE_MAX_F) + ROUND_HALF);
}

// Each pixel samples the biome-cell centre under the pixel centre, exactly the
// column worldgen_biome_map and the generator's biome map evaluate.
static void *AtlasSampleRows(void *Arg) {
  AtlasWorker *Worker = (AtlasWorker *)Arg;
  AtlasGrid *Grid = Worker->Grid;
  double Start = PlatformGetTime();
  for (int Pz = Worker->FirstRow; Pz < Grid->Side; Pz += Worker->RowStride) {
    int Z = BiomeCellCenter(Grid->OriginZ + (Pz * Grid->Step) + (Grid->Step / 2));
    for (int Px = 0; Px < Grid->Side; Px++) {
      int X =
          BiomeCellCenter(Grid->OriginX + (Px * Grid->Step) + (Grid->Step / 2));
      int Surface = GetPreliminarySurface(X, Z, Grid->Seed);
      size_t Cell = AtlasCell(Grid, Px, Pz);
      Grid->Surface[Cell] = Surface;
      Grid->Coast[Cell] = SampleCoastDistance(X, Z, Grid->Seed);
      Grid->Rugged[Cell] = SampleRuggedness(X, Z, Grid->Seed);
      Grid->Land[Cell] = (Surface > SEA_LEVEL) ? 1U : 0U;
      if (Grid->LakeWater != NULL) {
        Grid->LakeWater[Cell] = (int16_t)RIVER_NO_WATER;
        Grid->LakeId[Cell] = 0;
        Grid->LakeDry[Cell] = 0U;
        int Level = RIVER_NO_WATER;
        uint32_t Id = 0;
        int LatticeX = FloorDiv(X, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
        int LatticeZ = FloorDiv(Z, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
        if (Grid->Land[Cell] &&
            RiverLakeAt(LatticeX, LatticeZ, Grid->Seed, &Level, &Id)) {
          Grid->LakeWater[Cell] = (int16_t)Level;
          Grid->LakeId[Cell] = Id;
          if (GetPreliminarySurface(LatticeX, LatticeZ, Grid->Seed) >= Level) {
            ColumnShape Shape = EvaluateColumnShape(LatticeX, LatticeZ, Grid->Seed);
            Grid->LakeDry[Cell] = (Shape.Levee > 0.0F) ? (unsigned char)ATLAS_LAKE_SILL
                                                       : (unsigned char)ATLAS_LAKE_DRY_BED;
          }
        }
      }
      if (Grid->Biomes) {
        BiomeClimate Climate;
        Grid->Biome[Cell] =
            (unsigned char)SampleBiomeAt(X, Surface, Z, Grid->Seed, &Climate);
        Grid->Temperature[Cell] =
            AtlasUnitByte(Climate.Axes[CLIMATE_TEMPERATURE]);
        Grid->Humidity[Cell] = AtlasUnitByte(Climate.Axes[CLIMATE_HUMIDITY]);
        Grid->Shadow[Cell] =
            Grid->Land[Cell] ? AtlasUnitByte(ClimateRainShadow(X, Z, Grid->Seed))
                             : 0U;
      }
    }
  }
  Worker->Seconds = PlatformGetTime() - Start;
  return NULL;
}

// Rows are interleaved over the threads, and every pixel depends only on its
// own column, so the result is independent of the thread count. Returns the
// summed per-thread seconds.
static double AtlasSample(AtlasGrid *Grid, int *OutThreads) {
  int Threads = PreviewThreadCount(Grid->Side);
  AtlasWorker Workers[PREVIEW_MAX_THREADS];
  for (int Idx = 0; Idx < Threads; Idx++) {
    Workers[Idx] = (AtlasWorker){
        .Grid = Grid, .FirstRow = Idx, .RowStride = Threads, .Seconds = 0.0};
  }
  PreviewRunThreads(Workers, sizeof(Workers[0]), Threads, AtlasSampleRows);
  double Seconds = 0.0;
  for (int Idx = 0; Idx < Threads; Idx++) {
    Seconds += Workers[Idx].Seconds;
  }
  *OutThreads = Threads;
  return Seconds;
}

// ---- Layers ---------------------------------------------------------------

typedef struct {
  float Height;
  PreviewColor Color;
} AtlasColorStop;

static PreviewColor LerpStops(const AtlasColorStop *Stops, int Count,
                              float Height) {
  if (Height <= Stops[0].Height) {
    return Stops[0].Color;
  }
  for (int Idx = 1; Idx < Count; Idx++) {
    if (Height <= Stops[Idx].Height) {
      float T = (Height - Stops[Idx - 1].Height) /
                (Stops[Idx].Height - Stops[Idx - 1].Height);
      PreviewColor A = Stops[Idx - 1].Color;
      PreviewColor B = Stops[Idx].Color;
      return (PreviewColor){
          (unsigned char)((float)A.R + (T * (float)(B.R - A.R))),
          (unsigned char)((float)A.G + (T * (float)(B.G - A.G))),
          (unsigned char)((float)A.B + (T * (float)(B.B - A.B)))};
    }
  }
  return Stops[Count - 1].Color;
}

static PreviewColor ScaleColor(PreviewColor Color, float Factor) {
  const float BYTE_MAX_F = 255.0F;
  return (PreviewColor){
      (unsigned char)fminf((float)Color.R * Factor, BYTE_MAX_F),
      (unsigned char)fminf((float)Color.G * Factor, BYTE_MAX_F),
      (unsigned char)fminf((float)Color.B * Factor, BYTE_MAX_F)};
}

static PreviewColor AtlasMaskColor(const AtlasGrid *Grid, int Px, int Pz) {
  const PreviewColor LAND = {70, 150, 70};
  const PreviewColor OCEAN = {20, 50, 140};
  return Grid->Land[AtlasCell(Grid, Px, Pz)] ? LAND : OCEAN;
}

// Hypsometric land and bathymetric sea colours, shaded by a light from the
// north-west. Relief is exaggerated with the pixel spacing so macro slopes
// still read at coarse scales.
static PreviewColor AtlasReliefColor(const AtlasGrid *Grid, int Px, int Pz) {
  static const AtlasColorStop HYPSO[ATLAS_HYPSO_STOPS] = {
      {0.0F, {80, 150, 80}},
      {120.0F, {170, 175, 100}},
      {280.0F, {150, 115, 80}},
      {450.0F, {200, 195, 190}},
      {640.0F, {250, 250, 250}}};
  static const AtlasColorStop BATHY[ATLAS_BATHY_STOPS] = {
      {-512.0F, {5, 10, 40}},
      {-256.0F, {15, 35, 100}},
      {-64.0F, {35, 85, 175}},
      {0.0F, {100, 170, 225}}};
  const float EXAGGERATION_PER_PIXEL = 0.125F;
  const float AMBIENT = 0.35F;
  const float DIRECT = 0.9F;
  const float SEA_AMBIENT = 0.85F;
  const float SEA_DIRECT = 0.2F;

  float Exaggeration = fmaxf(1.0F, (float)Grid->Step * EXAGGERATION_PER_PIXEL);
  float Spacing = (float)(2 * Grid->Step);
  float Dx = (float)(AtlasSurfaceClamped(Grid, Px + 1, Pz) -
                     AtlasSurfaceClamped(Grid, Px - 1, Pz)) /
             Spacing * Exaggeration;
  float Dz = (float)(AtlasSurfaceClamped(Grid, Px, Pz + 1) -
                     AtlasSurfaceClamped(Grid, Px, Pz - 1)) /
             Spacing * Exaggeration;
  // Normal (-Dx, 1, -Dz) against the light (-1, 1, -1) / sqrt(3).
  const float INV_SQRT3 = 0.57735026F;
  float Length = sqrtf((Dx * Dx) + 1.0F + (Dz * Dz));
  float Shade = fmaxf(0.0F, (Dx + 1.0F + Dz) * INV_SQRT3 / Length);

  float Height = (float)Grid->Surface[AtlasCell(Grid, Px, Pz)];
  if (Grid->Land[AtlasCell(Grid, Px, Pz)]) {
    return ScaleColor(LerpStops(HYPSO, ATLAS_HYPSO_STOPS, Height),
                      AMBIENT + (DIRECT * Shade));
  }
  return ScaleColor(LerpStops(BATHY, ATLAS_BATHY_STOPS, Height),
                    SEA_AMBIENT + (SEA_DIRECT * Shade));
}

static PreviewColor AtlasBiomeColor(const AtlasGrid *Grid, int Px, int Pz) {
  return BiomePreviewColor((int)Grid->Biome[AtlasCell(Grid, Px, Pz)]);
}

// Ruggedness over land, plains green through foothill brown to mountain-belt
// white, with the belt threshold drawn darker; sea stays flat blue.
static PreviewColor AtlasRuggedColor(const AtlasGrid *Grid, int Px, int Pz) {
  static const AtlasColorStop RAMP[ATLAS_RUGGED_STOPS] = {
      {0.0F, {70, 150, 70}},
      {0.25F, {160, 165, 90}},
      {0.5F, {150, 100, 60}},
      {1.0F, {245, 240, 235}}};
  const PreviewColor OCEAN = {20, 50, 140};
  const float EDGE_SHADE = 0.6F;
  size_t Cell = AtlasCell(Grid, Px, Pz);
  if (!Grid->Land[Cell]) {
    return OCEAN;
  }
  float Rugged = Grid->Rugged[Cell];
  PreviewColor Color = LerpStops(RAMP, ATLAS_RUGGED_STOPS, Rugged);
  bool Belt = Rugged >= ATLAS_BELT_RUGGEDNESS;
  int Right = ClampInt(Px + 1, 0, Grid->Side - 1);
  int Down = ClampInt(Pz + 1, 0, Grid->Side - 1);
  bool Edge = Belt != (Grid->Rugged[AtlasCell(Grid, Right, Pz)] >=
                       ATLAS_BELT_RUGGEDNESS) ||
              Belt != (Grid->Rugged[AtlasCell(Grid, Px, Down)] >=
                       ATLAS_BELT_RUGGEDNESS);
  return Edge ? ScaleColor(Color, EDGE_SHADE) : Color;
}

// ---- Rivers ---------------------------------------------------------------

// Network statistics gathered while the river layer is rasterised.
typedef struct AtlasRiverStats {
  int LandNodes;
  int EndorheicNodes;
  int RiverLinks;
  double Length;
  double DrainingLength;
  int UphillLinks;
  long Samples;
  long UphillSamples;
  int PerchedNodes;
  int RiverNodes;
  double *Ridge;
  int RidgeCount;
  int RidgeCapacity;
  // Ridge crossings by link kind: normal, sink-breach gorge, lake (in or out
  // of a sink lake); links wholly under one lake are submerged, not counted.
  double *RidgeKind[ATLAS_RIDGE_KINDS];
  int RidgeKindCount[ATLAS_RIDGE_KINDS];
  int RidgeKindCapacity[ATLAS_RIDGE_KINDS];
  int SubmergedLinks;
  // Sinks inside the window by RiverSinkState, and the basins of lakes.
  int SinkStates[RIVER_SINK_OVERSIZED + 1];
  double *Levee;
  int LeveeCount;
  int LeveeCapacity;
  float LeveeMax;
  int LeveeMaxX;
  int LeveeMaxZ;
  double *Perched;
  int PerchedCount;
  int PerchedCapacity;
  uint64_t ValleyCarves;
  uint64_t CappedCarves;
  uint64_t NodeEvaluations;
  double Seconds;
  // Example links for cameras: the largest river, the largest fall, the
  // largest mouth and the highest river.
  RiverNodeInfo Examples[ATLAS_RIVER_EXAMPLES];
  int ExampleScore[ATLAS_RIVER_EXAMPLES];
  bool HaveExample[ATLAS_RIVER_EXAMPLES];
} AtlasRiverStats;

static void KeepExample(AtlasRiverStats *Stats, int Kind, int Score,
                        const RiverNodeInfo *Node) {
  if (!Stats->HaveExample[Kind] || Score > Stats->ExampleScore[Kind]) {
    Stats->HaveExample[Kind] = true;
    Stats->ExampleScore[Kind] = Score;
    Stats->Examples[Kind] = *Node;
  }
}

static bool PushDouble(double **Values, int *Count, int *Capacity,
                       double Value) {
  if (*Count == *Capacity) {
    int Grown = (*Capacity > 0) ? *Capacity * 2 : ATLAS_INITIAL_COMPONENTS;
    double *Bigger = (double *)realloc(*Values, (size_t)Grown * sizeof(double));
    if (Bigger == NULL) {
      return false;
    }
    *Values = Bigger;
    *Capacity = Grown;
  }
  (*Values)[(*Count)++] = Value;
  return true;
}

static bool AtlasInside(const AtlasGrid *Grid, int X, int Z) {
  int Extent = Grid->Side * Grid->Step;
  return X >= Grid->OriginX && Z >= Grid->OriginZ &&
         X < Grid->OriginX + Extent && Z < Grid->OriginZ + Extent;
}

// A link's curve (RiverLinkCurve) with the length along it to each point.
typedef struct {
  double X[RIVER_MAX_CURVE_POINTS];
  double Z[RIVER_MAX_CURVE_POINTS];
  double Arc[RIVER_MAX_CURVE_POINTS];
  int Count;
  double Length;
} AtlasCurve;

static bool LoadLinkCurve(AtlasCurve *Curve, const RiverNodeInfo *Node,
                          uint64_t Seed) {
  Curve->Count = RiverLinkCurve(Node->CellX, Node->CellZ, Seed, Curve->X,
                                Curve->Z, RIVER_MAX_CURVE_POINTS);
  Curve->Length = 0.0;
  for (int Idx = 0; Idx < Curve->Count; Idx++) {
    if (Idx > 0) {
      double Dx = Curve->X[Idx] - Curve->X[Idx - 1];
      double Dz = Curve->Z[Idx] - Curve->Z[Idx - 1];
      Curve->Length += sqrt((Dx * Dx) + (Dz * Dz));
    }
    Curve->Arc[Idx] = Curve->Length;
  }
  return Curve->Count >= 2;
}

// The point at share Along of the curve's length.
static void CurvePoint(const AtlasCurve *Curve, double Along, double *OutX,
                       double *OutZ) {
  double Target = Along * Curve->Length;
  int Idx = 0;
  while (Idx + 2 < Curve->Count && Curve->Arc[Idx + 1] < Target) {
    Idx++;
  }
  double Span = Curve->Arc[Idx + 1] - Curve->Arc[Idx];
  double Share = (Span > 0.0) ? fmin(fmax((Target - Curve->Arc[Idx]) / Span, 0.0), 1.0)
                              : 0.0;
  *OutX = Curve->X[Idx] + (Share * (Curve->X[Idx + 1] - Curve->X[Idx]));
  *OutZ = Curve->Z[Idx] + (Share * (Curve->Z[Idx + 1] - Curve->Z[Idx]));
}

// Marks the pixels within the channel's half width of the link (at least the
// pixel the centreline crosses), keeping the highest level per pixel.
static void RasterLink(AtlasGrid *Grid, const RiverNodeInfo *From,
                       const RiverNodeInfo *To, const AtlasCurve *Curve) {
  double Length = Curve->Length;
  const double HALF = 0.5;
  double PixelStep = HALF * (double)Grid->Step;
  int Steps = (int)ceil(Length / PixelStep);
  Steps = (Steps < 1) ? 1 : Steps;
  unsigned char Class = From->Drains ? ATLAS_RIVER_DRAINS : ATLAS_RIVER_ENDORHEIC;
  for (int Idx = 0; Idx <= Steps; Idx++) {
    double Along = (double)Idx / (double)Steps;
    double X = 0.0;
    double Z = 0.0;
    CurvePoint(Curve, Along, &X, &Z);
    float Coast = From->Coast + ((float)Along * (To->Coast - From->Coast));
    int Accumulation =
        From->Accumulation +
        (int)((double)((To->Ocean ? From->Accumulation : To->Accumulation) -
                       From->Accumulation) *
              Along);
    int Water = RiverLinkWater(From->Water, To->Water, (float)Length,
                               (float)Along, From->Shore);
    double Radius =
        HALF * (double)RiverWidth(Accumulation, Coast) / (double)Grid->Step;
    int Reach = (int)floor(Radius);
    int Px = (int)floor((X - (double)Grid->OriginX) / (double)Grid->Step);
    int Pz = (int)floor((Z - (double)Grid->OriginZ) / (double)Grid->Step);
    for (int Dz = -Reach; Dz <= Reach; Dz++) {
      for (int Dx = -Reach; Dx <= Reach; Dx++) {
        int Cx = Px + Dx;
        int Cz = Pz + Dz;
        if (Cx < 0 || Cz < 0 || Cx >= Grid->Side || Cz >= Grid->Side ||
            (double)((Dx * Dx) + (Dz * Dz)) > (Radius * Radius) + HALF) {
          continue;
        }
        size_t Cell = AtlasCell(Grid, Cx, Cz);
        if (!Grid->Land[Cell]) {
          continue;
        }
        if (Grid->River[Cell] == ATLAS_RIVER_NONE ||
            Water > Grid->RiverWater[Cell]) {
          Grid->RiverWater[Cell] = (int16_t)Water;
        }
        if (Grid->River[Cell] != ATLAS_RIVER_DRAINS) {
          Grid->River[Cell] = Class;
        }
      }
    }
  }
}

// The level along the link must never rise: checked every ATLAS_RIVER_SAMPLE
// blocks of its path.
static void CheckLinkLevels(AtlasRiverStats *Stats, const RiverNodeInfo *From,
                            const RiverNodeInfo *To, double Length) {
  int Steps = (int)ceil(Length / ATLAS_RIVER_SAMPLE);
  Steps = (Steps < 1) ? 1 : Steps;
  int Previous = From->Water;
  bool Uphill = From->Water < To->Water;
  for (int Idx = 0; Idx <= Steps; Idx++) {
    double Along = (double)Idx / (double)Steps;
    int Water = RiverLinkWater(From->Water, To->Water, (float)Length,
                               (float)Along, From->Shore);
    Stats->Samples++;
    if (Water > Previous) {
      Stats->UphillSamples++;
      Uphill = true;
    }
    Previous = Water;
  }
  Stats->UphillLinks += Uphill ? 1 : 0;
}

// Highest pre-river terrain along the link above its upstream level.
static bool MeasureRidge(AtlasRiverStats *Stats, const RiverNodeInfo *From,
                         const AtlasCurve *Curve, int Kind, uint64_t Seed) {
  double Length = Curve->Length;
  int Steps = (int)ceil(Length / ATLAS_RIDGE_SAMPLE);
  Steps = (Steps < 1) ? 1 : Steps;
  float Highest = -INFINITY;
  for (int Idx = 0; Idx <= Steps; Idx++) {
    double PointX = 0.0;
    double PointZ = 0.0;
    CurvePoint(Curve, (double)Idx / (double)Steps, &PointX, &PointZ);
    int X = FloorDiv((int)floor(PointX), SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    int Z = FloorDiv((int)floor(PointZ), SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    float Base = 0.0F;
    float Coast = 0.0F;
    EvaluatePreRiverColumn(X, Z, Seed, &Base, &Coast);
    if (Coast > 0.0F) {
      Highest = fmaxf(Highest, Base);
    }
  }
  if (!(Highest > -INFINITY)) {
    return true;
  }
  double Ridge = (double)(Highest - (float)From->Water);
  return PushDouble(&Stats->RidgeKind[Kind], &Stats->RidgeKindCount[Kind],
                    &Stats->RidgeKindCapacity[Kind], Ridge) &&
         PushDouble(&Stats->Ridge, &Stats->RidgeCount, &Stats->RidgeCapacity,
                    Ridge);
}

// Rasterises the river network over the window and gathers its statistics.
static bool AtlasRasterRivers(AtlasGrid *Grid) {
  AtlasRiverStats *Stats = Grid->Rivers;
  double Start = PlatformGetTime();
  uint64_t EvaluationsBefore = RiverNodeEvaluations();
  int Cell = RiverCellSize();
  int Extent = Grid->Side * Grid->Step;
  int LowX = FloorDiv(Grid->OriginX, Cell) - 1;
  int LowZ = FloorDiv(Grid->OriginZ, Cell) - 1;
  int HighX = FloorDiv(Grid->OriginX + Extent, Cell) + 1;
  int HighZ = FloorDiv(Grid->OriginZ + Extent, Cell) + 1;
  int Source = RiverSourceAccumulation();
  float Drop = RiverDrop();
  bool Ridges = Grid->Step <= ATLAS_RIDGE_MAX_STEP;
  bool Ok = true;
  for (int CellZ = LowZ; Ok && CellZ <= HighZ; CellZ++) {
    for (int CellX = LowX; Ok && CellX <= HighX; CellX++) {
      RiverNodeInfo Node = RiverNodeAt(CellX, CellZ, Grid->Seed);
      bool Inside = AtlasInside(Grid, Node.X, Node.Z);
      if (Node.Ocean) {
        continue;
      }
      if (Inside) {
        Stats->LandNodes++;
        Stats->EndorheicNodes += Node.Drains ? 0 : 1;
        int BasinNodes = 0;
        Stats->SinkStates[RiverSinkAt(CellX, CellZ, Grid->Seed, &BasinNodes)]++;
      }
      if (!Node.HasDown || Node.Accumulation < Source) {
        continue;
      }
      RiverNodeInfo Down = RiverNodeAt(Node.DownCellX, Node.DownCellZ, Grid->Seed);
      static AtlasCurve SCurve;
      if (!LoadLinkCurve(&SCurve, &Node, Grid->Seed)) {
        continue;
      }
      double Length = SCurve.Length;
      RasterLink(Grid, &Node, &Down, &SCurve);
      if (!Inside) {
        continue;
      }
      Stats->RiverLinks++;
      Stats->RiverNodes++;
      Stats->Length += Length;
      Stats->DrainingLength += Node.Drains ? Length : 0.0;
      CheckLinkLevels(Stats, &Node, &Down, Length);
      KeepExample(Stats, ATLAS_EXAMPLE_LARGEST, Node.Accumulation, &Node);
      KeepExample(Stats, ATLAS_EXAMPLE_FALL, Node.Water - Down.Water, &Node);
      if (Down.Ocean) {
        KeepExample(Stats, ATLAS_EXAMPLE_MOUTH, Node.Accumulation, &Node);
      }
      KeepExample(Stats, ATLAS_EXAMPLE_HIGHEST, Node.Water, &Node);
      int Own = (int)floorf(Node.Base - Drop);
      Own = (Own > SEA_LEVEL) ? Own : SEA_LEVEL;
      if (Node.Water > Own && Node.LakeLevel == RIVER_NO_WATER) {
        Stats->PerchedNodes++;
        Ok = PushDouble(&Stats->Perched, &Stats->PerchedCount,
                        &Stats->PerchedCapacity, (double)(Node.Water - Own));
      }
      bool Submerged = Node.LakeLevel != RIVER_NO_WATER &&
                       Down.LakeLevel == Node.LakeLevel &&
                       Down.LakeCellX == Node.LakeCellX &&
                       Down.LakeCellZ == Node.LakeCellZ;
      Stats->SubmergedLinks += Submerged ? 1 : 0;
      if (Ok && Ridges && !Submerged) {
        int Kind = 0;
        if (Node.LakeLevel != RIVER_NO_WATER || Node.RouteLake) {
          Kind = 2;
        } else if (Node.Routed) {
          Kind = 1;
        }
        Ok = MeasureRidge(Stats, &Node, &SCurve, Kind, Grid->Seed);
      }
    }
  }
  // Lakes over the river layer: a pixel whose column holds a lake level
  // above its surface.
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  for (size_t Pixel = 0; Pixel < Count; Pixel++) {
    if (Grid->Land[Pixel] && Grid->LakeWater[Pixel] != RIVER_NO_WATER &&
        Grid->Surface[Pixel] < Grid->LakeWater[Pixel]) {
      Grid->River[Pixel] = ATLAS_RIVER_LAKE;
      Grid->RiverWater[Pixel] = Grid->LakeWater[Pixel];
    }
  }
  Stats->NodeEvaluations = RiverNodeEvaluations() - EvaluationsBefore;
  Stats->Seconds = PlatformGetTime() - Start;
  return Ok;
}

static PreviewColor AtlasRiverColor(const AtlasGrid *Grid, int Px, int Pz) {
  const PreviewColor DRAINS = {40, 120, 255};
  const PreviewColor ENDORHEIC = {230, 60, 40};
  const PreviewColor LAKE = {70, 200, 240};
  const float DIM = 0.8F;
  size_t Cell = AtlasCell(Grid, Px, Pz);
  if (Grid->River[Cell] == ATLAS_RIVER_LAKE) {
    return LAKE;
  }
  if (Grid->River[Cell] == ATLAS_RIVER_DRAINS) {
    return DRAINS;
  }
  if (Grid->River[Cell] == ATLAS_RIVER_ENDORHEIC) {
    return ENDORHEIC;
  }
  return ScaleColor(AtlasReliefColor(Grid, Px, Pz), DIM);
}

// Temperature from blue (cold) to red (hot) with humidity as green; the sea
// dimmed so coasts read.
static PreviewColor AtlasClimateColor(const AtlasGrid *Grid, int Px, int Pz) {
  const float SEA_DIM = 0.45F;
  size_t Cell = AtlasCell(Grid, Px, Pz);
  unsigned char Temperature = Grid->Temperature[Cell];
  PreviewColor Color = {Temperature, Grid->Humidity[Cell],
                        (unsigned char)(UCHAR_MAX - Temperature)};
  return Grid->Land[Cell] ? Color : ScaleColor(Color, SEA_DIM);
}

// The relief, browned and darkened by the share of humidity the rain shadow
// takes away; the sea as in the mask.
static PreviewColor AtlasShadowColor(const AtlasGrid *Grid, int Px, int Pz) {
  const PreviewColor DRY = {150, 90, 30};
  size_t Cell = AtlasCell(Grid, Px, Pz);
  if (!Grid->Land[Cell]) {
    return AtlasMaskColor(Grid, Px, Pz);
  }
  PreviewColor Relief = AtlasReliefColor(Grid, Px, Pz);
  float T = (float)Grid->Shadow[Cell] / (float)UCHAR_MAX;
  return (PreviewColor){
      (unsigned char)((float)Relief.R + (T * (float)(DRY.R - Relief.R))),
      (unsigned char)((float)Relief.G + (T * (float)(DRY.G - Relief.G))),
      (unsigned char)((float)Relief.B + (T * (float)(DRY.B - Relief.B)))};
}

static const AtlasLayer ATLAS_LAYERS[] = {
    {"mask", false, AtlasMaskColor},
    {"relief", false, AtlasReliefColor},
    {"rugged", false, AtlasRuggedColor},
    {"biome", true, AtlasBiomeColor},
    {"climate", true, AtlasClimateColor},
    {"rainshadow", true, AtlasShadowColor},
    {"rivers", false, AtlasRiverColor},
};

static bool AtlasWriteLayers(const char *OutDir, const char *Name,
                             const AtlasGrid *Grid, cJSON *Written) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  unsigned char *Pixels = (unsigned char *)malloc(Count * RGB_CHANNELS);
  if (Pixels == NULL) {
    return false;
  }
  bool Ok = true;
  for (size_t Layer = 0;
       Ok && Layer < sizeof(ATLAS_LAYERS) / sizeof(ATLAS_LAYERS[0]); Layer++) {
    const AtlasLayer *Desc = &ATLAS_LAYERS[Layer];
    if ((Desc->NeedsBiomes && !Grid->Biomes) ||
        (Desc->Color == AtlasRiverColor && !Grid->RiversRasterised) ||
        (Desc->Color == AtlasShadowColor && !ClimateRainShadowOn())) {
      continue;
    }
    for (int Pz = 0; Pz < Grid->Side; Pz++) {
      for (int Px = 0; Px < Grid->Side; Px++) {
        PutPixel(Pixels, Grid->Side, Px, Pz, Desc->Color(Grid, Px, Pz));
      }
    }
    Ok = WritePng(OutDir, Name, Desc->Suffix, Grid->Side, Grid->Side, Pixels);
    cJSON_AddItemToArray(Written, cJSON_CreateString(Desc->Suffix));
  }
  free(Pixels);
  return Ok;
}

// ---- Shared metric helpers -------------------------------------------------

// Components of equal Class values over Neighbors (ATLAS_EDGE_NEIGHBORS or
// ATLAS_ALL_NEIGHBORS) connectivity. Cells whose class equals SkipClass stay
// unlabeled (-1); pass -1 to label every cell. Stack must hold Side * Side
// entries.
static bool LabelComponents(int Side, const unsigned char *Class, int SkipClass,
                            int Neighbors, int *Labels, int *Stack,
                            AtlasComponents *Out) {
  // Edge neighbours first, then the diagonals.
  static const int NEIGHBOR_DX[ATLAS_ALL_NEIGHBORS] = {1, -1, 0, 0,
                                                       1, 1, -1, -1};
  static const int NEIGHBOR_DZ[ATLAS_ALL_NEIGHBORS] = {0, 0, 1, -1,
                                                       1, -1, 1, -1};
  int Count = Side * Side;
  // All bits set reads back as -1 in every cell.
  memset(Labels, UCHAR_MAX, (size_t)Count * sizeof(int));
  for (int Start = 0; Start < Count; Start++) {
    if (Labels[Start] >= 0 || (int)Class[Start] == SkipClass) {
      continue;
    }
    if (Out->Count == Out->Capacity) {
      int Capacity =
          (Out->Capacity > 0) ? Out->Capacity * 2 : ATLAS_INITIAL_COMPONENTS;
      AtlasComponent *Grown = (AtlasComponent *)realloc(
          Out->Items, (size_t)Capacity * sizeof(AtlasComponent));
      if (Grown == NULL) {
        return false;
      }
      Out->Items = Grown;
      Out->Capacity = Capacity;
    }
    int Id = Out->Count++;
    AtlasComponent *Comp = &Out->Items[Id];
    *Comp = (AtlasComponent){.Area = 0,
                             .MinX = Start % Side,
                             .MaxX = Start % Side,
                             .MinZ = Start / Side,
                             .MaxZ = Start / Side,
                             .Border = false};
    int Top = 0;
    Stack[Top++] = Start;
    Labels[Start] = Id;
    while (Top > 0) {
      int Cell = Stack[--Top];
      int X = Cell % Side;
      int Z = Cell / Side;
      Comp->Area++;
      Comp->MinX = (X < Comp->MinX) ? X : Comp->MinX;
      Comp->MaxX = (X > Comp->MaxX) ? X : Comp->MaxX;
      Comp->MinZ = (Z < Comp->MinZ) ? Z : Comp->MinZ;
      Comp->MaxZ = (Z > Comp->MaxZ) ? Z : Comp->MaxZ;
      Comp->Border = Comp->Border || X == 0 || Z == 0 || X == Side - 1 ||
                     Z == Side - 1;
      for (int Dir = 0; Dir < Neighbors; Dir++) {
        int Nx = X + NEIGHBOR_DX[Dir];
        int Nz = Z + NEIGHBOR_DZ[Dir];
        if (Nx < 0 || Nz < 0 || Nx >= Side || Nz >= Side) {
          continue;
        }
        int Next = (Nz * Side) + Nx;
        if (Labels[Next] < 0 && Class[Next] == Class[Cell]) {
          Labels[Next] = Id;
          Stack[Top++] = Next;
        }
      }
    }
  }
  return true;
}

static double EquivalentDiameter(int AreaPixels, int Step) {
  double Area = (double)AreaPixels * (double)Step * (double)Step;
  return sqrt((double)4 * Area / ATLAS_PI);
}

static int ComparePatches(const void *Left, const void *Right) {
  double A = ((const AtlasPatch *)Left)->Diameter;
  double B = ((const AtlasPatch *)Right)->Diameter;
  return (A > B) - (A < B);
}

// Quantile Q of sorted patches, counting each patch once (ByArea false) or
// weighting it by its area (the patch a random point lies in).
static double PatchQuantile(const AtlasPatch *Sorted, int Count, double Q,
                            bool ByArea) {
  if (Count == 0) {
    return 0.0;
  }
  if (!ByArea) {
    return Sorted[(int)(Q * (double)(Count - 1))].Diameter;
  }
  double Total = 0.0;
  for (int Idx = 0; Idx < Count; Idx++) {
    Total += Sorted[Idx].Area;
  }
  double Running = 0.0;
  for (int Idx = 0; Idx < Count; Idx++) {
    Running += Sorted[Idx].Area;
    if (Running >= Q * Total) {
      return Sorted[Idx].Diameter;
    }
  }
  return Sorted[Count - 1].Diameter;
}

static void AddPatchQuantiles(cJSON *Node, const AtlasPatch *Sorted,
                              int Count) {
  cJSON_AddNumberToObject(Node, "count", Count);
  cJSON_AddNumberToObject(Node, "eqDiameterP50",
                          PatchQuantile(Sorted, Count, ATLAS_P50, false));
  cJSON_AddNumberToObject(Node, "eqDiameterP90",
                          PatchQuantile(Sorted, Count, ATLAS_P90, false));
  cJSON_AddNumberToObject(
      Node, "eqDiameterMax", (Count > 0) ? Sorted[Count - 1].Diameter : 0.0);
  cJSON_AddNumberToObject(Node, "areaWeightedEqDiameterP50",
                          PatchQuantile(Sorted, Count, ATLAS_P50, true));
  cJSON_AddNumberToObject(Node, "areaWeightedEqDiameterP90",
                          PatchQuantile(Sorted, Count, ATLAS_P90, true));
}

static int CompareDoubles(const void *Left, const void *Right) {
  double A = *(const double *)Left;
  double B = *(const double *)Right;
  return (A > B) - (A < B);
}

static double SortedQuantile(const double *Sorted, int Count, double Q) {
  return (Count > 0) ? Sorted[(int)(Q * (double)(Count - 1))] : 0.0;
}

// ---- Ocean ------------------------------------------------------------------

static bool AtlasAddOcean(cJSON *Node, const AtlasGrid *Grid) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  size_t Ocean = 0;
  for (size_t Cell = 0; Cell < Count; Cell++) {
    Ocean += Grid->Land[Cell] ? 0U : 1U;
  }
  cJSON_AddStringToObject(Node, "definition", ATLAS_OCEAN_DEFINITION);
  cJSON_AddNumberToObject(Node, "seaLevel", SEA_LEVEL);
  cJSON_AddNumberToObject(Node, "share", (double)Ocean / (double)Count);
  return true;
}

// ---- Land components, islands and continent gaps ----------------------------

// Exact Euclidean feature transform (Felzenszwalb-Huttenlocher lower envelope
// of parabolas): Nearest[cell] is the index of the closest site cell, or
// ATLAS_NO_SITE when there is no site at all. ColumnRow and the envelope
// buffers are scratch.
static void NearestSiteTransform(int Side, const int *SiteOf, int *ColumnRow,
                                 int *Nearest, int *Envelope,
                                 double *Bounds) {
  for (int X = 0; X < Side; X++) {
    int Last = ATLAS_NO_SITE;
    for (int Z = 0; Z < Side; Z++) {
      Last = (SiteOf[(Z * Side) + X] >= 0) ? Z : Last;
      ColumnRow[(Z * Side) + X] = Last;
    }
    Last = ATLAS_NO_SITE;
    for (int Z = Side - 1; Z >= 0; Z--) {
      Last = (SiteOf[(Z * Side) + X] >= 0) ? Z : Last;
      int Above = ColumnRow[(Z * Side) + X];
      if (Last >= 0 && (Above < 0 || (Last - Z) < (Z - Above))) {
        ColumnRow[(Z * Side) + X] = Last;
      }
    }
  }

  for (int Z = 0; Z < Side; Z++) {
    const int *Row = &ColumnRow[(size_t)Z * (size_t)Side];
    int Hull = -1;
    for (int Q = 0; Q < Side; Q++) {
      if (Row[Q] < 0) {
        continue;
      }
      double Fq = (double)((Row[Q] - Z) * (Row[Q] - Z)) + ((double)Q * Q);
      double Cross = 0.0;
      while (Hull >= 0) {
        int V = Envelope[Hull];
        double Fv = (double)((Row[V] - Z) * (Row[V] - Z)) + ((double)V * V);
        Cross = (Fq - Fv) / (double)(2 * (Q - V));
        if (Cross > Bounds[Hull]) {
          break;
        }
        Hull--;
      }
      Hull++;
      Envelope[Hull] = Q;
      Bounds[Hull] = (Hull == 0) ? -HUGE_VAL : Cross;
      Bounds[Hull + 1] = HUGE_VAL;
    }
    int Segment = 0;
    for (int X = 0; X < Side; X++) {
      if (Hull < 0) {
        Nearest[(Z * Side) + X] = ATLAS_NO_SITE;
        continue;
      }
      while (Segment < Hull && Bounds[Segment + 1] < (double)X) {
        Segment++;
      }
      int SiteX = Envelope[Segment];
      Nearest[(Z * Side) + X] = (Row[SiteX] * Side) + SiteX;
    }
  }
}

static double PixelDistance(int Side, int CellA, int CellB) {
  int RowA = CellA / Side;
  int RowB = CellB / Side;
  double Dx = (double)((CellA % Side) - (CellB % Side));
  double Dz = (double)(RowA - RowB);
  return sqrt((Dx * Dx) + (Dz * Dz));
}

// Median, over continents, of the water gap to the nearest other continent.
// The nearest-continent regions meet along Voronoi boundaries; the closest
// pair of sites across a boundary is the gap between those two continents.
static bool AddContinentGap(cJSON *Node, const AtlasGrid *Grid,
                            const int *Labels, const int *ContinentOf,
                            int Continents) {
  int Side = Grid->Side;
  size_t Count = (size_t)Side * (size_t)Side;
  int *SiteOf = (int *)malloc(Count * sizeof(int));
  int *ColumnRow = (int *)malloc(Count * sizeof(int));
  int *Nearest = (int *)malloc(Count * sizeof(int));
  int *Envelope = (int *)malloc((size_t)Side * sizeof(int));
  double *Bounds = (double *)malloc(((size_t)Side + 1) * sizeof(double));
  double *Gaps = (double *)malloc((size_t)Continents * (size_t)Continents *
                                  sizeof(double));
  double *Nearby = (double *)malloc((size_t)Continents * sizeof(double));
  bool Ok = SiteOf != NULL && ColumnRow != NULL && Nearest != NULL &&
            Envelope != NULL && Bounds != NULL && Gaps != NULL &&
            Nearby != NULL;
  if (Ok) {
    for (size_t Cell = 0; Cell < Count; Cell++) {
      SiteOf[Cell] = (Labels[Cell] >= 0) ? ContinentOf[Labels[Cell]] : -1;
    }
    memset(Nearest, UCHAR_MAX, Count * sizeof(int));
    NearestSiteTransform(Side, SiteOf, ColumnRow, Nearest, Envelope, Bounds);
    for (int Idx = 0; Idx < Continents * Continents; Idx++) {
      Gaps[Idx] = HUGE_VAL;
    }
    for (size_t Cell = 0; Cell < Count; Cell++) {
      int Here = Nearest[Cell];
      if (Here < 0) {
        continue;
      }
      bool HasRight =
          Cell + 1 < Count && (Cell % (size_t)Side) + 1 < (size_t)Side;
      bool HasBelow = Cell + (size_t)Side < Count;
      int Others[2] = {HasRight ? Nearest[Cell + 1] : -1,
                       HasBelow ? Nearest[Cell + (size_t)Side] : -1};
      for (int Idx = 0; Idx < 2; Idx++) {
        int There = Others[Idx];
        if (There < 0 || SiteOf[There] == SiteOf[Here]) {
          continue;
        }
        int A = SiteOf[Here];
        int B = SiteOf[There];
        double Gap = fmax(0.0, PixelDistance(Side, Here, There) - 1.0) *
                     (double)Grid->Step;
        Gaps[(A * Continents) + B] = fmin(Gaps[(A * Continents) + B], Gap);
        Gaps[(B * Continents) + A] = fmin(Gaps[(B * Continents) + A], Gap);
      }
    }
    int Measured = 0;
    for (int A = 0; A < Continents; A++) {
      double Best = HUGE_VAL;
      for (int B = 0; B < Continents; B++) {
        Best = fmin(Best, Gaps[(A * Continents) + B]);
      }
      if (Best < HUGE_VAL) {
        Nearby[Measured++] = Best;
      }
    }
    qsort(Nearby, (size_t)Measured, sizeof(double), CompareDoubles);
    cJSON_AddNumberToObject(Node, "continentsWithNeighbour", Measured);
    if (Measured > 0) {
      cJSON_AddNumberToObject(Node, "nearestContinentGapP50",
                              SortedQuantile(Nearby, Measured, ATLAS_P50));
    } else {
      cJSON_AddNullToObject(Node, "nearestContinentGapP50");
    }
  }
  free(SiteOf);
  free(ColumnRow);
  free(Nearest);
  free(Envelope);
  free(Bounds);
  free(Gaps);
  free(Nearby);
  return Ok;
}

static void AddIslands(cJSON *Node, const AtlasGrid *Grid,
                       const AtlasComponents *Comps) {
  int Bins[ATLAS_ISLAND_BINS] = {0};
  int Gated = 0;
  int Islands = 0;
  for (int Idx = 0; Idx < Comps->Count; Idx++) {
    const AtlasComponent *Comp = &Comps->Items[Idx];
    double Diameter = EquivalentDiameter(Comp->Area, Grid->Step);
    if (Comp->Border || Diameter >= ATLAS_CONTINENT_DIAMETER) {
      continue;
    }
    Islands++;
    Gated += (Diameter >= ATLAS_ISLAND_GATE_MIN &&
              Diameter <= ATLAS_ISLAND_GATE_MAX)
                 ? 1
                 : 0;
    for (int Bin = 0; Bin < ATLAS_ISLAND_BINS; Bin++) {
      if (Diameter < ATLAS_ISLAND_EDGES[Bin + 1]) {
        Bins[Bin]++;
        break;
      }
    }
  }
  double Window = (double)Grid->Side * (double)Grid->Step;
  double DensityArea = (double)ATLAS_DENSITY_SIDE * (double)ATLAS_DENSITY_SIDE;

  cJSON *IslandNode = cJSON_CreateObject();
  if (IslandNode == NULL) {
    return;
  }
  cJSON_AddNumberToObject(IslandNode, "count", Islands);
  cJSON_AddNumberToObject(IslandNode, "maxEqDiameter", ATLAS_CONTINENT_DIAMETER);
  cJSON_AddNumberToObject(IslandNode, "minResolvableEqDiameter",
                          EquivalentDiameter(1, Grid->Step));
  cJSON *BinArray = cJSON_CreateArray();
  for (int Bin = 0; BinArray != NULL && Bin < ATLAS_ISLAND_BINS; Bin++) {
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Entry, "minEqDiameter", ATLAS_ISLAND_EDGES[Bin]);
    cJSON_AddNumberToObject(Entry, "maxEqDiameter", ATLAS_ISLAND_EDGES[Bin + 1]);
    cJSON_AddNumberToObject(Entry, "count", Bins[Bin]);
    cJSON_AddItemToArray(BinArray, Entry);
  }
  cJSON_AddItemToObject(IslandNode, "bins", BinArray);
  cJSON_AddNumberToObject(IslandNode, "count100to1500", Gated);
  cJSON_AddNumberToObject(IslandNode, "count100to1500Per64kSquared",
                          (double)Gated * DensityArea / (Window * Window));
  cJSON_AddItemToObject(Node, "islands", IslandNode);
}

// Land is 8-connected (and the sea therefore 4-connected), so land touching
// only at a pixel corner is one landmass rather than two a fraction of a
// pixel apart.
static bool AtlasAddLand(cJSON *Node, const AtlasGrid *Grid) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int *Labels = (int *)malloc(Count * sizeof(int));
  int *Stack = (int *)malloc(Count * sizeof(int));
  AtlasComponents Comps = {NULL, 0, 0};
  bool Ok = Labels != NULL && Stack != NULL &&
            LabelComponents(Grid->Side, Grid->Land, 0, ATLAS_ALL_NEIGHBORS,
                            Labels, Stack, &Comps);
  free(Stack);

  AtlasPatch *Continents = NULL;
  int *ContinentOf = NULL;
  if (Ok) {
    Continents = (AtlasPatch *)malloc(
        ((size_t)Comps.Count + 1) * sizeof(AtlasPatch));
    ContinentOf = (int *)malloc(((size_t)Comps.Count + 1) * sizeof(int));
    Ok = Continents != NULL && ContinentOf != NULL;
  }
  if (Ok) {
    int LandArea = 0;
    int Largest = 0;
    int BorderCount = 0;
    int ContinentCount = 0;
    double *Extents = (double *)malloc(((size_t)Comps.Count + 1) *
                                       sizeof(double));
    Ok = Extents != NULL;
    for (int Idx = 0; Ok && Idx < Comps.Count; Idx++) {
      const AtlasComponent *Comp = &Comps.Items[Idx];
      LandArea += Comp->Area;
      Largest = (Comp->Area > Largest) ? Comp->Area : Largest;
      BorderCount += Comp->Border ? 1 : 0;
      double Diameter = EquivalentDiameter(Comp->Area, Grid->Step);
      ContinentOf[Idx] = -1;
      if (Diameter >= ATLAS_CONTINENT_DIAMETER) {
        int Span = ((Comp->MaxX - Comp->MinX) > (Comp->MaxZ - Comp->MinZ))
                       ? (Comp->MaxX - Comp->MinX)
                       : (Comp->MaxZ - Comp->MinZ);
        Extents[ContinentCount] = (double)(Span + 1) * (double)Grid->Step;
        Continents[ContinentCount] =
            (AtlasPatch){Diameter, (double)Comp->Area};
        if (ContinentCount < ATLAS_GAP_MAX_CONTINENTS) {
          ContinentOf[Idx] = ContinentCount;
        }
        ContinentCount++;
      }
    }
    if (Ok) {
      cJSON_AddNumberToObject(Node, "connectivity", ATLAS_ALL_NEIGHBORS);
      cJSON_AddNumberToObject(Node, "componentCount", Comps.Count);
      cJSON_AddNumberToObject(Node, "borderTouching", BorderCount);
      cJSON_AddNumberToObject(Node, "largestShareOfLand",
                              (LandArea > 0) ? (double)Largest / LandArea : 0.0);
      cJSON *ContinentNode = cJSON_CreateObject();
      if (ContinentNode != NULL) {
        qsort(Continents, (size_t)ContinentCount, sizeof(AtlasPatch),
              ComparePatches);
        qsort(Extents, (size_t)ContinentCount, sizeof(double), CompareDoubles);
        cJSON_AddNumberToObject(ContinentNode, "minEqDiameter",
                                ATLAS_CONTINENT_DIAMETER);
        AddPatchQuantiles(ContinentNode, Continents, ContinentCount);
        cJSON_AddNumberToObject(ContinentNode, "extentP10",
                                SortedQuantile(Extents, ContinentCount, ATLAS_P10));
        cJSON_AddNumberToObject(ContinentNode, "extentP50",
                                SortedQuantile(Extents, ContinentCount, ATLAS_P50));
        cJSON_AddNumberToObject(ContinentNode, "extentP90",
                                SortedQuantile(Extents, ContinentCount, ATLAS_P90));
        cJSON_AddNumberToObject(
            ContinentNode, "extentMax",
            (ContinentCount > 0) ? Extents[ContinentCount - 1] : 0.0);
        int GapContinents = (ContinentCount < ATLAS_GAP_MAX_CONTINENTS)
                                ? ContinentCount
                                : ATLAS_GAP_MAX_CONTINENTS;
        Ok = AddContinentGap(ContinentNode, Grid, Labels, ContinentOf,
                             GapContinents > 0 ? GapContinents : 1);
        cJSON_AddItemToObject(Node, "continents", ContinentNode);
      }
      AddIslands(Node, Grid, &Comps);
    }
    free(Extents);
  }
  free(Labels);
  free(Comps.Items);
  free(Continents);
  free(ContinentOf);
  return Ok;
}

// ---- Biome patches -----------------------------------------------------------

// Shore and water strips (rivers, lakes, beaches) between land biomes.
static bool AtlasStripBiome(int BiomeId) {
  const BiomeType *Biome = GetBiomeDef(BiomeId);
  return strcmp(Biome->Family, "coast") == 0 ||
         strcmp(Biome->Family, "water") == 0;
}

static bool AtlasOceanBiome(int BiomeId) {
  return strcmp(GetBiomeDef(BiomeId)->Family, "ocean") == 0;
}

// Area-weighted patch quantiles of the land (non-ocean) components of Class
// under Key, with their speckle share of the whole window. Class values at or
// above BIOME_REGISTRY_SIZE are left out.
static bool AddLandPatches(cJSON *Node, const char *Key, const AtlasGrid *Grid,
                           const unsigned char *Class) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int *Labels = (int *)malloc(Count * sizeof(int));
  int *Stack = (int *)malloc(Count * sizeof(int));
  AtlasComponents Comps = {NULL, 0, 0};
  bool Ok = Labels != NULL && Stack != NULL &&
            LabelComponents(Grid->Side, Class, -1, ATLAS_EDGE_NEIGHBORS,
                            Labels, Stack, &Comps);
  free(Stack);
  unsigned char *CompClass =
      Ok ? (unsigned char *)malloc((size_t)Comps.Count + 1) : NULL;
  AtlasPatch *Patches =
      Ok ? (AtlasPatch *)malloc(((size_t)Comps.Count + 1) * sizeof(AtlasPatch))
         : NULL;
  cJSON *Out = Ok ? cJSON_AddObjectToObject(Node, Key) : NULL;
  Ok = Ok && CompClass != NULL && Patches != NULL && Out != NULL;
  if (Ok) {
    for (size_t Cell = 0; Cell < Count; Cell++) {
      CompClass[Labels[Cell]] = Class[Cell];
    }
    int Land = 0;
    double Speckle = 0.0;
    for (int Idx = 0; Idx < Comps.Count; Idx++) {
      int Id = CompClass[Idx];
      if (Id >= BIOME_REGISTRY_SIZE || AtlasOceanBiome(Id)) {
        continue;
      }
      double Diameter = EquivalentDiameter(Comps.Items[Idx].Area, Grid->Step);
      Patches[Land++] = (AtlasPatch){Diameter, (double)Comps.Items[Idx].Area};
      Speckle += (Diameter < ATLAS_SPECKLE_DIAMETER)
                     ? (double)Comps.Items[Idx].Area
                     : 0.0;
    }
    qsort(Patches, (size_t)Land, sizeof(AtlasPatch), ComparePatches);
    AddPatchQuantiles(Out, Patches, Land);
    cJSON_AddNumberToObject(Out, "speckleAreaShare", Speckle / (double)Count);
  }
  free(Labels);
  free(CompClass);
  free(Patches);
  free(Comps.Items);
  return Ok;
}

// The biome classes with every shore and water strip pixel taken from its
// nearest land (non-strip, non-ocean) neighbour, one 4-neighbour ring per
// pass, so the patch sizes read as if rivers, lakes and beaches did not cut.
// Pixels no land reaches in ATLAS_STRIP_FILL_PASSES become
// BIOME_REGISTRY_SIZE.
static unsigned char *FillStrips(const AtlasGrid *Grid) {
  enum { ATLAS_STRIP_FILL_PASSES = 64 };
  static const int DX[4] = {1, -1, 0, 0};
  static const int DZ[4] = {0, 0, 1, -1};
  int Side = Grid->Side;
  size_t Count = (size_t)Side * (size_t)Side;
  unsigned char *Class = (unsigned char *)malloc(Count);
  unsigned char *Next = (unsigned char *)malloc(Count);
  unsigned char *Open = (unsigned char *)malloc(Count);
  bool Ok = Class != NULL && Next != NULL && Open != NULL;
  if (Ok) {
    for (size_t Cell = 0; Cell < Count; Cell++) {
      Class[Cell] = Grid->Biome[Cell];
      Open[Cell] = AtlasStripBiome(Grid->Biome[Cell]) ? 1U : 0U;
    }
    bool Changed = true;
    for (int Pass = 0; Pass < ATLAS_STRIP_FILL_PASSES && Changed; Pass++) {
      Changed = false;
      memcpy(Next, Class, Count);
      for (int Z = 0; Z < Side; Z++) {
        for (int X = 0; X < Side; X++) {
          size_t Cell = AtlasCell(Grid, X, Z);
          for (int Dir = 0; Open[Cell] && Dir < 4; Dir++) {
            int Nx = X + DX[Dir];
            int Nz = Z + DZ[Dir];
            if (Nx < 0 || Nz < 0 || Nx >= Side || Nz >= Side) {
              continue;
            }
            size_t From = AtlasCell(Grid, Nx, Nz);
            if (!Open[From] && !AtlasOceanBiome(Class[From])) {
              Next[Cell] = Class[From];
              Open[Cell] = 2U;
            }
          }
        }
      }
      for (size_t Cell = 0; Cell < Count; Cell++) {
        Changed = Changed || Open[Cell] == 2U;
        Open[Cell] = (Open[Cell] == 2U) ? 0U : Open[Cell];
      }
      memcpy(Class, Next, Count);
    }
    for (size_t Cell = 0; Cell < Count; Cell++) {
      Class[Cell] = Open[Cell] ? (unsigned char)BIOME_REGISTRY_SIZE : Class[Cell];
    }
  }
  free(Next);
  free(Open);
  if (!Ok) {
    free(Class);
    return NULL;
  }
  return Class;
}

// Temperature range minimum that places an ocean biome in its band: a
// sub-biome's first parent's, since the sub-biome lies inside that parent.
static float OceanBandMin(int Id) {
  const BiomeType *Biome = GetBiomeDef(Id);
  if (Biome->ParentCount > 0 && Biome->ParentIds[0] >= 0) {
    Biome = GetBiomeDef(Biome->ParentIds[0]);
  }
  return Biome->Ranges[CLIMATE_TEMPERATURE].Min;
}

// Sea temperature band of an ocean biome: the rank of its temperature range's
// minimum among the distinct minimums of every ocean biome, so a deep variant
// shares its shallow sibling's band and a sub-biome its parent's. -1 off the
// ocean.
static void OceanBands(int Bands[BIOME_REGISTRY_SIZE], int *OutCount) {
  float Mins[BIOME_REGISTRY_SIZE];
  int Distinct = 0;
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    Bands[Id] = -1;
    if (GetBiomeDef(Id)->Id != Id || !AtlasOceanBiome(Id)) {
      continue;
    }
    float Min = OceanBandMin(Id);
    bool Seen = false;
    for (int Idx = 0; Idx < Distinct; Idx++) {
      Seen = Seen || Mins[Idx] == Min;
    }
    if (!Seen) {
      Mins[Distinct++] = Min;
    }
  }
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    if (GetBiomeDef(Id)->Id != Id || !AtlasOceanBiome(Id)) {
      continue;
    }
    float Min = OceanBandMin(Id);
    int Rank = 0;
    for (int Idx = 0; Idx < Distinct; Idx++) {
      Rank += (Mins[Idx] < Min) ? 1 : 0;
    }
    Bands[Id] = Rank;
  }
  *OutCount = Distinct;
}

static int PixelBand(const int Bands[BIOME_REGISTRY_SIZE],
                     const AtlasGrid *Grid, int X, int Z) {
  if (X >= Grid->Side || Z >= Grid->Side) {
    return -1;
  }
  int Id = Grid->Biome[AtlasCell(Grid, X, Z)];
  return (Id < BIOME_REGISTRY_SIZE) ? Bands[Id] : -1;
}

// Edge-adjacent ocean pixel pairs whose sea temperature bands differ by more
// than one: an ice floe in temperate water, or a skipped band.
static int CountOceanBandJumps(const AtlasGrid *Grid, int *OutBands) {
  int Bands[BIOME_REGISTRY_SIZE];
  OceanBands(Bands, OutBands);
  int Jumps = 0;
  for (int Z = 0; Z < Grid->Side; Z++) {
    for (int X = 0; X < Grid->Side; X++) {
      int Own = PixelBand(Bands, Grid, X, Z);
      int Right = PixelBand(Bands, Grid, X + 1, Z);
      int Down = PixelBand(Bands, Grid, X, Z + 1);
      Jumps += (Own >= 0 && Right >= 0 && abs(Own - Right) > 1) ? 1 : 0;
      Jumps += (Own >= 0 && Down >= 0 && abs(Own - Down) > 1) ? 1 : 0;
    }
  }
  return Jumps;
}

static bool AtlasAddBiomes(cJSON *Node, const AtlasGrid *Grid) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int *Labels = (int *)malloc(Count * sizeof(int));
  int *Stack = (int *)malloc(Count * sizeof(int));
  AtlasComponents Comps = {NULL, 0, 0};
  bool Ok = Labels != NULL && Stack != NULL &&
            LabelComponents(Grid->Side, Grid->Biome, -1, ATLAS_EDGE_NEIGHBORS,
                            Labels, Stack, &Comps);
  free(Labels);
  free(Stack);
  AtlasPatch *Patches =
      Ok ? (AtlasPatch *)malloc(((size_t)Comps.Count + 1) * sizeof(AtlasPatch))
         : NULL;
  Ok = Ok && Patches != NULL;
  if (Ok) {
    bool Seen[BIOME_REGISTRY_SIZE] = {false};
    int Distinct = 0;
    double Speckle = 0.0;
    for (size_t Cell = 0; Cell < Count; Cell++) {
      int Id = Grid->Biome[Cell];
      Distinct += (Id < BIOME_REGISTRY_SIZE && !Seen[Id]) ? 1 : 0;
      if (Id < BIOME_REGISTRY_SIZE) {
        Seen[Id] = true;
      }
    }
    for (int Idx = 0; Idx < Comps.Count; Idx++) {
      double Diameter = EquivalentDiameter(Comps.Items[Idx].Area, Grid->Step);
      Patches[Idx] = (AtlasPatch){Diameter, (double)Comps.Items[Idx].Area};
      Speckle += (Diameter < ATLAS_SPECKLE_DIAMETER)
                     ? (double)Comps.Items[Idx].Area
                     : 0.0;
    }
    qsort(Patches, (size_t)Comps.Count, sizeof(AtlasPatch), ComparePatches);
    cJSON_AddNumberToObject(Node, "distinct", Distinct);
    AddPatchQuantiles(Node, Patches, Comps.Count);
    cJSON_AddNumberToObject(Node, "speckleMaxEqDiameter", ATLAS_SPECKLE_DIAMETER);
    cJSON_AddNumberToObject(Node, "speckleAreaShare", Speckle / (double)Count);
    int Bands = 0;
    int Jumps = CountOceanBandJumps(Grid, &Bands);
    cJSON_AddNumberToObject(Node, "oceanBands", Bands);
    cJSON_AddNumberToObject(Node, "oceanBandJumps", Jumps);
  }
  free(Patches);
  free(Comps.Items);
  Ok = Ok && AddLandPatches(Node, "land", Grid, Grid->Biome);
  unsigned char *Core = Ok ? FillStrips(Grid) : NULL;
  Ok = Ok && Core != NULL && AddLandPatches(Node, "landNoStrips", Grid, Core);
  free(Core);
  return Ok;
}

// ---- Height and slope histograms --------------------------------------------

// Smallest height whose cumulative count reaches Q of Total, over Bins[First,
// Last).
static int HistogramQuantile(const int *Bins, int First, int Last, int Total,
                             double Q) {
  long long Running = 0;
  for (int Bin = First; Bin < Last; Bin++) {
    Running += Bins[Bin];
    if ((double)Running >= Q * (double)Total && Running > 0) {
      return Bin - ATLAS_HEIGHT_OFFSET;
    }
  }
  return Last - 1 - ATLAS_HEIGHT_OFFSET;
}

static bool AtlasAddHeight(cJSON *Node, const AtlasGrid *Grid) {
  int *Bins = (int *)calloc(ATLAS_HEIGHT_BINS, sizeof(int));
  if (Bins == NULL) {
    return false;
  }
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int LandCount = 0;
  int SeaCount = 0;
  int LandMax = SEA_LEVEL;
  size_t LandMaxCell = 0;
  int SeaMin = SEA_LEVEL;
  for (size_t Cell = 0; Cell < Count; Cell++) {
    int Surface = Grid->Surface[Cell];
    int Bin = Surface + ATLAS_HEIGHT_OFFSET;
    Bins[ClampInt(Bin, 0, ATLAS_HEIGHT_BINS - 1)]++;
    if (Grid->Land[Cell]) {
      if (LandCount == 0 || Surface > LandMax) {
        LandMax = Surface;
        LandMaxCell = Cell;
      }
      LandCount++;
    } else {
      SeaMin = (SeaCount == 0 || Surface < SeaMin) ? Surface : SeaMin;
      SeaCount++;
    }
  }
  int SeaTop = SEA_LEVEL + ATLAS_HEIGHT_OFFSET + 1;
  cJSON_AddNumberToObject(
      Node, "landP50",
      HistogramQuantile(Bins, SeaTop, ATLAS_HEIGHT_BINS, LandCount, ATLAS_P50));
  cJSON_AddNumberToObject(
      Node, "landP95",
      HistogramQuantile(Bins, SeaTop, ATLAS_HEIGHT_BINS, LandCount, ATLAS_P95));
  cJSON_AddNumberToObject(
      Node, "landP99",
      HistogramQuantile(Bins, SeaTop, ATLAS_HEIGHT_BINS, LandCount, ATLAS_P99));
  cJSON_AddNumberToObject(Node, "landMax", LandMax);
  // Block column at the centre of the highest land pixel.
  int MaxPx = (int)(LandMaxCell % (size_t)Grid->Side);
  int MaxPz = (int)(LandMaxCell / (size_t)Grid->Side);
  int HalfStep = Grid->Step / 2;
  int MaxX = Grid->OriginX + (MaxPx * Grid->Step) + HalfStep;
  int MaxZ = Grid->OriginZ + (MaxPz * Grid->Step) + HalfStep;
  cJSON_AddNumberToObject(Node, "landMaxX", MaxX);
  cJSON_AddNumberToObject(Node, "landMaxZ", MaxZ);
  cJSON *TopBand = cJSON_CreateObject();
  cJSON *TopShares = cJSON_CreateArray();
  if (TopBand != NULL && TopShares != NULL) {
    cJSON_AddNumberToObject(TopBand, "from", ATLAS_TOP_BAND_FROM);
    cJSON_AddNumberToObject(TopBand, "binSize", ATLAS_TOP_BAND_BIN);
    for (int First = ATLAS_TOP_BAND_FROM + ATLAS_HEIGHT_OFFSET;
         First + ATLAS_TOP_BAND_BIN <= ATLAS_HEIGHT_BINS;
         First += ATLAS_TOP_BAND_BIN) {
      int Sum = 0;
      for (int Bin = First; Bin < First + ATLAS_TOP_BAND_BIN; Bin++) {
        Sum += Bins[Bin];
      }
      if (First - ATLAS_HEIGHT_OFFSET > LandMax) {
        break;
      }
      cJSON_AddItemToArray(
          TopShares,
          cJSON_CreateNumber((LandCount > 0) ? (double)Sum / LandCount : 0.0));
    }
    cJSON_AddItemToObject(TopBand, "landShares", TopShares);
    TopShares = NULL;
    cJSON_AddItemToObject(Node, "landTopBand", TopBand);
    TopBand = NULL;
  }
  cJSON_Delete(TopBand);
  cJSON_Delete(TopShares);
  cJSON_AddNumberToObject(
      Node, "seaP50", HistogramQuantile(Bins, 0, SeaTop, SeaCount, ATLAS_P50));
  cJSON_AddNumberToObject(Node, "seaMin", SeaMin);
  cJSON_AddNumberToObject(Node, "binSize", ATLAS_HISTOGRAM_STEP);
  cJSON *Histogram = cJSON_CreateArray();
  for (int First = 0; Histogram != NULL && First < ATLAS_HEIGHT_BINS;
       First += ATLAS_HISTOGRAM_STEP) {
    int Sum = 0;
    for (int Bin = First; Bin < First + ATLAS_HISTOGRAM_STEP; Bin++) {
      Sum += Bins[Bin];
    }
    if (Sum == 0) {
      continue;
    }
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Entry, "min", First - ATLAS_HEIGHT_OFFSET);
    cJSON_AddNumberToObject(Entry, "fraction", (double)Sum / (double)Count);
    cJSON_AddItemToArray(Histogram, Entry);
  }
  cJSON_AddItemToObject(Node, "histogram", Histogram);
  free(Bins);
  return true;
}

static double SlopeQuantile(const int *Fine, int Total, double Q) {
  long long Running = 0;
  for (int Bin = 0; Bin < ATLAS_SLOPE_FINE_BINS; Bin++) {
    Running += Fine[Bin];
    if ((double)Running >= Q * (double)Total && Running > 0) {
      return (double)Bin * (double)ATLAS_SLOPE_BIN_WIDTH;
    }
  }
  return (double)ATLAS_SLOPE_FINE_BINS * (double)ATLAS_SLOPE_BIN_WIDTH;
}

// Rise per block over land, from central differences at the pixel spacing:
// a terrain slope only at fine spacing; at coarse spacing it measures the
// smoothed macro gradient.
static bool AtlasAddSlope(cJSON *Node, const AtlasGrid *Grid) {
  int Fine[ATLAS_SLOPE_FINE_BINS] = {0};
  int Coarse[ATLAS_SLOPE_COARSE_BINS] = {0};
  int Total = 0;
  float Spacing = (float)(2 * Grid->Step);
  for (int Pz = 1; Pz < Grid->Side - 1; Pz++) {
    for (int Px = 1; Px < Grid->Side - 1; Px++) {
      if (!Grid->Land[AtlasCell(Grid, Px, Pz)]) {
        continue;
      }
      float Dx = (float)(Grid->Surface[AtlasCell(Grid, Px + 1, Pz)] -
                         Grid->Surface[AtlasCell(Grid, Px - 1, Pz)]) /
                 Spacing;
      float Dz = (float)(Grid->Surface[AtlasCell(Grid, Px, Pz + 1)] -
                         Grid->Surface[AtlasCell(Grid, Px, Pz - 1)]) /
                 Spacing;
      float Slope = sqrtf((Dx * Dx) + (Dz * Dz));
      int Bin = (int)(Slope / ATLAS_SLOPE_BIN_WIDTH);
      Fine[(Bin < ATLAS_SLOPE_FINE_BINS) ? Bin : ATLAS_SLOPE_FINE_BINS - 1]++;
      int Band = ATLAS_SLOPE_COARSE_BINS - 1;
      while (Band > 0 && Slope < ATLAS_SLOPE_COARSE_EDGES[Band]) {
        Band--;
      }
      Coarse[Band]++;
      Total++;
    }
  }
  cJSON_AddNumberToObject(Node, "blocksPerPixel", Grid->Step);
  cJSON_AddNumberToObject(Node, "landSamples", Total);
  cJSON_AddNumberToObject(Node, "p50", SlopeQuantile(Fine, Total, ATLAS_P50));
  cJSON_AddNumberToObject(Node, "p90", SlopeQuantile(Fine, Total, ATLAS_P90));
  cJSON_AddNumberToObject(Node, "p99", SlopeQuantile(Fine, Total, ATLAS_P99));
  cJSON *Histogram = cJSON_CreateArray();
  for (int Band = 0; Histogram != NULL && Band < ATLAS_SLOPE_COARSE_BINS;
       Band++) {
    cJSON *Entry = cJSON_CreateObject();
    if (Entry == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Entry, "min",
                            (double)ATLAS_SLOPE_COARSE_EDGES[Band]);
    cJSON_AddNumberToObject(
        Entry, "fraction",
        (Total > 0) ? (double)Coarse[Band] / (double)Total : 0.0);
    cJSON_AddItemToArray(Histogram, Entry);
  }
  cJSON_AddItemToObject(Node, "histogram", Histogram);
  return true;
}

static void AddCoastQuantiles(cJSON *Node, const char *Key, float *Values,
                              int Count) {
  static const double QUANTILES[] = {0.1, 0.5, 0.9};
  static const char *const NAMES[] = {"p10", "p50", "p90"};
  cJSON *Entry = cJSON_CreateObject();
  if (Entry == NULL) {
    return;
  }
  qsort(Values, (size_t)Count, sizeof(float), CompareFloats);
  cJSON_AddNumberToObject(Entry, "samples", Count);
  for (size_t Idx = 0; Count > 0 && Idx < sizeof(QUANTILES) / sizeof(QUANTILES[0]);
       Idx++) {
    int Rank = (int)(QUANTILES[Idx] * (double)(Count - 1));
    cJSON_AddNumberToObject(Entry, NAMES[Idx], (double)Values[Rank]);
  }
  cJSON_AddItemToObject(Node, Key, Entry);
}

// Quantiles of the signed coast distance (blocks, positive inland) over land
// and over sea columns: how far inland the land reaches and how wide the
// shelves and abyssal plains are, for tuning the coast and height splines.
static bool AtlasAddCoast(cJSON *Node, const AtlasGrid *Grid) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  float *Land = (float *)malloc(Count * sizeof(float));
  float *Sea = (float *)malloc(Count * sizeof(float));
  if (Land == NULL || Sea == NULL) {
    free(Land);
    free(Sea);
    return false;
  }
  int LandCount = 0;
  int SeaCount = 0;
  for (size_t Cell = 0; Cell < Count; Cell++) {
    if (Grid->Land[Cell]) {
      Land[LandCount++] = Grid->Coast[Cell];
    } else {
      Sea[SeaCount++] = Grid->Coast[Cell];
    }
  }
  AddCoastQuantiles(Node, "land", Land, LandCount);
  AddCoastQuantiles(Node, "sea", Sea, SeaCount);
  free(Land);
  free(Sea);
  return true;
}

// Second moments of one belt component, for its principal axes.
typedef struct {
  double Count;
  double SumX;
  double SumZ;
  double SumXX;
  double SumZZ;
  double SumXZ;
} AtlasMoments;

// Length of a belt along its principal axis (the full extent of a uniform
// bar, sqrt(12 * largest variance)), in blocks; its width is its area over
// that length, which stays right for a curved belt.
static double BeltLength(const AtlasMoments *Moments, int Step) {
  const double BAR_FACTOR = 12.0;
  const double HALF = 0.5;
  double Count = Moments->Count;
  double MeanX = Moments->SumX / Count;
  double MeanZ = Moments->SumZ / Count;
  double Vxx = (Moments->SumXX / Count) - (MeanX * MeanX);
  double Vzz = (Moments->SumZZ / Count) - (MeanZ * MeanZ);
  double Vxz = (Moments->SumXZ / Count) - (MeanX * MeanZ);
  double Mid = HALF * (Vxx + Vzz);
  double Spread = sqrt((HALF * (Vxx - Vzz) * HALF * (Vxx - Vzz)) + (Vxz * Vxz));
  return sqrt(BAR_FACTOR * (Mid + Spread)) * (double)Step;
}

// Land height and ruggedness: the share of land above ATLAS_HIGH_LAND, plains
// and belt shares, and the mountain belts (land at or above the belt
// ruggedness, 8-connected) with their length, width and elongation quantiles
// weighted by area.
static bool AtlasAddRelief(cJSON *Node, const AtlasGrid *Grid) {
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  unsigned char *Class = (unsigned char *)calloc(Count, 1);
  int *Labels = (int *)malloc(Count * sizeof(int));
  int *Stack = (int *)malloc(Count * sizeof(int));
  AtlasComponents Comps = {NULL, 0, 0};
  bool Ok = Class != NULL && Labels != NULL && Stack != NULL;
  int LandCount = 0;
  int HighCount = 0;
  int PlainsCount = 0;
  int BeltCount = 0;
  for (int Pz = 0; Ok && Pz < Grid->Side; Pz++) {
    for (int Px = 0; Px < Grid->Side; Px++) {
      size_t Cell = AtlasCell(Grid, Px, Pz);
      bool Land = Grid->Land[Cell] != 0;
      bool Belt = Land && Grid->Rugged[Cell] >= ATLAS_BELT_RUGGEDNESS;
      Class[Cell] = Belt ? 1U : 0U;
      LandCount += Land ? 1 : 0;
      HighCount += (Land && Grid->Surface[Cell] > ATLAS_HIGH_LAND) ? 1 : 0;
      PlainsCount +=
          (Land && Grid->Rugged[Cell] < ATLAS_PLAINS_RUGGEDNESS) ? 1 : 0;
      BeltCount += Belt ? 1 : 0;
    }
  }
  Ok = Ok && LabelComponents(Grid->Side, Class, 0, ATLAS_ALL_NEIGHBORS, Labels,
                             Stack, &Comps);
  AtlasMoments *Moments = NULL;
  if (Ok) {
    Moments = (AtlasMoments *)calloc((size_t)Comps.Count + 1, sizeof(AtlasMoments));
    Ok = Moments != NULL;
  }
  if (Ok) {
    for (int Pz = 0; Pz < Grid->Side; Pz++) {
      for (int Px = 0; Px < Grid->Side; Px++) {
        int Label = Labels[AtlasCell(Grid, Px, Pz)];
        if (Label < 0) {
          continue;
        }
        AtlasMoments *Item = &Moments[Label];
        double X = (double)Px;
        double Z = (double)Pz;
        Item->Count += 1.0;
        Item->SumX += X;
        Item->SumZ += Z;
        Item->SumXX += X * X;
        Item->SumZZ += Z * Z;
        Item->SumXZ += X * Z;
      }
    }
    double Land = (LandCount > 0) ? (double)LandCount : 1.0;
    cJSON_AddNumberToObject(Node, "landAbove200", (double)HighCount / Land);
    cJSON_AddNumberToObject(Node, "plainsShare", (double)PlainsCount / Land);
    cJSON_AddNumberToObject(Node, "beltShare", (double)BeltCount / Land);
    AtlasPatch *Lengths = (AtlasPatch *)malloc(((size_t)Comps.Count + 1) * sizeof(AtlasPatch));
    AtlasPatch *Widths = (AtlasPatch *)malloc(((size_t)Comps.Count + 1) * sizeof(AtlasPatch));
    AtlasPatch *Ratios = (AtlasPatch *)malloc(((size_t)Comps.Count + 1) * sizeof(AtlasPatch));
    Ok = Lengths != NULL && Widths != NULL && Ratios != NULL;
    int Belts = 0;
    for (int Idx = 0; Ok && Idx < Comps.Count; Idx++) {
      int Area = Comps.Items[Idx].Area;
      if (EquivalentDiameter(Area, Grid->Step) < ATLAS_BELT_MIN_DIAMETER) {
        continue;
      }
      double Blocks = (double)Area * (double)Grid->Step * (double)Grid->Step;
      double Length = BeltLength(&Moments[Idx], Grid->Step);
      double Width = Blocks / Length;
      Lengths[Belts] = (AtlasPatch){Length, Blocks};
      Widths[Belts] = (AtlasPatch){Width, Blocks};
      Ratios[Belts] = (AtlasPatch){Length / Width, Blocks};
      Belts++;
    }
    if (Ok) {
      cJSON *BeltNode = cJSON_CreateObject();
      if (BeltNode != NULL) {
        cJSON_AddNumberToObject(BeltNode, "ruggedness", ATLAS_BELT_RUGGEDNESS);
        cJSON_AddNumberToObject(BeltNode, "minEqDiameter", ATLAS_BELT_MIN_DIAMETER);
        cJSON_AddNumberToObject(BeltNode, "count", Belts);
        qsort(Lengths, (size_t)Belts, sizeof(AtlasPatch), ComparePatches);
        qsort(Widths, (size_t)Belts, sizeof(AtlasPatch), ComparePatches);
        qsort(Ratios, (size_t)Belts, sizeof(AtlasPatch), ComparePatches);
        cJSON_AddNumberToObject(BeltNode, "lengthP50ByArea",
                                PatchQuantile(Lengths, Belts, ATLAS_P50, true));
        cJSON_AddNumberToObject(BeltNode, "lengthP90ByArea",
                                PatchQuantile(Lengths, Belts, ATLAS_P90, true));
        cJSON_AddNumberToObject(BeltNode, "widthP50ByArea",
                                PatchQuantile(Widths, Belts, ATLAS_P50, true));
        cJSON_AddNumberToObject(BeltNode, "elongationP50ByArea",
                                PatchQuantile(Ratios, Belts, ATLAS_P50, true));
        cJSON_AddItemToObject(Node, "belts", BeltNode);
      }
    }
    free(Lengths);
    free(Widths);
    free(Ratios);
  }
  free(Class);
  free(Labels);
  free(Stack);
  free(Moments);
  free(Comps.Items);
  return Ok;
}

// River pixels reachable from the sea through river pixels (connected), and
// those whose level is reached without climbing (draining): a priority flood
// from the sea over the rasterised levels. With BorderOutlets, river pixels on
// the window's edge that the network drains beyond it are outlets too, so
// rivers the window cuts off from their mouths are not counted as lost.
static bool AddRiverFlood(cJSON *Node, const AtlasGrid *Grid,
                          bool BorderOutlets) {
  static const int NEIGHBOR_DX[ATLAS_ALL_NEIGHBORS] = {1, -1, 0, 0,
                                                       1, 1, -1, -1};
  static const int NEIGHBOR_DZ[ATLAS_ALL_NEIGHBORS] = {0, 0, 1, -1,
                                                       1, -1, 1, -1};
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int *Spill = (int *)malloc(Count * sizeof(int));
  int *Next = (int *)malloc(Count * sizeof(int));
  int *Heads = (int *)malloc(ATLAS_RIVER_LEVELS * sizeof(int));
  if (Spill == NULL || Next == NULL || Heads == NULL) {
    free(Spill);
    free(Next);
    free(Heads);
    return false;
  }
  long RiverPixels = 0;
  for (size_t Cell = 0; Cell < Count; Cell++) {
    RiverPixels += (Grid->River[Cell] != ATLAS_RIVER_NONE) ? 1 : 0;
    Spill[Cell] = -1;
    Next[Cell] = -1;
  }
  for (int Level = 0; Level < ATLAS_RIVER_LEVELS; Level++) {
    Heads[Level] = -1;
  }
  long Reached = 0;
  long Draining = 0;
  for (size_t Cell = 0; Cell < Count; Cell++) {
    int Px = (int)(Cell % (size_t)Grid->Side);
    int Pz = (int)(Cell / (size_t)Grid->Side);
    bool Border = Px == 0 || Pz == 0 || Px == Grid->Side - 1 || Pz == Grid->Side - 1;
    if (!Grid->Land[Cell]) {
      Spill[Cell] = 0;
      Next[Cell] = Heads[0];
      Heads[0] = (int)Cell;
    } else if (BorderOutlets && Border && Grid->River[Cell] == ATLAS_RIVER_DRAINS) {
      // A river the network drains beyond the window leaves through its edge.
      int Water = ClampInt(Grid->RiverWater[Cell] - SEA_LEVEL, 0,
                           ATLAS_RIVER_LEVELS - 1);
      Spill[Cell] = Water;
      Next[Cell] = Heads[Water];
      Heads[Water] = (int)Cell;
      Reached++;
      Draining++;
    }
  }
  for (int Level = 0; Level < ATLAS_RIVER_LEVELS; Level++) {
    while (Heads[Level] >= 0) {
      int Cell = Heads[Level];
      Heads[Level] = Next[Cell];
      int Cx = Cell % Grid->Side;
      int Cz = Cell / Grid->Side;
      for (int Dir = 0; Dir < ATLAS_ALL_NEIGHBORS; Dir++) {
        int Nx = Cx + NEIGHBOR_DX[Dir];
        int Nz = Cz + NEIGHBOR_DZ[Dir];
        if (Nx < 0 || Nz < 0 || Nx >= Grid->Side || Nz >= Grid->Side) {
          continue;
        }
        int Near = (Nz * Grid->Side) + Nx;
        if (Grid->River[Near] == ATLAS_RIVER_NONE || Spill[Near] >= 0) {
          continue;
        }
        int Water = ClampInt(Grid->RiverWater[Near] - SEA_LEVEL, 0,
                             ATLAS_RIVER_LEVELS - 1);
        int Level2 = (Water > Level) ? Water : Level;
        Spill[Near] = Level2;
        Reached++;
        Draining += (Level2 == Water) ? 1 : 0;
        Next[Near] = Heads[Level2];
        Heads[Level2] = Near;
      }
    }
  }
  free(Spill);
  free(Next);
  free(Heads);
  const char *Connected = BorderOutlets ? "floodBorderConnectedShare"
                                        : "floodConnectedShare";
  const char *Drains = BorderOutlets ? "floodBorderDrainingShare"
                                     : "floodDrainingShare";
  if (!BorderOutlets) {
    cJSON_AddNumberToObject(Node, "riverPixels", (double)RiverPixels);
  }
  cJSON_AddNumberToObject(Node, Connected,
                          (RiverPixels > 0) ? (double)Reached / (double)RiverPixels : 0.0);
  cJSON_AddNumberToObject(Node, Drains,
                          (RiverPixels > 0) ? (double)Draining / (double)RiverPixels : 0.0);
  return true;
}

static void AddDoubleQuantiles(cJSON *Node, const char *Key, double *Values,
                               int Count, double Limit) {
  cJSON *Quantiles = cJSON_CreateObject();
  if (Quantiles == NULL) {
    return;
  }
  cJSON_AddNumberToObject(Quantiles, "count", Count);
  if (Count > 0) {
    qsort(Values, (size_t)Count, sizeof(double), CompareDoubles);
    int Above = 0;
    for (int Idx = 0; Idx < Count; Idx++) {
      Above += (Values[Idx] > Limit) ? 1 : 0;
    }
    cJSON_AddNumberToObject(Quantiles, "p50", SortedQuantile(Values, Count, ATLAS_P50));
    cJSON_AddNumberToObject(Quantiles, "p90", SortedQuantile(Values, Count, ATLAS_P90));
    cJSON_AddNumberToObject(Quantiles, "p99", SortedQuantile(Values, Count, ATLAS_P99));
    cJSON_AddNumberToObject(Quantiles, "max", Values[Count - 1]);
    cJSON_AddNumberToObject(Quantiles, "limit", Limit);
    cJSON_AddNumberToObject(Quantiles, "shareAboveLimit", (double)Above / (double)Count);
  }
  cJSON_AddItemToObject(Node, Key, Quantiles);
}

// The lattice columns around a lake (its pixel box plus ATLAS_LEVEE_MARGIN)
// that lie outside every lake, nearest this one, and whose base the bank rule
// raised: the levees that hold the lake where its basin's low ground crosses
// the lake's edge.
static bool SurveyLevees(const AtlasGrid *Grid, int MinPx, int MaxPx, int MinPz,
                         int MaxPz) {
  AtlasRiverStats *Stats = Grid->Rivers;
  int LowX = FloorDiv(Grid->OriginX + (MinPx * Grid->Step) - ATLAS_LEVEE_MARGIN,
                      SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  int HighX = Grid->OriginX + ((MaxPx + 1) * Grid->Step) + ATLAS_LEVEE_MARGIN;
  int LowZ = FloorDiv(Grid->OriginZ + (MinPz * Grid->Step) - ATLAS_LEVEE_MARGIN,
                      SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  int HighZ = Grid->OriginZ + ((MaxPz + 1) * Grid->Step) + ATLAS_LEVEE_MARGIN;
  for (int Z = LowZ; Z <= HighZ; Z += SHAPE_LATTICE_STEP) {
    for (int X = LowX; X <= HighX; X += SHAPE_LATTICE_STEP) {
      RiverColumn River = SampleRiverColumnAt(X, Z, Grid->Seed);
      if (River.Lake || !(River.LakeEdge < (float)ATLAS_LEVEE_MARGIN) ||
          River.LakeEdge > River.Edge) {
        continue;
      }
      ColumnShape Shape = EvaluateColumnShape(X, Z, Grid->Seed);
      if (!(Shape.Levee > 0.0F)) {
        continue;
      }
      if (!PushDouble(&Stats->Levee, &Stats->LeveeCount, &Stats->LeveeCapacity,
                      (double)Shape.Levee)) {
        return false;
      }
      if (Shape.Levee > Stats->LeveeMax) {
        Stats->LeveeMax = Shape.Levee;
        Stats->LeveeMaxX = X;
        Stats->LeveeMaxZ = Z;
      }
    }
  }
  return true;
}

// Lakes as 8-connected pixels of one lake id: their count, area and size, and
// the levee survey around each (fine passes only).
static bool AddLakes(cJSON *Node, const AtlasGrid *Grid) {
  static const char *const SINK_KEYS[RIVER_SINK_OVERSIZED + 1] = {
      "notSinks", "endorheicSinks", "dryResolvedSinks", "lakeSinks",
      "oversizedSinks"};
  static const int NEIGHBOR_DX[ATLAS_ALL_NEIGHBORS] = {1, -1, 0, 0,
                                                       1, 1, -1, -1};
  static const int NEIGHBOR_DZ[ATLAS_ALL_NEIGHBORS] = {0, 0, 1, -1,
                                                       1, -1, 1, -1};
  const double DIAMETER_LIMIT = 512.0;
  AtlasRiverStats *Stats = Grid->Rivers;
  size_t Count = (size_t)Grid->Side * (size_t)Grid->Side;
  int *Labels = (int *)malloc(Count * sizeof(int));
  int *Stack = (int *)malloc(Count * sizeof(int));
  double *Diameters = NULL;
  int DiameterCount = 0;
  int DiameterCapacity = 0;
  bool Ok = Labels != NULL && Stack != NULL;
  long LandPixels = 0;
  long LakePixels = 0;
  // Land pixels a lake claims, and those of them whose lattice column stands
  // at or above the lake's level: sills over higher water nearby and dry lake
  // beds, all and of sink lakes alone (not ponds).
  long ClaimedPixels = 0;
  long SillPixels = 0;
  long DryBedPixels = 0;
  long SinkClaimedPixels = 0;
  long SinkDryBedPixels = 0;
  int SinkLakes = 0;
  int Ponds = 0;
  int Fragments = 0;
  // The largest sink lake and pond: area, a pixel of each, and its level.
  int BestArea[2] = {0, 0};
  int BestCell[2] = {0, 0};
  bool Survey = Grid->Step <= ATLAS_RIDGE_MAX_STEP;
  for (size_t Pixel = 0; Ok && Pixel < Count; Pixel++) {
    Labels[Pixel] = -1;
  }
  for (size_t Start = 0; Ok && Start < Count; Start++) {
    LandPixels += Grid->Land[Start] ? 1 : 0;
    if (Grid->Land[Start] && Grid->LakeWater[Start] != RIVER_NO_WATER) {
      ClaimedPixels++;
      SillPixels += (Grid->LakeDry[Start] == ATLAS_LAKE_SILL) ? 1 : 0;
      DryBedPixels += (Grid->LakeDry[Start] == ATLAS_LAKE_DRY_BED) ? 1 : 0;
      if ((Grid->LakeId[Start] & RIVER_POND_ID_BIT) == 0U) {
        SinkClaimedPixels++;
        SinkDryBedPixels += (Grid->LakeDry[Start] == ATLAS_LAKE_DRY_BED) ? 1 : 0;
      }
    }
    if (Grid->River[Start] != ATLAS_RIVER_LAKE || Labels[Start] >= 0) {
      continue;
    }
    uint32_t Id = Grid->LakeId[Start];
    int Area = 0;
    int MinPx = Grid->Side;
    int MaxPx = -1;
    int MinPz = Grid->Side;
    int MaxPz = -1;
    int Top = 0;
    Stack[Top++] = (int)Start;
    Labels[Start] = (int)Start;
    while (Top > 0) {
      int Cell = Stack[--Top];
      int Px = Cell % Grid->Side;
      int Pz = Cell / Grid->Side;
      Area++;
      MinPx = (Px < MinPx) ? Px : MinPx;
      MaxPx = (Px > MaxPx) ? Px : MaxPx;
      MinPz = (Pz < MinPz) ? Pz : MinPz;
      MaxPz = (Pz > MaxPz) ? Pz : MaxPz;
      for (int Dir = 0; Dir < ATLAS_ALL_NEIGHBORS; Dir++) {
        int Nx = Px + NEIGHBOR_DX[Dir];
        int Nz = Pz + NEIGHBOR_DZ[Dir];
        if (Nx < 0 || Nz < 0 || Nx >= Grid->Side || Nz >= Grid->Side) {
          continue;
        }
        size_t Next = ((size_t)Nz * (size_t)Grid->Side) + (size_t)Nx;
        if (Next < Count && Labels[Next] < 0 &&
            Grid->River[Next] == ATLAS_RIVER_LAKE && Grid->LakeId[Next] == Id &&
            Top < (int)Count) {
          Labels[Next] = (int)Start;
          Stack[Top++] = (int)Next;
        }
      }
    }
    LakePixels += Area;
    int Kind = ((Id & RIVER_POND_ID_BIT) != 0U) ? 1 : 0;
    if (Area > BestArea[Kind]) {
      BestArea[Kind] = Area;
      BestCell[Kind] = (int)Start;
    }
    double Diameter = EquivalentDiameter(Area, Grid->Step);
    if (Diameter < ATLAS_LAKE_MIN_DIAMETER) {
      Fragments++;
    } else if ((Id & RIVER_POND_ID_BIT) != 0U) {
      Ponds++;
    } else {
      SinkLakes++;
    }
    Ok = PushDouble(&Diameters, &DiameterCount, &DiameterCapacity,
                    EquivalentDiameter(Area, Grid->Step));
    if (Ok && Survey) {
      Ok = SurveyLevees(Grid, MinPx, MaxPx, MinPz, MaxPz);
    }
  }
  if (Ok) {
    const double KILO = 1000.0;
    double Extent = (double)Grid->Side * (double)Grid->Step;
    double Scale = ((double)ATLAS_DENSITY_SIDE * (double)ATLAS_DENSITY_SIDE) /
                   (Extent * Extent);
    cJSON *Lakes = cJSON_CreateObject();
    if (Lakes != NULL) {
      for (int State = RIVER_SINK_ENDORHEIC; State <= RIVER_SINK_OVERSIZED; State++) {
        cJSON_AddNumberToObject(Lakes, SINK_KEYS[State], Stats->SinkStates[State]);
      }
      cJSON_AddNumberToObject(Lakes, "sinkLakeComponents", SinkLakes);
      cJSON_AddNumberToObject(Lakes, "pondComponents", Ponds);
      cJSON_AddNumberToObject(Lakes, "minEqDiameter", ATLAS_LAKE_MIN_DIAMETER);
      cJSON_AddNumberToObject(Lakes, "smallerFragments", Fragments);
      cJSON_AddNumberToObject(Lakes, "lakesPer64kSquared",
                              (double)(SinkLakes + Ponds) * Scale);
      cJSON_AddNumberToObject(Lakes, "areaShareOfLand",
                              (LandPixels > 0) ? (double)LakePixels / (double)LandPixels
                                               : 0.0);
      cJSON_AddNumberToObject(Lakes, "dryBedShare",
                              (ClaimedPixels > 0)
                                  ? (double)DryBedPixels / (double)ClaimedPixels
                                  : 0.0);
      cJSON_AddNumberToObject(Lakes, "sinkDryBedShare",
                              (SinkClaimedPixels > 0)
                                  ? (double)SinkDryBedPixels / (double)SinkClaimedPixels
                                  : 0.0);
      cJSON_AddNumberToObject(Lakes, "sillShare",
                              (ClaimedPixels > 0)
                                  ? (double)SillPixels / (double)ClaimedPixels
                                  : 0.0);
      cJSON_AddNumberToObject(Lakes, "dryBedShareOfLand",
                              (LandPixels > 0) ? (double)DryBedPixels / (double)LandPixels
                                               : 0.0);
      cJSON_AddNumberToObject(Lakes, "submergedLinks", Stats->SubmergedLinks);
      AddDoubleQuantiles(Lakes, "eqDiameter", Diameters, DiameterCount,
                         DIAMETER_LIMIT);
      cJSON_AddBoolToObject(Lakes, "leveeSurveyed", Survey);
      cJSON_AddNumberToObject(Lakes, "leveeColumns", Stats->LeveeCount);
      cJSON_AddNumberToObject(Lakes, "leveeLengthKm",
                              (double)Stats->LeveeCount * SHAPE_LATTICE_STEP / KILO);
      AddDoubleQuantiles(Lakes, "leveeHeight", Stats->Levee, Stats->LeveeCount,
                         ATLAS_RIDGE_LIMIT);
      cJSON_AddNumberToObject(Lakes, "leveeMaxX", Stats->LeveeMaxX);
      cJSON_AddNumberToObject(Lakes, "leveeMaxZ", Stats->LeveeMaxZ);
      static const char *const BEST_KEYS[2] = {"largestSinkLake", "largestPond"};
      for (int Kind = 0; Kind < 2; Kind++) {
        cJSON *Best = (BestArea[Kind] > 0) ? cJSON_CreateObject() : NULL;
        if (Best == NULL) {
          continue;
        }
        int Px = BestCell[Kind] % Grid->Side;
        int Pz = BestCell[Kind] / Grid->Side;
        int CentreX = Grid->OriginX + (Px * Grid->Step) + (Grid->Step / 2);
        int CentreZ = Grid->OriginZ + (Pz * Grid->Step) + (Grid->Step / 2);
        cJSON_AddNumberToObject(Best, "x", CentreX);
        cJSON_AddNumberToObject(Best, "z", CentreZ);
        cJSON_AddNumberToObject(Best, "level", Grid->LakeWater[BestCell[Kind]]);
        cJSON_AddNumberToObject(Best, "eqDiameter", EquivalentDiameter(BestArea[Kind], Grid->Step));
        cJSON_AddItemToObject(Lakes, BEST_KEYS[Kind], Best);
      }
      cJSON_AddItemToObject(Node, "lakes", Lakes);
    }
  }
  free(Labels);
  free(Stack);
  free(Diameters);
  return Ok;
}

static bool AtlasAddRivers(cJSON *Node, const AtlasGrid *Grid) {
  AtlasRiverStats *Stats = Grid->Rivers;
  const double KILO = 1000.0;
  double Extent = (double)Grid->Side * (double)Grid->Step;
  double Scale = ((double)ATLAS_DENSITY_SIDE * (double)ATLAS_DENSITY_SIDE) /
                 (Extent * Extent);
  cJSON_AddBoolToObject(Node, "rasterised", Grid->RiversRasterised);
  cJSON_AddNumberToObject(Node, "cellSize", RiverCellSize());
  cJSON_AddNumberToObject(Node, "lambda", RiverLambda());
  cJSON_AddNumberToObject(Node, "sourceAccumulation", RiverSourceAccumulation());
  cJSON_AddNumberToObject(Node, "accumulationCap", RiverAccumulationCap());
  if (!Grid->RiversRasterised) {
    return true;
  }
  cJSON_AddNumberToObject(Node, "landNodes", Stats->LandNodes);
  cJSON_AddNumberToObject(Node, "endorheicNodeShare",
                          (Stats->LandNodes > 0)
                              ? (double)Stats->EndorheicNodes / (double)Stats->LandNodes
                              : 0.0);
  cJSON_AddNumberToObject(Node, "riverLinks", Stats->RiverLinks);
  cJSON_AddNumberToObject(Node, "riverNodeShare",
                          (Stats->LandNodes > 0)
                              ? (double)Stats->RiverNodes / (double)Stats->LandNodes
                              : 0.0);
  cJSON_AddNumberToObject(Node, "lengthKmPer64kSquared",
                          Stats->Length / KILO * Scale);
  cJSON_AddNumberToObject(Node, "connectedLengthShare",
                          (Stats->Length > 0.0) ? Stats->DrainingLength / Stats->Length
                                                : 0.0);
  cJSON_AddNumberToObject(Node, "uphillLinks", Stats->UphillLinks);
  cJSON_AddNumberToObject(Node, "levelSamples", (double)Stats->Samples);
  cJSON_AddNumberToObject(Node, "uphillSamples", (double)Stats->UphillSamples);
  cJSON_AddNumberToObject(Node, "perchedNodeShare",
                          (Stats->RiverNodes > 0)
                              ? (double)Stats->PerchedNodes / (double)Stats->RiverNodes
                              : 0.0);
  AddDoubleQuantiles(Node, "perchedExcess", Stats->Perched, Stats->PerchedCount,
                     ATLAS_RIDGE_LIMIT);
  AddDoubleQuantiles(Node, "ridgeCrossing", Stats->Ridge, Stats->RidgeCount,
                     ATLAS_RIDGE_LIMIT);
  static const char *const RIDGE_KEYS[ATLAS_RIDGE_KINDS] = {
      "ridgeCrossingNormal", "ridgeCrossingBreach", "ridgeCrossingLake"};
  for (int Kind = 0; Kind < ATLAS_RIDGE_KINDS; Kind++) {
    AddDoubleQuantiles(Node, RIDGE_KEYS[Kind], Stats->RidgeKind[Kind],
                       Stats->RidgeKindCount[Kind], ATLAS_RIDGE_LIMIT);
  }
  cJSON_AddNumberToObject(Node, "valleyCarveColumns", (double)Stats->ValleyCarves);
  cJSON_AddNumberToObject(Node, "canyonCapShare",
                          (Stats->ValleyCarves > 0U)
                              ? (double)Stats->CappedCarves / (double)Stats->ValleyCarves
                              : 0.0);
  cJSON_AddNumberToObject(Node, "nodeEvaluations", (double)Stats->NodeEvaluations);
  cJSON_AddNumberToObject(Node, "networkSeconds", Stats->Seconds);
  static const char *const EXAMPLE_KEYS[ATLAS_RIVER_EXAMPLES] = {
      "largest", "largestFall", "largestMouth", "highest"};
  cJSON *Examples = cJSON_CreateObject();
  for (int Kind = 0; Examples != NULL && Kind < ATLAS_RIVER_EXAMPLES; Kind++) {
    if (!Stats->HaveExample[Kind]) {
      continue;
    }
    const RiverNodeInfo *Example = &Stats->Examples[Kind];
    cJSON *Item = cJSON_CreateObject();
    if (Item == NULL) {
      continue;
    }
    cJSON_AddNumberToObject(Item, "x", Example->X);
    cJSON_AddNumberToObject(Item, "z", Example->Z);
    cJSON_AddNumberToObject(Item, "viaX", Example->ViaX);
    cJSON_AddNumberToObject(Item, "viaZ", Example->ViaZ);
    cJSON_AddNumberToObject(Item, "water", Example->Water);
    cJSON_AddNumberToObject(Item, "base", Example->Base);
    cJSON_AddNumberToObject(Item, "accumulation", Example->Accumulation);
    cJSON_AddNumberToObject(Item, "score", Stats->ExampleScore[Kind]);
    cJSON_AddItemToObject(Examples, EXAMPLE_KEYS[Kind], Item);
  }
  cJSON_AddItemToObject(Node, "examples", Examples);
  return AddLakes(Node, Grid) && AddRiverFlood(Node, Grid, false) &&
         AddRiverFlood(Node, Grid, true);
}

static const AtlasMetric ATLAS_METRICS[] = {
    {"ocean", false, AtlasAddOcean},
    {"land", false, AtlasAddLand},
    {"coast", false, AtlasAddCoast},
    {"height", false, AtlasAddHeight},
    {"relief", false, AtlasAddRelief},
    {"slope", false, AtlasAddSlope},
    {"rivers", false, AtlasAddRivers},
    {"biomes", true, AtlasAddBiomes},
};

// ---- Driver -------------------------------------------------------------------

static bool WriteJsonFile(const char *OutDir, const char *Name,
                          const char *Suffix, cJSON *Root) {
  char *Text = cJSON_Print(Root);
  if (Text == NULL) {
    return false;
  }
  char Path[FILEIO_MAX_PATH];
  int Written = snprintf(Path, sizeof(Path), "%s/%s_%s.json", OutDir, Name,
                         Suffix);
  bool Ok = false;
  if (Written >= 0 && (size_t)Written < sizeof(Path)) {
    FILE *File = fopen(Path, "wb");
    if (File != NULL) {
      Ok = fputs(Text, File) >= 0;
      Ok = (fclose(File) == 0) && Ok;
    }
  }
  cJSON_free(Text);
  return Ok;
}

static void AddAtlasHeader(cJSON *Root, const AtlasGrid *Grid, int CenterX,
                           int CenterZ, int Size) {
  char SeedText[ATLAS_SEED_CHARS];
  (void)snprintf(SeedText, sizeof(SeedText), "%llu",
                 (unsigned long long)Grid->Seed);
  cJSON_AddNumberToObject(Root, "generatorVersion", WORLDGEN_VERSION);
  cJSON_AddStringToObject(Root, "seed", SeedText);
  cJSON_AddNumberToObject(Root, "centerX", CenterX);
  cJSON_AddNumberToObject(Root, "centerZ", CenterZ);
  cJSON_AddNumberToObject(Root, "sizeBlocks", Size);
  cJSON_AddNumberToObject(Root, "blocksPerPixel", Grid->Step);
  cJSON_AddNumberToObject(Root, "side", Grid->Side);
  cJSON_AddBoolToObject(Root, "biomeLayer", Grid->Biomes);
}

bool WorldgenAtlasWrite(const char *OutDir, const char *Name, int CenterX,
                        int CenterZ, int Size, int BlocksPerPixel, bool Biomes,
                        char *Error, int ErrorSize) {
  if (Size <= 0 || BlocksPerPixel <= 0 || Size % BlocksPerPixel != 0 ||
      Size / BlocksPerPixel > WORLDGEN_ATLAS_MAX_SIDE) {
    SetError(Error, ErrorSize, "size must be a positive multiple of "
                               "blocksPerPixel with at most 2048 pixels per side",
             "");
    return false;
  }
  AtlasGrid Grid = {.OriginX = CenterX - (Size / 2),
                    .OriginZ = CenterZ - (Size / 2),
                    .Side = Size / BlocksPerPixel,
                    .Step = BlocksPerPixel,
                    .Seed = GetWorldSeed(),
                    .Biomes = Biomes};
  size_t Count = (size_t)Grid.Side * (size_t)Grid.Side;
  Grid.Surface = (int *)malloc(Count * sizeof(int));
  Grid.Coast = (float *)malloc(Count * sizeof(float));
  Grid.Rugged = (float *)malloc(Count * sizeof(float));
  Grid.Land = (unsigned char *)malloc(Count);
  Grid.Biome = Biomes ? (unsigned char *)malloc(Count) : NULL;
  Grid.Temperature = Biomes ? (unsigned char *)malloc(Count) : NULL;
  Grid.Humidity = Biomes ? (unsigned char *)malloc(Count) : NULL;
  Grid.Shadow = Biomes ? (unsigned char *)malloc(Count) : NULL;
  Grid.River = (unsigned char *)calloc(Count, 1);
  Grid.RiverWater = (int16_t *)calloc(Count, sizeof(int16_t));
  bool Lakes = RiversLoaded() && Grid.Step <= ATLAS_RIVER_MAX_STEP;
  Grid.LakeWater = Lakes ? (int16_t *)calloc(Count, sizeof(int16_t)) : NULL;
  Grid.LakeId = Lakes ? (uint32_t *)calloc(Count, sizeof(uint32_t)) : NULL;
  Grid.LakeDry = Lakes ? (unsigned char *)calloc(Count, 1) : NULL;
  AtlasRiverStats RiverStats = {0};
  Grid.Rivers = &RiverStats;
  cJSON *Root = cJSON_CreateObject();
  cJSON *Layers = cJSON_CreateArray();
  bool Ok = Grid.Surface != NULL && Grid.Coast != NULL && Grid.Rugged != NULL &&
            Grid.Land != NULL && Grid.River != NULL && Grid.RiverWater != NULL &&
            (!Lakes || (Grid.LakeWater != NULL && Grid.LakeId != NULL &&
                        Grid.LakeDry != NULL)) &&
            (!Biomes || (Grid.Biome != NULL && Grid.Temperature != NULL &&
                         Grid.Humidity != NULL && Grid.Shadow != NULL)) &&
            Root != NULL && Layers != NULL;

  if (Ok) {
    double Start = PlatformGetTime();
    int Threads = 1;
    RiverResetCarveCounts();
    double ThreadSeconds = AtlasSample(&Grid, &Threads);
    RiverCarveCounts(&RiverStats.ValleyCarves, &RiverStats.CappedCarves);
    double SampleEnd = PlatformGetTime();
    if (Lakes) {
      Grid.RiversRasterised = true;
      Ok = AtlasRasterRivers(&Grid);
    }

    AddAtlasHeader(Root, &Grid, CenterX, CenterZ, Size);
    for (size_t Idx = 0;
         Ok && Idx < sizeof(ATLAS_METRICS) / sizeof(ATLAS_METRICS[0]); Idx++) {
      const AtlasMetric *Metric = &ATLAS_METRICS[Idx];
      if (Metric->NeedsBiomes && !Biomes) {
        continue;
      }
      cJSON *Node = cJSON_CreateObject();
      Ok = Node != NULL && Metric->Add(Node, &Grid);
      cJSON_AddItemToObject(Root, Metric->Key, Node);
    }
    double MetricsEnd = PlatformGetTime();
    Ok = Ok && AtlasWriteLayers(OutDir, Name, &Grid, Layers);
    cJSON_AddItemToObject(Root, "layers", Layers);
    Layers = NULL;
    double End = PlatformGetTime();

    cJSON *Timing = cJSON_CreateObject();
    if (Timing != NULL) {
      cJSON_AddNumberToObject(Timing, "samples", (double)Count);
      cJSON_AddNumberToObject(Timing, "threads", Threads);
      cJSON_AddNumberToObject(Timing, "sampleWallSeconds", SampleEnd - Start);
      cJSON_AddNumberToObject(Timing, "microsPerSample",
                              ThreadSeconds * ATLAS_MICROS_PER_SECOND /
                                  (double)Count);
      cJSON_AddNumberToObject(Timing, "metricsSeconds", MetricsEnd - SampleEnd);
      cJSON_AddNumberToObject(Timing, "pngSeconds", End - MetricsEnd);
      cJSON_AddNumberToObject(Timing, "totalSeconds", End - Start);
      cJSON_AddItemToObject(Root, "timing", Timing);
    }
    Ok = Ok && WriteJsonFile(OutDir, Name, "atlas", Root);
  }
  cJSON_Delete(Root);
  cJSON_Delete(Layers);
  free(Grid.Surface);
  free(Grid.Coast);
  free(Grid.Rugged);
  free(Grid.Land);
  free(Grid.Biome);
  free(Grid.Temperature);
  free(Grid.Humidity);
  free(Grid.Shadow);
  free(Grid.River);
  free(Grid.RiverWater);
  free(Grid.LakeWater);
  free(Grid.LakeId);
  free(Grid.LakeDry);
  free(RiverStats.Ridge);
  for (int Kind = 0; Kind < ATLAS_RIDGE_KINDS; Kind++) {
    free(RiverStats.RidgeKind[Kind]);
  }
  free(RiverStats.Levee);
  free(RiverStats.Perched);
  if (!Ok) {
    SetError(Error, ErrorSize, "could not write the atlas for ", Name);
  }
  return Ok;
}
