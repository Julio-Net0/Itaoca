#include "world/feature.h"
#include "core/hash.h"
#include "core/utils.h"
#include "world/chunk.h"
#include "world/surface.h"
#include "world/surface_rules.h"
#include "world/terrain_density.h"
#include "world/worldgen_column_cache.h"
#include "world/biome.h"
#include "world/prefab.h"
#include "persistence/world_save.h"
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
  // One candidate per cell both spaces structures apart and bounds how many
  // cells a chunk's scan has to visit.
  GRID_CELL_SIZE = FEATURE_GRID_CELL_SIZE
};

// Salts keep the structure grid statistically independent of the flora rolls
// and of each other, so a column's existence roll and its prefab roll do not
// correlate.
#define STRUCTURE_EXIST_SALT 0x57A0C7DE00000001ULL
#define STRUCTURE_KIND_SALT 0x57A0C7DE00000002ULL
#define STRUCTURE_ORIENT_SALT 0x57A0C7DE00000003ULL
#define STRUCTURE_GROUND_SALT 0x57A0C7DE00000004ULL

// Fold the seed and both cell coordinates into one 64-bit value whose disjoint
// bit fields drive existence and the in-cell jitter.
static uint64_t HashCell(int CellX, int CellZ, uint64_t Seed) {
  const uint64_t PRIME_X = 0x9E3779B97F4A7C15ULL;
  const uint64_t PRIME_Z = 0xC2B2AE3D27D4EB4FULL;

  uint64_t Hash = Seed;
  Hash = SplitMix64(Hash ^ ((uint64_t)(uint32_t)CellX * PRIME_X));
  Hash = SplitMix64(Hash ^ ((uint64_t)(uint32_t)CellZ * PRIME_Z));
  return Hash;
}

// Floor division toward negative infinity, so the grid tiles continuously across
// the origin instead of mirroring around it.
static int FloorDiv(int Numerator, int Denominator) {
  int Quotient = Numerator / Denominator;
  int Remainder = Numerator % Denominator;
  if (Remainder != 0 && ((Remainder < 0) != (Denominator < 0))) {
    Quotient--;
  }
  return Quotient;
}

// One candidate per grid cell: the cell's hash picks a jittered column so
// structures never land on a fixed lattice. Existence and prefab choice are
// decided by the column's biome, not here.
void FeatureCellCandidate(int CellX, int CellZ, uint64_t Seed, int *OutX,
                          int *OutZ) {
  const unsigned int SHIFT_JITTER_X = 16U;
  const unsigned int SHIFT_JITTER_Z = 32U;

  uint64_t Hash = HashCell(CellX, CellZ, Seed);
  int JitterX = (int)((Hash >> SHIFT_JITTER_X) % (uint64_t)GRID_CELL_SIZE);
  int JitterZ = (int)((Hash >> SHIFT_JITTER_Z) % (uint64_t)GRID_CELL_SIZE);
  *OutX = (CellX * GRID_CELL_SIZE) + JitterX;
  *OutZ = (CellZ * GRID_CELL_SIZE) + JitterZ;
}

// A unit roll in [0, 1) of candidate column (WorldX, WorldZ) on Salt.
static float RollUnit(int WorldX, int WorldZ, uint64_t Seed, uint64_t Salt) {
  const uint64_t MASK16 = 0xFFFFULL;
  const float ROLL_SCALE = 65536.0F;
  return (float)(HashCell(WorldX, WorldZ, Seed ^ Salt) & MASK16) / ROLL_SCALE;
}

// Pick a prefab from the biome's trees (Tree) or from its other structures
// by weight, using a hash draw. NULL when that half of the set is empty.
static const Prefab *PickStructurePrefab(const BiomeType *Biome, bool Tree,
                                         uint64_t Hash) {
  int Count = Biome->StructureCount;
  if (Count > MAX_BIOME_STRUCTURES) {
    Count = MAX_BIOME_STRUCTURES;
  }
  int Total = Tree ? Biome->TreeWeight
                   : Biome->StructureTotalWeight - Biome->TreeWeight;
  if (Total <= 0) {
    return NULL;
  }
  int Roll = (int)(Hash % (uint64_t)Total);
  for (int Idx = 0; Idx < Count; Idx++) {
    if (Biome->Structures[Idx].Tree != Tree) {
      continue;
    }
    Roll -= Biome->Structures[Idx].Weight;
    if (Roll < 0) {
      return GetPrefabByIndex(Biome->Structures[Idx].PrefabIndex);
    }
  }
  return NULL;
}

// The density roll of candidate column (WorldX, WorldZ): one draw, a tree
// below TreeDensity, one of the biome's other structures on the next
// stretch (their weight share of structureDensity), nothing beyond.
static const Prefab *RollStructure(int WorldX, int WorldZ,
                                   const BiomeType *Biome, float TreeDensity,
                                   uint64_t Seed) {
  float Roll = RollUnit(WorldX, WorldZ, Seed, STRUCTURE_EXIST_SALT);
  float Others = Biome->StructureDensity *
                 (float)(Biome->StructureTotalWeight - Biome->TreeWeight) /
                 (float)Biome->StructureTotalWeight;
  bool Tree = Roll < TreeDensity;
  if (!Tree && Roll >= TreeDensity + Others) {
    return NULL;
  }
  uint64_t KindHash = HashCell(WorldX, WorldZ, Seed ^ STRUCTURE_KIND_SALT);
  return PickStructurePrefab(Biome, Tree, KindHash);
}

static bool BiomePlacesStructures(const BiomeType *Biome) {
  return Biome->StructureCount > 0 && Biome->StructureTotalWeight > 0;
}

// Whether the ground takes Structure: only a tree asks.
static bool GroundTakes(const Prefab *Structure, int WorldX, int WorldZ,
                        const BiomeType *Biome, const FeatureGround *Ground,
                        uint64_t Seed) {
  if (!Structure->Canopy.HasCanopy) {
    return true;
  }
  return SurfaceTreeGround(
      Biome, Ground->Column, Ground->Surface, Ground->WaterLevel, Ground->Slope,
      RollUnit(WorldX, WorldZ, Seed, STRUCTURE_GROUND_SALT));
}

const Prefab *FeatureRollStructure(int WorldX, int WorldZ,
                                   const BiomeType *Biome,
                                   const FeatureGround *Ground, uint64_t Seed) {
  if (Biome == NULL || !BiomePlacesStructures(Biome)) {
    return NULL;
  }
  const Prefab *Structure = RollStructure(
      WorldX, WorldZ, Biome,
      SurfaceTreeDensity(Biome, Ground->Column, WorldX, WorldZ, Seed), Seed);
  if (Structure == NULL ||
      !GroundTakes(Structure, WorldX, WorldZ, Biome, Ground, Seed)) {
    return NULL;
  }
  return Structure;
}

