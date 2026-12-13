#include "automation/worldgen_reef.h"
#include "core/fileio.h"
#include "persistence/world_save.h"
#include "platform/platform.h"
#include "third_party/cJSON.h"
#include "world/biome.h"
#include "world/block_system.h"
#include "world/cave_fields.h"
#include "world/chunk.h"
#include "world/feature.h"
#include "world/worldgen_column_cache.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  REEF_SPAN = 65536,
  REEF_STARTS = 4,
  REEF_SEARCH_RADIUS = 16384,
  REEF_MIN_SEPARATION = 1024,
  REEF_WINDOW = 128,
  // Cubes generated below the lowest surface and above the water or the
  // highest surface of a chunk column.
  REEF_CUBE_MARGIN = 16,
  // Plants need this much water over their ground, coral heads this much.
  REEF_PLANT_DEPTH = 2,
  REEF_HEAD_DEPTH = 3,
  REEF_FACES = 6
};

static const char *const REEF_BIOME = "Coral Reef";
static const double PERCENTILES[3] = {0.25, 0.5, 0.75};
static const char *const PERCENTILE_NAMES[3] = {"p25", "p50", "p75"};

typedef struct {
  int Floor[REEF_WINDOW][REEF_WINDOW];
  BlockID FloorBlock[REEF_WINDOW][REEF_WINDOW];
  unsigned char FloorBiome[REEF_WINDOW][REEF_WINDOW];
  int Top[REEF_WINDOW][REEF_WINDOW];
  BlockID TopBlock[REEF_WINDOW][REEF_WINDOW];
  int Plant[REEF_WINDOW][REEF_WINDOW];
  BlockID PlantBlock[REEF_WINDOW][REEF_WINDOW];
  int Water[REEF_WINDOW][REEF_WINDOW];
} ReefWindow;

typedef struct {
  long long Columns;
  long long Floor[BLOCK_REGISTRY_SIZE];
  long long Top[BLOCK_REGISTRY_SIZE];
  long long Plants;
  long long PlantShallow;
  long long PlantKinds[BLOCK_REGISTRY_SIZE];
  long long Heads;
  long long HeadShallow;
  long long AirPockets;
  long long Runs[REEF_WINDOW + 1];
  double FeatureSeconds;
  double FloraSeconds;
  long long Cubes;
} ReefTotals;

typedef struct {
  ReefWindow Window;
  ReefTotals Totals;
  DenseBlockBuffer Terrain;
  int SiteX[WORLDGEN_REEF_MAX_SITES];
  int SiteZ[WORLDGEN_REEF_MAX_SITES];
  int SiteCount;
  int ReefId;
  BlockID WaterId;
} ReefWork;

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

static bool IsSubmerged(BlockID Id) {
  return BlockSubmergedFluid(Id) != (BlockID)BLOCK_ID_AIR;
}

static int CountAirBeside(const Chunk *Scratch, int Lx, int Ly, int Lz) {
  static const int OFFSETS[REEF_FACES][3] = {{1, 0, 0},  {-1, 0, 0},
                                             {0, 1, 0},  {0, -1, 0},
                                             {0, 0, 1},  {0, 0, -1}};
  int Air = 0;
  for (int Face = 0; Face < REEF_FACES; Face++) {
    int X = Lx + OFFSETS[Face][0];
    int Y = Ly + OFFSETS[Face][1];
    int Z = Lz + OFFSETS[Face][2];
    if (X < 0 || Y < 0 || Z < 0 || X >= CHUNK_SIZE || Y >= CHUNK_SIZE ||
        Z >= CHUNK_SIZE) {
      continue;
    }
    Air += ((*Scratch->Blocks)[X][Y][Z] == (BlockID)BLOCK_ID_AIR) ? 1 : 0;
  }
  return Air;
}

// Records the floor, top and plant of each column of one generated cube.
static void ScanCube(ReefWork *Work, const Chunk *Scratch, int Ox, int Oz) {
  ReefWindow *W = &Work->Window;
  int BaseY = Scratch->ChunkY * CHUNK_SIZE;
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      int Px = Ox + Lx;
      int Pz = Oz + Lz;
      for (int Ly = CHUNK_SIZE - 1; Ly >= 0; Ly--) {
        int Y = BaseY + Ly;
        BlockID Terrain = Work->Terrain[Lx][Ly][Lz];
        BlockID Final = (*Scratch->Blocks)[Lx][Ly][Lz];
        if (Terrain != 0 && Y > W->Floor[Px][Pz] &&
            GetBlockDef(Terrain)->IsSolid) {
          W->Floor[Px][Pz] = Y;
          W->FloorBlock[Px][Pz] = Terrain;
          W->FloorBiome[Px][Pz] = GetChunkBiomeAtLocal(Scratch, Lx, Ly, Lz);
        }
        if (IsSubmerged(Final)) {
          Work->Totals.AirPockets += CountAirBeside(Scratch, Lx, Ly, Lz);
          if (Y > W->Plant[Px][Pz]) {
            W->Plant[Px][Pz] = Y;
            W->PlantBlock[Px][Pz] = Final;
          }
        } else if (Final != 0 && Final != Work->WaterId &&
                   GetBlockDef(Final)->IsSolid && Y > W->Top[Px][Pz]) {
          W->Top[Px][Pz] = Y;
          W->TopBlock[Px][Pz] = Final;
        }
      }
    }
  }
}

