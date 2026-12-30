#include "world/terrain_shape.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "core/noise_cdf.h"
#include "third_party/cJSON.h"
#include "world/cave_fields.h"
#include "world/chunk.h"
#include "world/coast_features.h"
#include "world/relief.h"
#include "world/rivers.h"
#include "world/shape_modifiers.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  // Spacing in blocks of the grid the coast distance is evaluated on, and the
  // per-thread memo of its nodes.
  COAST_GRID_STEP = 32,
  COAST_MEMO_SLOTS = 256,
  MAX_SPLINES = 128,
  MAX_SPLINE_POINTS = 256,
  MAX_POINTS_PER_SPLINE = 16,
  MAX_SPLINE_DEPTH = 8,
  SPLINE_NONE = -1
};

typedef enum {
  SHAPE_FIELD_WEIRDNESS = 0,
  SHAPE_FIELD_TERRAIN,
  SHAPE_FIELD_CONTINENT,
  SHAPE_FIELD_CHANNEL,
  SHAPE_FIELD_SIZE,
  SHAPE_FIELD_COUNT
} ShapeField;

typedef struct {
  float Location;
  float Value;
  float Derivative;
  // Index of a nested spline giving this point's value, or SPLINE_NONE.
  int Child;
} SplinePoint;

typedef struct {
  ShapeCoordinate Coordinate;
  int FirstPoint;
  int PointCount;
} Spline;

typedef struct {
  Spline Splines[MAX_SPLINES];
  int SplineCount;
  SplinePoint Points[MAX_SPLINE_POINTS];
  int PointCount;
  int BaseRoot;
  int VariationRoot;
  float CeilingTaper;
  // Share of the world below the continent threshold.
  float OceanShare;
  // Floor on |grad n| in the coast distance, per block; keeps the estimate
  // continuous where the field flattens (saddles, extrema).
  float MinGradient;
  // Ceiling on |grad v| in the coast distance. Where the warp folds the field
  // its gradient spikes and the first-order distance collapses towards 0,
  // which painted false shallow bands far offshore; capping the gradient
  // keeps the estimate at least as far as a typical slope would put it.
  float MaxGradient;
  // The coast distance is clamped to +-CoastClamp blocks.
  float CoastClamp;
  // Ocean channels: the continent value drops by ChannelDepth where the
  // channel field lies within ChannelWidth of zero (see ContinentValue).
  float ChannelDepth;
  float ChannelWidth;
  // Continent size variety: the value rises by SizeAmplitude times a very
  // low-frequency field, so some regions hold supercontinents and others open
  // ocean, while the threshold keeps the world's ocean share exact.
  float SizeAmplitude;
  char CdfPath[FILEIO_MAX_PATH];
  char ChannelCdfPath[FILEIO_MAX_PATH];
  char SizeCdfPath[FILEIO_MAX_PATH];
} ShapeData;

typedef struct {
  ShapeData Data;
  NoiseFieldDesc FieldDescs[SHAPE_FIELD_COUNT];
  NoiseField Fields[SHAPE_FIELD_COUNT];
  float TerrainVerticalScale;
  // Continent value below which the ocean share of the world lies.
  double ContinentThreshold;
} ShapeState;

static ShapeState *GetShapeState(void) {
  static ShapeState SState;
  return &SState;
}

static const char *const FIELD_KEYS[SHAPE_FIELD_COUNT] = {
    "weirdness", "terrain", "continent", "continentChannel", "continentSize"};

static const uint64_t FIELD_SALTS[SHAPE_FIELD_COUNT] = {
    0x5A4E0C0000000003ULL, 0x5A4E0C0000000005ULL, 0x5A4E0C0000000006ULL,
    0x5A4E0C0000000007ULL, 0x5A4E0C0000000008ULL};

static const char *const COORD_NAMES[SHAPE_COORD_COUNT] = {
    "weirdness", "coast", "relief", "ruggedness", "mountain", "ridge"};

// ---------------------------------------------------------------------------
// Noise fields
// ---------------------------------------------------------------------------

static void InstallDefaultFields(ShapeState *State) {
  const struct {
    int Octaves;
    float Frequency;
    bool ImproveXZ;
  } DEFAULTS[SHAPE_FIELD_COUNT] = {{4, 0.002F, false},
                                   {4, 0.012F, true},
                                   {5, 1.0F / 28000.0F, false},
                                   {3, 1.0F / 48000.0F, false},
                                   {2, 1.0F / 120000.0F, false}};
  const float DEFAULT_VERTICAL_SCALE = 1.5F;

  for (int Field = 0; Field < SHAPE_FIELD_COUNT; Field++) {
    NoiseFieldDesc Desc = NoiseDefaultDesc();
    Desc.Octaves = DEFAULTS[Field].Octaves;
    Desc.Frequency = DEFAULTS[Field].Frequency;
    Desc.ImproveXZ = DEFAULTS[Field].ImproveXZ;
    State->FieldDescs[Field] = Desc;
  }
  State->FieldDescs[SHAPE_FIELD_CONTINENT].Kind = NOISE_KIND_GRADIENT;
  State->FieldDescs[SHAPE_FIELD_CHANNEL].Kind = NOISE_KIND_GRADIENT;
  State->FieldDescs[SHAPE_FIELD_SIZE].Kind = NOISE_KIND_GRADIENT;
  State->TerrainVerticalScale = DEFAULT_VERTICAL_SCALE;
  State->ContinentThreshold = 0.0;
}

static void DefineFields(ShapeState *State) {
  for (int Field = 0; Field < SHAPE_FIELD_COUNT; Field++) {
    if (!NoiseFieldDefine(&State->Fields[Field], &State->FieldDescs[Field],
                          FIELD_SALTS[Field])) {
      LogError("SHAPE: noise field table is full; field '%s' samples as 0",
               FIELD_KEYS[Field]);
    }
  }
}

static void ReadFloat(const cJSON *Object, const char *Key, float *Out) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  if (cJSON_IsNumber(Item) != 0) {
    *Out = (float)Item->valuedouble;
  }
}

// "wavelength" (whole blocks) and "frequency" name the same scale; a file that
// gives both is an error, and the wavelength wins.
static void ReadScale(const cJSON *Object, int *Wavelength, float *Frequency,
                      const char *Where, const char *FilePath) {
  const cJSON *WavelengthItem =
      cJSON_GetObjectItemCaseSensitive(Object, "wavelength");
  const cJSON *FrequencyItem =
      cJSON_GetObjectItemCaseSensitive(Object, "frequency");
  bool HasWavelength = cJSON_IsNumber(WavelengthItem) != 0;
  if (HasWavelength && cJSON_IsNumber(FrequencyItem) != 0) {
    LogError("SHAPE: %s in %s sets both \"wavelength\" and \"frequency\"; "
             "using the wavelength",
             Where, FilePath);
  }
  if (HasWavelength) {
    if (WavelengthItem->valueint > 0) {
      *Wavelength = WavelengthItem->valueint;
    } else {
      LogError("SHAPE: %s in %s has a non-positive wavelength, keeping %d",
               Where, FilePath, *Wavelength);
    }
    return;
  }
  if (cJSON_IsNumber(FrequencyItem) != 0) {
    *Frequency = (float)FrequencyItem->valuedouble;
    *Wavelength = 0;
  }
}

