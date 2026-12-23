#include "world/rivers.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "third_party/cJSON.h"
#include "world/chunk.h"
#include "world/relief.h"
#include "world/terrain_shape.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  RIVER_FIELD_MEANDER_X = 0,
  RIVER_FIELD_MEANDER_Z,
  RIVER_FIELD_COUNT
} RiverField;

enum {
  DIRECTIONS = 8,
  MAX_CANDIDATES = 8,
  MAX_VIA_CANDIDATES = 9,
  MIN_POND_CELL = 256,
  POND_RIM_SAMPLES = 16,
  POND_MEMO_SIDE = 16,
  POND_MEMO_SLOTS = POND_MEMO_SIDE * POND_MEMO_SIDE,
  // A sink is resolved over the cells within sinkReach of it (at most
  // MAX_SINK_REACH), so only sinks that close can route a node.
  MAX_SINK_REACH = 6,
  SINK_SIDE_MAX = (2 * MAX_SINK_REACH) + 1,
  SINK_REGION_MAX = SINK_SIDE_MAX * SINK_SIDE_MAX,
  SINK_SLOTS = 4096,
  BASIN_WORD_BITS = 64,
  BASIN_WORDS = (SINK_REGION_MAX + BASIN_WORD_BITS - 1) / BASIN_WORD_BITS,
  // Sink lake states.
  LAKE_NONE = 0,
  LAKE_FILLED = 1,
  LAKE_OVERSIZED = 2,
  NODE_SLOTS = 1 << 16,
  // Cells around a query point whose links are considered.
  LINK_CELL_REACH = 2,
  MAX_LINKS = ((2 * LINK_CELL_REACH) + 1) * ((2 * LINK_CELL_REACH) + 1),
  LINK_NODES = MAX_LINKS,
  LINK_MEMO_SLOTS = 16,
  // Route subdivision: at most MAX_ROUTE_LEVELS halvings (2^levels + 1
  // control points) and MAX_ROUTE_SMOOTHING Chaikin passes, each doubling
  // the points.
  MAX_ROUTE_LEVELS = 3,
  MAX_ROUTE_SMOOTHING = 2,
  MAX_ROUTE_MIDS = (1 << MAX_ROUTE_LEVELS) - 1,
  MAX_ROUTE_CONTROLS = MAX_ROUTE_MIDS + 2,
  MAX_CURVE_POINTS = MAX_ROUTE_CONTROLS << MAX_ROUTE_SMOOTHING,
  // See ColumnMemo.
  COLUMN_MEMO_SIDE_X = 41,
  COLUMN_MEMO_SIDE_Z = 43,
  COLUMN_MEMO_SLOTS = COLUMN_MEMO_SIDE_X * COLUMN_MEMO_SIDE_Z,
  // Nodes one level walk holds before it recurses for the rest of the path.
  WATER_WALK_CHUNK = 256,
  ACCUMULATION_LIMIT = 4096,
  NO_DIRECTION = -1
};

// Stages of a node record, computed on demand.
enum {
  STAGE_BASIC = 1U << 0U,
  STAGE_FLOW = 1U << 1U,
  STAGE_ACCUMULATION = 1U << 2U,
  STAGE_WATER = 1U << 3U,
  STAGE_LINK = 1U << 4U,
  STAGE_NATURAL = 1U << 5U
};

static const int DIR_X[DIRECTIONS] = {1, -1, 0, 0, 1, 1, -1, -1};
static const int DIR_Z[DIRECTIONS] = {0, 0, 1, -1, 1, -1, 1, -1};

typedef struct {
  int CellSize;
  int Candidates;
  int BaseCandidates;
  int SinkReach;
  float Jitter;
  float Lambda;
  float Drop;
  int SourceAccumulation;
  int AccumulationCap;
  float WidthSource;
  float WidthMouth;
  float EstuaryGain;
  float EstuaryReach;
  float DepthSource;
  float DepthMouth;
  float StepSpacing;
  float GorgeDepth;
  // Route: RouteLevels halvings of each link, every new point the lowest
  // terrain among RouteCandidates points up to RouteSpread of its span aside,
  // then RouteSmoothing Chaikin passes.
  int RouteLevels;
  int RouteCandidates;
  float RouteSpread;
  int RouteSmoothing;
  float ShoreSample;
  float SillMargin;
  // Sink lakes: a resolved sink's basin fills to its pour point unless it
  // holds more than LakeMaxNodes nodes or would be deeper than LakeMaxDepth;
  // never below LakeMinAboveSea over the sea.
  int LakeMaxNodes;
  float LakeMaxDepth;
  float LakeMinAboveSea;
  float LakeMinDepth;
  // The level also stays below the lowest pre-river terrain on the edge of
  // the basin's columns, sampled every LakePourSample blocks, plus a natural
  // dam of at most LakePourDam blocks.
  float LakePourSample;
  float LakePourDam;
  // Only columns whose ground (landforms included) lies below the level hold
  // the lake; around its shore the distance to the edge is the height above
  // or below the level over the ground's slope, at most LakeShoreRun blocks
  // per block.
  float LakeShoreRun;
  // Placed ponds: one chance in PondChance per PondCell grid cell, radius
  // PondRadiusMin..PondRadiusMax at the lowest of PondCandidates points, level
  // one below the lowest of PondRimSamples rim points; skipped when the rim
  // varies more than PondMaxRimRange, the level lies less than PondMinAboveSea
  // over the sea, or a river or sink lake lies within the radius plus
  // PondClearance. Bowl PondDepth deep.
  int PondCell;
  float PondChance;
  float PondRadiusMin;
  float PondRadiusMax;
  int PondCandidates;
  float PondMaxRimRange;
  float PondMinAboveSea;
  float PondClearance;
  float PondDepth;
  float BankSlope;
  float BankReach;
  float BankMargin;
  float VariationNear;
  float VariationFar;
  float NearReach;
  // Meanders: the centreline swings aside by up to MeanderBase +
  // MeanderPerWidth * width blocks along a link (none at its ends); the
  // banks are roughened by a domain warp of BankWarp blocks.
  float MeanderBase;
  float MeanderPerWidth;
  // Meander wavelength along the river, per block of amplitude.
  float MeanderWavelength;
  float BankWarp;
  float SandReach;
  float ClayAbove;
  float SandBelow;
} RiverParams;

typedef struct {
  bool Loaded;
  RiverParams Params;
  NoiseFieldDesc Descs[RIVER_FIELD_COUNT];
  NoiseField Fields[RIVER_FIELD_COUNT];
} RiverState;

static const char *const FIELD_KEYS[RIVER_FIELD_COUNT] = {"riverMeanderX",
                                                          "riverMeanderZ"};
static const uint64_t FIELD_SALTS[RIVER_FIELD_COUNT] = {0x51BE400000000001ULL,
                                                        0x51BE400000000002ULL};
static const uint64_t CANDIDATE_SALT = 0x51BE40C0FFEE0001ULL;
static const double HALF = 0.5;
static const float HALF_F = 0.5F;

static RiverState *GetRiverState(void) {
  static RiverState SState;
  return &SState;
}

// ---- Loading ----------------------------------------------------------------

static void DefineFields(RiverState *State) {
  for (int Field = 0; Field < RIVER_FIELD_COUNT; Field++) {
    if (!NoiseFieldDefine(&State->Fields[Field], &State->Descs[Field],
                          FIELD_SALTS[Field])) {
      LogError("RIVERS: noise field table is full; field '%s' samples as 0",
               FIELD_KEYS[Field]);
    }
  }
}

void InitRivers(void) {
  const float MEANDER_WAVELENGTH = 512.0F;
  const int MEANDER_OCTAVES = 2;
  const float MEANDER_LACUNARITY = 2.2F;
  const float MEANDER_GAIN = 0.35F;
  RiverState *State = GetRiverState();
  State->Loaded = false;
  for (int Field = 0; Field < RIVER_FIELD_COUNT; Field++) {
    NoiseFieldDesc Desc = NoiseDefaultDesc();
    Desc.Kind = NOISE_KIND_GRADIENT;
    Desc.Fractal = NOISE_FRACTAL_FBM;
    Desc.Octaves = MEANDER_OCTAVES;
    Desc.Frequency = 1.0F / MEANDER_WAVELENGTH;
    Desc.Lacunarity = MEANDER_LACUNARITY;
    Desc.Gain = MEANDER_GAIN;
    State->Descs[Field] = Desc;
    State->Fields[Field] = NOISE_FIELD_INVALID;
  }
  DefineFields(State);
}

void LoadRiverNoise(const char *FilePath) {
  RiverState *State = GetRiverState();
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogWarn("RIVERS: could not read %s, keeping default meander fields",
            FilePath);
    return;
  }
  for (int Field = 0; Field < RIVER_FIELD_COUNT; Field++) {
    const cJSON *Item =
        cJSON_GetObjectItemCaseSensitive(Json, FIELD_KEYS[Field]);
    if (cJSON_IsObject(Item) != 0) {
      ReadNoiseFieldDesc(Item, &State->Descs[Field], FilePath);
    }
  }
  cJSON_Delete(Json);
  DefineFields(State);
}

static float ReadNumber(const cJSON *Object, const char *Key, float Fallback) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  return (cJSON_IsNumber(Item) != 0) ? (float)Item->valuedouble : Fallback;
}

static bool ParseRivers(const cJSON *Json, RiverParams *Out) {
  const cJSON *Width = cJSON_GetObjectItemCaseSensitive(Json, "width");
  const cJSON *Depth = cJSON_GetObjectItemCaseSensitive(Json, "depth");
  const cJSON *Banks = cJSON_GetObjectItemCaseSensitive(Json, "banks");
  const cJSON *Meander = cJSON_GetObjectItemCaseSensitive(Json, "meander");
  const cJSON *Bed = cJSON_GetObjectItemCaseSensitive(Json, "bed");
  const cJSON *Route = cJSON_GetObjectItemCaseSensitive(Json, "route");
  const cJSON *Lakes = cJSON_GetObjectItemCaseSensitive(Json, "lakes");
  const cJSON *Ponds = cJSON_GetObjectItemCaseSensitive(Json, "ponds");
  *Out = (RiverParams){
      .CellSize = (int)ReadNumber(Json, "cellSize", 0.0F),
      .Candidates = (int)ReadNumber(Json, "candidates", 1.0F),
      .BaseCandidates = (int)ReadNumber(Json, "baseCandidates", 1.0F),
      .SinkReach = (int)ReadNumber(Json, "sinkReach", 1.0F),
      .Jitter = ReadNumber(Json, "jitter", 0.0F),
      .Lambda = ReadNumber(Json, "lambda", 0.0F),
      .Drop = ReadNumber(Json, "drop", 0.0F),
      .SourceAccumulation = (int)ReadNumber(Json, "sourceAccumulation", 0.0F),
      .AccumulationCap = (int)ReadNumber(Json, "accumulationCap", 0.0F),
      .WidthSource = ReadNumber(Width, "source", 0.0F),
      .WidthMouth = ReadNumber(Width, "mouth", 0.0F),
      .EstuaryGain = ReadNumber(Width, "estuaryGain", 0.0F),
      .EstuaryReach = ReadNumber(Width, "estuaryReach", 0.0F),
      .DepthSource = ReadNumber(Depth, "source", 0.0F),
      .DepthMouth = ReadNumber(Depth, "mouth", 0.0F),
      .StepSpacing = ReadNumber(Json, "stepSpacing", 0.0F),
      .GorgeDepth = ReadNumber(Json, "gorgeDepth", 0.0F),
      .RouteLevels = (int)ReadNumber(Route, "levels", 0.0F),
      .RouteCandidates = (int)ReadNumber(Route, "candidates", 1.0F),
      .RouteSpread = ReadNumber(Route, "spread", 0.0F),
      .RouteSmoothing = (int)ReadNumber(Route, "smoothing", 0.0F),
      .SillMargin = ReadNumber(Banks, "sillMargin", 0.0F),
      .LakeMaxNodes = (int)ReadNumber(Lakes, "maxNodes", 0.0F),
      .LakeMaxDepth = ReadNumber(Lakes, "maxDepth", 0.0F),
      .LakeMinAboveSea = ReadNumber(Lakes, "minAboveSea", 0.0F),
      .LakeMinDepth = ReadNumber(Lakes, "minDepth", 0.0F),
      .LakePourSample = ReadNumber(Lakes, "pourSample", 0.0F),
      .LakePourDam = ReadNumber(Lakes, "pourDam", 0.0F),
      .LakeShoreRun = ReadNumber(Lakes, "shoreRun", 0.0F),
      .PondCell = (int)ReadNumber(Ponds, "cell", 0.0F),
      .PondChance = ReadNumber(Ponds, "chance", 0.0F),
      .PondRadiusMin = ReadNumber(Ponds, "radiusMin", 0.0F),
      .PondRadiusMax = ReadNumber(Ponds, "radiusMax", 0.0F),
      .PondCandidates = (int)ReadNumber(Ponds, "candidates", 1.0F),
      .PondMaxRimRange = ReadNumber(Ponds, "maxRimRange", 0.0F),
      .PondMinAboveSea = ReadNumber(Ponds, "minAboveSea", 0.0F),
      .PondClearance = ReadNumber(Ponds, "clearance", 0.0F),
      .PondDepth = ReadNumber(Ponds, "depth", 0.0F),
      .ShoreSample = ReadNumber(Json, "shoreSample", 0.0F),
      .BankSlope = ReadNumber(Banks, "slope", 0.0F),
      .BankReach = ReadNumber(Banks, "reach", 0.0F),
      .BankMargin = ReadNumber(Banks, "margin", 0.0F),
      .VariationNear = ReadNumber(Banks, "variationNear", 0.0F),
      .VariationFar = ReadNumber(Banks, "variationFar", 0.0F),
      .NearReach = ReadNumber(Banks, "nearReach", 0.0F),
      .MeanderBase = ReadNumber(Meander, "base", 0.0F),
      .MeanderPerWidth = ReadNumber(Meander, "perWidth", 0.0F),
      .MeanderWavelength = ReadNumber(Meander, "wavelengthPerAmplitude", 0.0F),
      .BankWarp = ReadNumber(Meander, "bankWarp", 0.0F),
      .SandReach = ReadNumber(Bed, "sandReach", 0.0F),
      .ClayAbove = ReadNumber(Bed, "clayAbove", 1.0F),
      .SandBelow = ReadNumber(Bed, "sandBelow", -1.0F)};
  const int MIN_CELL = 64;
  const float BOTH_SIDES = 2.0F;
  return Out->CellSize >= MIN_CELL && Out->CellSize % SHAPE_LATTICE_STEP == 0 &&
         Out->Candidates >= 1 && Out->Candidates <= MAX_CANDIDATES &&
         Out->BaseCandidates >= 1 && Out->BaseCandidates <= Out->Candidates &&
         Out->SinkReach >= 1 && Out->SinkReach <= MAX_SINK_REACH &&
         Out->GorgeDepth >= 0.0F && Out->RouteLevels >= 0 &&
         Out->RouteLevels <= MAX_ROUTE_LEVELS && Out->RouteCandidates >= 1 &&
         Out->RouteCandidates <= MAX_VIA_CANDIDATES && Out->RouteSpread >= 0.0F &&
         Out->RouteSmoothing >= 0 && Out->RouteSmoothing <= MAX_ROUTE_SMOOTHING &&
         Out->ShoreSample > 0.0F && Out->SillMargin > 0.0F &&
         Out->LakeMaxNodes >= 0 && Out->LakeMaxDepth >= 0.0F &&
         Out->LakeMinAboveSea >= 0.0F && Out->LakePourSample >= 1.0F &&
         Out->LakePourDam >= 0.0F && Out->LakeShoreRun > 0.0F &&
         Out->PondCell >= MIN_POND_CELL &&
         Out->PondChance >= 0.0F && Out->PondChance <= 1.0F &&
         Out->PondRadiusMin > 0.0F && Out->PondRadiusMax >= Out->PondRadiusMin &&
         (Out->PondRadiusMax + Out->BankReach) * BOTH_SIDES < (float)Out->PondCell &&
         Out->PondCandidates >= 1 && Out->PondCandidates <= MAX_CANDIDATES &&
         Out->PondMaxRimRange >= 0.0F && Out->PondClearance >= 0.0F &&
         Out->PondDepth >= 1.0F &&
         Out->MeanderWavelength > 0.0F &&
         Out->Jitter >= 0.0F && Out->Jitter <= 1.0F && Out->Lambda >= 0.0F &&
         Out->Drop >= 0.0F && Out->SourceAccumulation >= 1 &&
         Out->AccumulationCap >= Out->SourceAccumulation &&
         Out->AccumulationCap <= ACCUMULATION_LIMIT &&
         Out->WidthSource > 0.0F && Out->WidthMouth >= Out->WidthSource &&
         Out->EstuaryGain >= 0.0F && Out->EstuaryReach > 0.0F &&
         Out->DepthSource >= 1.0F && Out->DepthMouth >= Out->DepthSource &&
         Out->StepSpacing > 0.0F &&
         Out->BankSlope > 0.0F && Out->BankReach > 0.0F &&
         Out->BankMargin >= 1.0F && Out->VariationFar > Out->VariationNear &&
         Out->NearReach > 0.0F && Out->MeanderBase >= 0.0F &&
         Out->MeanderPerWidth >= 0.0F && Out->BankWarp >= 0.0F &&
         Out->SandReach >= 0.0F;
}