static void GenerateChunkColumn(ReefWork *Work, Chunk *Scratch, int WindowX,
                                int WindowZ, int ChunkX, int ChunkZ) {
  uint64_t Seed = GetWorldSeed();
  ColumnCache *Cache = GetColumnCache(COLUMN_CACHE_MAIN_SLOT);
  const ColumnEntry *Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
  int Ox = (ChunkX * CHUNK_SIZE) - WindowX;
  int Oz = (ChunkZ * CHUNK_SIZE) - WindowZ;
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      Work->Window.Water[Ox + Lx][Oz + Lz] = ColumnEntryWaterLevel(Column, Lx, Lz);
    }
  }
  int HighY = (Column->MaxSurface > Column->MaxWater) ? Column->MaxSurface
                                                      : Column->MaxWater;
  int Low = FloorDiv(Column->MinSurface - REEF_CUBE_MARGIN, CHUNK_SIZE);
  int High = FloorDiv(HighY + REEF_CUBE_MARGIN, CHUNK_SIZE);
  ReefTotals *Tot = &Work->Totals;
  for (int ChunkY = High; ChunkY >= Low; ChunkY--) {
    Scratch->ChunkX = ChunkX;
    Scratch->ChunkY = ChunkY;
    Scratch->ChunkZ = ChunkZ;
    Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
    FillChunkBiomeMap(Scratch, Column);
    GenerateChunkTerrain(Scratch, Column);
    if (Scratch->Blocks == NULL) {
      continue;
    }
    memcpy(Work->Terrain, *Scratch->Blocks, sizeof(Work->Terrain));
    double Start = PlatformGetTime();
    PlaceChunkFeatures(Scratch, Cache, true);
    double FeatureEnd = PlatformGetTime();
    Column = ColumnCacheLookup(Cache, ChunkX, ChunkZ, Seed);
    PlaceChunkFlora(Scratch, Column);
    double FloraEnd = PlatformGetTime();
    Tot->FeatureSeconds += FeatureEnd - Start;
    Tot->FloraSeconds += FloraEnd - FeatureEnd;
    Tot->Cubes++;
    ScanCube(Work, Scratch, Ox, Oz);
  }
}

static void ResetWindow(ReefWindow *W) {
  for (int X = 0; X < REEF_WINDOW; X++) {
    for (int Z = 0; Z < REEF_WINDOW; Z++) {
      W->Floor[X][Z] = INT_MIN;
      W->Top[X][Z] = INT_MIN;
      W->Plant[X][Z] = INT_MIN;
    }
  }
}

static bool IsReefColumn(const ReefWork *Work, int X, int Z) {
  const ReefWindow *W = &Work->Window;
  return W->Floor[X][Z] != INT_MIN && W->FloorBiome[X][Z] == Work->ReefId &&
         W->Floor[X][Z] < W->Water[X][Z];
}

static bool IsCoralFloor(const ReefWork *Work, int X, int Z) {
  const BiomeType *Reef = GetBiomeDef(Work->ReefId);
  return IsReefColumn(Work, X, Z) &&
         Work->Window.FloorBlock[X][Z] != (BlockID)Reef->UnderwaterBlockId;
}

static void TallyWindow(ReefWork *Work) {
  const ReefWindow *W = &Work->Window;
  ReefTotals *Tot = &Work->Totals;
  for (int X = 0; X < REEF_WINDOW; X++) {
    for (int Z = 0; Z < REEF_WINDOW; Z++) {
      if (!IsReefColumn(Work, X, Z)) {
        continue;
      }
      Tot->Columns++;
      Tot->Floor[W->FloorBlock[X][Z]]++;
      int Top = (W->Top[X][Z] > W->Floor[X][Z]) ? W->Top[X][Z] : W->Floor[X][Z];
      BlockID TopBlock =
          (W->Top[X][Z] > W->Floor[X][Z]) ? W->TopBlock[X][Z] : W->FloorBlock[X][Z];
      Tot->Top[TopBlock]++;
      if (Top > W->Floor[X][Z]) {
        Tot->Heads++;
        Tot->HeadShallow +=
            (W->Water[X][Z] - W->Floor[X][Z] < REEF_HEAD_DEPTH) ? 1 : 0;
      }
      if (W->Plant[X][Z] == Top + 1) {
        Tot->Plants++;
        Tot->PlantKinds[W->PlantBlock[X][Z]]++;
        Tot->PlantShallow += (W->Water[X][Z] - Top < REEF_PLANT_DEPTH) ? 1 : 0;
      }
    }
  }
  // Runs of coral floor along x; a run touching the window edge is cut.
  for (int Z = 0; Z < REEF_WINDOW; Z++) {
    int Run = 0;
    for (int X = 0; X <= REEF_WINDOW; X++) {
      if (X < REEF_WINDOW && IsCoralFloor(Work, X, Z)) {
        Run++;
        continue;
      }
      if (Run > 0 && Run < X) {
        Tot->Runs[Run]++;
      }
      Run = 0;
    }
  }
}