static void ReadNoiseWarpDesc(const cJSON *Object, NoiseWarpDesc *Warp,
                              const char *FilePath) {
  ReadFloat(Object, "amplitude", &Warp->Amplitude);
  ReadScale(Object, &Warp->Wavelength, &Warp->Frequency, "a warp", FilePath);
  const cJSON *OctavesItem = cJSON_GetObjectItemCaseSensitive(Object, "octaves");
  if (cJSON_IsNumber(OctavesItem) != 0 && OctavesItem->valueint > 0) {
    Warp->Octaves = OctavesItem->valueint;
  }
  ReadFloat(Object, "lacunarity", &Warp->Lacunarity);
  ReadFloat(Object, "gain", &Warp->Gain);
}

void ReadNoiseFieldDesc(const cJSON *Object, NoiseFieldDesc *Desc,
                        const char *FilePath) {
  const cJSON *KindItem = cJSON_GetObjectItemCaseSensitive(Object, "kind");
  if (cJSON_IsString(KindItem) != 0 &&
      !NoiseParseKind(KindItem->valuestring, &Desc->Kind)) {
    LogError("SHAPE: unknown noise kind '%s' in %s, keeping default",
             KindItem->valuestring, FilePath);
  }

  const cJSON *FractalItem = cJSON_GetObjectItemCaseSensitive(Object, "fractal");
  if (cJSON_IsString(FractalItem) != 0 &&
      !NoiseParseFractal(FractalItem->valuestring, &Desc->Fractal)) {
    LogError("SHAPE: unknown fractal '%s' in %s, keeping default",
             FractalItem->valuestring, FilePath);
  }

  const cJSON *OctavesItem = cJSON_GetObjectItemCaseSensitive(Object, "octaves");
  if (cJSON_IsNumber(OctavesItem) != 0 && OctavesItem->valueint > 0) {
    Desc->Octaves = OctavesItem->valueint;
  }

  ReadScale(Object, &Desc->Wavelength, &Desc->Frequency, "a noise field",
            FilePath);
  ReadFloat(Object, "lacunarity", &Desc->Lacunarity);
  ReadFloat(Object, "gain", &Desc->Gain);

  const cJSON *RotateItem = cJSON_GetObjectItemCaseSensitive(Object, "improveXZ");
  if (cJSON_IsBool(RotateItem) != 0) {
    Desc->ImproveXZ = cJSON_IsTrue(RotateItem) != 0;
  }

  const cJSON *WarpItem = cJSON_GetObjectItemCaseSensitive(Object, "warp");
  if (cJSON_IsObject(WarpItem) != 0) {
    ReadNoiseWarpDesc(WarpItem, &Desc->Warp, FilePath);
  }
}

static cJSON *ParseJsonFile(const char *FilePath, const char *Missing) {
  char *FileContent = ReadTextFile(FilePath);
  if (FileContent == NULL) {
    LogWarn("SHAPE: no file at %s, %s", FilePath, Missing);
    return NULL;
  }
  cJSON *Json = cJSON_Parse(FileContent);
  free(FileContent);
  if (Json == NULL) {
    LogError("SHAPE: JSON syntax error in %s, %s", FilePath, Missing);
  }
  return Json;
}

void LoadTerrainNoise(const char *FilePath) {
  ShapeState *State = GetShapeState();
  cJSON *Json = ParseJsonFile(FilePath, "keeping default noise fields");
  if (Json != NULL) {
    for (int Field = 0; Field < SHAPE_FIELD_COUNT; Field++) {
      const cJSON *Item =
          cJSON_GetObjectItemCaseSensitive(Json, FIELD_KEYS[Field]);
      if (cJSON_IsObject(Item) != 0) {
        ReadNoiseFieldDesc(Item, &State->FieldDescs[Field], FilePath);
      } else {
        LogWarn("SHAPE: %s has no \"%s\" field, keeping its default", FilePath,
                FIELD_KEYS[Field]);
      }
    }
    const cJSON *Terrain = cJSON_GetObjectItemCaseSensitive(
        Json, FIELD_KEYS[SHAPE_FIELD_TERRAIN]);
    if (cJSON_IsObject(Terrain) != 0) {
      ReadFloat(Terrain, "verticalScale", &State->TerrainVerticalScale);
    }
    cJSON_Delete(Json);
  }
  DefineFields(State);
}

// ---------------------------------------------------------------------------
// Splines
// ---------------------------------------------------------------------------

static int AddConstantSpline(ShapeData *Data, float Value) {
  int Index = Data->SplineCount++;
  Data->Splines[Index] = (Spline){.Coordinate = SHAPE_COORD_COAST,
                                  .FirstPoint = Data->PointCount,
                                  .PointCount = 1};
  Data->Points[Data->PointCount++] =
      (SplinePoint){.Location = 0.0F, .Value = Value, .Derivative = 0.0F,
                    .Child = SPLINE_NONE};
  return Index;
}

// A spline of numeric points over one coordinate.
static int AddPointSpline(ShapeData *Data, ShapeCoordinate Coordinate,
                          const float *Locations, const float *Values,
                          int Count) {
  int Index = Data->SplineCount++;
  Data->Splines[Index] = (Spline){.Coordinate = Coordinate,
                                  .FirstPoint = Data->PointCount,
                                  .PointCount = Count};
  for (int Idx = 0; Idx < Count; Idx++) {
    Data->Points[Data->PointCount++] =
        (SplinePoint){.Location = Locations[Idx], .Value = Values[Idx],
                      .Derivative = 0.0F, .Child = SPLINE_NONE};
  }
  return Index;
}

static void SetDefaultContinent(ShapeData *Data) {
  const float DEFAULT_OCEAN_SHARE = 0.68F;
  const float DEFAULT_MIN_GRADIENT = 1.0e-4F;
  const float DEFAULT_COAST_CLAMP = 8000.0F;
  Data->OceanShare = DEFAULT_OCEAN_SHARE;
  Data->MinGradient = DEFAULT_MIN_GRADIENT;
  Data->MaxGradient = INFINITY;
  Data->CoastClamp = DEFAULT_COAST_CLAMP;
  Data->ChannelDepth = 0.0F;
  Data->ChannelWidth = 0.0F;
  Data->SizeAmplitude = 0.0F;
  (void)snprintf(Data->CdfPath, sizeof(Data->CdfPath), "%s",
                 "assets/worldgen/continent_cdf.json");
  (void)snprintf(Data->ChannelCdfPath, sizeof(Data->ChannelCdfPath), "%s",
                 "assets/worldgen/continent_channel_cdf.json");
  (void)snprintf(Data->SizeCdfPath, sizeof(Data->SizeCdfPath), "%s",
                 "assets/worldgen/continent_size_cdf.json");
}

// Fallback when terrain_shape.json is missing or rejected: oceans off the
// coast rising to low land inland, constant variation.
static void InstallDefaultShape(ShapeData *Data) {
  const float COAST_LOCATIONS[] = {-3000.0F, -800.0F, 0.0F, 400.0F, 3000.0F};
  const float HEIGHTS[] = {-120.0F, -40.0F, 2.0F, 12.0F, 40.0F};
  const int BASE_POINTS = (int)(sizeof(HEIGHTS) / sizeof(HEIGHTS[0]));
  const float DEFAULT_VARIATION = 4.0F;
  const float DEFAULT_CEILING_TAPER = 64.0F;

  memset(Data, 0, sizeof(*Data));
  Data->BaseRoot = AddPointSpline(Data, SHAPE_COORD_COAST, COAST_LOCATIONS,
                                  HEIGHTS, BASE_POINTS);
  Data->VariationRoot = AddConstantSpline(Data, DEFAULT_VARIATION);
  Data->CeilingTaper = DEFAULT_CEILING_TAPER;
  SetDefaultContinent(Data);
}