void LoadRivers(const char *FilePath) {
  RiverState *State = GetRiverState();
  State->Loaded = false;
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogError("RIVERS: could not read %s; the world has no rivers", FilePath);
    return;
  }
  bool Ok = ParseRivers(Json, &State->Params);
  cJSON_Delete(Json);
  if (!Ok) {
    LogError("RIVERS: %s rejected (cellSize a lattice multiple of at least "
             "64, 1-8 candidates with 1..candidates base candidates, sinkReach "
             "1-6, route levels 0-3 with 1-9 candidates and 0-2 smoothing passes, "
             "candidates, accumulations 1..cap..4096, widths and "
             "depths growing from source to mouth, positive slopes, reaches "
             "and spacing, bank margin at least 1); the world has no rivers",
             FilePath);
    return;
  }
  State->Loaded = true;
  RiverResetCaches();
  LogInfo("RIVERS: rivers loaded from %s", FilePath);
}

bool RiversLoaded(void) { return GetRiverState()->Loaded; }

// ---- Small helpers ----------------------------------------------------------

static int FloorDiv(int Value, int Step) {
  int Quotient = Value / Step;
  if ((Value % Step != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

static float SmoothStep(float Low, float High, float Value) {
  const float SMOOTH_A = 3.0F;
  const float SMOOTH_B = 2.0F;
  float Unit = fminf(fmaxf((Value - Low) / (High - Low), 0.0F), 1.0F);
  return Unit * Unit * (SMOOTH_A - (SMOOTH_B * Unit));
}

static uint64_t CellKey(int CellX, int CellZ) {
  const unsigned int HALF_BITS = 32U;
  return ((uint64_t)(uint32_t)CellX << HALF_BITS) | (uint64_t)(uint32_t)CellZ;
}

// The shared tables are versioned slots (a sequence lock that never waits):
// an even version is stable, an odd one is being written. A writer that
// finds the slot busy drops its store, and a reader that sees it change
// treats the slot as a miss; every value is pure, so either only costs a
// recomputation.
static bool BeginWrite(atomic_uint *Version) {
  unsigned Seen = atomic_load_explicit(Version, memory_order_relaxed);
  if ((Seen & 1U) != 0U) {
    return false;
  }
  return atomic_compare_exchange_strong_explicit(
      Version, &Seen, Seen + 1U, memory_order_acquire, memory_order_relaxed);
}

static void EndWrite(atomic_uint *Version) {
  atomic_fetch_add_explicit(Version, 1U, memory_order_release);
}

// The version a read starts from, or false while a write is under way.
static bool BeginRead(atomic_uint *Version, unsigned *OutSeen) {
  *OutSeen = atomic_load_explicit(Version, memory_order_acquire);
  return (*OutSeen & 1U) == 0U;
}

static bool ReadHeld(atomic_uint *Version, unsigned Seen) {
  atomic_thread_fence(memory_order_acquire);
  return atomic_load_explicit(Version, memory_order_relaxed) == Seen;
}

// Strict total order of node potentials: P, then the cell, so equal heights
// never make two nodes drain into each other.
static bool KeyLess(float PotentialA, int CellXA, int CellZA, float PotentialB,
                    int CellXB, int CellZB) {
  if (PotentialA != PotentialB) {
    return PotentialA < PotentialB;
  }
  if (CellXA != CellXB) {
    return CellXA < CellXB;
  }
  return CellZA < CellZB;
}

// ---- Shared node table --------------------------------------------------------

typedef struct {
  int CellX;
  int CellZ;
  uint64_t Seed;
  uint32_t Have;
  int X;
  int Z;
  float Base;
  float Coast;
  float Potential;
  int8_t Flow;
  // Steepest descent alone (STAGE_NATURAL).
  int16_t Natural;
  bool Ocean;
  // Flow set by a sink's path (and that sink's height), not steepest descent.
  bool Routed;
  float SinkBase;
  // The routing sink fills to a lake, so its path cuts no gorge.
  bool RouteLake;
  // The highest sink lake whose basin holds the node (RIVER_NO_WATER when
  // none) and that sink's cell.
  int32_t LakeLevel;
  int LakeCellX;
  int LakeCellZ;
  bool Drains;
  int16_t Accumulation;
  int32_t Water;
  // The link's route points between node and downstream node, in order,
  // and the share of its curve's length before the coast.
  int MidX[MAX_ROUTE_MIDS];
  int MidZ[MAX_ROUTE_MIDS];
  float Shore;
} NodeRecord;

static NodeRecord SNodes[NODE_SLOTS];
static atomic_uint SNodeVersions[NODE_SLOTS];
static atomic_uint_fast64_t SEvaluations;
// Bumped when the shared tables are emptied, so per-thread memos drop their
// entries too.
static atomic_uint SGeneration;

static size_t NodeSlot(int CellX, int CellZ, uint64_t Seed) {
  return (size_t)(SplitMix64(CellKey(CellX, CellZ) ^ Seed) % (uint64_t)NODE_SLOTS);
}

// Copies the record of (CellX, CellZ) into *Out when it holds every stage in
// Stages.
static bool NodeLookup(int CellX, int CellZ, uint64_t Seed, uint32_t Stages,
                       NodeRecord *Out) {
  size_t Slot = NodeSlot(CellX, CellZ, Seed);
  unsigned Seen = 0;
  if (!BeginRead(&SNodeVersions[Slot], &Seen)) {
    return false;
  }
  NodeRecord Copy = SNodes[Slot];
  if (!ReadHeld(&SNodeVersions[Slot], Seen)) {
    return false;
  }
  bool Hit = Copy.Have != 0U && Copy.CellX == CellX && Copy.CellZ == CellZ &&
             Copy.Seed == Seed && (Copy.Have & Stages) == Stages;
  if (Hit) {
    *Out = Copy;
  }
  return Hit;
}

// Stores Record, keeping the stages a record of the same node already holds.
static void NodeStore(const NodeRecord *Record) {
  size_t Slot = NodeSlot(Record->CellX, Record->CellZ, Record->Seed);
  if (!BeginWrite(&SNodeVersions[Slot])) {
    return;
  }
  NodeRecord *Entry = &SNodes[Slot];
  bool Same = Entry->Have != 0U && Entry->CellX == Record->CellX &&
              Entry->CellZ == Record->CellZ && Entry->Seed == Record->Seed;
  if (!Same) {
    *Entry = *Record;
  } else {
    uint32_t New = Record->Have & ~Entry->Have;
    if ((New & STAGE_FLOW) != 0U) {
      Entry->Flow = Record->Flow;
      Entry->Routed = Record->Routed;
      Entry->SinkBase = Record->SinkBase;
      Entry->RouteLake = Record->RouteLake;
      Entry->LakeLevel = Record->LakeLevel;
      Entry->LakeCellX = Record->LakeCellX;
      Entry->LakeCellZ = Record->LakeCellZ;
    }
    if ((New & STAGE_NATURAL) != 0U) {
      Entry->Natural = Record->Natural;
    }
    if ((New & STAGE_LINK) != 0U) {
      memcpy(Entry->MidX, Record->MidX, sizeof(Entry->MidX));
      memcpy(Entry->MidZ, Record->MidZ, sizeof(Entry->MidZ));
      Entry->Shore = Record->Shore;
    }
    if ((New & STAGE_ACCUMULATION) != 0U) {
      Entry->Accumulation = Record->Accumulation;
    }
    if ((New & STAGE_WATER) != 0U) {
      Entry->Water = Record->Water;
      Entry->Drains = Record->Drains;
    }
    Entry->Have |= Record->Have;
  }
  EndWrite(&SNodeVersions[Slot]);
}

// ---- Node basics ----------------------------------------------------------------

// The candidate position Index of a cell: a lattice column inside the central
// Jitter share of the cell.
static void CandidatePosition(const RiverParams *Params, int CellX, int CellZ,
                              uint64_t Seed, int Index, int *OutX, int *OutZ) {
  const unsigned int HALF_BITS = 32U;
  const double UNIT = 1.0 / 4294967296.0;
  uint64_t Hash = SplitMix64(CellKey(CellX, CellZ) ^ Seed ^ CANDIDATE_SALT ^
                             (uint64_t)Index);
  double Fx = (double)(uint32_t)Hash * UNIT;
  double Fz = (double)(uint32_t)(Hash >> HALF_BITS) * UNIT;
  double Size = (double)Params->CellSize;
  double Span = (double)Params->Jitter * Size;
  double Lead = HALF * (Size - Span);
  int OffsetX = (int)floor((Lead + (Fx * Span)) / SHAPE_LATTICE_STEP) *
                SHAPE_LATTICE_STEP;
  int OffsetZ = (int)floor((Lead + (Fz * Span)) / SHAPE_LATTICE_STEP) *
                SHAPE_LATTICE_STEP;
  *OutX = (CellX * Params->CellSize) + OffsetX;
  *OutZ = (CellZ * Params->CellSize) + OffsetZ;
}

static NodeRecord NodeBasic(int CellX, int CellZ, uint64_t Seed) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_BASIC, &Record)) {
    return Record;
  }
  const RiverParams *Params = &GetRiverState()->Params;
  atomic_fetch_add_explicit(&SEvaluations, 1U, memory_order_relaxed);
  // The BaseCandidates candidates nearest a valley line (lowest |macro|),
  // in candidate order; of those, the lowest terrain.
  int CandX[MAX_CANDIDATES] = {0};
  int CandZ[MAX_CANDIDATES] = {0};
  float Macro[MAX_CANDIDATES] = {0.0F};
  bool Taken[MAX_CANDIDATES] = {false};
  for (int Index = 0; Index < Params->Candidates; Index++) {
    CandidatePosition(Params, CellX, CellZ, Seed, Index, &CandX[Index],
                      &CandZ[Index]);
    Macro[Index] = fabsf(SampleReliefMacroNoise(CandX[Index], CandZ[Index], Seed));
    Taken[Index] = false;
  }
  int BestX = CandX[0];
  int BestZ = CandZ[0];
  float Base = INFINITY;
  float Coast = 0.0F;
  for (int Pick = 0; Pick < Params->BaseCandidates; Pick++) {
    int Low = -1;
    for (int Index = 0; Index < Params->Candidates; Index++) {
      if (!Taken[Index] && (Low < 0 || Macro[Index] < Macro[Low])) {
        Low = Index;
      }
    }
    if (Low < 0) {
      break;
    }
    Taken[Low] = true;
    float CandBase = 0.0F;
    float CandCoast = 0.0F;
    EvaluatePreRiverColumn(CandX[Low], CandZ[Low], Seed, &CandBase, &CandCoast);
    if (CandBase < Base) {
      Base = CandBase;
      Coast = CandCoast;
      BestX = CandX[Low];
      BestZ = CandZ[Low];
    }
  }
  Record = (NodeRecord){.CellX = CellX,
                        .CellZ = CellZ,
                        .Seed = Seed,
                        .Have = STAGE_BASIC,
                        .X = BestX,
                        .Z = BestZ,
                        .Base = Base,
                        .Coast = Coast,
                        .Potential = Base + (Params->Lambda * Coast),
                        .Flow = NO_DIRECTION,
                        .Natural = NO_DIRECTION,
                        .Ocean = !(Coast > 0.0F),
                        .Routed = false,
                        .SinkBase = Base,
                        .RouteLake = false,
                        .LakeLevel = RIVER_NO_WATER,
                        .LakeCellX = CellX,
                        .LakeCellZ = CellZ,
                        .Drains = false,
                        .Accumulation = 0,
                        .Water = SEA_LEVEL,
                        .Shore = 1.0F};
  NodeStore(&Record);
  return Record;
}