static bool LocateSites(ReefWork *Work, int CenterX, int CenterZ, int Sites) {
  uint64_t Seed = GetWorldSeed();
  int Spacing = REEF_SPAN / REEF_STARTS;
  for (int Index = 0; Index < REEF_STARTS * REEF_STARTS && Work->SiteCount < Sites;
       Index++) {
    int StartX = CenterX - (REEF_SPAN / 2) + ((Index % REEF_STARTS) * Spacing) +
                 (Spacing / 2);
    int StartZ = CenterZ - (REEF_SPAN / 2) + ((Index / REEF_STARTS) * Spacing) +
                 (Spacing / 2);
    if (Index == 0) {
      StartX = CenterX;
      StartZ = CenterZ;
    }
    int FoundX = 0;
    int FoundZ = 0;
    float Distance = 0.0F;
    if (!FindBiomeLocation(Work->ReefId, StartX, StartZ, REEF_SEARCH_RADIUS,
                           Seed, &FoundX, &FoundZ, &Distance)) {
      continue;
    }
    bool Near = false;
    for (int Site = 0; Site < Work->SiteCount; Site++) {
      long long Dx = FoundX - Work->SiteX[Site];
      long long Dz = FoundZ - Work->SiteZ[Site];
      Near = Near || (Dx * Dx) + (Dz * Dz) <
                         (long long)REEF_MIN_SEPARATION * REEF_MIN_SEPARATION;
    }
    if (!Near) {
      Work->SiteX[Work->SiteCount] = FoundX;
      Work->SiteZ[Work->SiteCount] = FoundZ;
      Work->SiteCount++;
    }
  }
  return Work->SiteCount > 0;
}

static bool RunSites(ReefWork *Work) {
  Chunk *Scratch = (Chunk *)calloc(1, sizeof(Chunk));
  DenseBlockBuffer *Blocks =
      (DenseBlockBuffer *)calloc(1, sizeof(DenseBlockBuffer));
  if (Scratch == NULL || Blocks == NULL) {
    free(Scratch);
    free(Blocks);
    return false;
  }
  ChunkAttachBuffer(Scratch, Blocks);
  for (int Site = 0; Site < Work->SiteCount; Site++) {
    int WindowX =
        FloorDiv(Work->SiteX[Site] - (REEF_WINDOW / 2), CHUNK_SIZE) * CHUNK_SIZE;
    int WindowZ =
        FloorDiv(Work->SiteZ[Site] - (REEF_WINDOW / 2), CHUNK_SIZE) * CHUNK_SIZE;
    ResetWindow(&Work->Window);
    for (int Cx = 0; Cx < REEF_WINDOW / CHUNK_SIZE; Cx++) {
      for (int Cz = 0; Cz < REEF_WINDOW / CHUNK_SIZE; Cz++) {
        GenerateChunkColumn(Work, Scratch, WindowX, WindowZ,
                            (WindowX / CHUNK_SIZE) + Cx,
                            (WindowZ / CHUNK_SIZE) + Cz);
      }
    }
    TallyWindow(Work);
  }
  free(Scratch);
  free(Blocks);
  return true;
}

static cJSON *BlockCounts(const long long *Counts) {
  cJSON *Object = cJSON_CreateObject();
  for (int Id = 0; Object != NULL && Id < BLOCK_REGISTRY_SIZE; Id++) {
    if (Counts[Id] > 0) {
      cJSON_AddNumberToObject(Object, GetBlockDef(Id)->Name, (double)Counts[Id]);
    }
  }
  return Object;
}

