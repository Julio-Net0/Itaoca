#include "core/noise_cdf.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "third_party/cJSON.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const CDF_FORMAT = "itaoca-noise-cdf";
enum { CDF_FORMAT_VERSION = 1, HASH_HEX_CHARS = 16 };

void NoiseCdfSamplePosition(const NoiseCdfSampling *Sampling, uint64_t Seed,
                            int Index, int64_t *X, int64_t *Z) {
  const uint64_t POSITION_SALT = 0x4344465053ULL;
  uint64_t Width = (uint64_t)((Sampling->Span * 2) + 1);
  uint64_t Stream = SplitMix64(Seed ^ POSITION_SALT);
  uint64_t HashX = NoiseLatticeHash(Index, 0, Stream);
  uint64_t HashZ = NoiseLatticeHash(Index, 1, Stream);
  *X = (int64_t)(HashX % Width) - Sampling->Span;
  *Z = (int64_t)(HashZ % Width) - Sampling->Span;
}

static int CompareDoubles(const void *Left, const void *Right) {
  double A = *(const double *)Left;
  double B = *(const double *)Right;
  return (A > B) - (A < B);
}

bool NoiseCdfBuild(NoiseCdfTable *Out, const NoiseFieldDesc *Desc,
                   const NoiseCdfSampling *Sampling) {
  if (Sampling->Seeds <= 0 || Sampling->SamplesPerSeed <= 0 ||
      Sampling->Span < 0) {
    return false;
  }
  size_t PerSeed = (size_t)Sampling->SamplesPerSeed;
  size_t Total = PerSeed * (size_t)Sampling->Seeds;
  double *Values = (double *)malloc(Total * sizeof(double));
  int64_t *PositionsX = (int64_t *)malloc(PerSeed * sizeof(int64_t));
  int64_t *PositionsZ = (int64_t *)malloc(PerSeed * sizeof(int64_t));
  bool Ok = Values != NULL && PositionsX != NULL && PositionsZ != NULL;

  for (int SeedIndex = 0; Ok && SeedIndex < Sampling->Seeds; SeedIndex++) {
    uint64_t Seed = Sampling->FirstSeed + (uint64_t)SeedIndex;
    for (size_t Index = 0; Index < PerSeed; Index++) {
      NoiseCdfSamplePosition(Sampling, Seed, (int)Index, &PositionsX[Index],
                             &PositionsZ[Index]);
    }
    Ok = NoiseSampleDescBatch(Desc, 0, Seed, Sampling->SamplesPerSeed,
                              PositionsX, PositionsZ,
                              &Values[(size_t)SeedIndex * PerSeed]);
  }

  if (Ok) {
    qsort(Values, Total, sizeof(double), CompareDoubles);
    double LastRank = (double)(Total - 1);
    for (int Bin = 0; Bin <= NOISE_CDF_BINS; Bin++) {
      double Rank = LastRank * (double)Bin / (double)NOISE_CDF_BINS;
      size_t Low = (size_t)Rank;
      size_t High = (Low + 1 < Total) ? Low + 1 : Low;
      double Weight = Rank - (double)Low;
      Out->Quantiles[Bin] = Values[Low] + (Weight * (Values[High] - Values[Low]));
    }
    Out->SourceHash = NoiseFieldDescHash(Desc);
    Out->Seeds = Sampling->Seeds;
    Out->SamplesPerSeed = Sampling->SamplesPerSeed;
  }
  free(Values);
  free(PositionsX);
  free(PositionsZ);
  return Ok;
}

double NoiseCdfToUniform(const NoiseCdfTable *Table, double Value) {
  const double *Quantiles = Table->Quantiles;
  if (Value <= Quantiles[0]) {
    return 0.0;
  }
  if (Value >= Quantiles[NOISE_CDF_BINS]) {
    return 1.0;
  }
  // Largest bin whose lower quantile is <= Value.
  int Low = 0;
  int High = NOISE_CDF_BINS;
  while (High - Low > 1) {
    int Middle = (Low + High) / 2;
    if (Quantiles[Middle] <= Value) {
      Low = Middle;
    } else {
      High = Middle;
    }
  }
  double Width = Quantiles[Low + 1] - Quantiles[Low];
  double Within = (Width > 0.0) ? (Value - Quantiles[Low]) / Width : 0.0;
  return ((double)Low + Within) / (double)NOISE_CDF_BINS;
}

double NoiseCdfQuantile(const NoiseCdfTable *Table, double Share) {
  if (Share <= 0.0) {
    return Table->Quantiles[0];
  }
  if (Share >= 1.0) {
    return Table->Quantiles[NOISE_CDF_BINS];
  }
  double Position = Share * (double)NOISE_CDF_BINS;
  int Bin = (int)Position;
  double Weight = Position - (double)Bin;
  return Table->Quantiles[Bin] +
         (Weight * (Table->Quantiles[Bin + 1] - Table->Quantiles[Bin]));
}