// Draw a 0-7 orientation code from a hash, then clamp it to the orientations
// the prefab permits: a prefab that forbids rotation keeps the low two bits at
// 0, and one that forbids mirroring clears the mirror bit. Masking after the
// draw keeps the roll independent of prefab identity.
static int PickOrientation(const Prefab *PrefabVal, uint64_t Hash) {
  const int MIRROR_BIT = 0x4;
  const int ROTATION_MASK = 0x3;
  const uint64_t ORIENTATION_COUNT = 8ULL;

  int Code = (int)(Hash % ORIENTATION_COUNT);
  if (PrefabVal->AllowRotation == false) {
    Code &= ~ROTATION_MASK;
  }
  if (PrefabVal->AllowMirror == false) {
    Code &= ~MIRROR_BIT;
  }
  return Code;
}

int FeatureOrientation(const Prefab *Structure, int WorldX, int WorldZ,
                       uint64_t Seed) {
  return PickOrientation(Structure,
                         HashCell(WorldX, WorldZ, Seed ^ STRUCTURE_ORIENT_SALT));
}

PrefabReach MaxPrefabReach(void) {
  PrefabReach Reach = {0, 0, 0, 0};
  int Count = GetLoadedPrefabsCount();
  for (int Idx = 0; Idx < Count; Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Idx);
    if (PrefabVal == NULL) {
      continue;
    }
    int Footprint = PrefabVal->SizeX > PrefabVal->SizeZ ? PrefabVal->SizeX
                                                        : PrefabVal->SizeZ;
    int AnchorY = PrefabVal->HasOrigin ? PrefabVal->OriginY : 0;
    int Above = PrefabVal->SizeY - 1 - AnchorY;
    int Below = AnchorY + PrefabVal->RootDepth;
    Reach.Footprint = (Footprint > Reach.Footprint) ? Footprint : Reach.Footprint;
    Reach.Below = (Below > Reach.Below) ? Below : Reach.Below;
    Reach.Above = (Above > Reach.Above) ? Above : Reach.Above;
    if (PrefabVal->Canopy.HasCanopy &&
        PrefabVal->MaxWaterDepth > Reach.WaterDepth) {
      Reach.WaterDepth = PrefabVal->MaxWaterDepth;
    }
  }
  return Reach;
}

// Preliminary surface of any column, read from its cache entry. The entry holds
// exactly what GetPreliminarySurface returns, so this is the same value without
// re-evaluating the terrain shape. The entry is released before returning: a
// private one may be reused by the next lookup.
static int CachedSurface(ColumnCache *Cache, int WorldX, int WorldZ,
                         uint64_t Seed) {
  int ColumnX = FloorDiv(WorldX, CHUNK_SIZE);
  int ColumnZ = FloorDiv(WorldZ, CHUNK_SIZE);
  ColumnHandle Handle;
  const ColumnEntry *Entry =
      ColumnCacheAcquire(Cache, ColumnX, ColumnZ, Seed, &Handle);
  int Surface = Entry->Surface[WorldX - (ColumnX * CHUNK_SIZE)]
                              [WorldZ - (ColumnZ * CHUNK_SIZE)];
  ColumnCacheRelease(&Handle);
  return Surface;
}

// GetColumnWaterLevel at (WorldX, WorldZ), read from the column's cache entry.
static int CachedWaterLevel(ColumnCache *Cache, int WorldX, int WorldZ,
                            uint64_t Seed) {
  int ColumnX = FloorDiv(WorldX, CHUNK_SIZE);
  int ColumnZ = FloorDiv(WorldZ, CHUNK_SIZE);
  ColumnHandle Handle;
  const ColumnEntry *Entry =
      ColumnCacheAcquire(Cache, ColumnX, ColumnZ, Seed, &Handle);
  int Level = ColumnEntryWaterLevel(Entry, WorldX - (ColumnX * CHUNK_SIZE),
                                    WorldZ - (ColumnZ * CHUNK_SIZE));
  ColumnCacheRelease(&Handle);
  return Level;
}

// SurfaceColumnSample at (WorldX, WorldZ), read from the column's cache entry.
static SurfaceColumn CachedGround(ColumnCache *Cache, int WorldX, int WorldZ,
                                  uint64_t Seed) {
  int ColumnX = FloorDiv(WorldX, CHUNK_SIZE);
  int ColumnZ = FloorDiv(WorldZ, CHUNK_SIZE);
  ColumnHandle Handle;
  const ColumnEntry *Entry =
      ColumnCacheAcquire(Cache, ColumnX, ColumnZ, Seed, &Handle);
  SurfaceColumn Column =
      ColumnEntrySurface(Entry, WorldX - (ColumnX * CHUNK_SIZE),
                         WorldZ - (ColumnZ * CHUNK_SIZE));
  ColumnCacheRelease(&Handle);
  return Column;
}

// The biome SampleBiomeAt gives at (WorldX, Y, WorldZ), read from the column's
// cache entry: the cell column's cached surface biome when the cell lies in the
// surface depth band, otherwise a resolution of its cached climate. Either way
// the same id as the pure sampler, without re-evaluating the terrain shape.
static int CachedBiome(ColumnCache *Cache, int WorldX, int Y, int WorldZ,
                       uint64_t Seed) {
  int ColumnX = FloorDiv(WorldX, CHUNK_SIZE);
  int ColumnZ = FloorDiv(WorldZ, CHUNK_SIZE);
  ColumnHandle Handle;
  const ColumnEntry *Entry =
      ColumnCacheAcquire(Cache, ColumnX, ColumnZ, Seed, &Handle);
  int CellX = (WorldX - (ColumnX * CHUNK_SIZE)) / BIOME_CELL_SIZE;
  int CellZ = (WorldZ - (ColumnZ * CHUNK_SIZE)) / BIOME_CELL_SIZE;
  int Depth = Entry->CellFloor[CellX][CellZ] - BiomeCellCenter(Y);
  bool InBand = BiomeInSurfaceBand(Depth);
  int SurfaceBiome = Entry->SurfaceBiome[CellX][CellZ];
  BiomeClimate Climate = Entry->Climate[CellX][CellZ];
  ColumnCacheRelease(&Handle);
  if (InBand) {
    return SurfaceBiome;
  }
  Climate.Depth = (float)Depth;
  return ResolveBiome(&Climate);
}