typedef struct {
  ShapeData *Data;
  const char *FilePath;
  const char *Root;
} ParseContext;

static bool ParseCoordinate(const char *Name, ShapeCoordinate *Out) {
  for (int Coord = 0; Coord < SHAPE_COORD_COUNT; Coord++) {
    if (strcmp(Name, COORD_NAMES[Coord]) == 0) {
      *Out = (ShapeCoordinate)Coord;
      return true;
    }
  }
  return false;
}

static bool ParseSpline(const ParseContext *Ctx, const cJSON *Node, int Depth,
                        int *OutIndex);

static bool ParsePoint(const ParseContext *Ctx, const cJSON *Item, int Depth,
                       SplinePoint *Out) {
  const cJSON *Location = cJSON_GetObjectItemCaseSensitive(Item, "location");
  const cJSON *Value = cJSON_GetObjectItemCaseSensitive(Item, "value");
  const cJSON *Derivative =
      cJSON_GetObjectItemCaseSensitive(Item, "derivative");

  if (cJSON_IsNumber(Location) == 0 ||
      (Derivative != NULL && cJSON_IsNumber(Derivative) == 0)) {
    LogError("SHAPE: %s spline '%s' has a point with a non-numeric location or "
             "derivative",
             Ctx->FilePath, Ctx->Root);
    return false;
  }

  *Out = (SplinePoint){.Location = (float)Location->valuedouble,
                       .Value = 0.0F,
                       .Derivative = (Derivative != NULL)
                                         ? (float)Derivative->valuedouble
                                         : 0.0F,
                       .Child = SPLINE_NONE};
  if (cJSON_IsNumber(Value) != 0) {
    Out->Value = (float)Value->valuedouble;
    return true;
  }
  if (cJSON_IsObject(Value) != 0) {
    return ParseSpline(Ctx, Value, Depth + 1, &Out->Child);
  }
  LogError("SHAPE: %s spline '%s' has a point whose value is neither a number "
           "nor a spline",
           Ctx->FilePath, Ctx->Root);
  return false;
}

// A spline's points are reserved as one contiguous block before any nested
// spline is parsed, so children allocate after it and never interleave.
static bool ParseSpline(const ParseContext *Ctx, const cJSON *Node, int Depth,
                        int *OutIndex) {
  ShapeData *Data = Ctx->Data;
  if (Depth > MAX_SPLINE_DEPTH) {
    LogError("SHAPE: %s spline '%s' nests deeper than %d", Ctx->FilePath,
             Ctx->Root, MAX_SPLINE_DEPTH);
    return false;
  }

  const cJSON *CoordItem = cJSON_GetObjectItemCaseSensitive(Node, "coordinate");
  ShapeCoordinate Coordinate = SHAPE_COORD_COAST;
  if (cJSON_IsString(CoordItem) == 0 ||
      !ParseCoordinate(CoordItem->valuestring, &Coordinate)) {
    LogError("SHAPE: %s spline '%s' has unknown coordinate '%s'", Ctx->FilePath,
             Ctx->Root,
             (cJSON_IsString(CoordItem) != 0) ? CoordItem->valuestring : "?");
    return false;
  }

  const cJSON *PointsItem = cJSON_GetObjectItemCaseSensitive(Node, "points");
  int Count = (cJSON_IsArray(PointsItem) != 0) ? cJSON_GetArraySize(PointsItem)
                                               : 0;
  if (Count < 1 || Count > MAX_POINTS_PER_SPLINE) {
    LogError("SHAPE: %s spline '%s' must have 1..%d points, has %d",
             Ctx->FilePath, Ctx->Root, MAX_POINTS_PER_SPLINE, Count);
    return false;
  }
  if (Data->SplineCount >= MAX_SPLINES ||
      Data->PointCount + Count > MAX_SPLINE_POINTS) {
    LogError("SHAPE: %s exceeds %d points in total", Ctx->FilePath,
             MAX_SPLINE_POINTS);
    return false;
  }

  int Index = Data->SplineCount++;
  int First = Data->PointCount;
  Data->PointCount += Count;
  Data->Splines[Index] =
      (Spline){.Coordinate = Coordinate, .FirstPoint = First, .PointCount = Count};

  for (int Idx = 0; Idx < Count; Idx++) {
    SplinePoint Point;
    if (!ParsePoint(Ctx, cJSON_GetArrayItem(PointsItem, Idx), Depth, &Point)) {
      return false;
    }
    if (Idx > 0 && !(Point.Location > Data->Points[First + Idx - 1].Location)) {
      LogError("SHAPE: %s spline '%s' has non-increasing locations (%g after "
               "%g)",
               Ctx->FilePath, Ctx->Root, (double)Point.Location,
               (double)Data->Points[First + Idx - 1].Location);
      return false;
    }
    Data->Points[First + Idx] = Point;
  }

  *OutIndex = Index;
  return true;
}

// True when spline Index or any spline nested in it reads Coordinate.
static bool SplineReads(const ShapeData *Data, int Index,
                        ShapeCoordinate Coordinate) {
  const Spline *Curve = &Data->Splines[Index];
  if (Curve->Coordinate == Coordinate) {
    return true;
  }
  for (int Idx = 0; Idx < Curve->PointCount; Idx++) {
    int Child = Data->Points[Curve->FirstPoint + Idx].Child;
    if (Child != SPLINE_NONE && SplineReads(Data, Child, Coordinate)) {
      return true;
    }
  }
  return false;
}

static bool ParseContinent(const cJSON *Json, ShapeData *Data,
                           const char *FilePath) {
  SetDefaultContinent(Data);
  const cJSON *Node = cJSON_GetObjectItemCaseSensitive(Json, "continent");
  if (cJSON_IsObject(Node) == 0) {
    LogError("SHAPE: %s has no \"continent\" object", FilePath);
    return false;
  }
  ReadFloat(Node, "oceanShare", &Data->OceanShare);
  ReadFloat(Node, "minGradient", &Data->MinGradient);
  ReadFloat(Node, "maxGradient", &Data->MaxGradient);
  ReadFloat(Node, "sizeAmplitude", &Data->SizeAmplitude);
  ReadFloat(Node, "coastClamp", &Data->CoastClamp);
  ReadFloat(Node, "channelDepth", &Data->ChannelDepth);
  ReadFloat(Node, "channelWidth", &Data->ChannelWidth);
  const cJSON *Cdf = cJSON_GetObjectItemCaseSensitive(Node, "cdf");
  if (cJSON_IsString(Cdf) != 0) {
    (void)snprintf(Data->CdfPath, sizeof(Data->CdfPath), "%s",
                   Cdf->valuestring);
  }
  const cJSON *ChannelCdf =
      cJSON_GetObjectItemCaseSensitive(Node, "channelCdf");
  if (cJSON_IsString(ChannelCdf) != 0) {
    (void)snprintf(Data->ChannelCdfPath, sizeof(Data->ChannelCdfPath), "%s",
                   ChannelCdf->valuestring);
  }
  const cJSON *SizeCdf = cJSON_GetObjectItemCaseSensitive(Node, "sizeCdf");
  if (cJSON_IsString(SizeCdf) != 0) {
    (void)snprintf(Data->SizeCdfPath, sizeof(Data->SizeCdfPath), "%s",
                   SizeCdf->valuestring);
  }
  if (!(Data->OceanShare > 0.0F && Data->OceanShare < 1.0F) ||
      !(Data->MinGradient > 0.0F) || !(Data->MaxGradient >= Data->MinGradient) ||
      !(Data->CoastClamp > 0.0F) || !(Data->ChannelDepth >= 0.0F) ||
      !(Data->ChannelWidth >= 0.0F) || !(Data->SizeAmplitude >= 0.0F)) {
    LogError("SHAPE: %s continent needs 0 < oceanShare < 1, 0 < minGradient "
             "<= maxGradient, a positive coastClamp, and non-negative channel "
             "and size settings",
             FilePath);
    return false;
  }
  return true;
}