static void FormatHash(uint64_t Hash, char Out[HASH_HEX_CHARS + 1]) {
  (void)snprintf(Out, HASH_HEX_CHARS + 1, "%016" PRIx64, Hash);
}

// Exactly HASH_HEX_CHARS hex digits.
static bool ParseHex64(const cJSON *Item, uint64_t *Out) {
  const int HEX_BASE = 16;
  if (cJSON_IsString(Item) == 0 ||
      strlen(Item->valuestring) != HASH_HEX_CHARS) {
    return false;
  }
  char *End = NULL;
  *Out = (uint64_t)strtoull(Item->valuestring, &End, HEX_BASE);
  return End != NULL && *End == '\0';
}

// Quantiles are stored twice: as readable numbers and as their IEEE bit
// patterns. Only the bits are loaded, so the table is bit-identical on every
// platform whatever its strtod rounds.
static cJSON *QuantileBitsToJson(const NoiseCdfTable *Table) {
  cJSON *Array = cJSON_CreateArray();
  for (int Bin = 0; Array != NULL && Bin <= NOISE_CDF_BINS; Bin++) {
    uint64_t Bits = 0;
    char Text[HASH_HEX_CHARS + 1];
    memcpy(&Bits, &Table->Quantiles[Bin], sizeof(Bits));
    FormatHash(Bits, Text);
    cJSON *Item = cJSON_CreateString(Text);
    if (Item == NULL) {
      cJSON_Delete(Array);
      return NULL;
    }
    cJSON_AddItemToArray(Array, Item);
  }
  return Array;
}

static cJSON *WarpToJson(const NoiseWarpDesc *Warp) {
  cJSON *Object = cJSON_CreateObject();
  if (Object == NULL) {
    return NULL;
  }
  (void)cJSON_AddNumberToObject(Object, "amplitude", (double)Warp->Amplitude);
  if (Warp->Wavelength > 0) {
    (void)cJSON_AddNumberToObject(Object, "wavelength", Warp->Wavelength);
  } else {
    (void)cJSON_AddNumberToObject(Object, "frequency", (double)Warp->Frequency);
  }
  (void)cJSON_AddNumberToObject(Object, "octaves", Warp->Octaves);
  (void)cJSON_AddNumberToObject(Object, "lacunarity", (double)Warp->Lacunarity);
  (void)cJSON_AddNumberToObject(Object, "gain", (double)Warp->Gain);
  return Object;
}

static cJSON *DescToJson(const NoiseFieldDesc *Desc) {
  cJSON *Object = cJSON_CreateObject();
  if (Object == NULL) {
    return NULL;
  }
  (void)cJSON_AddStringToObject(Object, "kind", NoiseKindName(Desc->Kind));
  (void)cJSON_AddStringToObject(Object, "fractal",
                                NoiseFractalName(Desc->Fractal));
  (void)cJSON_AddNumberToObject(Object, "octaves", Desc->Octaves);
  if (Desc->Wavelength > 0) {
    (void)cJSON_AddNumberToObject(Object, "wavelength", Desc->Wavelength);
  } else {
    (void)cJSON_AddNumberToObject(Object, "frequency", (double)Desc->Frequency);
  }
  (void)cJSON_AddNumberToObject(Object, "lacunarity", (double)Desc->Lacunarity);
  (void)cJSON_AddNumberToObject(Object, "gain", (double)Desc->Gain);
  (void)cJSON_AddBoolToObject(Object, "improveXZ", Desc->ImproveXZ);
  if (Desc->Warp.Amplitude != 0.0F) {
    cJSON *Warp = WarpToJson(&Desc->Warp);
    if (Warp != NULL) {
      cJSON_AddItemToObject(Object, "warp", Warp);
    }
  }
  return Object;
}