// True when no structure anchored anywhere in the scanned column range can
// reach this cube: every anchor is a terrain top, and no solid block (so no
// top) lies above a column's upper density bound. Below the surface there is no
// cheap bound on a top, so only cubes above every candidate are skipped.
static bool CubeOutOfReach(const Chunk *ChunkVal, ColumnCache *Cache,
                           int MinX, int MaxX, int MinZ, int MaxZ,
                           const PrefabReach *Reach, uint64_t Seed) {
  float HighestBound = 0.0F;
  bool First = true;
  for (int ColumnX = FloorDiv(MinX, CHUNK_SIZE);
       ColumnX <= FloorDiv(MaxX, CHUNK_SIZE); ColumnX++) {
    for (int ColumnZ = FloorDiv(MinZ, CHUNK_SIZE);
         ColumnZ <= FloorDiv(MaxZ, CHUNK_SIZE); ColumnZ++) {
      ColumnHandle Handle;
      const ColumnEntry *Entry =
          ColumnCacheAcquire(Cache, ColumnX, ColumnZ, Seed, &Handle);
      float BoundHigh = Entry->BoundHigh;
      ColumnCacheRelease(&Handle);
      HighestBound = (First || BoundHigh > HighestBound) ? BoundHigh
                                                         : HighestBound;
      First = false;
    }
  }

  // A structure is stamped from T + 1 - Below to T + 1 + Above.
  int BaseY = ChunkVal->ChunkY * CHUNK_SIZE;
  int ReachHigh = (int)floorf(HighestBound) + 1 + Reach->Above;
  return BaseY > ReachHigh;
}

// Terrain tops of recent candidate columns, per thread. GetTerrainTop is pure,
// so a hit is exactly a fresh probe; a worker generating a column's vertical
// stack, and its neighbours, keeps meeting the same candidates.
enum {
  TOP_MEMO_SLOTS = 2048
};

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  int Top;
  int SolidBelow;
  float Slope;
} TopMemoEntry;

// Shattered terrain leaves thin floating fragments; a structure needs ground
// at least GROUND_THICKNESS blocks deep under its anchor.
enum {
  GROUND_THICKNESS = 3
};

static int CachedTerrainTop(int WorldX, int WorldZ, uint64_t Seed,
                            int *OutSolidBelow, float *OutSlope) {
  static _Thread_local TopMemoEntry SMemo[TOP_MEMO_SLOTS];
  const unsigned int HALF_BITS = 32U;
  uint64_t Key = ((uint64_t)(uint32_t)WorldX << HALF_BITS) |
                 (uint64_t)(uint32_t)WorldZ;
  TopMemoEntry *Entry =
      &SMemo[SplitMix64(Key ^ Seed) % (uint64_t)TOP_MEMO_SLOTS];
  if (Entry->Valid && Entry->X == WorldX && Entry->Z == WorldZ &&
      Entry->Seed == Seed) {
    if (OutSolidBelow != NULL) {
      *OutSolidBelow = Entry->SolidBelow;
    }
    if (OutSlope != NULL) {
      *OutSlope = Entry->Slope;
    }
    return Entry->Top;
  }
  int SolidBelow = 0;
  float Slope = 0.0F;
  int Top = GetTerrainTopWithDepth(WorldX, WorldZ, Seed, GROUND_THICKNESS - 1,
                                   &SolidBelow, &Slope);
  *Entry = (TopMemoEntry){.X = WorldX,
                          .Z = WorldZ,
                          .Seed = Seed,
                          .Valid = true,
                          .Top = Top,
                          .SolidBelow = SolidBelow,
                          .Slope = Slope};
  if (OutSolidBelow != NULL) {
    *OutSolidBelow = SolidBelow;
  }
  if (OutSlope != NULL) {
    *OutSlope = Slope;
  }
  return Top;
}

typedef struct {
  int WorldX;
  int WorldZ;
  int Surface;
  int BiomeId;
  const Prefab *Structure;
} StructureCandidate;

// Everything that decides a grid cell's structure except whether it reaches a
// given cube. Cache, when given, only avoids recomputation: the pure path gives
// the same candidate.
static bool ResolveCandidateFresh(int CellX, int CellZ, uint64_t Seed,
                                 ColumnCache *Cache, StructureCandidate *Out) {
  FeatureCellCandidate(CellX, CellZ, Seed, &Out->WorldX, &Out->WorldZ);
  int WorldX = Out->WorldX;
  int WorldZ = Out->WorldZ;

  // The column's surface biome (the biome at its preliminary surface) decides
  // the prefab, resolved exactly as the pure sampler does, so every chunk
  // re-deriving an overhanging structure agrees on it. The density roll
  // comes before the terrain-top probe, which only surviving candidates pay.
  int Preliminary = (Cache != NULL)
                        ? CachedSurface(Cache, WorldX, WorldZ, Seed)
                        : GetPreliminarySurface(WorldX, WorldZ, Seed);
  BiomeClimate Climate;
  int BiomeId = (Cache != NULL)
                    ? CachedBiome(Cache, WorldX, Preliminary, WorldZ, Seed)
                    : SampleBiomeAt(WorldX, Preliminary, WorldZ, Seed, &Climate);
  const BiomeType *Biome = GetBiomeDef(BiomeId);
  Out->BiomeId = BiomeId;
  if (!BiomePlacesStructures(Biome)) {
    return false;
  }
  SurfaceColumn Column =
      (Cache != NULL) ? CachedGround(Cache, WorldX, WorldZ, Seed)
                      : SurfaceColumnSample(WorldX, WorldZ, Seed, &Climate);
  Out->Structure = RollStructure(
      WorldX, WorldZ, Biome,
      SurfaceTreeDensity(Biome, &Column, WorldX, WorldZ, Seed), Seed);
  if (Out->Structure == NULL) {
    return false;
  }

  // The anchor is the real terrain top: solid by definition with open space
  // above it, wherever the 3D field put the ground.
  int SolidBelow = 0;
  FeatureGround Ground = {.Column = &Column};
  Out->Surface =
      CachedTerrainTop(WorldX, WorldZ, Seed, &SolidBelow, &Ground.Slope);
  Ground.Surface = Out->Surface;
  Ground.WaterLevel = (Cache != NULL)
                          ? CachedWaterLevel(Cache, WorldX, WorldZ, Seed)
                          : GetColumnWaterLevel(WorldX, WorldZ, Seed);
  if (!PrefabAnchorTakesWater(Out->Structure, Out->Surface,
                              Ground.WaterLevel) ||
      SolidBelow < GROUND_THICKNESS - 1) {
    return false;
  }
  return GroundTakes(Out->Structure, WorldX, WorldZ, Biome, &Ground, Seed);
}