static bool ParseShapeFile(const cJSON *Json, ShapeData *Data,
                           const char *FilePath) {
  const char *const ROOT_KEYS[] = {"baseHeight", "variation"};
  int *Roots[] = {&Data->BaseRoot, &Data->VariationRoot};

  memset(Data, 0, sizeof(*Data));
  for (size_t Idx = 0; Idx < sizeof(ROOT_KEYS) / sizeof(ROOT_KEYS[0]); Idx++) {
    const cJSON *Node = cJSON_GetObjectItemCaseSensitive(Json, ROOT_KEYS[Idx]);
    if (cJSON_IsObject(Node) == 0) {
      LogError("SHAPE: %s has no \"%s\" spline", FilePath, ROOT_KEYS[Idx]);
      return false;
    }
    ParseContext Ctx = {.Data = Data, .FilePath = FilePath, .Root = ROOT_KEYS[Idx]};
    if (!ParseSpline(&Ctx, Node, 1, Roots[Idx])) {
      return false;
    }
  }

  const float DEFAULT_CEILING_TAPER = 64.0F;
  Data->CeilingTaper = DEFAULT_CEILING_TAPER;
  ReadFloat(Json, "ceilingTaper", &Data->CeilingTaper);
  if (!(Data->CeilingTaper >= 1.0F)) {
    LogError("SHAPE: %s ceilingTaper must be at least 1", FilePath);
    return false;
  }
  return ParseContinent(Json, Data, FilePath);
}

// Channel profile (1 - x^2)^2 for |x| < 1, x = channel value / width, and its
// derivative with respect to the channel value.
static double ChannelBump(double Channel, double Width, double *OutSlope) {
  *OutSlope = 0.0;
  if (!(Width > 0.0)) {
    return 0.0;
  }
  double Unit = Channel / Width;
  if (Unit <= -1.0 || Unit >= 1.0) {
    return 0.0;
  }
  double Rest = 1.0 - (Unit * Unit);
  const double SLOPE_FACTOR = -4.0;
  *OutSlope = SLOPE_FACTOR * Unit * Rest / Width;
  return Rest * Rest;
}

enum {
  // Quantile groups of the size field read by the threshold solve: its value
  // moves slowly, so 64 representative values bound the share error far
  // below the atlas's sampling noise.
  SIZE_SOLVE_GROUPS = 64,
  SIZE_SOLVE_STRIDE = NOISE_CDF_BINS / SIZE_SOLVE_GROUPS
};

// Fills Shifts with the offsets the land threshold takes over the joint
// distribution of the channel field m and the size field M (independent of
// the continent field n and of each other): depth * bump(m) - amplitude * M,
// m at its 256 bin midpoints and M at SIZE_SOLVE_GROUPS group midpoints.
// Returns the count.
static int FillThresholdShifts(const ShapeData *Data,
                               const NoiseCdfTable *Channel,
                               const NoiseCdfTable *Size, double *Shifts) {
  const double HALF = 0.5;
  int ChannelCount = (Channel != NULL) ? NOISE_CDF_BINS : 1;
  int SizeCount = (Size != NULL) ? SIZE_SOLVE_GROUPS : 1;
  int Count = 0;
  for (int Bin = 0; Bin < ChannelCount; Bin++) {
    double Bump = 0.0;
    if (Channel != NULL) {
      double Mid = HALF * (Channel->Quantiles[Bin] + Channel->Quantiles[Bin + 1]);
      double Slope = 0.0;
      Bump = ChannelBump(Mid, (double)Data->ChannelWidth, &Slope);
    }
    for (int Group = 0; Group < SizeCount; Group++) {
      double Value = 0.0;
      if (Size != NULL) {
        int Centre = (Group * SIZE_SOLVE_STRIDE) + (SIZE_SOLVE_STRIDE / 2);
        Value = Size->Quantiles[Centre];
      }
      Shifts[Count++] = ((double)Data->ChannelDepth * Bump) -
                        ((double)Data->SizeAmplitude * Value);
    }
  }
  return Count;
}

// Ocean share of the world for continent threshold T: the mean over the shift
// distribution of F_n(T + shift).
static double OceanShareAt(const NoiseCdfTable *Continent, const double *Shifts,
                           int Count, double Threshold) {
  double Sum = 0.0;
  for (int Idx = 0; Idx < Count; Idx++) {
    Sum += NoiseCdfToUniform(Continent, Threshold + Shifts[Idx]);
  }
  return Sum / (double)Count;
}

// Reads an optional table; a feature whose table is missing is left out of
// the solve, with the reason logged.
static const NoiseCdfTable *ReadOptionalCdf(NoiseCdfTable *Out,
                                            const NoiseFieldDesc *Desc,
                                            const char *Path,
                                            const char *What) {
  if (NoiseCdfReadJson(Out, Desc, Path)) {
    return Out;
  }
  LogError("SHAPE: no usable %s CDF at %s; the ocean share ignores it", What,
           Path);
  return NULL;
}