static cJSON *RunPercentiles(const long long *Runs) {
  cJSON *Object = cJSON_CreateObject();
  long long Total = 0;
  for (int Length = 1; Length <= REEF_WINDOW; Length++) {
    Total += Runs[Length];
  }
  cJSON_AddNumberToObject(Object, "count", (double)Total);
  for (int Idx = 0; Idx < 3; Idx++) {
    long long Seen = 0;
    int Value = 0;
    for (int Length = 1; Total > 0 && Length <= REEF_WINDOW; Length++) {
      Seen += Runs[Length];
      if ((double)Seen >= PERCENTILES[Idx] * (double)Total) {
        Value = Length;
        break;
      }
    }
    cJSON_AddNumberToObject(Object, PERCENTILE_NAMES[Idx], Value);
  }
  return Object;
}

static double MeanMicros(double Seconds, long long Count) {
  const double MICROS = 1.0e6;
  return (Count > 0) ? Seconds * MICROS / (double)Count : 0.0;
}

static cJSON *BuildReport(const ReefWork *Work, double Seconds) {
  const ReefTotals *Tot = &Work->Totals;
  cJSON *Root = cJSON_CreateObject();
  if (Root == NULL) {
    return NULL;
  }
  cJSON *Sites = cJSON_AddArrayToObject(Root, "sites");
  for (int Site = 0; Sites != NULL && Site < Work->SiteCount; Site++) {
    int Pair[2] = {Work->SiteX[Site], Work->SiteZ[Site]};
    cJSON_AddItemToArray(Sites, cJSON_CreateIntArray(Pair, 2));
  }
  cJSON_AddNumberToObject(Root, "columns", (double)Tot->Columns);
  cJSON_AddItemToObject(Root, "floor", BlockCounts(Tot->Floor));
  cJSON_AddItemToObject(Root, "top", BlockCounts(Tot->Top));
  cJSON_AddItemToObject(Root, "coralRun", RunPercentiles(Tot->Runs));
  cJSON *Plants = cJSON_AddObjectToObject(Root, "plants");
  cJSON_AddNumberToObject(Plants, "columns", (double)Tot->Plants);
  cJSON_AddNumberToObject(Plants, "shallow", (double)Tot->PlantShallow);
  cJSON_AddItemToObject(Plants, "kinds", BlockCounts(Tot->PlantKinds));
  cJSON *Heads = cJSON_AddObjectToObject(Root, "heads");
  cJSON_AddNumberToObject(Heads, "columns", (double)Tot->Heads);
  cJSON_AddNumberToObject(Heads, "shallow", (double)Tot->HeadShallow);
  cJSON_AddNumberToObject(Root, "airPockets", (double)Tot->AirPockets);
  cJSON *Timing = cJSON_AddObjectToObject(Root, "timing");
  cJSON_AddNumberToObject(Timing, "cubes", (double)Tot->Cubes);
  cJSON_AddNumberToObject(Timing, "featureMicrosPerCube",
                          MeanMicros(Tot->FeatureSeconds, Tot->Cubes));
  cJSON_AddNumberToObject(Timing, "floraMicrosPerCube",
                          MeanMicros(Tot->FloraSeconds, Tot->Cubes));
  cJSON_AddNumberToObject(Timing, "seconds", Seconds);
  return Root;
}

static bool WriteReport(const char *OutDir, const char *Name, cJSON *Root) {
  char *Text = cJSON_Print(Root);
  if (Text == NULL) {
    return false;
  }
  char Path[FILEIO_MAX_PATH];
  (void)snprintf(Path, sizeof(Path), "%s/%s_reef.json", OutDir, Name);
  FILE *File = fopen(Path, "wb");
  bool Ok = File != NULL && fputs(Text, File) >= 0;
  if (File != NULL) {
    Ok = (fclose(File) == 0) && Ok;
  }
  cJSON_free(Text);
  return Ok;
}

bool WorldgenReefWrite(const char *OutDir, const char *Name, int CenterX,
                       int CenterZ, int Sites, char *Error, int ErrorSize) {
  if (Sites < WORLDGEN_REEF_MIN_SITES || Sites > WORLDGEN_REEF_MAX_SITES) {
    SetError(Error, ErrorSize, "site count out of range");
    return false;
  }
  int ReefId = FindBiomeByName(REEF_BIOME);
  if (ReefId < 0) {
    SetError(Error, ErrorSize, "no Coral Reef biome is loaded");
    return false;
  }
  ReefWork *Work = (ReefWork *)calloc(1, sizeof(ReefWork));
  if (Work == NULL) {
    SetError(Error, ErrorSize, "out of memory");
    return false;
  }
  Work->ReefId = ReefId;
  Work->WaterId = TerrainFluidBlock(CAVE_FLUID_WATER);
  double Start = PlatformGetTime();
  if (!LocateSites(Work, CenterX, CenterZ, Sites)) {
    free(Work);
    SetError(Error, ErrorSize, "no Coral Reef found near the start points");
    return false;
  }
  bool Ok = RunSites(Work);
  cJSON *Root = Ok ? BuildReport(Work, PlatformGetTime() - Start) : NULL;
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