static bool ResolveCandidate(int CellX, int CellZ, uint64_t Seed,
                             ColumnCache *Cache, StructureCandidate *Out);

static int RootTopAt(int WorldX, int WorldZ, void *Context) {
  return CachedTerrainTop(WorldX, WorldZ, *(const uint64_t *)Context, NULL,
                          NULL);
}

void PlaceChunkFeatures(Chunk *ChunkVal, ColumnCache *Cache, bool AllowSkip) {
  uint64_t Seed = GetWorldSeed();

  // A structure rooted up to the largest prefab's footprint outside the chunk
  // can still stamp cells into it, so the scan widens the chunk's column range
  // by that reach on every side before mapping to grid cells.
  PrefabReach Reach = MaxPrefabReach();
  int Margin = Reach.Footprint;

  int MinX = (ChunkVal->ChunkX * CHUNK_SIZE) - Margin;
  int MaxX = (ChunkVal->ChunkX * CHUNK_SIZE) + CHUNK_SIZE - 1 + Margin;
  int MinZ = (ChunkVal->ChunkZ * CHUNK_SIZE) - Margin;
  int MaxZ = (ChunkVal->ChunkZ * CHUNK_SIZE) + CHUNK_SIZE - 1 + Margin;

  if (AllowSkip && CubeOutOfReach(ChunkVal, Cache, MinX, MaxX, MinZ, MaxZ,
                                  &Reach, Seed)) {
    return;
  }

  int CellMinX = FloorDiv(MinX, GRID_CELL_SIZE);
  int CellMaxX = FloorDiv(MaxX, GRID_CELL_SIZE);
  int CellMinZ = FloorDiv(MinZ, GRID_CELL_SIZE);
  int CellMaxZ = FloorDiv(MaxZ, GRID_CELL_SIZE);
  int BaseY = ChunkVal->ChunkY * CHUNK_SIZE;
  int TopY = BaseY + CHUNK_SIZE - 1;

  for (int CellX = CellMinX; CellX <= CellMaxX; CellX++) {
    for (int CellZ = CellMinZ; CellZ <= CellMaxZ; CellZ++) {
      StructureCandidate Candidate;
      if (!ResolveCandidate(CellX, CellZ, Seed, Cache, &Candidate)) {
        continue;
      }

      // Nothing to stamp here when the structure's vertical extent misses this
      // cube.
      const Prefab *Structure = Candidate.Structure;
      int AnchorY = Structure->HasOrigin ? Structure->OriginY : 0;
      int StampLow = Candidate.Surface + 1 - AnchorY;
      int StampHigh = StampLow + Structure->SizeY - 1;
      StampLow -= Structure->RootDepth;
      if (StampHigh < BaseY || StampLow > TopY) {
        continue;
      }

      // Orientation rolls on its own salt so it stays independent of the
      // existence and kind draws, then is masked by the prefab's flags. Keyed on
      // the anchor column, every chunk re-deriving an overhanging structure
      // agrees on its orientation.
      int Orientation =
          FeatureOrientation(Structure, Candidate.WorldX, Candidate.WorldZ, Seed);

      StampPrefabIntoChunk(ChunkVal, Structure, Candidate.WorldX,
                           Candidate.Surface + 1, Candidate.WorldZ,
                           Orientation);
      StampPrefabRoots(ChunkVal, Structure, Candidate.WorldX,
                       Candidate.Surface + 1, Candidate.WorldZ, Orientation,
                       RootTopAt, &Seed);
    }
  }
}

// Whole-candidate memo in two levels: a cube re-derives every grid cell its
// footprint margin reaches, and the cubes of a column stack and its neighbours
// meet the same cells over and over, on whichever worker owns them. The
// resolution is pure (Cache only avoids recomputation), so a hit at either
// level returns exactly what a fresh resolution would. Each thread keeps its
// own small level; behind it one level shared by every thread, so a cell one
// worker resolved is not resolved again by the next. Both are indexed by the
// cell's position in a repeating square window, so cells closer than the
// window's side never evict each other.
enum {
  CANDIDATE_WINDOW_CELLS = 64,
  SHARED_WINDOW_CELLS = 256,
  CACHE_LINE_BYTES = 64
};

typedef struct {
  int CellX;
  int CellZ;
  uint64_t Seed;
  uint32_t Epoch;
  bool Placed;
  StructureCandidate Candidate;
} CandidateMemoEntry;

// One shared slot under a sequence lock: a writer makes the sequence odd while
// it stores the fields and even again after, and a reader keeps what it read
// only when the sequence was even and unchanged around its reads. A writer
// that finds the slot taken skips the store rather than wait. The prefab is
// kept as its registry index, -1 for none.
typedef struct {
  _Alignas(CACHE_LINE_BYTES) _Atomic uint32_t Sequence;
  _Atomic uint32_t Epoch;
  _Atomic uint64_t Seed;
  _Atomic int CellX;
  _Atomic int CellZ;
  _Atomic int Placed;
  _Atomic int WorldX;
  _Atomic int WorldZ;
  _Atomic int Surface;
  _Atomic int BiomeId;
  _Atomic int PrefabIndex;
} SharedCandidateSlot;

static SharedCandidateSlot
    SSharedCandidates[SHARED_WINDOW_CELLS * SHARED_WINDOW_CELLS];

// Epoch 0 marks a slot nothing ever wrote, so the epoch skips it on wrapping.
static _Atomic uint32_t SCandidateEpoch = 1;

void FeatureMemoNewEpoch(void) {
  uint32_t Next = atomic_fetch_add(&SCandidateEpoch, 1U) + 1U;
  if (Next == 0U) {
    atomic_fetch_add(&SCandidateEpoch, 1U);
  }
}

static int PrefabIndexOf(const Prefab *Structure) {
  return (Structure != NULL) ? Structure->Index : -1;
}

// Slot of a cell in a square window of Side cells, a power of two.
static size_t WindowSlot(int CellX, int CellZ, uint32_t Side) {
  uint32_t Mask = Side - 1U;
  return ((size_t)((uint32_t)CellX & Mask) * Side) +
         (size_t)((uint32_t)CellZ & Mask);
}