// The continent threshold from the fields' CDF tables, solved by bisection so
// continents, channels and the size field together leave the configured ocean
// share. Without a valid continent table the median of a symmetric field (0)
// stands in.
static void ResolveContinentThreshold(ShapeState *State) {
  const ShapeData *Data = &State->Data;
  static NoiseCdfTable SContinent;
  static NoiseCdfTable SChannel;
  static NoiseCdfTable SSize;
  static double SShifts[NOISE_CDF_BINS * SIZE_SOLVE_GROUPS];
  if (!NoiseCdfReadJson(&SContinent, &State->FieldDescs[SHAPE_FIELD_CONTINENT],
                        Data->CdfPath)) {
    State->ContinentThreshold = 0.0;
    LogError("SHAPE: no usable continent CDF at %s; the ocean share falls "
             "back to about one half",
             Data->CdfPath);
    return;
  }
  const NoiseCdfTable *Channel = NULL;
  if (Data->ChannelDepth > 0.0F && Data->ChannelWidth > 0.0F) {
    Channel = ReadOptionalCdf(&SChannel, &State->FieldDescs[SHAPE_FIELD_CHANNEL],
                              Data->ChannelCdfPath, "channel");
  }
  const NoiseCdfTable *Size = NULL;
  if (Data->SizeAmplitude > 0.0F) {
    Size = ReadOptionalCdf(&SSize, &State->FieldDescs[SHAPE_FIELD_SIZE],
                           Data->SizeCdfPath, "continent size");
  }
  int ShiftCount = FillThresholdShifts(Data, Channel, Size, SShifts);
  double LowShift = SShifts[0];
  double HighShift = SShifts[0];
  for (int Idx = 1; Idx < ShiftCount; Idx++) {
    LowShift = fmin(LowShift, SShifts[Idx]);
    HighShift = fmax(HighShift, SShifts[Idx]);
  }
  const int ITERATIONS = 64;
  const double HALF = 0.5;
  double Low = SContinent.Quantiles[0] - HighShift;
  double High = SContinent.Quantiles[NOISE_CDF_BINS] - LowShift;
  for (int Step = 0; Step < ITERATIONS; Step++) {
    double Mid = HALF * (Low + High);
    double Share = OceanShareAt(&SContinent, SShifts, ShiftCount, Mid);
    if (Share < (double)Data->OceanShare) {
      Low = Mid;
    } else {
      High = Mid;
    }
  }
  State->ContinentThreshold = HALF * (Low + High);
  LogInfo("SHAPE: continent threshold %.6f for ocean share %.3f",
          State->ContinentThreshold, (double)Data->OceanShare);
}

void LoadTerrainShape(const char *FilePath) {
  ShapeState *State = GetShapeState();
  cJSON *Json = ParseJsonFile(FilePath, "using the built-in shape");
  if (Json == NULL) {
    InstallDefaultShape(&State->Data);
    ResolveContinentThreshold(State);
    return;
  }

  // Parsed into a scratch copy so a rejected file never leaves a half-written
  // shape behind.
  static ShapeData SParsed;
  if (ParseShapeFile(Json, &SParsed, FilePath)) {
    State->Data = SParsed;
    LogInfo("SHAPE: %d splines, %d points loaded from %s",
            State->Data.SplineCount, State->Data.PointCount, FilePath);
  } else {
    LogError("SHAPE: %s rejected, using the built-in shape", FilePath);
    InstallDefaultShape(&State->Data);
  }
  cJSON_Delete(Json);
  ResolveContinentThreshold(State);
}

void InitTerrainShape(void) {
  ShapeState *State = GetShapeState();
  for (int Field = 0; Field < SHAPE_FIELD_COUNT; Field++) {
    State->Fields[Field] = NOISE_FIELD_INVALID;
  }
  InstallDefaultFields(State);
  DefineFields(State);
  InstallDefaultShape(&State->Data);
}

static float EvaluateSpline(const ShapeData *Data, int Index,
                            const ShapeCoords *Coords);

static float PointValue(const ShapeData *Data, const SplinePoint *Point,
                        const ShapeCoords *Coords) {
  return (Point->Child != SPLINE_NONE)
             ? EvaluateSpline(Data, Point->Child, Coords)
             : Point->Value;
}

// Cubic Hermite between neighbouring points; linear with the end derivative
// beyond either end.
static float EvaluateSpline(const ShapeData *Data, int Index,
                            const ShapeCoords *Coords) {
  const Spline *Curve = &Data->Splines[Index];
  const SplinePoint *Points = &Data->Points[Curve->FirstPoint];
  int Last = Curve->PointCount - 1;
  float Input = Coords->Values[Curve->Coordinate];

  if (Input <= Points[0].Location) {
    return PointValue(Data, &Points[0], Coords) +
           (Points[0].Derivative * (Input - Points[0].Location));
  }
  if (Input >= Points[Last].Location) {
    return PointValue(Data, &Points[Last], Coords) +
           (Points[Last].Derivative * (Input - Points[Last].Location));
  }

  int Segment = 0;
  while (Segment < Last - 1 && Input >= Points[Segment + 1].Location) {
    Segment++;
  }
  const SplinePoint *Left = &Points[Segment];
  const SplinePoint *Right = &Points[Segment + 1];

  // Cubic Hermite basis: h00 = 2t^3 - 3t^2 + 1, h10 = t^3 - 2t^2 + t,
  // h01 = 3t^2 - 2t^3, h11 = t^3 - t^2.
  const float TWO = 2.0F;
  const float THREE = 3.0F;
  float Span = Right->Location - Left->Location;
  float T = (Input - Left->Location) / Span;
  float T2 = T * T;
  float T3 = T2 * T;
  float H00 = (TWO * T3) - (THREE * T2) + 1.0F;
  float H10 = T3 - (TWO * T2) + T;
  float H01 = (-TWO * T3) + (THREE * T2);
  float H11 = T3 - T2;

  return (H00 * PointValue(Data, Left, Coords)) +
         (H10 * Span * Left->Derivative) +
         (H01 * PointValue(Data, Right, Coords)) +
         (H11 * Span * Right->Derivative);
}

// ---------------------------------------------------------------------------
// Sampling
// ---------------------------------------------------------------------------

// The continent value v = n - depth * bump(m / width) and its gradient: the
// continent field n with ocean channels cut along the zero lines of the
// channel field m, which keep continents apart where n alone would join them.
static NoiseGrad ContinentValue(const ShapeState *State, int GlobalX,
                                int GlobalZ, uint64_t Seed) {
  NoiseGrad Sample = NoiseSampleGrad2D(State->Fields[SHAPE_FIELD_CONTINENT],
                                       Seed, GlobalX, GlobalZ, 0.0, 0.0);
  double Depth = (double)State->Data.ChannelDepth;
  if (Depth > 0.0) {
    NoiseGrad Channel = NoiseSampleGrad2D(State->Fields[SHAPE_FIELD_CHANNEL],
                                          Seed, GlobalX, GlobalZ, 0.0, 0.0);
    double Slope = 0.0;
    double Bump = ChannelBump(Channel.Value, (double)State->Data.ChannelWidth,
                              &Slope);
    Sample.Value -= Depth * Bump;
    Sample.Dx -= Depth * Slope * Channel.Dx;
    Sample.Dz -= Depth * Slope * Channel.Dz;
  }
  double Amplitude = (double)State->Data.SizeAmplitude;
  if (Amplitude > 0.0) {
    NoiseGrad Size = NoiseSampleGrad2D(State->Fields[SHAPE_FIELD_SIZE], Seed,
                                       GlobalX, GlobalZ, 0.0, 0.0);
    Sample.Value += Amplitude * Size.Value;
    Sample.Dx += Amplitude * Size.Dx;
    Sample.Dz += Amplitude * Size.Dz;
  }
  return Sample;
}

// The coast distance at one node of the coast grid, from the exact continent
// value and gradient there.
static float CoastNode(const ShapeState *State, int NodeX, int NodeZ,
                       uint64_t Seed) {
  NoiseGrad Sample = ContinentValue(State, NodeX * COAST_GRID_STEP,
                                    NodeZ * COAST_GRID_STEP, Seed);
  double Gradient =
      sqrt((Sample.Dx * Sample.Dx) + (Sample.Dz * Sample.Dz));
  if (Gradient < (double)State->Data.MinGradient) {
    Gradient = (double)State->Data.MinGradient;
  }
  if (Gradient > (double)State->Data.MaxGradient) {
    Gradient = (double)State->Data.MaxGradient;
  }
  double Distance = (Sample.Value - State->ContinentThreshold) / Gradient;
  double Clamp = (double)State->Data.CoastClamp;
  if (Distance > Clamp) {
    Distance = Clamp;
  } else if (Distance < -Clamp) {
    Distance = -Clamp;
  }
  return (float)Distance;
}

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  float Distance;
} CoastMemoEntry;