bool NoiseCdfWriteJson(const NoiseCdfTable *Table, const NoiseFieldDesc *Desc,
                       const char *Path) {
  char HashText[HASH_HEX_CHARS + 1];
  FormatHash(Table->SourceHash, HashText);

  cJSON *Root = cJSON_CreateObject();
  cJSON *Quantiles = cJSON_CreateDoubleArray(Table->Quantiles,
                                             NOISE_CDF_BINS + 1);
  cJSON *Bits = QuantileBitsToJson(Table);
  cJSON *Source = DescToJson(Desc);
  if (Root == NULL || Quantiles == NULL || Bits == NULL || Source == NULL) {
    cJSON_Delete(Root);
    cJSON_Delete(Quantiles);
    cJSON_Delete(Bits);
    cJSON_Delete(Source);
    LogError("NOISE_CDF: out of memory writing %s", Path);
    return false;
  }
  (void)cJSON_AddStringToObject(Root, "format", CDF_FORMAT);
  (void)cJSON_AddNumberToObject(Root, "version", CDF_FORMAT_VERSION);
  (void)cJSON_AddStringToObject(Root, "sourceHash", HashText);
  cJSON_AddItemToObject(Root, "source", Source);
  (void)cJSON_AddNumberToObject(Root, "seeds", Table->Seeds);
  (void)cJSON_AddNumberToObject(Root, "samplesPerSeed", Table->SamplesPerSeed);
  (void)cJSON_AddNumberToObject(Root, "bins", NOISE_CDF_BINS);
  cJSON_AddItemToObject(Root, "quantiles", Quantiles);
  cJSON_AddItemToObject(Root, "quantileBits", Bits);

  char *Text = cJSON_Print(Root);
  cJSON_Delete(Root);
  bool Written = Text != NULL && WriteTextFile(Path, Text);
  cJSON_free(Text);
  if (!Written) {
    LogError("NOISE_CDF: could not write %s", Path);
  }
  return Written;
}

static bool ReadQuantiles(const cJSON *Root, NoiseCdfTable *Out) {
  const cJSON *Bins = cJSON_GetObjectItemCaseSensitive(Root, "bins");
  const cJSON *Array = cJSON_GetObjectItemCaseSensitive(Root, "quantileBits");
  if (cJSON_IsNumber(Bins) == 0 || Bins->valueint != NOISE_CDF_BINS ||
      cJSON_IsArray(Array) == 0 ||
      cJSON_GetArraySize(Array) != NOISE_CDF_BINS + 1) {
    return false;
  }
  int Index = 0;
  const cJSON *Item = NULL;
  cJSON_ArrayForEach(Item, Array) {
    uint64_t Bits = 0;
    double Value = 0.0;
    if (!ParseHex64(Item, &Bits)) {
      return false;
    }
    memcpy(&Value, &Bits, sizeof(Value));
    if (!isfinite(Value) || (Index > 0 && Value < Out->Quantiles[Index - 1])) {
      return false;
    }
    Out->Quantiles[Index++] = Value;
  }
  return true;
}

static int ReadInt(const cJSON *Root, const char *Key) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Root, Key);
  return (cJSON_IsNumber(Item) != 0) ? Item->valueint : 0;
}

static bool ParseTable(const cJSON *Root, NoiseCdfTable *Out,
                       const char *Path) {
  const cJSON *Format = cJSON_GetObjectItemCaseSensitive(Root, "format");
  const cJSON *Version = cJSON_GetObjectItemCaseSensitive(Root, "version");
  const cJSON *Hash = cJSON_GetObjectItemCaseSensitive(Root, "sourceHash");
  if (cJSON_IsString(Format) == 0 || strcmp(Format->valuestring, CDF_FORMAT) != 0 ||
      cJSON_IsNumber(Version) == 0 || Version->valueint != CDF_FORMAT_VERSION) {
    LogError("NOISE_CDF: %s is not a version %d noise CDF table", Path,
             CDF_FORMAT_VERSION);
    return false;
  }
  if (!ParseHex64(Hash, &Out->SourceHash)) {
    LogError("NOISE_CDF: %s has no 16-digit hex sourceHash", Path);
    return false;
  }
  if (!ReadQuantiles(Root, Out)) {
    LogError("NOISE_CDF: %s needs %d ascending quantileBits", Path,
             NOISE_CDF_BINS + 1);
    return false;
  }
  Out->Seeds = ReadInt(Root, "seeds");
  Out->SamplesPerSeed = ReadInt(Root, "samplesPerSeed");
  return true;
}

bool NoiseCdfReadJson(NoiseCdfTable *Out, const NoiseFieldDesc *Expected,
                      const char *Path) {
  char *Text = ReadTextFile(Path);
  if (Text == NULL) {
    LogError("NOISE_CDF: no table at %s", Path);
    return false;
  }
  cJSON *Root = cJSON_Parse(Text);
  free(Text);
  if (Root == NULL) {
    LogError("NOISE_CDF: JSON syntax error in %s", Path);
    return false;
  }
  NoiseCdfTable Table;
  bool Parsed = ParseTable(Root, &Table, Path);
  cJSON_Delete(Root);
  if (!Parsed) {
    return false;
  }

  uint64_t ExpectedHash = NoiseFieldDescHash(Expected);
  if (Table.SourceHash != ExpectedHash) {
    char Stored[HASH_HEX_CHARS + 1];
    char Current[HASH_HEX_CHARS + 1];
    FormatHash(Table.SourceHash, Stored);
    FormatHash(ExpectedHash, Current);
    LogError("NOISE_CDF: %s was measured from field %s but the field is now "
             "%s; rebuild it with ItaocaServer --noise-cdf",
             Path, Stored, Current);
    return false;
  }
  *Out = Table;
  return true;
}