static bool SharedCandidateLoad(SharedCandidateSlot *Slot, int CellX,
                                int CellZ, uint64_t Seed, uint32_t Epoch,
                                bool *OutPlaced, StructureCandidate *Out) {
  uint32_t Before = atomic_load_explicit(&Slot->Sequence, memory_order_acquire);
  if ((Before & 1U) != 0U) {
    return false;
  }
  uint32_t SlotEpoch = atomic_load_explicit(&Slot->Epoch, memory_order_relaxed);
  uint64_t SlotSeed = atomic_load_explicit(&Slot->Seed, memory_order_relaxed);
  int SlotCellX = atomic_load_explicit(&Slot->CellX, memory_order_relaxed);
  int SlotCellZ = atomic_load_explicit(&Slot->CellZ, memory_order_relaxed);
  int Placed = atomic_load_explicit(&Slot->Placed, memory_order_relaxed);
  StructureCandidate Candidate = {
      .WorldX = atomic_load_explicit(&Slot->WorldX, memory_order_relaxed),
      .WorldZ = atomic_load_explicit(&Slot->WorldZ, memory_order_relaxed),
      .Surface = atomic_load_explicit(&Slot->Surface, memory_order_relaxed),
      .BiomeId = atomic_load_explicit(&Slot->BiomeId, memory_order_relaxed)};
  int PrefabIndex =
      atomic_load_explicit(&Slot->PrefabIndex, memory_order_relaxed);
  atomic_thread_fence(memory_order_acquire);
  if (atomic_load_explicit(&Slot->Sequence, memory_order_relaxed) != Before ||
      SlotEpoch != Epoch || SlotSeed != Seed || SlotCellX != CellX ||
      SlotCellZ != CellZ) {
    return false;
  }
  Candidate.Structure = GetPrefabByIndex(PrefabIndex);
  *OutPlaced = Placed != 0;
  *Out = Candidate;
  return true;
}

static void SharedCandidateStore(SharedCandidateSlot *Slot, int CellX,
                                 int CellZ, uint64_t Seed, uint32_t Epoch,
                                 bool Placed,
                                 const StructureCandidate *Candidate) {
  uint32_t Sequence =
      atomic_load_explicit(&Slot->Sequence, memory_order_relaxed);
  if ((Sequence & 1U) != 0U ||
      !atomic_compare_exchange_strong_explicit(&Slot->Sequence, &Sequence,
                                               Sequence + 1U,
                                               memory_order_acquire,
                                               memory_order_relaxed)) {
    return;
  }
  atomic_thread_fence(memory_order_release);
  atomic_store_explicit(&Slot->Epoch, Epoch, memory_order_relaxed);
  atomic_store_explicit(&Slot->Seed, Seed, memory_order_relaxed);
  atomic_store_explicit(&Slot->CellX, CellX, memory_order_relaxed);
  atomic_store_explicit(&Slot->CellZ, CellZ, memory_order_relaxed);
  atomic_store_explicit(&Slot->Placed, Placed ? 1 : 0, memory_order_relaxed);
  atomic_store_explicit(&Slot->WorldX, Candidate->WorldX,
                        memory_order_relaxed);
  atomic_store_explicit(&Slot->WorldZ, Candidate->WorldZ,
                        memory_order_relaxed);
  atomic_store_explicit(&Slot->Surface, Candidate->Surface,
                        memory_order_relaxed);
  atomic_store_explicit(&Slot->BiomeId, Candidate->BiomeId,
                        memory_order_relaxed);
  atomic_store_explicit(&Slot->PrefabIndex,
                        PrefabIndexOf(Candidate->Structure),
                        memory_order_relaxed);
  atomic_store_explicit(&Slot->Sequence, Sequence + 2U, memory_order_release);
}

static bool ResolveCandidate(int CellX, int CellZ, uint64_t Seed,
                             ColumnCache *Cache, StructureCandidate *Out) {
  static _Thread_local CandidateMemoEntry
      SMemo[CANDIDATE_WINDOW_CELLS * CANDIDATE_WINDOW_CELLS];
  // Acquire: a thread that sees the epoch a recapture opened also sees the
  // prefab it published, so the old one is never kept under the new epoch.
  uint32_t Epoch = atomic_load_explicit(&SCandidateEpoch, memory_order_acquire);
  CandidateMemoEntry *Entry =
      &SMemo[WindowSlot(CellX, CellZ, CANDIDATE_WINDOW_CELLS)];
  if (Entry->Epoch != Epoch || Entry->CellX != CellX ||
      Entry->CellZ != CellZ || Entry->Seed != Seed) {
    SharedCandidateSlot *Slot =
        &SSharedCandidates[WindowSlot(CellX, CellZ, SHARED_WINDOW_CELLS)];
    bool Placed = false;
    StructureCandidate Candidate = {0};
    if (!SharedCandidateLoad(Slot, CellX, CellZ, Seed, Epoch, &Placed,
                             &Candidate)) {
      Placed = ResolveCandidateFresh(CellX, CellZ, Seed, Cache, &Candidate);
      SharedCandidateStore(Slot, CellX, CellZ, Seed, Epoch, Placed,
                           &Candidate);
    }
    *Entry = (CandidateMemoEntry){.CellX = CellX,
                                  .CellZ = CellZ,
                                  .Seed = Seed,
                                  .Epoch = Epoch,
                                  .Placed = Placed,
                                  .Candidate = Candidate};
  }
  *Out = Entry->Candidate;
  return Entry->Placed;
}

bool ResolveStructureAt(int WorldX, int WorldZ, uint64_t Seed, int *OutBiomeId,
                        const char **OutPrefabName) {
  StructureCandidate Candidate;
  if (!ResolveCandidate(FloorDiv(WorldX, GRID_CELL_SIZE),
                        FloorDiv(WorldZ, GRID_CELL_SIZE), Seed, NULL,
                        &Candidate)) {
    return false;
  }
  *OutBiomeId = Candidate.BiomeId;
  *OutPrefabName = Candidate.Structure->Name;
  return true;
}

int FeatureTerrainTop(int WorldX, int WorldZ, uint64_t Seed) {
  return CachedTerrainTop(WorldX, WorldZ, Seed, NULL, NULL);
}

bool FeatureCellPlacement(int CellX, int CellZ, uint64_t Seed,
                          FeaturePlacement *Out) {
  StructureCandidate Candidate;
  if (!ResolveCandidate(CellX, CellZ, Seed, NULL, &Candidate)) {
    return false;
  }
  *Out = (FeaturePlacement){
      .WorldX = Candidate.WorldX,
      .WorldZ = Candidate.WorldZ,
      .Surface = Candidate.Surface,
      .Orientation = FeatureOrientation(Candidate.Structure, Candidate.WorldX,
                                        Candidate.WorldZ, Seed),
      .Structure = Candidate.Structure};
  return true;
}