static bool NodeLess(const NodeRecord *A, const NodeRecord *B) {
  return KeyLess(A->Potential, A->CellX, A->CellZ, B->Potential, B->CellX,
                 B->CellZ);
}

// Steepest descent: the lowest 8-neighbour below the node, or NO_DIRECTION.
static int NaturalFlow(const NodeRecord *Node, uint64_t Seed) {
  int Best = NO_DIRECTION;
  NodeRecord Lowest = *Node;
  for (int Dir = 0; Dir < DIRECTIONS; Dir++) {
    NodeRecord Near =
        NodeBasic(Node->CellX + DIR_X[Dir], Node->CellZ + DIR_Z[Dir], Seed);
    if (NodeLess(&Near, &Lowest)) {
      Lowest = Near;
      Best = Dir;
    }
  }
  return Best;
}

static int DirectionTo(int FromX, int FromZ, int ToX, int ToZ) {
  for (int Dir = 0; Dir < DIRECTIONS; Dir++) {
    if (FromX + DIR_X[Dir] == ToX && FromZ + DIR_Z[Dir] == ToZ) {
      return Dir;
    }
  }
  return NO_DIRECTION;
}

// ---- Sinks -------------------------------------------------------------------------

static NodeRecord NodeNatural(int CellX, int CellZ, uint64_t Seed) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_NATURAL, &Record)) {
    return Record;
  }
  Record = NodeBasic(CellX, CellZ, Seed);
  Record.Natural = Record.Ocean ? (int16_t)NO_DIRECTION
                                : (int16_t)NaturalFlow(&Record, Seed);
  Record.Have |= STAGE_NATURAL;
  NodeStore(&Record);
  return Record;
}

static bool IsSink(const NodeRecord *Node) {
  return !Node->Ocean && Node->Natural == NO_DIRECTION;
}

// A sink's way out: the cells from the sink (first) to its outlet (last) as
// offsets from the sink, or Length 0 when its region holds no lower node.
typedef struct {
  uint64_t Seed;
  // The lake's basin: region cells (row-major over the sink's region) reached
  // below the pour point.
  uint64_t Basin[BASIN_WORDS];
  int CellX;
  int CellZ;
  int Length;
  // The lake the basin fills to (LAKE_*), its level and node count.
  int Lake;
  int LakeLevel;
  int BasinNodes;
  // The path's last basin node and the node after it (cells), and the lowest
  // point of the edge between their columns, where the outflow leaves.
  int ExitFromX;
  int ExitFromZ;
  int ExitToX;
  int ExitToZ;
  int PourX;
  int PourZ;
  bool Valid;
  bool HasPour;
  // Offsets plus MAX_SINK_REACH, so they fit unsigned bytes.
  uint8_t PathX[SINK_REGION_MAX];
  uint8_t PathZ[SINK_REGION_MAX];
} SinkRecord;

static bool BasinHolds(const SinkRecord *Sink, int Side, int Rx, int Rz) {
  if (Rx < 0 || Rz < 0 || Rx >= Side || Rz >= Side) {
    return false;
  }
  int Bit = (Rz * Side) + Rx;
  return ((Sink->Basin[Bit / BASIN_WORD_BITS] >> (unsigned)(Bit % BASIN_WORD_BITS)) &
          1U) != 0U;
}

static int PathOffset(uint8_t Stored) { return (int)Stored - MAX_SINK_REACH; }

static SinkRecord SSinks[SINK_SLOTS];
static atomic_uint SSinkVersions[SINK_SLOTS];

typedef struct {
  int Side;
  NodeRecord Nodes[SINK_REGION_MAX];
  // Minimax path key (potential and cell of the highest node on the best
  // path so far) and the cell it came from.
  float PathPotential[SINK_REGION_MAX];
  int PathCellX[SINK_REGION_MAX];
  int PathCellZ[SINK_REGION_MAX];
  int Parent[SINK_REGION_MAX];
  bool Reached[SINK_REGION_MAX];
  bool Done[SINK_REGION_MAX];
  // The basin's edges (region cell and direction to the node outside), in
  // the order they are sampled.
  int EdgeCell[SINK_REGION_MAX * DIRECTIONS];
  int EdgeDir[SINK_REGION_MAX * DIRECTIONS];
  float EdgeKey[SINK_REGION_MAX * DIRECTIONS];
} FloodScratch;

static bool PathLess(const FloodScratch *Flood, int A, int B) {
  return KeyLess(Flood->PathPotential[A], Flood->PathCellX[A],
                 Flood->PathCellZ[A], Flood->PathPotential[B],
                 Flood->PathCellX[B], Flood->PathCellZ[B]);
}

// Minimax flood from the sink at region index Sink: the region node reachable
// over the lowest pass that is lower than the sink (or ocean). Returns its
// index, or -1 when the region holds none.
static int FloodToOutlet(FloodScratch *Flood, int Sink) {
  int Side = Flood->Side;
  int Count = Side * Side;
  for (int Idx = 0; Idx < Count; Idx++) {
    Flood->Reached[Idx] = false;
    Flood->Done[Idx] = false;
    Flood->Parent[Idx] = -1;
  }
  const NodeRecord *Start = &Flood->Nodes[Sink];
  Flood->Reached[Sink] = true;
  Flood->PathPotential[Sink] = Start->Potential;
  Flood->PathCellX[Sink] = Start->CellX;
  Flood->PathCellZ[Sink] = Start->CellZ;
  for (;;) {
    int Pick = -1;
    for (int Idx = 0; Idx < Count; Idx++) {
      if (Flood->Reached[Idx] && !Flood->Done[Idx] &&
          (Pick < 0 || PathLess(Flood, Idx, Pick))) {
        Pick = Idx;
      }
    }
    if (Pick < 0) {
      return -1;
    }
    Flood->Done[Pick] = true;
    const NodeRecord *Node = &Flood->Nodes[Pick];
    if (Pick != Sink && (Node->Ocean || NodeLess(Node, Start))) {
      return Pick;
    }
    int Rx = Pick % Side;
    int Rz = Pick / Side;
    for (int Dir = 0; Dir < DIRECTIONS; Dir++) {
      int Nx = Rx + DIR_X[Dir];
      int Nz = Rz + DIR_Z[Dir];
      if (Nx < 0 || Nz < 0 || Nx >= Side || Nz >= Side) {
        continue;
      }
      int Next = (Nz * Side) + Nx;
      if (Flood->Done[Next]) {
        continue;
      }
      const NodeRecord *Near = &Flood->Nodes[Next];
      bool NearHigher = KeyLess(Flood->PathPotential[Pick],
                                Flood->PathCellX[Pick], Flood->PathCellZ[Pick],
                                Near->Potential, Near->CellX, Near->CellZ);
      float Potential = NearHigher ? Near->Potential : Flood->PathPotential[Pick];
      int CellX = NearHigher ? Near->CellX : Flood->PathCellX[Pick];
      int CellZ = NearHigher ? Near->CellZ : Flood->PathCellZ[Pick];
      if (!Flood->Reached[Next] ||
          KeyLess(Potential, CellX, CellZ, Flood->PathPotential[Next],
                  Flood->PathCellX[Next], Flood->PathCellZ[Next])) {
        Flood->Reached[Next] = true;
        Flood->PathPotential[Next] = Potential;
        Flood->PathCellX[Next] = CellX;
        Flood->PathCellZ[Next] = CellZ;
        Flood->Parent[Next] = Pick;
      }
    }
  }
}

// Whether a lake at Level over a sink at SinkBase is deep enough and high
// enough over the sea.
static bool LakeHolds(const RiverParams *Params, int Level, float SinkBase) {
  float Depth = (float)Level - SinkBase;
  return Level >= SEA_LEVEL + (int)Params->LakeMinAboveSea &&
         Depth >= Params->LakeMinDepth && Depth > 0.0F;
}

// The stretch of the bisector of nodes A and B (as offsets along it from their
// midpoint, along the unit vector (UnitX, UnitZ)) where no node of the cells
// around theirs lies nearer: where their columns meet. False when they share
// no edge.
static bool EdgeSpan(const RiverParams *Params, const NodeRecord *A,
                     const NodeRecord *B, double UnitX, double UnitZ,
                     uint64_t Seed, double *OutLow, double *OutHigh) {
  double MidX = HALF * (double)(A->X + B->X);
  double MidZ = HALF * (double)(A->Z + B->Z);
  double Ax = (double)A->X - MidX;
  double Az = (double)A->Z - MidZ;
  double ToA = (Ax * Ax) + (Az * Az);
  const double REACH_CELLS = 1.5;
  double Low = -REACH_CELLS * (double)Params->CellSize;
  double High = REACH_CELLS * (double)Params->CellSize;
  int MinX = ((A->CellX < B->CellX) ? A->CellX : B->CellX) - 1;
  int MaxX = ((A->CellX > B->CellX) ? A->CellX : B->CellX) + 1;
  int MinZ = ((A->CellZ < B->CellZ) ? A->CellZ : B->CellZ) - 1;
  int MaxZ = ((A->CellZ > B->CellZ) ? A->CellZ : B->CellZ) + 1;
  for (int CellZ = MinZ; CellZ <= MaxZ && Low <= High; CellZ++) {
    for (int CellX = MinX; CellX <= MaxX && Low <= High; CellX++) {
      if ((CellX == A->CellX && CellZ == A->CellZ) ||
          (CellX == B->CellX && CellZ == B->CellZ)) {
        continue;
      }
      NodeRecord Other = NodeBasic(CellX, CellZ, Seed);
      double Cx = (double)Other.X - MidX;
      double Cz = (double)Other.Z - MidZ;
      // At P = T * Unit: |P - C|^2 - |P - A|^2 = Slope * T + Offset >= 0.
      const double TWICE = 2.0;
      double Slope = TWICE * ((UnitX * (Ax - Cx)) + (UnitZ * (Az - Cz)));
      double Offset = (Cx * Cx) + (Cz * Cz) - ToA;
      if (Slope > 0.0) {
        Low = fmax(Low, -Offset / Slope);
      } else if (Slope < 0.0) {
        High = fmin(High, -Offset / Slope);
      } else if (Offset < 0.0) {
        return false;
      }
    }
  }
  *OutLow = Low;
  *OutHigh = High;
  return Low <= High;
}

// The lowest pre-river terrain on the edge between the columns of nodes A and
// B, sampled every LakePourSample blocks along it (INFINITY when they share
// no edge), and its column. Stops early below Stop.
static float EdgeLowest(const RiverParams *Params, const NodeRecord *A,
                        const NodeRecord *B, uint64_t Seed, float Stop,
                        int *OutX, int *OutZ) {
  double MidX = HALF * (double)(A->X + B->X);
  double MidZ = HALF * (double)(A->Z + B->Z);
  double UnitX = -(double)(B->Z - A->Z);
  double UnitZ = (double)(B->X - A->X);
  double Span = sqrt((UnitX * UnitX) + (UnitZ * UnitZ));
  float Lowest = INFINITY;
  double Low = 0.0;
  double High = 0.0;
  if (Span <= 0.0) {
    return Lowest;
  }
  UnitX /= Span;
  UnitZ /= Span;
  if (!EdgeSpan(Params, A, B, UnitX, UnitZ, Seed, &Low, &High)) {
    return Lowest;
  }
  double Sample = (double)Params->LakePourSample;
  int Steps = (int)ceil((High - Low) / Sample);
  for (int Step = 0; Step <= Steps; Step++) {
    double Along = fmin(Low + ((double)Step * Sample), High);
    int X = FloorDiv((int)floor(MidX + (Along * UnitX)), SHAPE_LATTICE_STEP) *
            SHAPE_LATTICE_STEP;
    int Z = FloorDiv((int)floor(MidZ + (Along * UnitZ)), SHAPE_LATTICE_STEP) *
            SHAPE_LATTICE_STEP;
    float Terrain = 0.0F;
    float Coast = 0.0F;
    EvaluatePreRiverColumn(X, Z, Seed, &Terrain, &Coast);
    if (Terrain < Lowest) {
      Lowest = Terrain;
      *OutX = X;
      *OutZ = Z;
    }
    if (Lowest < Stop) {
      break;
    }
  }
  return Lowest;
}