// Per-thread memo of coast grid nodes: a node serves every column of the four
// grid cells around it, and the shape, landform and biome passes all read the
// same columns. Pure, so a hit returns exactly what a fresh evaluation would.
static float CoastNodeCached(const ShapeState *State, int NodeX, int NodeZ,
                             uint64_t Seed) {
  static _Thread_local CoastMemoEntry SMemo[COAST_MEMO_SLOTS];
  const unsigned int HALF_BITS = 32U;
  uint64_t Key = ((uint64_t)(uint32_t)NodeX << HALF_BITS) |
                 (uint64_t)(uint32_t)NodeZ;
  CoastMemoEntry *Entry =
      &SMemo[SplitMix64(Key ^ Seed) % (uint64_t)COAST_MEMO_SLOTS];
  if (Entry->Valid && Entry->X == NodeX && Entry->Z == NodeZ &&
      Entry->Seed == Seed) {
    return Entry->Distance;
  }
  float Distance = CoastNode(State, NodeX, NodeZ, Seed);
  *Entry = (CoastMemoEntry){.X = NodeX,
                            .Z = NodeZ,
                            .Seed = Seed,
                            .Valid = true,
                            .Distance = Distance};
  return Distance;
}

static int FloorDivInt(int Value, int Step) {
  int Quotient = Value / Step;
  if ((Value % Step != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

// The canonical continent coast distance is the bilinear blend of the four
// coast grid nodes around the column. The continent and channel fields vary
// over kilometres, so the blend differs from a per-column evaluation by a
// small fraction of a block, while one evaluation now serves a whole grid
// cell.
float SampleContinentCoast(int GlobalX, int GlobalZ, uint64_t Seed) {
  const ShapeState *State = GetShapeState();
  int NodeX = FloorDivInt(GlobalX, COAST_GRID_STEP);
  int NodeZ = FloorDivInt(GlobalZ, COAST_GRID_STEP);
  float Fx = (float)(GlobalX - (NodeX * COAST_GRID_STEP)) / (float)COAST_GRID_STEP;
  float Fz = (float)(GlobalZ - (NodeZ * COAST_GRID_STEP)) / (float)COAST_GRID_STEP;
  return ShapeBilinear(CoastNodeCached(State, NodeX, NodeZ, Seed),
                       CoastNodeCached(State, NodeX + 1, NodeZ, Seed),
                       CoastNodeCached(State, NodeX, NodeZ + 1, Seed),
                       CoastNodeCached(State, NodeX + 1, NodeZ + 1, Seed), Fx,
                       Fz);
}

// The coast distance: the continent's, with the coast features applied.
static float CoastDistanceParts(int GlobalX, int GlobalZ, uint64_t Seed,
                                float *OutHotspotCoast) {
  const ShapeState *State = GetShapeState();
  float Continent = SampleContinentCoast(GlobalX, GlobalZ, Seed);
  float Coast =
      ApplyCoastFeatures(GlobalX, GlobalZ, Seed, Continent, OutHotspotCoast);
  float Clamp = State->Data.CoastClamp;
  return fminf(fmaxf(Coast, -Clamp), Clamp);
}

float SampleCoastDistance(int GlobalX, int GlobalZ, uint64_t Seed) {
  float HotspotCoast = 0.0F;
  return CoastDistanceParts(GlobalX, GlobalZ, Seed, &HotspotCoast);
}

// The shape coordinates of a column, with the relief's gully erosion only
// when Eroded is set.
static ShapeCoords ShapeCoordsAt(int GlobalX, int GlobalZ, uint64_t Seed,
                                 bool Eroded) {
  const ShapeState *State = GetShapeState();
  ShapeCoords Coords;
  Coords.Values[SHAPE_COORD_WEIRDNESS] =
      NoiseSample2D(State->Fields[SHAPE_FIELD_WEIRDNESS], Seed,
                    (float)GlobalX, (float)GlobalZ);
  float HotspotCoast = 0.0F;
  float Coast = CoastDistanceParts(GlobalX, GlobalZ, Seed, &HotspotCoast);
  ReliefSample Relief = SampleRelief(GlobalX, GlobalZ, Seed, Coast, HotspotCoast);
  if (Eroded) {
    ApplyReliefEroder(GlobalX, GlobalZ, Seed, &Relief);
  }
  Coords.Values[SHAPE_COORD_COAST] = Coast;
  Coords.Values[SHAPE_COORD_RELIEF] = Relief.Height + Relief.Erosion;
  Coords.Values[SHAPE_COORD_RIDGE] = Relief.Ridge;
  Coords.Values[SHAPE_COORD_RUGGEDNESS] = Relief.Rugged;
  Coords.Values[SHAPE_COORD_MOUNTAIN] = Relief.Mountain;
  return Coords;
}

ShapeCoords SampleShapeCoords(int GlobalX, int GlobalZ, uint64_t Seed) {
  return ShapeCoordsAt(GlobalX, GlobalZ, Seed, false);
}

// Lowest numeric value in spline Index and the splines nested in it.
static float SplineMinimum(const ShapeData *Data, int Index) {
  const Spline *Curve = &Data->Splines[Index];
  float Lowest = INFINITY;
  for (int Idx = 0; Idx < Curve->PointCount; Idx++) {
    const SplinePoint *Point = &Data->Points[Curve->FirstPoint + Idx];
    float Value = (Point->Child != SPLINE_NONE)
                      ? SplineMinimum(Data, Point->Child)
                      : Point->Value;
    Lowest = fminf(Lowest, Value);
  }
  return Lowest;
}

float GetShapeFloorBound(void) {
  const ShapeData *Data = &GetShapeState()->Data;
  return SplineMinimum(Data, Data->BaseRoot);
}

// The coast profile spline plus the relief, before any landform modifier.
static ColumnShape SplineShape(int LatticeX, int LatticeZ, uint64_t Seed,
                               ShapeCoords *OutCoords) {
  const ShapeState *State = GetShapeState();
  const ShapeData *Data = &State->Data;
  ShapeCoords Coords = ShapeCoordsAt(LatticeX, LatticeZ, Seed, true);
  *OutCoords = Coords;

  ColumnShape Shape;
  Shape.Base = ReliefSoftCap(EvaluateSpline(Data, Data->BaseRoot, &Coords) +
                             Coords.Values[SHAPE_COORD_RELIEF]);
  Shape.Variation = fmaxf(0.0F, EvaluateSpline(Data, Data->VariationRoot, &Coords));
  Shape.ShellDepth = 0.0F;
  Shape.WaterLevel = 0.0F;
  Shape.Bed = RIVER_BED_NONE;
  Shape.Levee = 0.0F;
  Shape.ClimateBase = Shape.Base;
  Shape.Coast = Coords.Values[SHAPE_COORD_COAST];
  Shape.Mountain = Coords.Values[SHAPE_COORD_MOUNTAIN];
  Shape.Ridge = Coords.Values[SHAPE_COORD_RIDGE];
  Shape.WaterKind = COLUMN_WATER_NONE;
  return Shape;
}

void EvaluatePreRiverColumn(int LatticeX, int LatticeZ, uint64_t Seed,
                            float *OutBase, float *OutCoast) {
  ShapeCoords Coords;
  ColumnShape Shape = SplineShape(LatticeX, LatticeZ, Seed, &Coords);
  *OutBase = Shape.Base;
  *OutCoast = Coords.Values[SHAPE_COORD_COAST];
}

// Per-thread memo of recent landform bases: a lake column's shore distance
// reads its neighbours' too.
enum {
  LANDFORM_MEMO_SLOTS = 512
};

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  float Base;
} LandformMemoEntry;

float EvaluateLandformBase(int LatticeX, int LatticeZ, uint64_t Seed) {
  static _Thread_local LandformMemoEntry SMemo[LANDFORM_MEMO_SLOTS];
  const unsigned int HALF_BITS = 32U;
  uint64_t Key = ((uint64_t)(uint32_t)LatticeX << HALF_BITS) |
                 (uint64_t)(uint32_t)LatticeZ;
  LandformMemoEntry *Entry =
      &SMemo[SplitMix64(Key ^ Seed) % (uint64_t)LANDFORM_MEMO_SLOTS];
  if (Entry->Valid && Entry->X == LatticeX && Entry->Z == LatticeZ &&
      Entry->Seed == Seed) {
    return Entry->Base;
  }
  ShapeCoords Coords;
  ColumnShape Shape = SplineShape(LatticeX, LatticeZ, Seed, &Coords);
  ApplyShapeModifiers(LatticeX, LatticeZ, &Shape.Base, &Shape.Variation, Seed);
  *Entry = (LandformMemoEntry){
      .X = LatticeX, .Z = LatticeZ, .Seed = Seed, .Valid = true, .Base = Shape.Base};
  return Shape.Base;
}

static float WaterOfRiver(const RiverColumn *River) {
  return (River->Water != RIVER_NO_WATER) ? (float)River->Water
                                          : (float)SEA_LEVEL;
}

// The river's part of a column, last: its channel and valley carve, banks and
// sills standing above any higher channel level within reach, the 3D noise
// faded out along the corridor, its water level, bed and cave shell.
static void ApplyRiver(int LatticeX, int LatticeZ, uint64_t Seed, float Coast,
                       ColumnShape *Shape) {
  RiverColumn River = SampleRiverColumn(LatticeX, LatticeZ, Seed, Coast);
  Shape->WaterLevel = WaterOfRiver(&River);
  Shape->Bed = (int)River.Bed;
  if (River.Lake) {
    Shape->WaterKind = COLUMN_WATER_LAKE;
  } else if (River.Water != RIVER_NO_WATER) {
    Shape->WaterKind = COLUMN_WATER_RIVER;
  }
  float ShellWater = Shape->WaterLevel;
  Shape->Levee = 0.0F;
  if (River.Count > 0) {
    bool Capped = false;
    float Carved = RiverCarveBase(&River, Shape->Base, &Capped);
    RiverCountCarve(Carved < Shape->Base, Capped);
    Shape->Base = Carved;
  }
  Shape->Variation *= RiverVariationScale(&River);
  if (RiverColumnNearChannel(&River)) {
    int Near = RiverWaterNear(LatticeX, LatticeZ, Seed);
    if (Near != RIVER_NO_WATER && (float)Near > Shape->WaterLevel) {
      // A channel column under a higher level nearby is a cascade's sill,
      // just above that level; a dry column is a bank.
      float Margin = (River.Water != RIVER_NO_WATER) ? RiverSillMargin()
                                                     : RiverBankMargin();
      float Raised = fmaxf(Shape->Base, (float)Near + Margin);
      Shape->Levee = Raised - Shape->Base;
      Shape->Base = Raised;
      ShellWater = (float)Near;
    }
  }
  Shape->ShellDepth =
      CaveShellDepth(LatticeX, LatticeZ, Shape->Base, ShellWater, Seed);
  // Caves are not part of the river valleys: a channel can lie deep where it
  // fills a hollow, so no cave opens within a valley above its level minus
  // RIVER_CAVE_CLEARANCE.
  if (River.Count > 0 || RiverColumnNearChannel(&River)) {
    const float RIVER_CAVE_CLEARANCE = 128.0F;
    float Level = ShellWater;
    for (int Idx = 0; Idx < River.Count && Idx < RIVER_COLUMN_CHANNELS; Idx++) {
      Level = fmaxf(Level, (float)River.Channels[Idx].Water);
    }
    Shape->ShellDepth = fmaxf(Shape->ShellDepth,
                              Shape->Base - (Level - RIVER_CAVE_CLEARANCE));
  }
}

ColumnShape EvaluateColumnShapeUnmodified(int LatticeX, int LatticeZ,
                                          uint64_t Seed, ShapeCoords *OutCoords) {
  ShapeCoords Coords;
  ColumnShape Shape = SplineShape(LatticeX, LatticeZ, Seed, &Coords);
  if (OutCoords != NULL) {
    *OutCoords = Coords;
  }
  Shape.WaterLevel = (float)SEA_LEVEL;
  Shape.ShellDepth = CaveShellDepth(LatticeX, LatticeZ, Shape.Base,
                                    Shape.WaterLevel, Seed);
  return Shape;
}

// Per-thread memo of recent lattice columns. Neighbouring chunk columns share
// their edge lattice corners, and the structure pass probes the same columns
// repeatedly; the function is pure, so a hit returns exactly what a fresh
// evaluation would. Indexed by the lattice position in an odd-sided window
// rather than by a hash: a far LOD job reads its columns at a power-of-two
// step, which the odd sides spread over every slot, and a level-3 job reads
// about 37 positions per axis, which the window holds without two of them
// sharing a slot.
enum {
  SHAPE_MEMO_SIDE_X = 41,
  SHAPE_MEMO_SIDE_Z = 43,
  SHAPE_MEMO_SLOTS = SHAPE_MEMO_SIDE_X * SHAPE_MEMO_SIDE_Z
};

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  ColumnShape Shape;
} ShapeMemoEntry;

static ColumnShape EvaluateColumnShapeFresh(int LatticeX, int LatticeZ,
                                            uint64_t Seed);

ColumnShape EvaluateColumnShape(int LatticeX, int LatticeZ, uint64_t Seed) {
  static _Thread_local ShapeMemoEntry SMemo[SHAPE_MEMO_SLOTS];
  ShapeMemoEntry *Entry = &SMemo[OddWindowSlot(
      LatticeX, LatticeZ, SHAPE_MEMO_SIDE_X, SHAPE_MEMO_SIDE_Z)];
  if (Entry->Valid && Entry->X == LatticeX && Entry->Z == LatticeZ &&
      Entry->Seed == Seed) {
    return Entry->Shape;
  }
  ColumnShape Shape = EvaluateColumnShapeFresh(LatticeX, LatticeZ, Seed);
  *Entry = (ShapeMemoEntry){.X = LatticeX,
                            .Z = LatticeZ,
                            .Seed = Seed,
                            .Valid = true,
                            .Shape = Shape};
  return Shape;
}

static ColumnShape EvaluateColumnShapeFresh(int LatticeX, int LatticeZ,
                                            uint64_t Seed) {
  ShapeCoords Coords;
  ColumnShape Shape = SplineShape(LatticeX, LatticeZ, Seed, &Coords);
  // Landforms, then rivers, so the channel cuts through them and the cave
  // shell follows the final surface.
  ApplyShapeModifiers(LatticeX, LatticeZ, &Shape.Base, &Shape.Variation, Seed);
  ApplyRiver(LatticeX, LatticeZ, Seed, Coords.Values[SHAPE_COORD_COAST], &Shape);
  return Shape;
}

// The water level field at a lattice column, the value EvaluateColumnShape
// stores in WaterLevel. Separate from the shape so readers that need only the
// water do not pay for the splines.
static float EvaluateWaterLevel(int LatticeX, int LatticeZ, uint64_t Seed) {
  RiverColumn River = SampleRiverColumnAt(LatticeX, LatticeZ, Seed);
  return WaterOfRiver(&River);
}

float GetCeilingTaper(void) { return GetShapeState()->Data.CeilingTaper; }

float SampleTerrainNoise3D(int X, int Y, int Z, uint64_t Seed) {
  const ShapeState *State = GetShapeState();
  return NoiseSample3D(State->Fields[SHAPE_FIELD_TERRAIN], Seed, (float)X,
                       (float)Y * State->TerrainVerticalScale, (float)Z);
}

// ---------------------------------------------------------------------------
// Self-check
// ---------------------------------------------------------------------------

// Steepest the curve can be next to point Idx: a bound used only to size the
// continuity tolerance.
static float LocalSlopeBound(const SplinePoint *Points, int Count, int Idx) {
  const float HERMITE_SLOPE_FACTOR = 1.5F;
  float Bound = fabsf(Points[Idx].Derivative);
  for (int Side = -1; Side <= 1; Side += 2) {
    int Other = Idx + Side;
    if (Other < 0 || Other >= Count || Points[Other].Child != SPLINE_NONE) {
      continue;
    }
    float Span = fabsf(Points[Other].Location - Points[Idx].Location);
    float Rise = fabsf(Points[Other].Value - Points[Idx].Value);
    float Slope = (HERMITE_SLOPE_FACTOR * Rise / Span) +
                  fabsf(Points[Other].Derivative) + fabsf(Points[Idx].Derivative);
    Bound = fmaxf(Bound, Slope);
  }
  return Bound;
}

bool TerrainShapeSelfCheck(char *Failure, int FailureSize, int *OutChecked) {
  const float EPSILON = 1.0e-3F;
  const float SLACK = 1.0e-3F;
  const ShapeData *Data = &GetShapeState()->Data;
  int Checked = 0;

  for (int Index = 0; Index < Data->SplineCount; Index++) {
    const Spline *Curve = &Data->Splines[Index];
    const SplinePoint *Points = &Data->Points[Curve->FirstPoint];
    for (int Idx = 0; Idx < Curve->PointCount; Idx++) {
      if (Points[Idx].Child != SPLINE_NONE) {
        continue;
      }
      ShapeCoords Coords = {{0.0F, 0.0F, 0.0F, 0.0F}};
      float Location = Points[Idx].Location;
      Coords.Values[Curve->Coordinate] = Location;
      float At = EvaluateSpline(Data, Index, &Coords);
      if (At != Points[Idx].Value) {
        (void)snprintf(Failure, (size_t)FailureSize,
                       "spline %d point %d at %g gives %g, expected %g", Index,
                       Idx, (double)Location, (double)At,
                       (double)Points[Idx].Value);
        return false;
      }

      float Tolerance =
          (LocalSlopeBound(Points, Curve->PointCount, Idx) * EPSILON) + SLACK;
      for (int Side = -1; Side <= 1; Side += 2) {
        Coords.Values[Curve->Coordinate] = Location + ((float)Side * EPSILON);
        float Near = EvaluateSpline(Data, Index, &Coords);
        if (fabsf(Near - At) > Tolerance) {
          (void)snprintf(Failure, (size_t)FailureSize,
                         "spline %d is discontinuous at point %d (%g vs %g)",
                         Index, Idx, (double)Near, (double)At);
          return false;
        }
      }
      Checked++;
    }
  }
  *OutChecked = Checked;
  return true;
}

static int FloorToLattice(int Value) {
  int Quotient = Value / SHAPE_LATTICE_STEP;
  if ((Value % SHAPE_LATTICE_STEP != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient * SHAPE_LATTICE_STEP;
}

int GetPreliminarySurface(int GlobalX, int GlobalZ, uint64_t Seed) {
  int X0 = FloorToLattice(GlobalX);
  int Z0 = FloorToLattice(GlobalZ);
  float Fx = (float)(GlobalX - X0) / (float)SHAPE_LATTICE_STEP;
  float Fz = (float)(GlobalZ - Z0) / (float)SHAPE_LATTICE_STEP;

  float B00 = EvaluateColumnShape(X0, Z0, Seed).Base;
  float B10 = EvaluateColumnShape(X0 + SHAPE_LATTICE_STEP, Z0, Seed).Base;
  float B01 = EvaluateColumnShape(X0, Z0 + SHAPE_LATTICE_STEP, Seed).Base;
  float B11 = EvaluateColumnShape(X0 + SHAPE_LATTICE_STEP,
                                  Z0 + SHAPE_LATTICE_STEP, Seed)
                  .Base;
  return (int)floorf(ShapeBilinear(B00, B10, B01, B11, Fx, Fz));
}

int GetColumnWaterLevel(int GlobalX, int GlobalZ, uint64_t Seed) {
  int X0 = FloorToLattice(GlobalX);
  int Z0 = FloorToLattice(GlobalZ);
  int X1 = X0 + SHAPE_LATTICE_STEP;
  int Z1 = Z0 + SHAPE_LATTICE_STEP;
  return ColumnWaterLevelFromCorners(EvaluateWaterLevel(X0, Z0, Seed),
                                     EvaluateWaterLevel(X1, Z0, Seed),
                                     EvaluateWaterLevel(X0, Z1, Seed),
                                     EvaluateWaterLevel(X1, Z1, Seed));
}

int GetPreliminaryFloor(int GlobalX, int GlobalZ, uint64_t Seed) {
  int X0 = FloorToLattice(GlobalX);
  int Z0 = FloorToLattice(GlobalZ);
  float Fx = (float)(GlobalX - X0) / (float)SHAPE_LATTICE_STEP;
  float Fz = (float)(GlobalZ - Z0) / (float)SHAPE_LATTICE_STEP;

  float Levels[2][2];
  for (int Ix = 0; Ix < 2; Ix++) {
    for (int Iz = 0; Iz < 2; Iz++) {
      ColumnShape Shape =
          EvaluateColumnShape(X0 + (Ix * SHAPE_LATTICE_STEP),
                              Z0 + (Iz * SHAPE_LATTICE_STEP), Seed);
      Levels[Ix][Iz] = ShapeFloorLevel(Shape.Base, Shape.Variation);
    }
  }
  return (int)floorf(ShapeBilinear(Levels[0][0], Levels[1][0], Levels[0][1],
                                   Levels[1][1], Fx, Fz));
}