bool FindDisplacedStructureAnchor(int CellRadius, int MinGap, uint64_t Seed,
                                  int *OutX, int *OutY, int *OutZ) {
  for (int CellX = -CellRadius; CellX <= CellRadius; CellX++) {
    for (int CellZ = -CellRadius; CellZ <= CellRadius; CellZ++) {
      StructureCandidate Candidate;
      if (!ResolveCandidate(CellX, CellZ, Seed, NULL, &Candidate)) {
        continue;
      }
      int Preliminary =
          GetPreliminarySurface(Candidate.WorldX, Candidate.WorldZ, Seed);
      if (abs(Candidate.Surface - Preliminary) < MinGap) {
        continue;
      }
      *OutX = Candidate.WorldX;
      *OutY = Candidate.Surface + 1;
      *OutZ = Candidate.WorldZ;
      return true;
    }
  }
  return false;
}

bool FindStructureAnchor(int CellRadius, uint64_t Seed, int *OutX, int *OutY,
                         int *OutZ) {
  for (int CellX = -CellRadius; CellX <= CellRadius; CellX++) {
    for (int CellZ = -CellRadius; CellZ <= CellRadius; CellZ++) {
      StructureCandidate Candidate;
      if (!ResolveCandidate(CellX, CellZ, Seed, NULL, &Candidate)) {
        continue;
      }
      *OutX = Candidate.WorldX;
      *OutY = Candidate.Surface + 1;
      *OutZ = Candidate.WorldZ;
      return true;
    }
  }
  return false;
}

bool FindStructureByName(const char *PrefabName, int StartX, int StartZ,
                         int MaxRadius, uint64_t Seed, int *OutX, int *OutY,
                         int *OutZ, float *OutDistance) {
  if (PrefabName == NULL || PrefabName[0] == '\0') {
    return false;
  }

  int TargetPrefabIdx = -1;
  const Prefab *TargetPrefab = NULL;

  int LoadedPrefabs = GetLoadedPrefabsCount();
  for (int Idx = 0; Idx < LoadedPrefabs; Idx++) {
    const Prefab *P = GetPrefabByIndex(Idx);
    if (P != NULL && NameMatchesExact(P->Name, PrefabName)) {
      TargetPrefabIdx = Idx;
      TargetPrefab = P;
      break;
    }
  }
  if (TargetPrefabIdx == -1) {
    for (int Idx = 0; Idx < LoadedPrefabs; Idx++) {
      const Prefab *P = GetPrefabByIndex(Idx);
      if (P != NULL && NameMatchesPrefix(P->Name, PrefabName)) {
        TargetPrefabIdx = Idx;
        TargetPrefab = P;
        break;
      }
    }
  }

  if (TargetPrefab == NULL || TargetPrefabIdx == -1) {
    return false;
  }

  bool SpawnsInAnyBiome = false;
  int LoadedBiomes = GetLoadedBiomesCount();
  for (int BIdx = 0; BIdx < LoadedBiomes; BIdx++) {
    const BiomeType *B = GetBiomeDef(BIdx);
    if (B == NULL) {
      continue;
    }
    for (int SIdx = 0; SIdx < B->StructureCount; SIdx++) {
      if (B->Structures[SIdx].PrefabIndex == TargetPrefabIdx) {
        SpawnsInAnyBiome = true;
        break;
      }
    }
    if (SpawnsInAnyBiome) {
      break;
    }
  }

  if (!SpawnsInAnyBiome) {
    return false;
  }

  int CenterCellX = FloorDiv(StartX, GRID_CELL_SIZE);
  int CenterCellZ = FloorDiv(StartZ, GRID_CELL_SIZE);
  int MaxCellRadius = MaxRadius / GRID_CELL_SIZE;
  if (MaxCellRadius < 1) {
    MaxCellRadius = 1;
  }

  const int MAX_EVALUATIONS = 50000;
  int Evaluations = 0;

  const float INITIAL_SEARCH_DISTANCE = 1.0e9F;
  bool Found = false;
  float BestDist = INITIAL_SEARCH_DISTANCE;
  int BestX = 0;
  int BestY = 0;
  int BestZ = 0;

  for (int Ring = 0; Ring <= MaxCellRadius; Ring++) {
    if (Ring == 0) {
      StructureCandidate Candidate;
      if (ResolveCandidate(CenterCellX, CenterCellZ, Seed, NULL, &Candidate) &&
          Candidate.Structure == TargetPrefab) {
        float Dx = (float)(Candidate.WorldX - StartX);
        float Dz = (float)(Candidate.WorldZ - StartZ);
        Found = true;
        BestDist = sqrtf((Dx * Dx) + (Dz * Dz));
        BestX = Candidate.WorldX;
        BestY = Candidate.Surface + 1;
        BestZ = Candidate.WorldZ;
        break;
      }
      continue;
    }

    int Side = 2 * Ring;
    int CellX = CenterCellX - Ring;
    int CellZ = CenterCellZ - Ring;
    const int STEP_X[4] = {1, 0, -1, 0};
    const int STEP_Z[4] = {0, 1, 0, -1};

    for (int Edge = 0; Edge < 4; Edge++) {
      for (int StepIdx = 0; StepIdx < Side; StepIdx++) {
        if (++Evaluations > MAX_EVALUATIONS) {
          goto ExitPrefabSearch;
        }

        StructureCandidate Candidate;
        if (ResolveCandidate(CellX, CellZ, Seed, NULL, &Candidate) &&
            Candidate.Structure == TargetPrefab) {
          float Dx = (float)(Candidate.WorldX - StartX);
          float Dz = (float)(Candidate.WorldZ - StartZ);
          float Dist = sqrtf((Dx * Dx) + (Dz * Dz));
          if (!Found || Dist < BestDist) {
            Found = true;
            BestDist = Dist;
            BestX = Candidate.WorldX;
            BestY = Candidate.Surface + 1;
            BestZ = Candidate.WorldZ;
          }
        }

        CellX += STEP_X[Edge];
        CellZ += STEP_Z[Edge];
      }
    }

    if (Found) {
      break;
    }
  }

ExitPrefabSearch:
  if (Found) {
    if (OutX != NULL) {
      *OutX = BestX;
    }
    if (OutY != NULL) {
      *OutY = BestY;
    }
    if (OutZ != NULL) {
      *OutZ = BestZ;
    }
    if (OutDistance != NULL) {
      *OutDistance = BestDist;
    }
    return true;
  }
  return false;
}