static void ResolveSink(int CellX, int CellZ, uint64_t Seed, SinkRecord *Out,
                        FloodScratch *Flood) {
  int Reach = GetRiverState()->Params.SinkReach;
  int Side = (2 * Reach) + 1;
  Flood->Side = Side;
  for (int Rz = 0; Rz < Side; Rz++) {
    for (int Rx = 0; Rx < Side; Rx++) {
      Flood->Nodes[(Rz * Side) + Rx] =
          NodeBasic(CellX - Reach + Rx, CellZ - Reach + Rz, Seed);
    }
  }
  *Out = (SinkRecord){.CellX = CellX,
                       .CellZ = CellZ,
                       .Seed = Seed,
                       .Valid = true,
                       .Length = 0,
                       .Lake = LAKE_NONE,
                       .LakeLevel = RIVER_NO_WATER};
  int Sink = (Reach * Side) + Reach;
  int Outlet = FloodToOutlet(Flood, Sink);
  if (Outlet < 0) {
    return;
  }
  int Length = 0;
  for (int Cell = Outlet; Cell >= 0; Cell = Flood->Parent[Cell]) {
    Length++;
  }
  Out->Length = Length;
  int Slot = Length - 1;
  for (int Cell = Outlet; Cell >= 0 && Slot >= 0; Cell = Flood->Parent[Cell]) {
    Out->PathX[Slot] = (uint8_t)((Cell % Side) - Reach + MAX_SINK_REACH);
    Out->PathZ[Slot] = (uint8_t)((Cell / Side) - Reach + MAX_SINK_REACH);
    Slot--;
  }
  // The pour point is the highest node on the way out (the outlet's path
  // key); the basin is every node reached below it, so nothing past the pass
  // belongs to the lake.
  const RiverParams *Params = &GetRiverState()->Params;
  int PassX = Flood->PathCellX[Outlet] - (CellX - Reach);
  int PassZ = Flood->PathCellZ[Outlet] - (CellZ - Reach);
  float PassBase = Flood->Nodes[(PassZ * Side) + PassX].Base;
  int Count = Side * Side;
  for (int Idx = 0; Idx < Count; Idx++) {
    if (Flood->Done[Idx] && PathLess(Flood, Idx, Outlet)) {
      Out->Basin[Idx / BASIN_WORD_BITS] |= UINT64_C(1)
                                           << (unsigned)(Idx % BASIN_WORD_BITS);
      Out->BasinNodes++;
    }
  }
  int Level = (int)floorf(PassBase) - 1;
  float SinkBase = Flood->Nodes[Sink].Base;
  if (!LakeHolds(Params, Level, SinkBase)) {
    return;
  }
  if (Out->BasinNodes > Params->LakeMaxNodes ||
      (float)Level - SinkBase > Params->LakeMaxDepth) {
    Out->Lake = LAKE_OVERSIZED;
    return;
  }
  // The path's last basin node and the next one: the outflow's edge.
  int ExitFrom = Sink;
  int ExitTo = Outlet;
  for (int Idx = 1; Idx < Out->Length; Idx++) {
    int Current = ((PathOffset(Out->PathZ[Idx]) + Reach) * Side) +
                  PathOffset(Out->PathX[Idx]) + Reach;
    if (!BasinHolds(Out, Side, Current % Side, Current / Side)) {
      ExitTo = Current;
      break;
    }
    ExitFrom = Current;
  }
  Out->ExitFromX = Flood->Nodes[ExitFrom].CellX;
  Out->ExitFromZ = Flood->Nodes[ExitFrom].CellZ;
  Out->ExitToX = Flood->Nodes[ExitTo].CellX;
  Out->ExitToZ = Flood->Nodes[ExitTo].CellZ;
  // The nodes are coarse: between them the terrain on the basin's edge can lie
  // below the pass, so the level stays under the lowest point of the edge
  // between the basin's columns and every other node's.
  // A basin that spills too low is dry whatever the order, so the edges run
  // from the way out and the lowest nodes outside up, to find that early.
  int Edges = 0;
  for (int Idx = 0; Idx < Count; Idx++) {
    if (!BasinHolds(Out, Side, Idx % Side, Idx / Side)) {
      continue;
    }
    for (int Dir = 0; Dir < DIRECTIONS; Dir++) {
      int Rx = (Idx % Side) + DIR_X[Dir];
      int Rz = (Idx / Side) + DIR_Z[Dir];
      if (BasinHolds(Out, Side, Rx, Rz)) {
        continue;
      }
      bool InRegion = Rx >= 0 && Rz >= 0 && Rx < Side && Rz < Side;
      float Key = InRegion ? Flood->Nodes[(Rz * Side) + Rx].Base
                           : NodeBasic(Flood->Nodes[Idx].CellX + DIR_X[Dir],
                                       Flood->Nodes[Idx].CellZ + DIR_Z[Dir], Seed)
                                 .Base;
      if (Idx == ExitFrom && InRegion && (Rz * Side) + Rx == ExitTo) {
        Key = -INFINITY;
      }
      int At = Edges++;
      while (At > 0 && Key < Flood->EdgeKey[At - 1]) {
        Flood->EdgeCell[At] = Flood->EdgeCell[At - 1];
        Flood->EdgeDir[At] = Flood->EdgeDir[At - 1];
        Flood->EdgeKey[At] = Flood->EdgeKey[At - 1];
        At--;
      }
      Flood->EdgeCell[At] = Idx;
      Flood->EdgeDir[At] = Dir;
      Flood->EdgeKey[At] = Key;
    }
  }
  float Lowest = INFINITY;
  float Stop = SinkBase + Params->LakeMinDepth + 1.0F - Params->LakePourDam;
  for (int Edge = 0; Edge < Edges && !(Lowest < Stop); Edge++) {
    int Idx = Flood->EdgeCell[Edge];
    int Dir = Flood->EdgeDir[Edge];
    const NodeRecord *Node = &Flood->Nodes[Idx];
    int Rx = (Idx % Side) + DIR_X[Dir];
    int Rz = (Idx / Side) + DIR_Z[Dir];
    bool InRegion = Rx >= 0 && Rz >= 0 && Rx < Side && Rz < Side;
    NodeRecord Near = InRegion ? Flood->Nodes[(Rz * Side) + Rx]
                               : NodeBasic(Node->CellX + DIR_X[Dir],
                                           Node->CellZ + DIR_Z[Dir], Seed);
    int X = 0;
    int Z = 0;
    float Low = EdgeLowest(Params, Node, &Near, Seed, Stop, &X, &Z);
    Lowest = fminf(Lowest, Low);
    if (Idx == ExitFrom && InRegion && (Rz * Side) + Rx == ExitTo && Low < INFINITY) {
      Out->HasPour = true;
      Out->PourX = X;
      Out->PourZ = Z;
    }
  }
  if (Lowest < INFINITY) {
    int Edge = (int)floorf(Lowest + Params->LakePourDam) - 1;
    Level = (Edge < Level) ? Edge : Level;
  }
  if (!LakeHolds(Params, Level, SinkBase)) {
    Out->HasPour = false;
    return;
  }
  Out->Lake = LAKE_FILLED;
  Out->LakeLevel = Level;
}

// The way out of the sink at (CellX, CellZ), from the shared table.
static void SinkPath(int CellX, int CellZ, uint64_t Seed, SinkRecord *Out) {
  static _Thread_local FloodScratch *SFlood;
  size_t Slot = (size_t)(SplitMix64(CellKey(CellX, CellZ) ^ Seed ^
                                    CANDIDATE_SALT) %
                         (uint64_t)SINK_SLOTS);
  unsigned Seen = 0;
  if (BeginRead(&SSinkVersions[Slot], &Seen)) {
    *Out = SSinks[Slot];
    bool Hit = Out->Valid && Out->CellX == CellX && Out->CellZ == CellZ &&
               Out->Seed == Seed;
    if (ReadHeld(&SSinkVersions[Slot], Seen) && Hit) {
      return;
    }
  }
  if (SFlood == NULL) {
    SFlood = (FloodScratch *)calloc(1, sizeof(FloodScratch));
    if (SFlood == NULL) {
      LogError("RIVERS: out of memory resolving sinks; rivers end there");
      *Out = (SinkRecord){.Valid = false, .Length = 0};
      return;
    }
  }
  ResolveSink(CellX, CellZ, Seed, Out, SFlood);
  if (BeginWrite(&SSinkVersions[Slot])) {
    SSinks[Slot] = *Out;
    EndWrite(&SSinkVersions[Slot]);
  }
}

// The node's flow: along the way out of the lowest sink within sinkReach
// whose path crosses it, else steepest descent. Ocean nodes and sinks with no
// way out have none.
static NodeRecord NodeFlow(int CellX, int CellZ, uint64_t Seed) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_FLOW, &Record)) {
    return Record;
  }
  int Reach = GetRiverState()->Params.SinkReach;
  int Side = (2 * Reach) + 1;
  Record = NodeNatural(CellX, CellZ, Seed);
  int Flow = NO_DIRECTION;
  if (!Record.Ocean) {
    bool Found = false;
    bool FoundLake = false;
    NodeRecord Best = Record;
    for (int Dz = -Reach; Dz <= Reach; Dz++) {
      for (int Dx = -Reach; Dx <= Reach; Dx++) {
        NodeRecord Sink = NodeNatural(CellX + Dx, CellZ + Dz, Seed);
        if (!IsSink(&Sink)) {
          continue;
        }
        SinkRecord Path;
        SinkPath(Sink.CellX, Sink.CellZ, Seed, &Path);
        // Nested basins: the highest lake holding the node covers the rest.
        if (Path.Lake == LAKE_FILLED && Path.LakeLevel > Record.LakeLevel &&
            BasinHolds(&Path, Side, Reach - Dx, Reach - Dz)) {
          Record.LakeLevel = Path.LakeLevel;
          Record.LakeCellX = Sink.CellX;
          Record.LakeCellZ = Sink.CellZ;
        }
        if (Found && !NodeLess(&Sink, &Best)) {
          continue;
        }
        for (int Idx = 0; Idx + 1 < Path.Length; Idx++) {
          if (PathOffset(Path.PathX[Idx]) == -Dx &&
              PathOffset(Path.PathZ[Idx]) == -Dz) {
            Flow = DirectionTo(PathOffset(Path.PathX[Idx]),
                               PathOffset(Path.PathZ[Idx]),
                               PathOffset(Path.PathX[Idx + 1]),
                               PathOffset(Path.PathZ[Idx + 1]));
            Found = true;
            FoundLake = Path.Lake == LAKE_FILLED;
            Best = Sink;
            break;
          }
        }
      }
    }
    if (!Found) {
      Flow = Record.Natural;
    }
    Record.Routed = Found;
    Record.RouteLake = FoundLake;
    Record.SinkBase = Found ? Best.Base : Record.Base;
  }
  Record.Flow = (int8_t)Flow;
  Record.Have |= STAGE_FLOW;
  NodeStore(&Record);
  return Record;
}

// ---- Accumulation and level ---------------------------------------------------

// min(Need, nodes draining through the cell, itself included). Exact counts
// (below Need) are stored; saturated ones are lower bounds and are not, so
// every stored value is the same whichever query computed it.
static int Accumulation(int CellX, int CellZ, uint64_t Seed, int Need) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_ACCUMULATION, &Record)) {
    return (Record.Accumulation < Need) ? Record.Accumulation : Need;
  }
  const RiverParams *Params = &GetRiverState()->Params;
  Record = NodeBasic(CellX, CellZ, Seed);
  if (Record.Ocean) {
    return 0;
  }
  int Count = 1;
  for (int Dir = 0; Dir < DIRECTIONS && Count < Need; Dir++) {
    int UpX = CellX + DIR_X[Dir];
    int UpZ = CellZ + DIR_Z[Dir];
    NodeRecord Up = NodeFlow(UpX, UpZ, Seed);
    if (Up.Flow != NO_DIRECTION && UpX + DIR_X[Up.Flow] == CellX &&
        UpZ + DIR_Z[Up.Flow] == CellZ) {
      Count += Accumulation(UpX, UpZ, Seed, Need - Count);
    }
  }
  if (Count > Need) {
    Count = Need;
  }
  if (Count < Need || Need == Params->AccumulationCap) {
    NodeRecord Store = Record;
    Store.Accumulation = (int16_t)Count;
    Store.Have = STAGE_BASIC | STAGE_ACCUMULATION;
    NodeStore(&Store);
  }
  return Count;
}

static int NodeAccumulation(int CellX, int CellZ, uint64_t Seed) {
  return Accumulation(CellX, CellZ, Seed,
                      GetRiverState()->Params.AccumulationCap);
}

// The floor a node's level follows: its terrain, or on a sink's path the
// gorge the river cuts towards the sink's height, at most GorgeDepth deep.
static float NodeFloor(const RiverParams *Params, const NodeRecord *Node) {
  if (!Node->Routed || Node->RouteLake) {
    return Node->Base;
  }
  return fmaxf(fminf(Node->Base, Node->SinkBase), Node->Base - Params->GorgeDepth);
}

static int LevelBelow(const RiverParams *Params, float Base) {
  int Level = (int)floorf(Base - Params->Drop);
  return (Level > SEA_LEVEL) ? Level : SEA_LEVEL;
}

// A node's own level: below its floor, or its lake's surface when higher.
static int OwnLevel(const RiverParams *Params, const NodeRecord *Node) {
  int Level = LevelBelow(Params, NodeFloor(Params, Node));
  return (Node->LakeLevel > Level) ? Node->LakeLevel : Level;
}

// W(node) = max(W(downstream), floor(Base - drop)), walked down to the sea
// (or an endorheic sink) and filled back. A walk longer than one chunk takes
// the rest of the path's level from a nested walk, so the result never
// depends on where a walk started.
static NodeRecord NodeWater(int CellX, int CellZ, uint64_t Seed) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_WATER, &Record)) {
    return Record;
  }
  const RiverParams *Params = &GetRiverState()->Params;
  NodeRecord Path[WATER_WALK_CHUNK];
  int Length = 0;
  int Water = SEA_LEVEL;
  bool Drains = false;
  int CurX = CellX;
  int CurZ = CellZ;
  for (;;) {
    NodeRecord Known;
    if (NodeLookup(CurX, CurZ, Seed, STAGE_WATER, &Known)) {
      Water = Known.Water;
      Drains = Known.Drains;
      break;
    }
    if (Length == WATER_WALK_CHUNK) {
      NodeRecord Rest = NodeWater(CurX, CurZ, Seed);
      Water = Rest.Water;
      Drains = Rest.Drains;
      break;
    }
    NodeRecord Node = NodeFlow(CurX, CurZ, Seed);
    if (Node.Ocean || Node.Flow == NO_DIRECTION) {
      Node.Water = Node.Ocean ? SEA_LEVEL : OwnLevel(Params, &Node);
      Node.Drains = Node.Ocean;
      Node.Have |= STAGE_WATER;
      NodeStore(&Node);
      if (Length == 0) {
        return Node;
      }
      Water = Node.Water;
      Drains = Node.Drains;
      break;
    }
    Path[Length++] = Node;
    CurX += DIR_X[Node.Flow];
    CurZ += DIR_Z[Node.Flow];
  }
  if (Length == 0) {
    NodeRecord Start = NodeFlow(CellX, CellZ, Seed);
    Start.Water = Water;
    Start.Drains = Drains;
    return Start;
  }
  for (int Idx = Length - 1; Idx >= 0; Idx--) {
    NodeRecord *Node = &Path[Idx];
    int Own = OwnLevel(Params, Node);
    Water = (Own > Water) ? Own : Water;
    Node->Water = Water;
    Node->Drains = Drains;
    Node->Have |= STAGE_WATER;
    NodeStore(Node);
  }
  return Path[0];
}

// ---- Links ----------------------------------------------------------------------

static int RouteControlCount(const RiverParams *Params) {
  return (1 << Params->RouteLevels) + 1;
}

// The lowest pre-river terrain among the route candidates across the middle of
// (Ax, Az)-(Bx, Bz), up to RouteSpread of its length aside; sea candidates
// only count on a link into the sea.
static void SnapMidpoint(const RiverParams *Params, double Ax, double Az,
                         double Bx, double Bz, bool IntoSea, uint64_t Seed,
                         int *OutX, int *OutZ) {
  double MidX = HALF * (Ax + Bx);
  double MidZ = HALF * (Az + Bz);
  double SideX = -(Bz - Az);
  double SideZ = Bx - Ax;
  *OutX = FloorDiv((int)floor(MidX), SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  *OutZ = FloorDiv((int)floor(MidZ), SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
  float Lowest = INFINITY;
  for (int Index = 0; Index < Params->RouteCandidates; Index++) {
    double Offset =
        (Params->RouteCandidates > 1)
            ? (double)Params->RouteSpread *
                  (((double)Index / (HALF * (double)(Params->RouteCandidates - 1))) - 1.0)
            : 0.0;
    int X = FloorDiv((int)floor(MidX + (Offset * SideX)), SHAPE_LATTICE_STEP) *
            SHAPE_LATTICE_STEP;
    int Z = FloorDiv((int)floor(MidZ + (Offset * SideZ)), SHAPE_LATTICE_STEP) *
            SHAPE_LATTICE_STEP;
    float Base = 0.0F;
    float Coast = 0.0F;
    EvaluatePreRiverColumn(X, Z, Seed, &Base, &Coast);
    if (!(Coast > 0.0F) && !IntoSea) {
      continue;
    }
    if (Base < Lowest) {
      Lowest = Base;
      *OutX = X;
      *OutZ = Z;
    }
  }
}

// The link's control points (node, route points, downstream node) smoothed by
// the Chaikin passes into the curve the channel follows; returns its point
// count. Pure in the two nodes and the seed's route points.
static int BuildCurve(const RiverParams *Params, const NodeRecord *Node,
                      const NodeRecord *Down, double *OutX, double *OutZ) {
  int Controls = RouteControlCount(Params);
  double X[MAX_CURVE_POINTS];
  double Z[MAX_CURVE_POINTS];
  X[0] = (double)Node->X;
  Z[0] = (double)Node->Z;
  for (int Idx = 1; Idx + 1 < Controls; Idx++) {
    X[Idx] = (double)Node->MidX[Idx - 1];
    Z[Idx] = (double)Node->MidZ[Idx - 1];
  }
  X[Controls - 1] = (double)Down->X;
  Z[Controls - 1] = (double)Down->Z;
  int Count = Controls;
  const double NEAR = 0.25;
  const double FAR = 0.75;
  for (int Pass = 0; Pass < Params->RouteSmoothing; Pass++) {
    double Nx[MAX_CURVE_POINTS];
    double Nz[MAX_CURVE_POINTS];
    int Out = 0;
    Nx[Out] = X[0];
    Nz[Out++] = Z[0];
    for (int Idx = 0; Idx + 1 < Count; Idx++) {
      if (Idx > 0) {
        Nx[Out] = (FAR * X[Idx]) + (NEAR * X[Idx + 1]);
        Nz[Out++] = (FAR * Z[Idx]) + (NEAR * Z[Idx + 1]);
      }
      if (Idx + 2 < Count) {
        Nx[Out] = (NEAR * X[Idx]) + (FAR * X[Idx + 1]);
        Nz[Out++] = (NEAR * Z[Idx]) + (FAR * Z[Idx + 1]);
      }
    }
    Nx[Out] = X[Count - 1];
    Nz[Out++] = Z[Count - 1];
    Count = Out;
    memcpy(X, Nx, sizeof(double) * (size_t)Count);
    memcpy(Z, Nz, sizeof(double) * (size_t)Count);
  }
  memcpy(OutX, X, sizeof(double) * (size_t)Count);
  memcpy(OutZ, Z, sizeof(double) * (size_t)Count);
  return Count;
}

// A link runs from its node to its downstream node along a route: the
// straight link halved RouteLevels times, every new point moved to the lowest
// terrain across the middle of its span, then smoothed. On a link into the
// sea, Shore is the share of the curve's length before its first point at or
// beyond the coast.
static NodeRecord NodeLink(int CellX, int CellZ, uint64_t Seed) {
  NodeRecord Record;
  if (NodeLookup(CellX, CellZ, Seed, STAGE_LINK | STAGE_FLOW, &Record)) {
    return Record;
  }
  const RiverParams *Params = &GetRiverState()->Params;
  Record = NodeFlow(CellX, CellZ, Seed);
  memset(Record.MidX, 0, sizeof(Record.MidX));
  memset(Record.MidZ, 0, sizeof(Record.MidZ));
  Record.Shore = 1.0F;
  if (Record.Flow != NO_DIRECTION) {
    NodeRecord Down = NodeBasic(CellX + DIR_X[Record.Flow],
                                CellZ + DIR_Z[Record.Flow], Seed);
    int Controls = RouteControlCount(Params);
    // A lake's outflow leaves through the lowest point of its basin's edge.
    SinkRecord Lake = {.HasPour = false};
    if (Record.LakeLevel != RIVER_NO_WATER) {
      SinkPath(Record.LakeCellX, Record.LakeCellZ, Seed, &Lake);
      Lake.HasPour = Lake.HasPour && Lake.ExitFromX == CellX &&
                     Lake.ExitFromZ == CellZ && Lake.ExitToX == Down.CellX &&
                     Lake.ExitToZ == Down.CellZ;
    }
    double X[MAX_ROUTE_CONTROLS];
    double Z[MAX_ROUTE_CONTROLS];
    X[0] = (double)Record.X;
    Z[0] = (double)Record.Z;
    X[Controls - 1] = (double)Down.X;
    Z[Controls - 1] = (double)Down.Z;
    for (int Stride = (Controls - 1) / 2; Stride >= 1; Stride /= 2) {
      for (int Idx = Stride; Idx < Controls - 1; Idx += 2 * Stride) {
        int Px = Lake.PourX;
        int Pz = Lake.PourZ;
        if (!Lake.HasPour || Stride != (Controls - 1) / 2) {
          SnapMidpoint(Params, X[Idx - Stride], Z[Idx - Stride], X[Idx + Stride],
                       Z[Idx + Stride], Down.Ocean, Seed, &Px, &Pz);
        }
        X[Idx] = (double)Px;
        Z[Idx] = (double)Pz;
        Record.MidX[Idx - 1] = Px;
        Record.MidZ[Idx - 1] = Pz;
      }
    }
    if (Down.Ocean) {
      double Cx[MAX_CURVE_POINTS];
      double Cz[MAX_CURVE_POINTS];
      int Count = BuildCurve(Params, &Record, &Down, Cx, Cz);
      double Total = 0.0;
      for (int Idx = 0; Idx + 1 < Count; Idx++) {
        Total += sqrt(((Cx[Idx + 1] - Cx[Idx]) * (Cx[Idx + 1] - Cx[Idx])) +
                      ((Cz[Idx + 1] - Cz[Idx]) * (Cz[Idx + 1] - Cz[Idx])));
      }
      double Arc = 0.0;
      bool Found = false;
      for (int Idx = 0; Idx + 1 < Count && !Found; Idx++) {
        double Dx = Cx[Idx + 1] - Cx[Idx];
        double Dz = Cz[Idx + 1] - Cz[Idx];
        double Part = sqrt((Dx * Dx) + (Dz * Dz));
        int Steps = (int)ceil(Part / (double)Params->ShoreSample);
        Steps = (Steps < 1) ? 1 : Steps;
        for (int Step = 0; Step < Steps; Step++) {
          double Along = (double)Step / (double)Steps;
          int Sx = (int)floor(Cx[Idx] + (Along * Dx));
          int Sz = (int)floor(Cz[Idx] + (Along * Dz));
          if (!(SampleCoastDistance(Sx, Sz, Seed) > 0.0F)) {
            Record.Shore = (Total > 0.0) ? (float)((Arc + (Along * Part)) / Total) : 0.0F;
            Found = true;
            break;
          }
        }
        Arc += Part;
      }
    }
  }
  Record.Have |= STAGE_LINK;
  NodeStore(&Record);
  return Record;
}

int RiverLinkCurve(int CellX, int CellZ, uint64_t Seed, double *OutX,
                   double *OutZ, int Max) {
  const RiverParams *Params = &GetRiverState()->Params;
  if (!GetRiverState()->Loaded || Max < MAX_CURVE_POINTS) {
    return 0;
  }
  NodeRecord Node = NodeLink(CellX, CellZ, Seed);
  if (Node.Flow == NO_DIRECTION) {
    return 0;
  }
  NodeRecord Down =
      NodeBasic(CellX + DIR_X[Node.Flow], CellZ + DIR_Z[Node.Flow], Seed);
  return BuildCurve(Params, &Node, &Down, OutX, OutZ);
}

RiverNodeInfo RiverNodeAt(int CellX, int CellZ, uint64_t Seed) {
  RiverNodeInfo Info = {.CellX = CellX, .CellZ = CellZ};
  if (!GetRiverState()->Loaded) {
    return Info;
  }
  NodeRecord Link = NodeLink(CellX, CellZ, Seed);
  NodeRecord Water = NodeWater(CellX, CellZ, Seed);
  Info.X = Link.X;
  Info.Z = Link.Z;
  Info.Base = Link.Base;
  Info.Coast = Link.Coast;
  Info.Potential = Link.Potential;
  Info.Ocean = Link.Ocean;
  Info.Routed = Link.Routed;
  Info.RouteLake = Link.RouteLake;
  Info.LakeLevel = Link.LakeLevel;
  Info.LakeCellX = Link.LakeCellX;
  Info.LakeCellZ = Link.LakeCellZ;
  Info.HasDown = Link.Flow != NO_DIRECTION;
  Info.DownCellX = Info.HasDown ? CellX + DIR_X[Link.Flow] : CellX;
  Info.DownCellZ = Info.HasDown ? CellZ + DIR_Z[Link.Flow] : CellZ;
  int Middle = (RouteControlCount(&GetRiverState()->Params) - 1) / 2;
  Info.ViaX = (Middle > 0) ? Link.MidX[Middle - 1] : Link.X;
  Info.ViaZ = (Middle > 0) ? Link.MidZ[Middle - 1] : Link.Z;
  Info.Shore = Link.Shore;
  Info.Drains = Water.Drains;
  Info.Accumulation = NodeAccumulation(CellX, CellZ, Seed);
  Info.Water = Water.Water;
  return Info;
}

RiverSinkState RiverSinkAt(int CellX, int CellZ, uint64_t Seed,
                           int *OutBasinNodes) {
  *OutBasinNodes = 0;
  if (!GetRiverState()->Loaded) {
    return RIVER_SINK_NOT;
  }
  NodeRecord Node = NodeNatural(CellX, CellZ, Seed);
  if (!IsSink(&Node)) {
    return RIVER_SINK_NOT;
  }
  SinkRecord Path;
  SinkPath(CellX, CellZ, Seed, &Path);
  *OutBasinNodes = Path.BasinNodes;
  if (Path.Length == 0) {
    return RIVER_SINK_ENDORHEIC;
  }
  if (Path.Lake == LAKE_FILLED) {
    return RIVER_SINK_LAKE;
  }
  return (Path.Lake == LAKE_OVERSIZED) ? RIVER_SINK_OVERSIZED : RIVER_SINK_DRY;
}

// ---- Channel geometry -----------------------------------------------------------

static float BitLog2(int Value) {
  int Bits = 0;
  while ((Value >> (Bits + 1)) != 0) {
    Bits++;
  }
  return (float)Bits + ((float)(Value - (1 << Bits)) / (float)(1 << Bits));
}

// River order in [0, 1]: log2(Accumulation) / log2(cap), from the bit length
// plus a linear fraction, so no libm call enters the shape.
static float RiverOrder(const RiverParams *Params, int Accumulation) {
  float CapLog = BitLog2(Params->AccumulationCap);
  float Log = BitLog2((Accumulation > 1) ? Accumulation : 1);
  return (CapLog > 0.0F) ? fminf(Log / CapLog, 1.0F) : 1.0F;
}

static float EstuaryScale(const RiverParams *Params, float Coast) {
  return 1.0F + (Params->EstuaryGain *
                 (1.0F - SmoothStep(0.0F, Params->EstuaryReach, Coast)));
}

float RiverWidth(int Accumulation, float Coast) {
  const RiverParams *Params = &GetRiverState()->Params;
  float Order = RiverOrder(Params, Accumulation);
  float Width = Params->WidthSource +
                ((Params->WidthMouth - Params->WidthSource) * Order);
  return Width * EstuaryScale(Params, Coast);
}

static float RiverDepth(const RiverParams *Params, int Accumulation) {
  return Params->DepthSource + ((Params->DepthMouth - Params->DepthSource) *
                                RiverOrder(Params, Accumulation));
}

int RiverLinkWater(int WaterA, int WaterB, float Length, float Along,
                   float Shore) {
  const RiverParams *Params = &GetRiverState()->Params;
  // On a link into the sea the fall ends at the coast.
  float End = fminf(fmaxf(Shore, 0.0F), 1.0F);
  if (End <= 0.0F || Along >= End) {
    return WaterB;
  }
  float Span = Length * End;
  float Unit = fminf(fmaxf(Along / End, 0.0F), 1.0F);
  int Fall = WaterA - WaterB;
  if (Fall <= 0) {
    return WaterA;
  }
  int Steps = (int)floorf(Span / Params->StepSpacing);
  Steps = (Steps < 1) ? 1 : Steps;
  Steps = (Steps > Fall) ? Fall : Steps;
  int Passed = (int)floorf(Unit * (float)Steps);
  Passed = (Passed > Steps) ? Steps : Passed;
  int Remaining = Steps - Passed;
  // WaterB + ceil(Fall * Remaining / Steps) in integers.
  return WaterB + (((Fall * Remaining) + Steps - 1) / Steps);
}

typedef struct {
  // The link's curve as offsets from its node at (OriginX, OriginZ), the
  // length along it to each point, and its bounding box.
  int OriginX;
  int OriginZ;
  int Count;
  float X[MAX_CURVE_POINTS];
  float Z[MAX_CURVE_POINTS];
  float Arc[MAX_CURVE_POINTS];
  float Length;
  float MinX;
  float MaxX;
  float MinZ;
  float MaxZ;
  int WaterA;
  int WaterB;
  int AccumulationA;
  int AccumulationB;
  float Shore;
  // The meander's amplitude in blocks and the scale from blocks along the
  // curve to the meander field's own coordinate.
  float Swing;
  double SwingScale;
  // Row of the meander field this link reads, so links swing independently.
  int64_t MeanderRow;
} RiverLink;

typedef struct {
  uint64_t Seed;
  RiverLink Links[MAX_LINKS];
  int CellX;
  int CellZ;
  unsigned Generation;
  int Count;
  // The nodes of the cells around (row-major over LINK_CELL_REACH), with
  // their sink lake, for lake extent.
  int NodeX[LINK_NODES];
  int NodeZ[LINK_NODES];
  int NodeLake[LINK_NODES];
  uint32_t NodeLakeId[LINK_NODES];
  bool Valid;
  bool AnyLake;
} LinkMemoEntry;

// Distance from the cell to a box given in blocks.
static double CellBoxDistance(const RiverParams *Params, int CellX, int CellZ,
                              double MinX, double MaxX, double MinZ,
                              double MaxZ) {
  double Size = (double)Params->CellSize;
  double LowX = (double)CellX * Size;
  double LowZ = (double)CellZ * Size;
  double Dx = fmax(0.0, fmax(LowX - MaxX, MinX - (LowX + Size)));
  double Dz = fmax(0.0, fmax(LowZ - MaxZ, MinZ - (LowZ + Size)));
  return fmax(Dx, Dz);
}

static float FieldWavelength(const NoiseFieldDesc *Desc) {
  if (Desc->Wavelength > 0) {
    return (float)Desc->Wavelength;
  }
  return (Desc->Frequency > 0.0F) ? 1.0F / Desc->Frequency : 1.0F;
}

// The river links (accumulation at the source threshold or more) that can
// reach into cell (CellX, CellZ), memoised per thread.
static const LinkMemoEntry *CellLinks(int CellX, int CellZ, uint64_t Seed) {
  static _Thread_local LinkMemoEntry SMemo[LINK_MEMO_SLOTS];
  LinkMemoEntry *Entry =
      &SMemo[SplitMix64(CellKey(CellX, CellZ) ^ Seed) % (uint64_t)LINK_MEMO_SLOTS];
  unsigned Generation = atomic_load_explicit(&SGeneration, memory_order_relaxed);
  if (Entry->Valid && Entry->CellX == CellX && Entry->CellZ == CellZ &&
      Entry->Seed == Seed && Entry->Generation == Generation) {
    return Entry;
  }
  const RiverState *State = GetRiverState();
  const RiverParams *Params = &State->Params;
  const float NO_COAST = 1.0e9F;
  float WidestSwing =
      Params->MeanderBase + (Params->MeanderPerWidth * Params->WidthMouth);
  double Reach = (HALF * (double)Params->WidthMouth *
                  (1.0 + (double)Params->EstuaryGain)) +
                 (double)Params->BankReach + (double)WidestSwing + 1.0;
  Entry->CellX = CellX;
  Entry->CellZ = CellZ;
  Entry->Seed = Seed;
  Entry->Generation = Generation;
  Entry->Count = 0;
  Entry->AnyLake = false;
  for (int Dz = -LINK_CELL_REACH; Dz <= LINK_CELL_REACH; Dz++) {
    for (int Dx = -LINK_CELL_REACH; Dx <= LINK_CELL_REACH; Dx++) {
      NodeRecord Node = NodeFlow(CellX + Dx, CellZ + Dz, Seed);
      int Slot = ((Dz + LINK_CELL_REACH) * ((2 * LINK_CELL_REACH) + 1)) +
                 Dx + LINK_CELL_REACH;
      Entry->NodeX[Slot] = Node.X;
      Entry->NodeZ[Slot] = Node.Z;
      Entry->NodeLake[Slot] = Node.Ocean ? RIVER_NO_WATER : Node.LakeLevel;
      Entry->NodeLakeId[Slot] =
          (uint32_t)SplitMix64(CellKey(Node.LakeCellX, Node.LakeCellZ) ^ Seed) &
          ~RIVER_POND_ID_BIT;
      Entry->AnyLake = Entry->AnyLake || Entry->NodeLake[Slot] != RIVER_NO_WATER;
      if (Node.Ocean || Node.Flow == NO_DIRECTION) {
        continue;
      }
      int DownX = Node.CellX + DIR_X[Node.Flow];
      int DownZ = Node.CellZ + DIR_Z[Node.Flow];
      NodeRecord Down = NodeBasic(DownX, DownZ, Seed);
      // Route points lie within RouteSpread of a span aside, so the straight
      // link's box with that margin is a safe first rejection.
      double Spread = (double)Params->RouteSpread *
                      (fabs((double)(Down.X - Node.X)) + fabs((double)(Down.Z - Node.Z)));
      if (CellBoxDistance(Params, CellX, CellZ,
                          fmin((double)Node.X, (double)Down.X) - Spread,
                          fmax((double)Node.X, (double)Down.X) + Spread,
                          fmin((double)Node.Z, (double)Down.Z) - Spread,
                          fmax((double)Node.Z, (double)Down.Z) + Spread) > Reach) {
        continue;
      }
      int Accumulation = NodeAccumulation(Node.CellX, Node.CellZ, Seed);
      if (Accumulation < Params->SourceAccumulation) {
        continue;
      }
      NodeRecord Shape = NodeLink(Node.CellX, Node.CellZ, Seed);
      double Cx[MAX_CURVE_POINTS];
      double Cz[MAX_CURVE_POINTS];
      int Count = BuildCurve(Params, &Shape, &Down, Cx, Cz);
      RiverLink Link = {.OriginX = Node.X,
                        .OriginZ = Node.Z,
                        .Count = Count,
                        .Shore = Shape.Shore,
                        .MinX = INFINITY,
                        .MaxX = -INFINITY,
                        .MinZ = INFINITY,
                        .MaxZ = -INFINITY};
      float Arc = 0.0F;
      for (int Idx = 0; Idx < Count; Idx++) {
        Link.X[Idx] = (float)(Cx[Idx] - (double)Node.X);
        Link.Z[Idx] = (float)(Cz[Idx] - (double)Node.Z);
        if (Idx > 0) {
          float Dx2 = Link.X[Idx] - Link.X[Idx - 1];
          float Dz2 = Link.Z[Idx] - Link.Z[Idx - 1];
          Arc += sqrtf((Dx2 * Dx2) + (Dz2 * Dz2));
        }
        Link.Arc[Idx] = Arc;
        Link.MinX = fminf(Link.MinX, Link.X[Idx]);
        Link.MaxX = fmaxf(Link.MaxX, Link.X[Idx]);
        Link.MinZ = fminf(Link.MinZ, Link.Z[Idx]);
        Link.MaxZ = fmaxf(Link.MaxZ, Link.Z[Idx]);
      }
      Link.Length = Arc;
      if (CellBoxDistance(Params, CellX, CellZ, (double)Node.X + Link.MinX,
                          (double)Node.X + Link.MaxX, (double)Node.Z + Link.MinZ,
                          (double)Node.Z + Link.MaxZ) > Reach) {
        continue;
      }
      const int64_t ROW_SPACING = 4099;
      Link.MeanderRow = (((int64_t)Node.CellX * ROW_SPACING) + (int64_t)Node.CellZ) *
                        ROW_SPACING;
      Link.AccumulationA = Accumulation;
      Link.AccumulationB =
          Down.Ocean ? Accumulation : NodeAccumulation(DownX, DownZ, Seed);
      // Larger rivers swing wider and slower: the amplitude grows with the
      // channel's width and the wavelength with the amplitude, so the
      // centreline's slope stays the same.
      Link.Swing = Params->MeanderBase +
                   (Params->MeanderPerWidth * RiverWidth(Accumulation, NO_COAST));
      Link.SwingScale =
          (Link.Swing > 0.0F)
              ? (double)FieldWavelength(&State->Descs[RIVER_FIELD_MEANDER_X]) /
                    ((double)Params->MeanderWavelength * (double)Link.Swing)
              : 0.0;
      Link.WaterA = NodeWater(Node.CellX, Node.CellZ, Seed).Water;
      Link.WaterB = NodeWater(DownX, DownZ, Seed).Water;
      Entry->Links[Entry->Count++] = Link;
    }
  }
  Entry->Valid = true;
  return Entry;
}

static RiverBed BedAt(const RiverParams *Params, float Coast, float Pattern) {
  if (Coast < Params->SandReach || Pattern < Params->SandBelow) {
    return RIVER_BED_SAND;
  }
  return (Pattern > Params->ClayAbove) ? RIVER_BED_CLAY : RIVER_BED_GRAVEL;
}

static void KeepChannel(RiverColumn *Column, RiverChannel Channel) {
  if (Column->Count < RIVER_COLUMN_CHANNELS) {
    Column->Channels[Column->Count++] = Channel;
    return;
  }
  int Worst = 0;
  for (int Idx = 1; Idx < Column->Count; Idx++) {
    if (Column->Channels[Idx].Edge > Column->Channels[Worst].Edge) {
      Worst = Idx;
    }
  }
  if (Channel.Edge < Column->Channels[Worst].Edge) {
    Column->Channels[Worst] = Channel;
  }
}

typedef struct {
  // Euclidean distance to the nearest point of the curve, the same signed
  // across the curve, whether that point lies strictly between its ends, and
  // the share of the curve's length before it.
  double Distance;
  double Across;
  bool Inside;
  double Arc;
} LinkProjection;

static LinkProjection ProjectOnLink(const RiverLink *Link, double Px,
                                    double Pz) {
  LinkProjection Best = {.Distance = INFINITY};
  double Lx = Px - (double)Link->OriginX;
  double Lz = Pz - (double)Link->OriginZ;
  for (int Idx = 0; Idx + 1 < Link->Count; Idx++) {
    double Ax = (double)Link->X[Idx];
    double Az = (double)Link->Z[Idx];
    double Ux = (double)Link->X[Idx + 1] - Ax;
    double Uz = (double)Link->Z[Idx + 1] - Az;
    double LengthSq = (Ux * Ux) + (Uz * Uz);
    double Raw = (LengthSq > 0.0) ? (((Lx - Ax) * Ux) + ((Lz - Az) * Uz)) / LengthSq
                                  : 0.0;
    double Along = fmin(fmax(Raw, 0.0), 1.0);
    double Ox = Lx - (Ax + (Along * Ux));
    double Oz = Lz - (Az + (Along * Uz));
    double Distance = sqrt((Ox * Ox) + (Oz * Oz));
    if (Distance < Best.Distance) {
      double Arc = (double)Link->Arc[Idx] +
                   (Along * (double)(Link->Arc[Idx + 1] - Link->Arc[Idx]));
      double Cross = (Ux * (Lz - Az)) - (Uz * (Lx - Ax));
      bool PastStart = Idx > 0 || Raw > 0.0;
      bool BeforeEnd = Idx + 2 < Link->Count || Raw < 1.0;
      Best = (LinkProjection){
          .Distance = Distance,
          .Across = (Cross < 0.0) ? -Distance : Distance,
          .Inside = PastStart && BeforeEnd,
          .Arc = (Link->Length > 0.0F) ? Arc / (double)Link->Length : 0.0};
    }
  }
  return Best;
}

// How far the meandering centreline sits aside of the curve at share Arc: a
// noise read along the link's own row, faded to 0 at both ends so links meet
// at their nodes.
static double MeanderOffset(const RiverState *State, const RiverLink *Link,
                            double Arc, uint64_t Seed) {
  const double FADE = 4.0;
  if (Link->Swing <= 0.0F) {
    return 0.0;
  }
  double Field = Arc * (double)Link->Length * Link->SwingScale;
  double Whole = floor(Field);
  NoiseGrad Swing = NoiseSampleGrad2D(State->Fields[RIVER_FIELD_MEANDER_X], Seed,
                                      (int64_t)Whole, Link->MeanderRow,
                                      Field - Whole, 0.0);
  return (double)Link->Swing * FADE * Arc * (1.0 - Arc) * Swing.Value;
}

// ---- Lakes ----------------------------------------------------------------------

enum {
  LAKE_NODES = 9
};

// The nodes of the 3x3 cells around a column, with their sink lakes.
typedef struct {
  int X[LAKE_NODES];
  int Z[LAKE_NODES];
  int Lake[LAKE_NODES];
  uint32_t Id[LAKE_NODES];
  bool Any;
} LakeNodes;

static uint32_t SinkLakeId(const NodeRecord *Node, uint64_t Seed) {
  return (uint32_t)SplitMix64(CellKey(Node->LakeCellX, Node->LakeCellZ) ^ Seed) &
         ~RIVER_POND_ID_BIT;
}

static void FillLakeNode(LakeNodes *Nodes, int Slot, const NodeRecord *Node,
                         uint64_t Seed) {
  Nodes->X[Slot] = Node->X;
  Nodes->Z[Slot] = Node->Z;
  Nodes->Lake[Slot] = Node->Ocean ? RIVER_NO_WATER : Node->LakeLevel;
  Nodes->Id[Slot] = SinkLakeId(Node, Seed);
  Nodes->Any = Nodes->Any || Nodes->Lake[Slot] != RIVER_NO_WATER;
}

// Sink lake extent: a column belongs to the lake of its nearest node among the
// 3x3 cells around it (the level keeps the water below the terrain on the
// edge of the basin's columns) where its ground, landforms included, lies
// below the level, so the shore follows the terrain. Sets the lake's level and id and,
// through OutEdge, a signed distance to the shore: negative inside.
static void SinkLakeAt(const LakeNodes *Nodes, int LatticeX, int LatticeZ,
                       uint64_t Seed, int *OutLevel, uint32_t *OutId,
                       float *OutEdge) {
  *OutLevel = RIVER_NO_WATER;
  *OutEdge = INFINITY;
  if (!Nodes->Any) {
    return;
  }
  double Px = (double)LatticeX;
  double Pz = (double)LatticeZ;
  int Nearest = 0;
  double NearestSq = INFINITY;
  for (int Slot = 0; Slot < LAKE_NODES; Slot++) {
    double Ox = Px - (double)Nodes->X[Slot];
    double Oz = Pz - (double)Nodes->Z[Slot];
    double Sq = (Ox * Ox) + (Oz * Oz);
    if (Sq < NearestSq) {
      NearestSq = Sq;
      Nearest = Slot;
    }
  }
  int OwnLake = Nodes->Lake[Nearest];
  uint32_t OwnId = Nodes->Id[Nearest];
  // Distance to the bisector with the nearest node of another state:
  // (|p - b|^2 - |p - a|^2) / (2 |b - a|).
  const double BISECTOR = 2.0;
  double Boundary = INFINITY;
  for (int Slot = 0; Slot < LAKE_NODES; Slot++) {
    bool Same = Nodes->Lake[Slot] == OwnLake &&
                (OwnLake == RIVER_NO_WATER || Nodes->Id[Slot] == OwnId);
    if (Same) {
      continue;
    }
    double Ax = (double)Nodes->X[Nearest];
    double Az = (double)Nodes->Z[Nearest];
    double Bx = (double)Nodes->X[Slot];
    double Bz = (double)Nodes->Z[Slot];
    double Span = sqrt(((Bx - Ax) * (Bx - Ax)) + ((Bz - Az) * (Bz - Az)));
    if (Span <= 0.0) {
      continue;
    }
    double ToB = ((Px - Bx) * (Px - Bx)) + ((Pz - Bz) * (Pz - Bz));
    Boundary = fmin(Boundary, (ToB - NearestSq) / (BISECTOR * Span));
  }
  if (OwnLake == RIVER_NO_WATER) {
    *OutEdge = (float)Boundary;
    return;
  }
  // The distance to the shore is the height above the level over the
  // terrain's slope (the distance to that contour, to first order), at most
  // LakeShoreRun blocks per block where the ground is flat.
  float Terrain = EvaluateLandformBase(LatticeX, LatticeZ, Seed);
  float TerrainX = EvaluateLandformBase(LatticeX + SHAPE_LATTICE_STEP, LatticeZ, Seed);
  float TerrainZ = EvaluateLandformBase(LatticeX, LatticeZ + SHAPE_LATTICE_STEP, Seed);
  float SlopeX = (TerrainX - Terrain) / (float)SHAPE_LATTICE_STEP;
  float SlopeZ = (TerrainZ - Terrain) / (float)SHAPE_LATTICE_STEP;
  float Slope = fmaxf(sqrtf((SlopeX * SlopeX) + (SlopeZ * SlopeZ)),
                      1.0F / GetRiverState()->Params.LakeShoreRun);
  float Shore = (Terrain - (float)OwnLake) / Slope;
  if (!(Shore < 0.0F)) {
    // Dry ground inside the lake's cell: land.
    *OutEdge = Shore;
    return;
  }
  *OutLevel = OwnLake;
  *OutId = OwnId;
  *OutEdge = fmaxf(-(float)Boundary, Shore);
}

typedef struct {
  int GridX;
  int GridZ;
  uint64_t Seed;
  unsigned Generation;
  bool Valid;
  bool Present;
  int X;
  int Z;
  float Radius;
  int Level;
} PondMemoEntry;

static const uint64_t POND_SALT = 0x51BE40B0DD000001ULL;

// Unit vectors at sixteenths of a turn, so rims need no libm call.
static const double RIM_COS[POND_RIM_SAMPLES] = {
    1.0, 0.9238795325112867, 0.7071067811865476, 0.3826834323650898,
    0.0, -0.3826834323650898, -0.7071067811865476, -0.9238795325112867,
    -1.0, -0.9238795325112867, -0.7071067811865476, -0.3826834323650898,
    0.0, 0.3826834323650898, 0.7071067811865476, 0.9238795325112867};

static double RimSin(int Index) {
  const int QUARTER = POND_RIM_SAMPLES / 4;
  return RIM_COS[(Index + POND_RIM_SAMPLES - QUARTER) % POND_RIM_SAMPLES];
}


// Whether a river channel or a sink lake lies within Reach blocks of (X, Z).
static bool WaterNearPoint(const RiverParams *Params, double X, double Z,
                           double Reach, uint64_t Seed) {
  int LowX = FloorDiv((int)floor(X - Reach), Params->CellSize);
  int HighX = FloorDiv((int)floor(X + Reach), Params->CellSize);
  int LowZ = FloorDiv((int)floor(Z - Reach), Params->CellSize);
  int HighZ = FloorDiv((int)floor(Z + Reach), Params->CellSize);
  for (int Cz = LowZ; Cz <= HighZ; Cz++) {
    for (int Cx = LowX; Cx <= HighX; Cx++) {
      const LinkMemoEntry *Links = CellLinks(Cx, Cz, Seed);
      if (Links->AnyLake) {
        return true;
      }
      for (int Idx = 0; Idx < Links->Count; Idx++) {
        LinkProjection On = ProjectOnLink(&Links->Links[Idx], X, Z);
        if (On.Distance - (double)(HALF_F * Params->WidthMouth) < Reach) {
          return true;
        }
      }
    }
  }
  return false;
}

static PondMemoEntry PondFresh(int GridX, int GridZ, uint64_t Seed) {
  const RiverParams *Params = &GetRiverState()->Params;
  const double UNIT = 1.0 / 4294967296.0;
  const unsigned int HALF_BITS = 32U;
  PondMemoEntry Pond = {.GridX = GridX, .GridZ = GridZ, .Seed = Seed, .Present = false};
  uint64_t Roll = SplitMix64(CellKey(GridX, GridZ) ^ Seed ^ POND_SALT);
  if ((double)(uint32_t)Roll * UNIT >= (double)Params->PondChance) {
    return Pond;
  }
  double Size = (double)Params->PondCell;
  double Span = HALF * Size;
  float Lowest = INFINITY;
  for (int Index = 0; Index < Params->PondCandidates; Index++) {
    uint64_t Hash = SplitMix64(Roll ^ (uint64_t)(Index + 1));
    double Fx = (double)(uint32_t)Hash * UNIT;
    double Fz = (double)(uint32_t)(Hash >> HALF_BITS) * UNIT;
    int X = FloorDiv((int)floor(((double)GridX * Size) + (HALF * HALF * Size) + (Fx * Span)),
                     SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    int Z = FloorDiv((int)floor(((double)GridZ * Size) + (HALF * HALF * Size) + (Fz * Span)),
                     SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    float Base = 0.0F;
    float Coast = 0.0F;
    EvaluatePreRiverColumn(X, Z, Seed, &Base, &Coast);
    if (Coast > 0.0F && Base < Lowest) {
      Lowest = Base;
      Pond.X = X;
      Pond.Z = Z;
    }
  }
  if (!(Lowest < INFINITY)) {
    return Pond;
  }
  double Share = (double)(uint32_t)(Roll >> HALF_BITS) * UNIT;
  Pond.Radius = Params->PondRadiusMin +
                (float)(Share * (double)(Params->PondRadiusMax - Params->PondRadiusMin));
  float RimLow = INFINITY;
  float RimHigh = -INFINITY;
  for (int Index = 0; Index < POND_RIM_SAMPLES; Index++) {
    int X = (int)floor((double)Pond.X + ((double)Pond.Radius * RIM_COS[Index]));
    int Z = (int)floor((double)Pond.Z + ((double)Pond.Radius * RimSin(Index)));
    X = FloorDiv(X, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    Z = FloorDiv(Z, SHAPE_LATTICE_STEP) * SHAPE_LATTICE_STEP;
    float Base = 0.0F;
    float Coast = 0.0F;
    EvaluatePreRiverColumn(X, Z, Seed, &Base, &Coast);
    if (!(Coast > 0.0F)) {
      return Pond;
    }
    RimLow = fminf(RimLow, Base);
    RimHigh = fmaxf(RimHigh, Base);
  }
  Pond.Level = (int)floorf(RimLow) - 1;
  if (RimHigh - RimLow > Params->PondMaxRimRange ||
      Pond.Level < SEA_LEVEL + (int)Params->PondMinAboveSea ||
      WaterNearPoint(Params, (double)Pond.X, (double)Pond.Z,
                     (double)(Pond.Radius + Params->PondClearance), Seed)) {
    return Pond;
  }
  Pond.Present = true;
  return Pond;
}

// A column reads the 3 x 3 pond cells around it, so the memo indexes a cell
// by its position in a repeating POND_MEMO_SIDE x POND_MEMO_SIDE window of
// cells instead of by a hash: cells closer than the window's side never share
// a slot, while two cells of one neighbourhood that hashed to one slot would
// evict each other on every column and recompute a pond each time.
static PondMemoEntry PondAt(int GridX, int GridZ, uint64_t Seed) {
  static _Thread_local PondMemoEntry SMemo[POND_MEMO_SLOTS];
  PondMemoEntry *Entry =
      &SMemo[(((uint32_t)GridZ % (uint32_t)POND_MEMO_SIDE) * (uint32_t)POND_MEMO_SIDE) +
             ((uint32_t)GridX % (uint32_t)POND_MEMO_SIDE)];
  unsigned Generation = atomic_load_explicit(&SGeneration, memory_order_relaxed);
  if (Entry->Valid && Entry->GridX == GridX && Entry->GridZ == GridZ &&
      Entry->Seed == Seed && Entry->Generation == Generation) {
    return *Entry;
  }
  PondMemoEntry Pond = PondFresh(GridX, GridZ, Seed);
  Pond.Generation = Generation;
  Pond.Valid = true;
  *Entry = Pond;
  return Pond;
}

static RiverColumn RiverColumnFresh(int LatticeX, int LatticeZ, uint64_t Seed,
                                    float Coast) {
  const float FAR_EDGE = 1.0e9F;
  RiverColumn Column = {.Water = RIVER_NO_WATER,
                        .Edge = FAR_EDGE,
                        .Count = 0,
                        .Bed = RIVER_BED_NONE,
                        .Lake = false,
                        .LakeId = 0,
                        .LakeEdge = FAR_EDGE};
  const RiverState *State = GetRiverState();
  const RiverParams *Params = &State->Params;
  if (!State->Loaded || Coast < -Params->BankReach) {
    return Column;
  }
  NoiseGrad WarpX = NoiseSampleGrad2D(State->Fields[RIVER_FIELD_MEANDER_X],
                                      Seed, LatticeX, LatticeZ, 0.0, 0.0);
  NoiseGrad WarpZ = NoiseSampleGrad2D(State->Fields[RIVER_FIELD_MEANDER_Z],
                                      Seed, LatticeX, LatticeZ, 0.0, 0.0);
  double Px = (double)LatticeX + ((double)Params->BankWarp * WarpX.Value);
  double Pz = (double)LatticeZ + ((double)Params->BankWarp * WarpZ.Value);
  int CellX = FloorDiv((int)floor(Px), Params->CellSize);
  int CellZ = FloorDiv((int)floor(Pz), Params->CellSize);
  const LinkMemoEntry *Links = CellLinks(CellX, CellZ, Seed);
  float WetCoast = 0.0F;
  float WidestHalf =
      HALF_F * Params->WidthMouth * (1.0F + Params->EstuaryGain);
  for (int Idx = 0; Idx < Links->Count; Idx++) {
    const RiverLink *Link = &Links->Links[Idx];
    // Nothing of a link whose box lies beyond its widest channel, swing and
    // valley can reach the column.
    double Lx = Px - (double)Link->OriginX;
    double Lz = Pz - (double)Link->OriginZ;
    double Outside = fmax(fmax((double)Link->MinX - Lx, Lx - (double)Link->MaxX),
                          fmax((double)Link->MinZ - Lz, Lz - (double)Link->MaxZ));
    if (Outside > (double)(WidestHalf + Link->Swing + Params->BankReach)) {
      continue;
    }
    LinkProjection On = ProjectOnLink(Link, Px, Pz);
    double Along = On.Arc;
    int Accumulation =
        Link->AccumulationA +
        (int)((double)(Link->AccumulationB - Link->AccumulationA) * Along);
    float Width = RiverWidth(Accumulation, Coast);
    float Half = HALF_F * Width;
    // The swing is at most its amplitude, so far links skip the noise.
    if ((float)On.Distance - Half - Link->Swing > Params->BankReach) {
      continue;
    }
    double Swing = MeanderOffset(State, Link, Along, Seed);
    float Distance =
        (float)(On.Inside ? fabs(On.Across - Swing) : On.Distance);
    float Edge = Distance - Half;
    if (Edge > Params->BankReach) {
      continue;
    }
    int Water = RiverLinkWater(Link->WaterA, Link->WaterB, Link->Length,
                               (float)Along, Link->Shore);
    RiverChannel Channel = {.Edge = Edge,
                            .HalfWidth = Half,
                            .Depth = RiverDepth(Params, Accumulation),
                            .Water = Water};
    KeepChannel(&Column, Channel);
    Column.Edge = fminf(Column.Edge, Edge);
    if (Edge < 0.0F && Coast > 0.0F && Water > Column.Water) {
      Column.Water = Water;
      WetCoast = Coast;
    }
  }
  if (Coast > 0.0F) {
    // Sink lakes: the basin's columns hold the lake's level wherever their
    // terrain lies below it.
    int LakeLevel = RIVER_NO_WATER;
    uint32_t LakeId = 0;
    float LakeEdge = INFINITY;
    // The column's own cell (unwarped) and its ring, from the cell memo's 5x5.
    LakeNodes Nodes = {.Any = false};
    int OwnX = FloorDiv(LatticeX, Params->CellSize) - CellX;
    int OwnZ = FloorDiv(LatticeZ, Params->CellSize) - CellZ;
    const int SIDE = (2 * LINK_CELL_REACH) + 1;
    for (int Dz = -1; Dz <= 1; Dz++) {
      for (int Dx = -1; Dx <= 1; Dx++) {
        int Mx = OwnX + Dx + LINK_CELL_REACH;
        int Mz = OwnZ + Dz + LINK_CELL_REACH;
        int Slot = ((Dz + 1) * 3) + Dx + 1;
        if (Mx >= 0 && Mz >= 0 && Mx < SIDE && Mz < SIDE) {
          int From = (Mz * SIDE) + Mx;
          Nodes.X[Slot] = Links->NodeX[From];
          Nodes.Z[Slot] = Links->NodeZ[From];
          Nodes.Lake[Slot] = Links->NodeLake[From];
          Nodes.Id[Slot] = Links->NodeLakeId[From];
          Nodes.Any = Nodes.Any || Nodes.Lake[Slot] != RIVER_NO_WATER;
        } else {
          NodeRecord Node = NodeFlow(FloorDiv(LatticeX, Params->CellSize) + Dx,
                                     FloorDiv(LatticeZ, Params->CellSize) + Dz, Seed);
          FillLakeNode(&Nodes, Slot, &Node, Seed);
        }
      }
    }
    SinkLakeAt(&Nodes, LatticeX, LatticeZ, Seed, &LakeLevel, &LakeId, &LakeEdge);
    Column.LakeEdge = LakeEdge;
    Column.Edge = fminf(Column.Edge, LakeEdge);
    if (LakeLevel != RIVER_NO_WATER) {
      Column.Lake = true;
      Column.LakeId = LakeId;
      if (LakeLevel > Column.Water) {
        Column.Water = LakeLevel;
        WetCoast = Coast;
      }
    }
    // Placed ponds: a bowl carved below the level, banks like a channel's.
    int GridX = FloorDiv(LatticeX, Params->PondCell);
    int GridZ = FloorDiv(LatticeZ, Params->PondCell);
    for (int Dz = -1; Dz <= 1; Dz++) {
      for (int Dx = -1; Dx <= 1; Dx++) {
        PondMemoEntry Pond = PondAt(GridX + Dx, GridZ + Dz, Seed);
        if (!Pond.Present) {
          continue;
        }
        double Ox = (double)(LatticeX - Pond.X);
        double Oz = (double)(LatticeZ - Pond.Z);
        float Edge = (float)sqrt((Ox * Ox) + (Oz * Oz)) - Pond.Radius;
        if (Edge > Params->BankReach) {
          continue;
        }
        RiverChannel Bowl = {.Edge = Edge,
                             .HalfWidth = Pond.Radius,
                             .Depth = Params->PondDepth,
                             .Water = Pond.Level};
        KeepChannel(&Column, Bowl);
        Column.Edge = fminf(Column.Edge, Edge);
        Column.LakeEdge = fminf(Column.LakeEdge, Edge);
        if (Edge < 0.0F) {
          Column.Lake = true;
          Column.LakeId = (uint32_t)SplitMix64(CellKey(GridX + Dx, GridZ + Dz) ^ Seed ^ POND_SALT) |
                          RIVER_POND_ID_BIT;
          if (Pond.Level > Column.Water) {
            Column.Water = Pond.Level;
            WetCoast = Coast;
          }
        }
      }
    }
  }
  if (Column.Water != RIVER_NO_WATER) {
    Column.Bed = BedAt(Params, WetCoast, (float)WarpZ.Value);
  }
  return Column;
}

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  unsigned Generation;
  bool Valid;
  RiverColumn Column;
} ColumnMemoEntry;

// The column's memo entry, valid or to be filled. Indexed by the lattice
// position in an odd-sided window rather than by a hash: a far LOD job reads
// its columns at a power-of-two step, which the odd sides spread over every
// slot, and a level-3 job reads about 37 positions per axis, which the
// window holds without two of them sharing a slot; with a hash, positions of
// one job that shared a slot evicted each other on every read.
static ColumnMemoEntry *ColumnMemo(int LatticeX, int LatticeZ, uint64_t Seed,
                                   unsigned *OutGeneration, bool *OutHit) {
  static _Thread_local ColumnMemoEntry SMemo[COLUMN_MEMO_SLOTS];
  ColumnMemoEntry *Entry = &SMemo[OddWindowSlot(
      LatticeX, LatticeZ, COLUMN_MEMO_SIDE_X, COLUMN_MEMO_SIDE_Z)];
  *OutGeneration = atomic_load_explicit(&SGeneration, memory_order_relaxed);
  *OutHit = Entry->Valid && Entry->X == LatticeX && Entry->Z == LatticeZ &&
            Entry->Seed == Seed && Entry->Generation == *OutGeneration;
  return Entry;
}

bool RiverPondAt(int GridX, int GridZ, uint64_t Seed, int *OutX, int *OutZ,
                 float *OutRadius) {
  if (!GetRiverState()->Loaded) {
    return false;
  }
  PondMemoEntry Pond = PondAt(GridX, GridZ, Seed);
  *OutX = Pond.X;
  *OutZ = Pond.Z;
  *OutRadius = Pond.Radius;
  return Pond.Present;
}

bool RiverLakeAt(int LatticeX, int LatticeZ, uint64_t Seed, int *OutLevel,
                 uint32_t *OutId) {
  const RiverState *State = GetRiverState();
  const RiverParams *Params = &State->Params;
  *OutLevel = RIVER_NO_WATER;
  *OutId = 0;
  if (!State->Loaded || !(SampleCoastDistance(LatticeX, LatticeZ, Seed) > 0.0F)) {
    return false;
  }
  LakeNodes Nodes = {.Any = false};
  for (int Dz = -1; Dz <= 1; Dz++) {
    for (int Dx = -1; Dx <= 1; Dx++) {
      NodeRecord Node = NodeFlow(FloorDiv(LatticeX, Params->CellSize) + Dx,
                                 FloorDiv(LatticeZ, Params->CellSize) + Dz, Seed);
      FillLakeNode(&Nodes, ((Dz + 1) * 3) + Dx + 1, &Node, Seed);
    }
  }
  float Edge = 0.0F;
  SinkLakeAt(&Nodes, LatticeX, LatticeZ, Seed, OutLevel, OutId, &Edge);
  int GridX = FloorDiv(LatticeX, Params->PondCell);
  int GridZ = FloorDiv(LatticeZ, Params->PondCell);
  for (int Dz = -1; Dz <= 1; Dz++) {
    for (int Dx = -1; Dx <= 1; Dx++) {
      PondMemoEntry Pond = PondAt(GridX + Dx, GridZ + Dz, Seed);
      double Ox = (double)(LatticeX - Pond.X);
      double Oz = (double)(LatticeZ - Pond.Z);
      if (Pond.Present && (Ox * Ox) + (Oz * Oz) < (double)Pond.Radius * (double)Pond.Radius &&
          Pond.Level > *OutLevel) {
        *OutLevel = Pond.Level;
        *OutId = (uint32_t)SplitMix64(CellKey(GridX + Dx, GridZ + Dz) ^ Seed ^ POND_SALT) |
                 RIVER_POND_ID_BIT;
      }
    }
  }
  return *OutLevel != RIVER_NO_WATER;
}

RiverColumn SampleRiverColumnAt(int LatticeX, int LatticeZ, uint64_t Seed) {
  unsigned Generation = 0;
  bool Hit = false;
  ColumnMemoEntry *Entry = ColumnMemo(LatticeX, LatticeZ, Seed, &Generation, &Hit);
  if (Hit) {
    return Entry->Column;
  }
  return SampleRiverColumn(LatticeX, LatticeZ, Seed,
                           SampleCoastDistance(LatticeX, LatticeZ, Seed));
}

RiverColumn SampleRiverColumn(int LatticeX, int LatticeZ, uint64_t Seed,
                              float Coast) {
  unsigned Generation = 0;
  bool Hit = false;
  ColumnMemoEntry *Entry = ColumnMemo(LatticeX, LatticeZ, Seed, &Generation, &Hit);
  if (Hit) {
    return Entry->Column;
  }
  RiverColumn Column = RiverColumnFresh(LatticeX, LatticeZ, Seed, Coast);
  *Entry = (ColumnMemoEntry){.X = LatticeX,
                             .Z = LatticeZ,
                             .Seed = Seed,
                             .Generation = Generation,
                             .Valid = true,
                             .Column = Column};
  return Column;
}

float RiverCarveBase(const RiverColumn *River, float Base, bool *OutCapped) {
  const RiverParams *Params = &GetRiverState()->Params;
  *OutCapped = false;
  float Carved = Base;
  for (int Idx = 0; Idx < River->Count; Idx++) {
    const RiverChannel *Channel = &River->Channels[Idx];
    float Water = (float)Channel->Water;
    float Target = 0.0F;
    if (Channel->Edge < 0.0F) {
      float Centre = (Channel->Edge + Channel->HalfWidth) / Channel->HalfWidth;
      float Depth = Channel->Depth * (1.0F - (Centre * Centre));
      Target = Water - fmaxf(1.0F, Depth);
    } else {
      // The valley side reaches the terrain within BankReach: a deeper cut
      // steepens it rather than leaving a cliff at the reach.
      float Rise = Base - (Water + 1.0F);
      float Slope = Params->BankSlope;
      if (Rise > Slope * Params->BankReach) {
        Slope = Rise / Params->BankReach;
        *OutCapped = true;
      }
      Target = Water + 1.0F + (Slope * Channel->Edge);
    }
    Carved = fminf(Carved, Target);
  }
  return Carved;
}

bool RiverColumnNearChannel(const RiverColumn *River) {
  return River->Edge < GetRiverState()->Params.NearReach;
}

int RiverWaterNear(int LatticeX, int LatticeZ, uint64_t Seed) {
  int Highest = RIVER_NO_WATER;
  for (int Dz = -RIVER_BANK_LATTICE_REACH; Dz <= RIVER_BANK_LATTICE_REACH; Dz++) {
    for (int Dx = -RIVER_BANK_LATTICE_REACH; Dx <= RIVER_BANK_LATTICE_REACH;
         Dx++) {
      int X = LatticeX + (Dx * SHAPE_LATTICE_STEP);
      int Z = LatticeZ + (Dz * SHAPE_LATTICE_STEP);
      RiverColumn Near = SampleRiverColumnAt(X, Z, Seed);
      Highest = (Near.Water > Highest) ? Near.Water : Highest;
    }
  }
  return Highest;
}

float RiverBankMargin(void) { return GetRiverState()->Params.BankMargin; }

float RiverSillMargin(void) { return GetRiverState()->Params.SillMargin; }

float RiverVariationScale(const RiverColumn *River) {
  const RiverParams *Params = &GetRiverState()->Params;
  if (River->Count == 0 && !(River->LakeEdge < Params->VariationFar)) {
    return 1.0F;
  }
  return SmoothStep(Params->VariationNear, Params->VariationFar, River->Edge);
}

// ---- Diagnostics and accessors --------------------------------------------------

int RiverCellSize(void) { return GetRiverState()->Params.CellSize; }
int RiverSourceAccumulation(void) {
  return GetRiverState()->Params.SourceAccumulation;
}
int RiverAccumulationCap(void) { return GetRiverState()->Params.AccumulationCap; }
float RiverLambda(void) { return GetRiverState()->Params.Lambda; }
float RiverDrop(void) { return GetRiverState()->Params.Drop; }

void RiverResetCaches(void) {
  // Only while no other thread reads the tables (self-test).
  memset(SNodes, 0, sizeof(SNodes));
  memset(SSinks, 0, sizeof(SSinks));
  atomic_fetch_add_explicit(&SGeneration, 1U, memory_order_relaxed);
}

uint64_t RiverNodeEvaluations(void) {
  return (uint64_t)atomic_load_explicit(&SEvaluations, memory_order_relaxed);
}

static atomic_uint_fast64_t SValleyCarves;
static atomic_uint_fast64_t SCappedCarves;

void RiverCountCarve(bool InValley, bool Capped) {
  if (InValley) {
    atomic_fetch_add_explicit(&SValleyCarves, 1U, memory_order_relaxed);
  }
  if (Capped) {
    atomic_fetch_add_explicit(&SCappedCarves, 1U, memory_order_relaxed);
  }
}

void RiverCarveCounts(uint64_t *OutValley, uint64_t *OutCapped) {
  *OutValley = (uint64_t)atomic_load_explicit(&SValleyCarves, memory_order_relaxed);
  *OutCapped = (uint64_t)atomic_load_explicit(&SCappedCarves, memory_order_relaxed);
}

void RiverResetCarveCounts(void) {
  atomic_store_explicit(&SValleyCarves, 0U, memory_order_relaxed);
  atomic_store_explicit(&SCappedCarves, 0U, memory_order_relaxed);
}