// Salts keep the flora draws independent of the tree grid and of each other, so
// a column's existence roll and its kind roll do not correlate.
#define FLORA_EXIST_SALT 0xF10A0DEC0DE00001ULL
#define FLORA_KIND_SALT 0xF10A0DEC0DE00002ULL
#define UNDERWATER_FLORA_EXIST_SALT 0xF10A0DEC0DE00003ULL
#define UNDERWATER_FLORA_KIND_SALT 0xF10A0DEC0DE00004ULL

static bool FloraGrowsIn(const BiomeFloraEntry *Entry, FloraZone Zone) {
  return Zone == FLORA_ZONE_ANY || Entry->Zone == FLORA_ZONE_ANY ||
         Entry->Zone == Zone;
}

// Pick a flora kind of Zone from the biome's weighted set using a hash draw.
// Assumes FloraZoneWeight[Zone] > 0.
static const BiomeFloraEntry *PickFlora(const BiomeType *Biome, FloraZone Zone,
                                        uint64_t Hash) {
  int Count = Biome->FloraCount;
  if (Count > MAX_BIOME_FLORA) {
    Count = MAX_BIOME_FLORA;
  }
  int Roll = (int)(Hash % (uint64_t)Biome->FloraZoneWeight[Zone]);
  const BiomeFloraEntry *Last = &Biome->Flora[0];
  for (int Idx = 0; Idx < Count; Idx++) {
    const BiomeFloraEntry *Entry = &Biome->Flora[Idx];
    if (!FloraGrowsIn(Entry, Zone)) {
      continue;
    }
    Last = Entry;
    Roll -= Entry->Weight;
    if (Roll < 0) {
      return Entry;
    }
  }
  return Last;
}

static float FloraLerp(float From, float To, float Fraction) {
  return From + ((To - From) * Fraction);
}

FloraZone FeatureFloraZone(const BiomeType *Biome, const ColumnEntry *Column,
                           FloraFoliage *Foliage, int ChunkX, int ChunkZ,
                           int Lx, int Lz) {
  if (!Biome->HasForest) {
    return FLORA_ZONE_ANY;
  }
  uint64_t Seed = GetWorldSeed();
  if (!Foliage->Ready) {
    for (int Gx = 0; Gx < FLORA_GRID; Gx++) {
      for (int Gz = 0; Gz < FLORA_GRID; Gz++) {
        Foliage->Foliage[Gx][Gz] =
            SurfaceFoliage((ChunkX * CHUNK_SIZE) + (Gx * SHAPE_LATTICE_STEP),
                           (ChunkZ * CHUNK_SIZE) + (Gz * SHAPE_LATTICE_STEP),
                           Seed);
      }
    }
    Foliage->Ready = true;
  }
  int Cx = Lx / SHAPE_LATTICE_STEP;
  int Cz = Lz / SHAPE_LATTICE_STEP;
  float Fx = (float)(Lx % SHAPE_LATTICE_STEP) / (float)SHAPE_LATTICE_STEP;
  float Fz = (float)(Lz % SHAPE_LATTICE_STEP) / (float)SHAPE_LATTICE_STEP;
  float Corners[2][2][2];
  for (int Dx = 0; Dx < 2; Dx++) {
    for (int Dz = 0; Dz < 2; Dz++) {
      Corners[0][Dx][Dz] = Foliage->Foliage[Cx + Dx][Cz + Dz];
      Corners[1][Dx][Dz] = Column->SurfaceCorners[Cx + Dx][Cz + Dz].Mountain;
    }
  }
  float Value[2];
  for (int Kind = 0; Kind < 2; Kind++) {
    float Near = FloraLerp(Corners[Kind][0][0], Corners[Kind][1][0], Fx);
    float Far = FloraLerp(Corners[Kind][0][1], Corners[Kind][1][1], Fx);
    Value[Kind] = FloraLerp(Near, Far, Fz);
  }
  return SurfaceFloraZone(Biome, Value[0], Value[1]);
}

// Writes the flora kind Entry above the ground at Ly of the cube: its top half
// too when the cube has air for it, else its fallback.
static void GrowFlora(Chunk *ChunkVal, int Lx, int Ly, int Lz,
                      const BiomeFloraEntry *Entry) {
  int Block = Entry->BlockId;
  if (Entry->TopId >= 0) {
    if (Ly + 2 < CHUNK_SIZE && ChunkGetLocal(ChunkVal, Lx, Ly + 2, Lz) == 0) {
      (*ChunkVal->Blocks)[Lx][Ly + 2][Lz] = (BlockID)Entry->TopId;
      ChunkVal->SolidBlockCount++;
    } else {
      Block = Entry->FallbackId;
    }
  }
  if (Block >= 0) {
    (*ChunkVal->Blocks)[Lx][Ly + 1][Lz] = (BlockID)Block;
    ChunkVal->SolidBlockCount++;
  }
}

// The highest underwater flora density among the cube's biome cells, 0 when
// none grows underwater flora.
static float CubeUnderwaterDensity(const Chunk *ChunkVal) {
  float Max = 0.0F;
  for (int Cx = 0; Cx < CHUNK_SIZE; Cx += BIOME_CELL_SIZE) {
    for (int Cy = 0; Cy < CHUNK_SIZE; Cy += BIOME_CELL_SIZE) {
      for (int Cz = 0; Cz < CHUNK_SIZE; Cz += BIOME_CELL_SIZE) {
        const BiomeType *Biome =
            GetBiomeDef(GetChunkBiomeAtLocal(ChunkVal, Cx, Cy, Cz));
        if (Biome->UnderwaterFloraCount > 0 &&
            Biome->UnderwaterFloraDensity > Max) {
          Max = Biome->UnderwaterFloraDensity;
        }
      }
    }
  }
  return Max;
}

static const BiomeFloraEntry *PickUnderwaterFlora(const BiomeType *Biome,
                                                  uint64_t Hash) {
  int Count = (Biome->UnderwaterFloraCount < MAX_BIOME_FLORA)
                  ? Biome->UnderwaterFloraCount
                  : MAX_BIOME_FLORA;
  int Roll = (int)(Hash % (uint64_t)Biome->UnderwaterFloraTotalWeight);
  for (int Idx = 0; Idx < Count - 1; Idx++) {
    Roll -= Biome->UnderwaterFlora[Idx].Weight;
    if (Roll < 0) {
      return &Biome->UnderwaterFlora[Idx];
    }
  }
  return &Biome->UnderwaterFlora[Count - 1];
}

// Submerged flora in the water cell above the floor: the highest non-water
// block below the water of a column, with at least the biome's minimum depth
// of water over it, that is its surface, underwater or patch block. The
// plant takes the water's cell, so no air is ever opened.
static void PlaceUnderwaterFlora(Chunk *ChunkVal, const ColumnEntry *Column,
                                 uint64_t Seed) {
  const uint64_t MASK16 = 0xFFFFULL;
  const float DENSITY_SCALE = 65536.0F;
  int BaseY = ChunkVal->ChunkY * CHUNK_SIZE;
  // The highest plant cell keeps a water block above it, so a plant needs a
  // water level at least two blocks above the cube's base.
  if (Column->MaxWater - BaseY - 1 < 1) {
    return;
  }
  // A column's existence roll above the cube's highest density can pass in
  // no biome cell, so it is rejected before its floor is searched.
  float MaxDensity = CubeUnderwaterDensity(ChunkVal);
  if (MaxDensity <= 0.0F) {
    return;
  }
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      int WaterLevel = ColumnEntryWaterLevel(Column, Lx, Lz);
      int High = WaterLevel - BaseY - 1;
      if (High < 1) {
        continue;
      }
      High = (High < CHUNK_SIZE - 1) ? High : CHUNK_SIZE - 1;
      if (ChunkGetLocal(ChunkVal, Lx, High, Lz) != Water) {
        continue;
      }
      int WorldX = (ChunkVal->ChunkX * CHUNK_SIZE) + Lx;
      int WorldZ = (ChunkVal->ChunkZ * CHUNK_SIZE) + Lz;
      uint64_t ExistHash =
          HashCell(WorldX, WorldZ, Seed ^ UNDERWATER_FLORA_EXIST_SALT);
      float Roll = (float)(ExistHash & MASK16) / DENSITY_SCALE;
      if (Roll >= MaxDensity) {
        continue;
      }
      int Floor = High - 1;
      while (Floor >= 0 && ChunkGetLocal(ChunkVal, Lx, Floor, Lz) == Water) {
        Floor--;
      }
      if (Floor < 0) {
        continue;
      }
      const BiomeType *Biome =
          GetBiomeDef(GetChunkBiomeAtLocal(ChunkVal, Lx, Floor, Lz));
      BlockID Ground = ChunkGetLocal(ChunkVal, Lx, Floor, Lz);
      if (Biome->UnderwaterFloraCount == 0 ||
          WaterLevel - (BaseY + Floor) < Biome->UnderwaterFloraMinDepth ||
          (Ground != (BlockID)Biome->SurfaceBlockId &&
           Ground != (BlockID)Biome->UnderwaterBlockId &&
           !SurfaceIsPatchBlock(Biome, Ground))) {
        continue;
      }
      if (Roll >= Biome->UnderwaterFloraDensity) {
        continue;
      }
      const BiomeFloraEntry *Flora = PickUnderwaterFlora(
          Biome, HashCell(WorldX, WorldZ, Seed ^ UNDERWATER_FLORA_KIND_SALT));
      (*ChunkVal->Blocks)[Lx][Floor + 1][Lz] = (BlockID)Flora->BlockId;
    }
  }
}

void PlaceChunkFlora(Chunk *ChunkVal, const ColumnEntry *Column) {
  // Uniform cubes hold no surface block with air or water above it inside the
  // cube.
  if (ChunkVal->Blocks == (DenseBlockBuffer *)0) {
    return;
  }
  uint64_t Seed = GetWorldSeed();
  const uint64_t MASK16 = 0xFFFFULL;
  const float DENSITY_SCALE = 65536.0F;
  PlaceUnderwaterFlora(ChunkVal, Column, Seed);

  // An all-air or all-solid cube holds no surface with air above it, and a
  // cube wholly at or below the water level of every column grows nothing.
  int BaseY = ChunkVal->ChunkY * CHUNK_SIZE;
  if (ChunkVal->SolidBlockCount == 0 ||
      ChunkVal->SolidBlockCount == (int)CHUNK_VOLUME ||
      BaseY + CHUNK_SIZE - 1 <= Column->MinWater) {
    return;
  }

  FloraFoliage Foliage = {.Ready = false};
  for (int Lx = 0; Lx < CHUNK_SIZE; Lx++) {
    for (int Lz = 0; Lz < CHUNK_SIZE; Lz++) {
      // The highest block of the biome's surface or patch block with air above
      // it, both inside this cube; the flora voxel above the top row would
      // belong to the cube above, which this pass cannot write.
      int WaterLevel = ColumnEntryWaterLevel(Column, Lx, Lz);
      for (int Ly = CHUNK_SIZE - 2; Ly >= 0; Ly--) {
        if (BaseY + Ly <= WaterLevel) {
          break;
        }
        BlockID Ground = ChunkGetLocal(ChunkVal, Lx, Ly, Lz);
        if (Ground == 0 || ChunkGetLocal(ChunkVal, Lx, Ly + 1, Lz) != 0) {
          continue;
        }
        const BiomeType *Biome =
            GetBiomeDef(GetChunkBiomeAtLocal(ChunkVal, Lx, Ly, Lz));
        if ((Ground != (BlockID)Biome->SurfaceBlockId &&
             !SurfaceIsPatchBlock(Biome, Ground)) ||
            strcmp(Biome->Family, "underground") == 0) {
          continue;
        }
        if (Biome->FloraCount > 0 && Biome->FloraTotalWeight > 0) {
          FloraZone Zone =
              FeatureFloraZone(Biome, Column, &Foliage, ChunkVal->ChunkX,
                               ChunkVal->ChunkZ, Lx, Lz);
          int WorldX = (ChunkVal->ChunkX * CHUNK_SIZE) + Lx;
          int WorldZ = (ChunkVal->ChunkZ * CHUNK_SIZE) + Lz;
          uint64_t ExistHash = HashCell(WorldX, WorldZ, Seed ^ FLORA_EXIST_SALT);
          float Roll = (float)(ExistHash & MASK16) / DENSITY_SCALE;
          if (Biome->FloraZoneWeight[Zone] > 0 &&
              Roll < Biome->FloraZoneDensity[Zone]) {
            uint64_t KindHash =
                HashCell(WorldX, WorldZ, Seed ^ FLORA_KIND_SALT);
            GrowFlora(ChunkVal, Lx, Ly, Lz, PickFlora(Biome, Zone, KindHash));
          }
        }
        break;
      }
    }
  }
}
