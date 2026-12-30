#include "server/lod_gen_selftest.h"

#include "core/log.h"
#include "persistence/world_save.h"
#include "platform/os_time.h"
#include "world/biome.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/feature.h"
#include "world/lod/lod_canopy.h"
#include "world/lod/lod_downsample.h"
#include "world/lod/lod_gen.h"
#include "world/lod/lod_store.h"
#include "world/surface.h"
#include "world/terrain_density.h"
#include "world/worldgen_column_cache.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  // Lattice probe check: LATTICE_SIDE^2 columns, LATTICE_SPACING blocks apart.
  LATTICE_SIDE = 64,
  LATTICE_SPACING = 116,
  // Columns per level of the determinism and timing pass.
  COLUMNS_PER_LEVEL = 4,
  // Agreement regions: one level-3 column (8 x 8 chunks) each.
  REGION_CHUNKS = 8,
  REGION_COUNT = 3,
  REGION_OFFSET = 5120,
  // Chunk rows kept above and below the region's terrain, so trees and the
  // floor of the lowest valley are all ingested.
  REGION_MARGIN_BLOCKS = 40,
  AGREEMENT_LEVELS = 3,
  // Voxels compared around each column's surface.
  BAND_VOXELS = 2,
  // Chunks per region axis as a shift: one level-3 section.
  REGION_SHIFT = 7,
  // Level-1 section of the synthetic-only precedence case, and its first chunk.
  SYNTH_SECTION = 5,
  SYNTH_CHUNK = SYNTH_SECTION * 2,
  OCTANTS = 8,
  PERCENT = 100,
  CHECK_TEXT_CHARS = 160,
  // Canopy check: how far from spawn to look for a forest and an open sea,
  // and how far past the biome's nearest edge to step into it. The biome
  // search reaches about 1.6k blocks, while an open sea can lie further from
  // a spawn inside a continent, so the search restarts from macro positions
  // (CANOPY_MACRO_STEP apart, out to CANOPY_MACRO_RINGS rings) on the right
  // side of the coast.
  CANOPY_SEARCH_RADIUS = 8192,
  CANOPY_INSET_BLOCKS = 96,
  CANOPY_MACRO_STEP = 1024,
  CANOPY_MACRO_RINGS = 16,
  CANOPY_MACRO_RADIUS = 1024,
  // Blocks above a column's top that hold the tallest canopy.
  CANOPY_BAND_BLOCKS = 24,
  // Levels the generator stamps tree by tree; beyond, it tints top voxels.
  CANOPY_STAMPED_LEVELS = 3,
  // Levels whose whole column over a deep ocean holds no land.
  OPEN_SEA_LEVELS = 2,
  // Synthetic light: full, the floor a canopy shades down to, the tinted
  // canopy top of the coarse levels, and how deep water reads as dark.
  LIGHT_FULL = 15,
  CANOPY_SHADE_FLOOR = 5,
  TINTED_TOP_LIGHT = 14,
  DARK_WATER_BLOCKS = 8
};

#define FNV_OFFSET 0xCBF29CE484222325ULL
#define FNV_PRIME 0x100000001B3ULL
#define SEED_SALT 0x5DEECE66DULL
#define MICROS_PER_SECOND 1000000.0

// Minimum agreement per level (index 0 unused). Against the downsampled real
// terrain (no trees): class of every voxel in the band around the surface,
// exact and +-1 voxel column height, and the top voxel's block where the
// heights agree. Against the real chunks with trees and flora: class of every
// voxel in the band (synthetic canopies included), exact column height and the
// overlap of the leaf voxels over each column (intersection over union, in the
// canopy band).
//
// They are measured on the regions around the spawn, so they follow the
// terrain there and are recorded per generator version; a version without an
// entry fails instead of being judged against another world's numbers.
typedef struct {
  int Version;
  double Occupancy[AGREEMENT_LEVELS + 1];
  double TopExact[AGREEMENT_LEVELS + 1];
  double TopNear[AGREEMENT_LEVELS + 1];
  double Surface[AGREEMENT_LEVELS + 1];
  double TreeOccupancy[AGREEMENT_LEVELS + 1];
  double CanopyIou[AGREEMENT_LEVELS + 1];
} AgreementMinimums;

static const AgreementMinimums AGREEMENT_MINIMUMS[] = {
    {.Version = 6,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 88.0, 82.0},
     .TreeOccupancy = {0.0, 98.0, 96.5, 96.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // The spawn sits inland on a mountainous continent, where surface blocks
    // and tree cover agree less than on the version 6 lowland spawn. Measured
    // L1/L2/L3: surface 91.0/87.8/80.0, tree occupancy 98.0/96.2/94.7.
    {.Version = 7,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.5, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Islands and coast detail leave the spawn regions as they were: measured
    // L1/L2/L3 surface 91.1/87.6/79.8, tree occupancy 98.0/96.2/94.7.
    {.Version = 8,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.5, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Relief v2 leaves the spawn on forested lowland: surface blocks agree far
    // better and the denser forest lowers tree occupancy a little. Measured
    // L1/L2/L3: surface 99.7/99.6/99.3, tree occupancy 97.4/96.7/96.2.
    {.Version = 9,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Relief gullies (B2b) leave the spawn lowland as it was.
    {.Version = 10,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Rivers (B3a) cross the spawn lowland in valleys of their own.
    {.Version = 11,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Lakes (B3b) fill hollows of the spawn lowland.
    {.Version = 12,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Climate v2 (B4a) re-keys the spawn biomes.
    {.Version = 13,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Lake shores follow the terrain, leaving dry ground in a lake's cell as
    // land.
    {.Version = 14,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Climate share tuning (B4b-1) moves the snow and forest borders.
    {.Version = 15,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // The 11 sub-biomes of B4b-2 change palettes and tree sets, not terrain.
    {.Version = 16,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 88.0, 86.0, 78.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // The surface rules (B5a) put soil depth, rock, snow, shores and patches
    // on the palette; the LOD reads the same rules on one block column per
    // voxel column, so the per-block dithers and slope cost some surface
    // agreement (measured 98.3 / 96.9 / 95.2%, version 16 99.5 / 99.3 / 98.7%).
    {.Version = 17,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 94.0, 92.0, 88.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // The foliage field (B5b) grows forest patches of larger crowns: twice the
    // leaf voxels around the spawn, canopy IoU 84.5 / 90.3 / 79.7% (version 17
    // 81.7 / 87.2 / 75.9%), surface as in version 17.
    {.Version = 18,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 94.0, 92.0, 88.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Signature trees and ground cover (B5c): new crowns through the prefab
    // envelopes, plants above the ground; minimums as in version 18.
    {.Version = 19,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 94.0, 92.0, 88.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 50.0, 40.0, 25.0}},
    // Coral reefs (B5d): mixed reef floors, coral heads and submerged plants
    // under water; minimums as in version 19. Canopies since crowns are thinned
    // and stamped in their prefabs' own shape: measured L1/L2/L3 97.3/92.8/83.3.
    {.Version = 20,
     .Occupancy = {0.0, 95.0, 95.0, 95.0},
     .TopExact = {0.0, 95.0, 95.0, 90.0},
     .TopNear = {0.0, 98.0, 98.0, 98.0},
     .Surface = {0.0, 94.0, 92.0, 88.0},
     .TreeOccupancy = {0.0, 97.0, 95.5, 94.0},
     .CanopyIou = {0.0, 90.0, 60.0, 60.0}},
};

static const AgreementMinimums *FindAgreementMinimums(void) {
  for (size_t Idx = 0;
       Idx < sizeof(AGREEMENT_MINIMUMS) / sizeof(AGREEMENT_MINIMUMS[0]); Idx++) {
    if (AGREEMENT_MINIMUMS[Idx].Version == WORLDGEN_VERSION) {
      return &AGREEMENT_MINIMUMS[Idx];
    }
  }
  return NULL;
}
// Present parent octants whose child section the child level also emits.
static const double MIN_HIERARCHY = 98.0;

static bool Check(bool Condition, const char *What) {
  if (!Condition) {
    LogError("LOD_TEST: FAIL %s", What);
  }
  return Condition;
}

typedef struct {
  int Count;
  int Y[LOD_GEN_MAX_SECTIONS];
  uint64_t Present[LOD_GEN_MAX_SECTIONS];
  LodVoxel *Voxels;
  LodGenResult Result;
} Collected;

static void CollectSection(void *User, int SectionY,
                           const LodVoxel Voxels[LOD_SECTION_VOLUME],
                           uint64_t PresentCells) {
  Collected *Out = (Collected *)User;
  if (Out->Count >= LOD_GEN_MAX_SECTIONS) {
    return;
  }
  memcpy(Out->Voxels + ((size_t)Out->Count * LOD_SECTION_VOLUME), Voxels,
         sizeof(LodVoxel) * LOD_SECTION_VOLUME);
  Out->Y[Out->Count] = SectionY;
  Out->Present[Out->Count] = PresentCells;
  Out->Count++;
}

static bool CollectedInit(Collected *Out) {
  *Out = (Collected){0};
  Out->Voxels = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME *
                                   (size_t)LOD_GEN_MAX_SECTIONS);
  return Out->Voxels != NULL;
}

static void Generate(LodGenScratch *Scratch, Collected *Out, int Level, int X,
                     int Z, uint64_t Seed) {
  Out->Count = 0;
  LodGenerateColumn(Scratch, Level, X, Z, Seed, CollectSection, Out, &Out->Result);
}

static int FindCollected(const Collected *In, int SectionY) {
  for (int Idx = 0; Idx < In->Count; Idx++) {
    if (In->Y[Idx] == SectionY) {
      return Idx;
    }
  }
  return -1;
}

// The synthetic voxel at absolute voxel height Voxel of column (I, K); false
// when the generator left that height out (below its range).
static bool CollectedVoxel(const Collected *In, int I, int Voxel, int K,
                           LodVoxel *Out) {
  int SectionY = LodFloorShift(Voxel, 4);
  int Found = FindCollected(In, SectionY);
  if (Found >= 0) {
    *Out = In->Voxels[((size_t)Found * LOD_SECTION_VOLUME) +
                      (size_t)LodVoxelIndex(I, Voxel - (SectionY * LOD_SECTION_SIZE), K)];
    return true;
  }
  *Out = LOD_VOXEL_AIR;
  return SectionY > In->Result.LastY ||
         (SectionY >= In->Result.FirstY && SectionY <= In->Result.LastY);
}

static uint64_t HashWord(uint64_t Hash, uint64_t Value) {
  return (Hash ^ Value) * FNV_PRIME;
}

static uint64_t HashCollected(const Collected *In, int Level, int X, int Z) {
  uint64_t Hash = FNV_OFFSET;
  Hash = HashWord(Hash, (uint64_t)(uint32_t)Level);
  Hash = HashWord(Hash, (uint64_t)(uint32_t)X);
  Hash = HashWord(Hash, (uint64_t)(uint32_t)Z);
  for (int Idx = 0; Idx < In->Count; Idx++) {
    Hash = HashWord(Hash, (uint64_t)(uint32_t)In->Y[Idx]);
    Hash = HashWord(Hash, In->Present[Idx]);
    const LodVoxel *Voxels = In->Voxels + ((size_t)Idx * LOD_SECTION_VOLUME);
    for (int Voxel = 0; Voxel < LOD_SECTION_VOLUME; Voxel++) {
      Hash = HashWord(Hash, Voxels[Voxel]);
    }
  }
  return Hash;
}

// --- lattice probe -----------------------------------------------------------

static bool TestLatticeTop(uint64_t Seed, int CentreX, int CentreZ) {
  int Mismatches = 0;
  double FastSeconds = 0.0;
  double SlowSeconds = 0.0;
  int BaseX = LodFloorShift(CentreX, 2) * 4;
  int BaseZ = LodFloorShift(CentreZ, 2) * 4;
  int Count = LATTICE_SIDE * LATTICE_SIDE;
  int *Fast = (int *)malloc(sizeof(int) * (size_t)Count);
  if (!Check(Fast != NULL, "lattice probe scratch allocation")) {
    return false;
  }
  // Two passes rather than interleaved calls: the column shapes are memoised
  // per thread, so the second probe of a column would get them for free.
  for (int Pass = 0; Pass < 2; Pass++) {
    double Start = OsGetTimeSeconds();
    for (int Idx = 0; Idx < Count; Idx++) {
      int X = BaseX + (((Idx / LATTICE_SIDE) - (LATTICE_SIDE / 2)) * LATTICE_SPACING);
      int Z = BaseZ + (((Idx % LATTICE_SIDE) - (LATTICE_SIDE / 2)) * LATTICE_SPACING);
      if (Pass == 0) {
        Fast[Idx] = GetTerrainTopOnLattice(X, Z, Seed);
      } else if (GetTerrainTop(X, Z, Seed) != Fast[Idx]) {
        Mismatches++;
      }
    }
    double Elapsed = OsGetTimeSeconds() - Start;
    if (Pass == 0) {
      FastSeconds = Elapsed;
    } else {
      SlowSeconds = Elapsed;
    }
  }
  free(Fast);
  LogInfo("LOD_TEST: ok lattice terrain top equals GetTerrainTop on %d/%d "
          "columns, %.2f us vs %.2f us per column",
          Count - Mismatches, Count, FastSeconds * MICROS_PER_SECOND / Count,
          SlowSeconds * MICROS_PER_SECOND / Count);
  return Check(Mismatches == 0, "lattice terrain top matches GetTerrainTop");
}

// --- determinism and cost ----------------------------------------------------

typedef struct {
  int Level;
  int X;
  int Z;
} ColumnRef;

// Column Idx of the determinism and cost pass: COLUMNS_PER_LEVEL per level
// around the spawn, level 1 first.
static ColumnRef SpawnColumn(const SpawnPoint *Spawn, int Idx) {
  static const int OFFSETS[COLUMNS_PER_LEVEL][2] = {{0, 0}, {1, 0}, {-2, 1}, {3, -3}};
  int Level = 1 + (Idx / COLUMNS_PER_LEVEL);
  int Offset = Idx % COLUMNS_PER_LEVEL;
  int Shift = 4 + Level;
  return (ColumnRef){.Level = Level,
                     .X = LodFloorShift(Spawn->X, Shift) + OFFSETS[Offset][0],
                     .Z = LodFloorShift(Spawn->Z, Shift) + OFFSETS[Offset][1]};
}

static bool TestDeterminism(LodGenScratch *Scratch, Collected *Work,
                            const SpawnPoint *Spawn, uint64_t Seed) {
  enum { COUNT = LOD_MAX_LEVEL * COLUMNS_PER_LEVEL };
  uint64_t First[COUNT];
  int Count = COUNT;
  double LevelSeconds[LOD_MAX_LEVEL + 1] = {0};
  int LevelSections[LOD_MAX_LEVEL + 1] = {0};
  int LevelSamples[LOD_MAX_LEVEL + 1] = {0};
  uint64_t Combined = FNV_OFFSET;
  for (int Idx = 0; Idx < Count; Idx++) {
    ColumnRef Column = SpawnColumn(Spawn, Idx);
    const ColumnRef *Ref = &Column;
    double Start = OsGetTimeSeconds();
    Generate(Scratch, Work, Ref->Level, Ref->X, Ref->Z, Seed);
    LevelSeconds[Ref->Level] += OsGetTimeSeconds() - Start;
    LevelSections[Ref->Level] += Work->Count;
    LevelSamples[Ref->Level] += Work->Result.TopSamples + Work->Result.BiomeSamples;
    First[Idx] = HashCollected(Work, Ref->Level, Ref->X, Ref->Z);
    Combined = HashWord(Combined, First[Idx]);
  }
  bool Same = true;
  for (int Idx = Count - 1; Idx >= 0; Idx--) {
    ColumnRef Column = SpawnColumn(Spawn, Idx);
    const ColumnRef *Ref = &Column;
    Generate(Scratch, Work, Ref->Level, Ref->X, Ref->Z, Seed);
    Same = Same && HashCollected(Work, Ref->Level, Ref->X, Ref->Z) == First[Idx];
  }
  uint64_t Other = FNV_OFFSET;
  for (int Idx = 0; Idx < Count; Idx++) {
    ColumnRef Column = SpawnColumn(Spawn, Idx);
    const ColumnRef *Ref = &Column;
    Generate(Scratch, Work, Ref->Level, Ref->X, Ref->Z, Seed ^ SEED_SALT);
    Other = HashWord(Other, HashCollected(Work, Ref->Level, Ref->X, Ref->Z));
  }
  if (!Check(Same, "generated columns repeat exactly in reverse order") ||
      !Check(Other != Combined, "another seed generates other columns")) {
    return false;
  }
  LogInfo("LOD_TEST: ok synthetic generation deterministic over %d columns "
          "(hash %016llx)",
          Count, (unsigned long long)Combined);
  for (int Level = 1; Level <= LOD_MAX_LEVEL; Level++) {
    double Micros = LevelSeconds[Level] * MICROS_PER_SECOND;
    LogInfo("LOD_TEST: ok gen cost L%d: %.0f us/column, %.0f us/section, %.1f "
            "sections/column, %d samples/column",
            Level, Micros / COLUMNS_PER_LEVEL,
            (LevelSections[Level] > 0) ? Micros / LevelSections[Level] : 0.0,
            (double)LevelSections[Level] / COLUMNS_PER_LEVEL,
            LevelSamples[Level] / COLUMNS_PER_LEVEL);
  }
  return true;
}

// --- parent / child consistency ----------------------------------------------

static uint64_t OctantMask(int Octant) {
  uint64_t Mask = 0;
  int Ox = (Octant & 1) * 2;
  int Oy = ((Octant >> 1) & 1) * 2;
  int Oz = ((Octant >> 2) & 1) * 2;
  for (int Cell = 0; Cell < OCTANTS; Cell++) {
    Mask |= LodCellBit(Ox + (Cell & 1), Oy + ((Cell >> 1) & 1), Oz + ((Cell >> 2) & 1));
  }
  return Mask;
}

static bool TestHierarchy(LodGenScratch *Scratch, Collected *Parent,
                          Collected *Children, const SpawnPoint *Spawn,
                          uint64_t Seed) {
  int Wanted = 0;
  int Found = 0;
  for (int Level = 2; Level <= LOD_MAX_LEVEL; Level++) {
    int X = LodFloorShift(Spawn->X, 4 + Level);
    int Z = LodFloorShift(Spawn->Z, 4 + Level);
    Generate(Scratch, Parent, Level, X, Z, Seed);
    for (int Child = 0; Child < 4; Child++) {
      int Cx = (X * 2) + (Child & 1);
      int Cz = (Z * 2) + (Child >> 1);
      Generate(Scratch, &Children[Child], Level - 1, Cx, Cz, Seed);
    }
    for (int Idx = 0; Idx < Parent->Count; Idx++) {
      for (int Octant = 0; Octant < OCTANTS; Octant++) {
        if ((Parent->Present[Idx] & OctantMask(Octant)) == 0U) {
          continue;
        }
        int Child = (Octant & 1) | (((Octant >> 2) & 1) << 1);
        int ChildY = (Parent->Y[Idx] * 2) + ((Octant >> 1) & 1);
        Wanted++;
        if (FindCollected(&Children[Child], ChildY) >= 0) {
          Found++;
        }
      }
    }
  }
  double Share = (Wanted > 0) ? (double)Found * PERCENT / (double)Wanted : 100.0;
  LogInfo("LOD_TEST: ok %d/%d present parent octants (%.1f%%) have their child "
          "section, levels 2-7 at spawn",
          Found, Wanted, Share);
  return Check(Share >= MIN_HIERARCHY, "present parent octants refine into children");
}

// --- agreement with real chunks ---------------------------------------------

static bool GenerateRealChunk(Chunk *Out, int ChunkX, int ChunkY, int ChunkZ,
                              uint64_t Seed, bool Features) {
  const ColumnEntry *Column = ColumnCacheLookup(
      GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, Seed);
  if (Column == NULL) {
    return false;
  }
  static ColumnEntry SLocal;
  SLocal = *Column;
  Out->ChunkX = ChunkX;
  Out->ChunkY = ChunkY;
  Out->ChunkZ = ChunkZ;
  const TerrainGenOptions OPTIONS = {.AllowClassification = true,
                                     .CountClasses = false,
                                     .DebugDensity = (float *)0,
                                     .CornerRows = (struct CornerRowRing *)0};
  FillChunkBiomeMap(Out, &SLocal);
  (void)GenerateChunkTerrainEx(Out, &SLocal, &OPTIONS);
  if (Features) {
    PlaceChunkFeatures(Out, GetColumnCache(COLUMN_CACHE_MAIN_SLOT), true);
    PlaceChunkFlora(Out, &SLocal);
  }
  return true;
}

static void PatchOfChunk(const Chunk *Source, LodVoxel *Grid, LodPatch8 *Out) {
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        Grid[LodVoxelIndex(X, Y, Z)] = LodCanonicalVoxel(
            ChunkGetLocal(Source, X, Y, Z), GetChunkBiomeAtLocal(Source, X, Y, Z));
      }
    }
  }
  LodDownsampleSection(Grid, 1, Out);
}

typedef struct {
  int ChunkX;
  int ChunkZ;
  int ChunkYMin;
  int ChunkYMax;
} Region;

static Region RegionAround(int BlockX, int BlockZ, uint64_t Seed) {
  int Width = REGION_CHUNKS * CHUNK_SIZE;
  Region Out = {.ChunkX = LodFloorShift(BlockX, REGION_SHIFT) * REGION_CHUNKS,
                .ChunkZ = LodFloorShift(BlockZ, REGION_SHIFT) * REGION_CHUNKS};
  int Low = INT_MAX;
  int High = SEA_LEVEL;
  for (int X = 0; X <= Width; X += 4) {
    for (int Z = 0; Z <= Width; Z += 4) {
      int Top = GetTerrainTopOnLattice((Out.ChunkX * CHUNK_SIZE) + X,
                                       (Out.ChunkZ * CHUNK_SIZE) + Z, Seed);
      Low = (Top < Low) ? Top : Low;
      High = (Top > High) ? Top : High;
    }
  }
  Out.ChunkYMin = LodFloorShift(Low - REGION_MARGIN_BLOCKS, 4);
  Out.ChunkYMax = LodFloorShift(High + REGION_MARGIN_BLOCKS, 4);
  return Out;
}

static bool IngestRegion(LodStore *Store, const Region *R, Chunk *Work,
                         LodVoxel *Grid, uint64_t Seed, bool Features) {
  LodPatch8 Patch;
  for (int Cx = R->ChunkX; Cx < R->ChunkX + REGION_CHUNKS; Cx++) {
    for (int Cz = R->ChunkZ; Cz < R->ChunkZ + REGION_CHUNKS; Cz++) {
      for (int Cy = R->ChunkYMin; Cy <= R->ChunkYMax; Cy++) {
        if (!GenerateRealChunk(Work, Cx, Cy, Cz, Seed, Features)) {
          return false;
        }
        PatchOfChunk(Work, Grid, &Patch);
        if (LodStoreWritePatchDeferred(Store, 1, Cx, Cy, Cz, &Patch,
                                       LOD_ORIGIN_INGESTED) == LOD_WRITE_NO_MEMORY) {
          return false;
        }
      }
    }
  }
  return LodStoreFlush(Store);
}

static LodVoxel RealVoxel(const LodStore *Store, int Level, int X, int Y, int Z) {
  int Sx = LodFloorShift(X, 4);
  int Sy = LodFloorShift(Y, 4);
  int Sz = LodFloorShift(Z, 4);
  const LodSection *Section = LodStoreFind(Store, Level, Sx, Sy, Sz);
  if (Section == NULL) {
    return LOD_VOXEL_AIR;
  }
  return LodSectionGet(Section, X - (Sx * LOD_SECTION_SIZE),
                       Y - (Sy * LOD_SECTION_SIZE), Z - (Sz * LOD_SECTION_SIZE));
}

static LodClass VoxelClass(LodVoxel Voxel) {
  return LodClassifyBlock(LodVoxelBlock(Voxel));
}

// A stamped tree's trunk: opaque like terrain, but standing on it.
static bool IsTrunk(LodVoxel Voxel) {
  int Count = GetLoadedPrefabsCount();
  for (int Idx = 0; Idx < Count; Idx++) {
    const Prefab *Tree = GetPrefabByIndex(Idx);
    if (Tree->Canopy.HasCanopy && LodVoxelBlock(Voxel) == Tree->Canopy.TrunkBlock) {
      return true;
    }
  }
  return false;
}

typedef struct {
  int64_t Columns;
  int64_t TopExact;
  int64_t TopNear;
  int64_t SurfaceSame;
  int64_t Voxels;
  int64_t VoxelsSame;
  // Leaf voxels in the canopy band over each compared column: the real
  // chunks', the generator's and both.
  int64_t RealLeaves;
  int64_t SynLeaves;
  int64_t BothLeaves;
} Agreement;

static double Pct(int64_t Part, int64_t Whole) {
  return (Whole > 0) ? (double)Part * PERCENT / (double)Whole : 0.0;
}

// The highest opaque voxel of a column at or below High, or INT_MIN.
static int RealTop(const LodStore *Store, int Level, int X, int Z, int Low, int High) {
  for (int Y = High; Y >= Low; Y--) {
    if (VoxelClass(RealVoxel(Store, Level, X, Y, Z)) == LOD_CLASS_OPAQUE) {
      return Y;
    }
  }
  return INT_MIN;
}

static int SyntheticTop(const Collected *In, int I, int K, int Low, int High,
                        bool IgnoreTrees) {
  for (int Y = High; Y >= Low; Y--) {
    LodVoxel Voxel = LOD_VOXEL_AIR;
    if (CollectedVoxel(In, I, Y, K, &Voxel) && VoxelClass(Voxel) == LOD_CLASS_OPAQUE &&
        !(IgnoreTrees && IsTrunk(Voxel))) {
      return Y;
    }
  }
  return INT_MIN;
}

// Against bare terrain the synthetic trees have nothing to match: they count
// as the air they stand in, so terrain fidelity is measured on its own.
static LodClass SyntheticClass(LodVoxel Voxel, bool IgnoreTrees) {
  LodClass Class = VoxelClass(Voxel);
  return (IgnoreTrees && (Class == LOD_CLASS_LEAVES || IsTrunk(Voxel))) ? LOD_CLASS_AIR
                                                                      : Class;
}

static void CompareColumn(const LodStore *Store, const Collected *Synth, int Level,
                          int SectionX, int SectionZ, int Low, int High,
                          bool IgnoreTrees, Agreement *Out) {
  int SeaVoxel = LodFloorShift(SEA_LEVEL, Level);
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      int X = (SectionX * LOD_SECTION_SIZE) + I;
      int Z = (SectionZ * LOD_SECTION_SIZE) + K;
      int Real = RealTop(Store, Level, X, Z, Low, High);
      int Syn = SyntheticTop(Synth, I, K, Low, High, IgnoreTrees);
      if (Real == INT_MIN || Syn == INT_MIN || Real == High) {
        continue;
      }
      int Diff = Real - Syn;
      // From level 2 on a crown may stand in the terrain's top voxel. Bare
      // terrain cannot tell; the comparison with trees judges those columns.
      LodVoxel Over = LOD_VOXEL_AIR;
      (void)CollectedVoxel(Synth, I, Syn + 1, K, &Over);
      if (IgnoreTrees && Level > 1 && LodCanopyThinned(Level) && Diff == 1 &&
          VoxelClass(Over) == LOD_CLASS_LEAVES) {
        continue;
      }
      Out->Columns++;
      Out->TopExact += (Diff == 0) ? 1 : 0;
      Out->TopNear += (Diff >= -1 && Diff <= 1) ? 1 : 0;
      if (Diff == 0) {
        LodVoxel SynVoxel = LOD_VOXEL_AIR;
        (void)CollectedVoxel(Synth, I, Syn, K, &SynVoxel);
        Out->SurfaceSame +=
            (LodVoxelBlock(RealVoxel(Store, Level, X, Real, Z)) == LodVoxelBlock(SynVoxel))
                ? 1
                : 0;
      }
      int CanopyHigh = ((Real > Syn) ? Real : Syn) + 1 + (CANOPY_BAND_BLOCKS >> Level);
      CanopyHigh = (CanopyHigh < High) ? CanopyHigh : High;
      for (int Y = ((Real < Syn) ? Real : Syn) + 1; Y <= CanopyHigh; Y++) {
        LodVoxel SynVoxel = LOD_VOXEL_AIR;
        (void)CollectedVoxel(Synth, I, Y, K, &SynVoxel);
        bool RealLeaf = VoxelClass(RealVoxel(Store, Level, X, Y, Z)) == LOD_CLASS_LEAVES;
        bool SynLeaf = VoxelClass(SynVoxel) == LOD_CLASS_LEAVES;
        Out->RealLeaves += RealLeaf ? 1 : 0;
        Out->SynLeaves += SynLeaf ? 1 : 0;
        Out->BothLeaves += (RealLeaf && SynLeaf) ? 1 : 0;
      }
      int BandLow = ((Real < Syn) ? Real : Syn) - BAND_VOXELS;
      int BandHigh = ((Real > Syn) ? Real : Syn);
      BandHigh = ((BandHigh > SeaVoxel) ? BandHigh : SeaVoxel) + BAND_VOXELS;
      BandLow = (BandLow > Low) ? BandLow : Low;
      BandHigh = (BandHigh < High) ? BandHigh : High;
      for (int Y = BandLow; Y <= BandHigh; Y++) {
        LodVoxel SynVoxel = LOD_VOXEL_AIR;
        // The voxel holding the sea level row differs by design: the
        // downsample makes it water, the generator keeps every level's sea
        // surface at the sea level (see lod_gen.h).
        if (Y == SeaVoxel || !CollectedVoxel(Synth, I, Y, K, &SynVoxel)) {
          continue;
        }
        Out->Voxels++;
        Out->VoxelsSame += (VoxelClass(RealVoxel(Store, Level, X, Y, Z)) ==
                            SyntheticClass(SynVoxel, IgnoreTrees))
                               ? 1
                               : 0;
      }
    }
  }
}

static void CompareRegion(const LodStore *Store, LodGenScratch *Scratch,
                          Collected *Synth, const Region *R, uint64_t Seed,
                          bool IgnoreTrees, Agreement Out[AGREEMENT_LEVELS + 1]) {
  for (int Level = 1; Level <= AGREEMENT_LEVELS; Level++) {
    int Step = 1 << Level;
    // Voxels wholly inside the ingested chunk rows, one voxel in from each end
    // so the downsample's exposure test saw real neighbours.
    int Low = LodFloorShift(R->ChunkYMin * CHUNK_SIZE, Level) + 1;
    int High = LodFloorShift((R->ChunkYMax * CHUNK_SIZE) + CHUNK_SIZE - Step, Level) - 1;
    int Columns = REGION_CHUNKS >> Level;
    int BaseX = LodFloorShift(R->ChunkX, Level);
    int BaseZ = LodFloorShift(R->ChunkZ, Level);
    for (int A = 0; A < Columns; A++) {
      for (int B = 0; B < Columns; B++) {
        Generate(Scratch, Synth, Level, BaseX + A, BaseZ + B, Seed);
        CompareColumn(Store, Synth, Level, BaseX + A, BaseZ + B, Low, High,
                      IgnoreTrees, &Out[Level]);
      }
    }
  }
}

static bool MeasureAgreement(LodGenScratch *Scratch, Collected *Synth,
                             const SpawnPoint *Spawn, uint64_t Seed, bool Features,
                             Agreement Out[AGREEMENT_LEVELS + 1]) {
  Chunk *Work = ChunkCreateStandalone();
  LodVoxel *Grid = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME);
  bool Passed = Check(Work != NULL && Grid != NULL, "agreement scratch allocation");
  static const int OFFSETS[REGION_COUNT][2] = {
      {0, 0}, {REGION_OFFSET, 0}, {0, -REGION_OFFSET}};
  for (int Idx = 0; Passed && Idx < REGION_COUNT; Idx++) {
    Region R = RegionAround(Spawn->X + OFFSETS[Idx][0], Spawn->Z + OFFSETS[Idx][1], Seed);
    LodStoreConfig Config;
    LodStoreDefaultConfig(&Config);
    LodStore Store;
    Passed = Check(LodStoreInit(&Store, &Config), "agreement store allocation");
    if (!Passed) {
      break;
    }
    Passed = Check(IngestRegion(&Store, &R, Work, Grid, Seed, Features),
                   "agreement region ingestion");
    if (Passed) {
      CompareRegion(&Store, Scratch, Synth, &R, Seed, !Features, Out);
    }
    LodStoreFree(&Store);
  }
  free(Grid);
  if (Work != NULL) {
    ChunkFreeStandalone(Work);
  }
  return Passed;
}

static bool TestAgreement(LodGenScratch *Scratch, Collected *Synth,
                          const SpawnPoint *Spawn, uint64_t Seed) {
  const AgreementMinimums *Min = FindAgreementMinimums();
  char Missing[CHECK_TEXT_CHARS];
  (void)snprintf(Missing, sizeof(Missing),
                 "agreement minimums recorded for generator version %d",
                 WORLDGEN_VERSION);
  if (!Check(Min != NULL, Missing)) {
    return false;
  }
  Agreement Terrain[AGREEMENT_LEVELS + 1] = {0};
  Agreement Features[AGREEMENT_LEVELS + 1] = {0};
  if (!MeasureAgreement(Scratch, Synth, Spawn, Seed, false, Terrain) ||
      !MeasureAgreement(Scratch, Synth, Spawn, Seed, true, Features)) {
    return false;
  }
  bool Passed = true;
  for (int Level = 1; Level <= AGREEMENT_LEVELS; Level++) {
    const Agreement *T = &Terrain[Level];
    const Agreement *F = &Features[Level];
    double Occupancy = Pct(T->VoxelsSame, T->Voxels);
    double Exact = Pct(T->TopExact, T->Columns);
    double Near = Pct(T->TopNear, T->Columns);
    double Surface = Pct(T->SurfaceSame, T->TopExact);
    LogInfo("LOD_TEST: ok agreement L%d vs real terrain (synthetic leaves as air): "
            "occupancy %.1f%% of %lld voxels, top exact %.1f%% / +-1 %.1f%% of %lld "
            "columns, surface block %.1f%% (minimums %.0f/%.0f/%.0f/%.0f)",
            Level, Occupancy, (long long)T->Voxels, Exact, Near, (long long)T->Columns,
            Surface, Min->Occupancy[Level], Min->TopExact[Level], Min->TopNear[Level],
            Min->Surface[Level]);
    LogInfo("LOD_TEST: ok agreement L%d vs real chunks with trees and flora: "
            "occupancy %.1f%% of %lld voxels, top exact %.1f%% / +-1 %.1f%% of %lld "
            "columns, surface block %.1f%%",
            Level, Pct(F->VoxelsSame, F->Voxels), (long long)F->Voxels,
            Pct(F->TopExact, F->Columns), Pct(F->TopNear, F->Columns),
            (long long)F->Columns, Pct(F->SurfaceSame, F->TopExact));
    LogInfo("LOD_TEST: ok canopy L%d vs real trees: %lld real / %lld synthetic leaf "
            "voxels, %lld shared (recall %.1f%%, precision %.1f%%, IoU %.1f%%)",
            Level, (long long)F->RealLeaves, (long long)F->SynLeaves,
            (long long)F->BothLeaves, Pct(F->BothLeaves, F->RealLeaves),
            Pct(F->BothLeaves, F->SynLeaves),
            Pct(F->BothLeaves, F->RealLeaves + F->SynLeaves - F->BothLeaves));
    char What[CHECK_TEXT_CHARS];
    (void)snprintf(What, sizeof(What), "level %d agreement above its minimums", Level);
    Passed = Check(Occupancy >= Min->Occupancy[Level] && Exact >= Min->TopExact[Level] &&
                       Near >= Min->TopNear[Level] && Surface >= Min->Surface[Level],
                   What) &&
             Passed;
    double TreeOccupancy = Pct(F->VoxelsSame, F->Voxels);
    double CanopyIou = Pct(F->BothLeaves, F->RealLeaves + F->SynLeaves - F->BothLeaves);
    double TreeTopExact = Pct(F->TopExact, F->Columns);
    (void)snprintf(What, sizeof(What),
                   "level %d agreement with trees above its minimums (%.0f/%.0f)", Level,
                   Min->TreeOccupancy[Level], Min->CanopyIou[Level]);
    Passed = Check(TreeOccupancy >= Min->TreeOccupancy[Level] &&
                       CanopyIou >= Min->CanopyIou[Level] &&
                       TreeTopExact >= Min->TopExact[Level],
                   What) &&
             Passed;
  }
  return Passed;
}

// --- lone trees ---------------------------------------------------------------

enum {
  // Blocks per axis of the world a lone tree is downsampled in, its ground, and
  // the offsets of its anchor tried per axis.
  LONE_SPAN = 2 * CHUNK_SIZE,
  LONE_GROUND = 4,
  LONE_ANCHOR = 11,
  LONE_OFFSETS = 8,
  LONE_ORIENTATIONS = 8,
  // Crowns shading fewer columns than this are drawn as one voxel anyway.
  LONE_MIN_COLUMNS = 32
};
// Most a crown's area seen from above may grow per level, on average.
static const double LONE_MAX_GROWTH[] = {0.0, 1.35, 1.6};
// Least agreement of a prefab's own level-1 leaves with the downsampled tree,
// which differ where a chunk border cuts a crown and on ties.
static const double LONE_MIN_STAMP_IOU = 97.0;

typedef struct {
  LodVoxel Blocks[OCTANTS][LOD_SECTION_VOLUME];
  LodVoxel Section[LOD_SECTION_VOLUME];
} LoneWorld;

static LodVoxel *LoneBlock(LoneWorld *W, int X, int Y, int Z) {
  int Octant = (X / CHUNK_SIZE) + (2 * (Y / CHUNK_SIZE)) + (4 * (Z / CHUNK_SIZE));
  return &W->Blocks[Octant][LodVoxelIndex(X % CHUNK_SIZE, Y % CHUNK_SIZE, Z % CHUNK_SIZE)];
}

// One tree on flat ground, its cells as the structure pass stamps them.
static void PlantLoneTree(LoneWorld *W, const Prefab *Tree, int AnchorX, int AnchorZ,
                          int Ground, int Orientation, LodVoxel Soil) {
  for (int X = 0; X < LONE_SPAN; X++) {
    for (int Y = 0; Y < LONE_SPAN; Y++) {
      for (int Z = 0; Z < LONE_SPAN; Z++) {
        *LoneBlock(W, X, Y, Z) = (Y <= Ground) ? Soil : LOD_VOXEL_AIR;
      }
    }
  }
  for (int Idx = 0; Idx < Tree->CellCount; Idx++) {
    int Dx = 0;
    int Dy = 0;
    int Dz = 0;
    PrefabCellOffset(Tree, Idx, Orientation, &Dx, &Dy, &Dz);
    int Y = Ground + 1 + Dy;
    if (Y > Ground && Y < LONE_SPAN) {
      *LoneBlock(W, AnchorX + Dx, Y, AnchorZ + Dz) =
          LodCanonicalVoxel(Tree->Cells[Idx].BlockId, 0);
    }
  }
}

// Columns of the section that hold a leaf.
static int LeafColumns(const LodVoxel Voxels[LOD_SECTION_VOLUME]) {
  int Count = 0;
  for (int X = 0; X < LOD_SECTION_SIZE; X++) {
    for (int Z = 0; Z < LOD_SECTION_SIZE; Z++) {
      bool Leaf = false;
      for (int Y = 0; Y < LOD_SECTION_SIZE; Y++) {
        Leaf = Leaf || VoxelClass(Voxels[LodVoxelIndex(X, Y, Z)]) == LOD_CLASS_LEAVES;
      }
      Count += Leaf ? 1 : 0;
    }
  }
  return Count;
}

static void PastePatch(LodVoxel Voxels[LOD_SECTION_VOLUME], const LodPatch8 *Patch,
                       int Octant) {
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        Voxels[LodVoxelIndex(X + (LOD_PATCH_SIZE * (Octant & 1)),
                             Y + (LOD_PATCH_SIZE * ((Octant >> 1) & 1)),
                             Z + (LOD_PATCH_SIZE * (Octant >> 2)))] =
            Patch->Voxels[LodPatchIndex(X, Y, Z)];
      }
    }
  }
}

typedef struct {
  int64_t Both;
  int64_t Either;
} LeafAgreement;

// Level-1 leaves of the section against those the synthetic generator stamps
// for the same tree, at and above the anchor's voxel.
static void CompareLoneStamp(const LodVoxel Voxels[LOD_SECTION_VOLUME], const Prefab *Tree,
                             int AnchorX, int AnchorY, int AnchorZ, int Orientation,
                             LeafAgreement *Out) {
  bool Stamp[LOD_SECTION_VOLUME] = {false};
  int Phase = PrefabCrownPhase(Orientation, AnchorX, AnchorY, AnchorZ);
  for (int Idx = Tree->CrownStart[Phase]; Idx < Tree->CrownStart[Phase + 1]; Idx++) {
    int Dx = 0;
    int Dz = 0;
    PrefabCrownOffset(&Tree->Crown[Idx], Orientation, &Dx, &Dz);
    for (int Row = 0; Row + (AnchorY / 2) < LOD_SECTION_SIZE; Row++) {
      if (((Tree->Crown[Idx].Leaves >> (unsigned)Row) & 1U) != 0U) {
        Stamp[LodVoxelIndex((AnchorX / 2) + Dx, (AnchorY / 2) + Row, (AnchorZ / 2) + Dz)] = true;
      }
    }
  }
  int FirstRow = (AnchorY + 1) / 2;
  for (int X = 0; X < LOD_SECTION_SIZE; X++) {
    for (int Y = FirstRow; Y < LOD_SECTION_SIZE; Y++) {
      for (int Z = 0; Z < LOD_SECTION_SIZE; Z++) {
        int Idx = LodVoxelIndex(X, Y, Z);
        bool Real = Voxels[Idx] != LOD_VOXEL_AIR &&
                    BlockIsFoliage(GetBlockDef(LodVoxelBlock(Voxels[Idx])));
        Out->Both += (Real && Stamp[Idx]) ? 1 : 0;
        Out->Either += (Real || Stamp[Idx]) ? 1 : 0;
      }
    }
  }
}

// Every tree standing alone keeps a leaf on levels 1-3 wherever it stands on
// the coarse grid, its crown does not grow past LONE_MAX_GROWTH, and the
// synthetic generator's level-1 shape of it is the downsampled one.
static bool TestLoneTrees(void) {
  LoneWorld *W = (LoneWorld *)malloc(sizeof(LoneWorld));
  if (!Check(W != NULL, "lone tree scratch allocation")) {
    return false;
  }
  LodVoxel Soil = LodCanonicalVoxel(TerrainStoneBlockId(), 0);
  bool Passed = true;
  int Trees = 0;
  double WorstGrowth[] = {0.0, 0.0, 0.0};
  LeafAgreement Agreement = {0};
  for (int Kind = 0; Kind < GetLoadedPrefabsCount(); Kind++) {
    const Prefab *Tree = GetPrefabByIndex(Kind);
    if (!Tree->Canopy.HasCanopy) {
      continue;
    }
    Trees++;
    int Missing = 0;
    int64_t Shown[LOD_CANOPY_THIN_MAX_LEVEL + 1] = {0};
    for (int Offset = 0; Offset < LONE_OFFSETS * LONE_OFFSETS * LONE_OFFSETS; Offset++) {
      int Rise = Offset / (LONE_OFFSETS * LONE_OFFSETS);
      int AnchorX = LONE_ANCHOR + (Offset % LONE_OFFSETS);
      int AnchorZ = LONE_ANCHOR + ((Offset / LONE_OFFSETS) % LONE_OFFSETS);
      int Ground = LONE_GROUND - (Rise / 2);
      int Orientation = (AnchorX + AnchorZ + Rise) % LONE_ORIENTATIONS;
      PlantLoneTree(W, Tree, AnchorX, AnchorZ, Ground, Orientation, Soil);
      LodPatch8 Patch;
      for (int Octant = 0; Octant < OCTANTS; Octant++) {
        LodDownsampleSection(W->Blocks[Octant], 1, &Patch);
        PastePatch(W->Section, &Patch, Octant);
      }
      CompareLoneStamp(W->Section, Tree, AnchorX, Ground + 1, AnchorZ, Orientation, &Agreement);
      for (int Level = 1; Level <= LOD_CANOPY_THIN_MAX_LEVEL; Level++) {
        if (Level > 1) {
          LodDownsampleSection(W->Section, Level, &Patch);
          for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
            W->Section[Idx] = LOD_VOXEL_AIR;
          }
          PastePatch(W->Section, &Patch, 0);
        }
        int Columns = LeafColumns(W->Section);
        Missing += (Columns == 0) ? 1 : 0;
        Shown[Level] += Columns;
      }
    }
    for (int Level = 1; Level <= 2; Level++) {
      const int VOXEL_COLUMNS = 1 << (2 * Level);
      double Growth = (double)(Shown[Level] * VOXEL_COLUMNS) /
                      (LONE_OFFSETS * LONE_OFFSETS * LONE_OFFSETS) /
                      (double)Tree->Canopy.CanopyColumnsAbove[0];
      if (Tree->Canopy.CanopyColumnsAbove[0] >= LONE_MIN_COLUMNS) {
        WorstGrowth[Level] = (Growth > WorstGrowth[Level]) ? Growth : WorstGrowth[Level];
      }
    }
    char What[CHECK_TEXT_CHARS];
    (void)snprintf(What, sizeof(What), "a lone %s keeps leaves on levels 1-%d (%d lost)",
                   Tree->Name, LOD_CANOPY_THIN_MAX_LEVEL, Missing);
    Passed = Check(Missing == 0, What) && Passed;
  }
  free(W);
  Passed = Check(Trees > 0, "a tree prefab is loaded") && Passed;
  Passed = Check(WorstGrowth[1] <= LONE_MAX_GROWTH[1] && WorstGrowth[2] <= LONE_MAX_GROWTH[2],
                 "crowns keep their size at levels 1 and 2") &&
           Passed;
  double StampIou = Pct(Agreement.Both, Agreement.Either);
  LogInfo("LOD_TEST: %d lone trees: crowns at most %.2f times their area at level 1 and %.2f "
          "at level 2, stamped level-1 leaves IoU %.2f%%",
          Trees, WorstGrowth[1], WorstGrowth[2], StampIou);
  Passed = Check(StampIou >= LONE_MIN_STAMP_IOU,
                 "a stamped lone tree is the downsampled one at level 1") &&
           Passed;
  if (Passed) {
    LogInfo("LOD_TEST: ok %d lone trees keep leaves on levels 1-%d, whatever their orientation",
            Trees, LOD_CANOPY_THIN_MAX_LEVEL);
  }
  return Passed;
}

// --- synthetic canopies -------------------------------------------------------

typedef struct {
  int Leaves;
  // Leaf voxels in a voxel column whose terrain lies under water.
  int OverWater;
  // Leaf voxels with a non-opaque voxel under them or a leaf over them: only
  // possible where a canopy stands above the terrain top.
  int Raised;
} CanopyCount;

static void CountCanopy(const Collected *In, CanopyCount *Out) {
  *Out = (CanopyCount){0};
  if (In->Count == 0) {
    return;
  }
  int Low = In->Y[0] * LOD_SECTION_SIZE;
  int High = (In->Y[In->Count - 1] * LOD_SECTION_SIZE) + LOD_SECTION_SIZE - 1;
  BlockID Ice = TerrainIceBlockId();
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      bool Wet = false;
      int Leaves = 0;
      LodClass Below = LOD_CLASS_AIR;
      for (int Y = Low; Y <= High; Y++) {
        LodVoxel Voxel = LOD_VOXEL_AIR;
        (void)CollectedVoxel(In, I, Y, K, &Voxel);
        LodClass Class = VoxelClass(Voxel);
        // Sea ice is see-through and solid too, but it is the sea's surface.
        if (Class == LOD_CLASS_WATER || LodVoxelBlock(Voxel) == Ice) {
          Wet = true;
          Class = LOD_CLASS_WATER;
        }
        if (Class == LOD_CLASS_LEAVES) {
          Leaves++;
          Out->Raised += (Below != LOD_CLASS_OPAQUE && Y > Low) ? 1 : 0;
        }
        if (Class == LOD_CLASS_LEAVES && Below == LOD_CLASS_LEAVES) {
          Out->Raised++;
        }
        Below = Class;
      }
      Out->Leaves += Leaves;
      Out->OverWater += Wet ? Leaves : 0;
    }
  }
}

// The named biome searched from (StartX, StartZ), stepped CANOPY_INSET_BLOCKS
// past its nearest edge as seen from there.
static bool FindBiomeInteriorFrom(int BiomeId, int StartX, int StartZ, int Radius,
                                  uint64_t Seed, int *OutX, int *OutZ) {
  float Distance = 0.0F;
  if (!FindBiomeLocation(BiomeId, StartX, StartZ, Radius, Seed, OutX, OutZ, &Distance)) {
    return false;
  }
  if (Distance > 0.0F) {
    float Scale = (float)CANOPY_INSET_BLOCKS / Distance;
    *OutX += (int)((float)(*OutX - StartX) * Scale);
    *OutZ += (int)((float)(*OutZ - StartZ) * Scale);
  }
  return true;
}

// A column of the named biome, first searched from the spawn, then from macro
// positions whose coast distance lies in [MinCoast, MaxCoast]; false when the
// biome is not within reach.
static bool FindBiomeInterior(const char *Name, const SpawnPoint *Spawn, uint64_t Seed,
                              float MinCoast, float MaxCoast, int *OutX, int *OutZ) {
  int BiomeId = FindBiomeByName(Name);
  if (BiomeId < 0) {
    return false;
  }
  if (FindBiomeInteriorFrom(BiomeId, Spawn->X, Spawn->Z, CANOPY_SEARCH_RADIUS, Seed,
                            OutX, OutZ)) {
    return true;
  }
  for (int Ring = 1; Ring <= CANOPY_MACRO_RINGS; Ring++) {
    for (int Dx = -Ring; Dx <= Ring; Dx++) {
      for (int Dz = -Ring; Dz <= Ring; Dz++) {
        if (abs(Dx) != Ring && abs(Dz) != Ring) {
          continue;
        }
        int X = Spawn->X + (Dx * CANOPY_MACRO_STEP);
        int Z = Spawn->Z + (Dz * CANOPY_MACRO_STEP);
        float Coast = SampleCoastDistance(X, Z, Seed);
        if (Coast >= MinCoast && Coast <= MaxCoast &&
            FindBiomeInteriorFrom(BiomeId, X, Z, CANOPY_MACRO_RADIUS, Seed, OutX, OutZ)) {
          return true;
        }
      }
    }
  }
  return false;
}

// Coast distance bands the canopy check searches in: forests well inland,
// open sea past the continental slope.
static const float CANOPY_FOREST_COAST = 300.0F;
static const float CANOPY_SEA_COAST = -3000.0F;

static bool FindForestAndSea(const SpawnPoint *Spawn, uint64_t Seed, int *ForestX,
                             int *ForestZ, int *SeaX, int *SeaZ) {
  return FindBiomeInterior("Taiga", Spawn, Seed, CANOPY_FOREST_COAST, INFINITY, ForestX,
                           ForestZ) &&
         FindBiomeInterior("Deep Ocean", Spawn, Seed, -INFINITY, CANOPY_SEA_COAST, SeaX,
                           SeaZ);
}

// Synthetic generation grows leaves over a forest on every level, none over
// the open sea, and from level 4 on only in place of the top voxel: a canopy
// never stands a whole coarse voxel above the ground.
static bool TestSyntheticCanopies(LodGenScratch *Scratch, Collected *Work,
                                  const SpawnPoint *Spawn, uint64_t Seed) {
  int ForestX = 0;
  int ForestZ = 0;
  int SeaX = 0;
  int SeaZ = 0;
  bool Found = FindForestAndSea(Spawn, Seed, &ForestX, &ForestZ, &SeaX, &SeaZ);
  if (!Check(Found, "a taiga and a deep ocean near spawn")) {
    return false;
  }
  bool Passed = true;
  int OverWater = 0;
  int Raised = 0;
  for (int Level = 1; Level <= LOD_MAX_LEVEL; Level++) {
    CanopyCount Forest;
    CanopyCount Sea;
    Generate(Scratch, Work, Level, LodFloorShift(ForestX, 4 + Level),
             LodFloorShift(ForestZ, 4 + Level), Seed);
    CountCanopy(Work, &Forest);
    Generate(Scratch, Work, Level, LodFloorShift(SeaX, 4 + Level),
             LodFloorShift(SeaZ, 4 + Level), Seed);
    CountCanopy(Work, &Sea);
    LogInfo("LOD_TEST: canopy L%d: forest column %d leaf voxels (%d over water, %d "
            "raised), sea column %d leaf voxels (%d over water)",
            Level, Forest.Leaves, Forest.OverWater, Forest.Raised, Sea.Leaves,
            Sea.OverWater);
    Passed = Passed && Forest.Leaves > 0;
    if (Level <= OPEN_SEA_LEVELS) {
      Passed = Passed && Sea.Leaves == 0;
    }
    if (Level > CANOPY_STAMPED_LEVELS) {
      OverWater += Forest.OverWater + Sea.OverWater;
      Raised += Forest.Raised + Sea.Raised;
    }
  }
  if (!Check(Passed, "forests grow leaves on every level and the open sea none") ||
      !Check(OverWater == 0, "no tinted canopy over water") ||
      !Check(Raised == 0, "levels 4+ only turn the top voxel to leaves")) {
    return false;
  }
  LogInfo("LOD_TEST: ok synthetic canopies over a forest on levels 1-%d, none over "
          "the sea, none raised from level 4",
          LOD_MAX_LEVEL);
  return true;
}

// --- canopy seam -------------------------------------------------------------

// Forest biomes whose canopy share must match across the stamped / tinted
// ring, and the coarse columns sampled per side around each one's interior.
static const char *const SEAM_BIOMES[] = {
    "Forest",        "Birch Forest", "Taiga",  "Old Growth Taiga",
    "Dark Forest",   "Snowy Taiga",  "Jungle", "Mangrove Swamp",
    "Sparse Jungle", "Grove",        "Swamp"};
enum { SEAM_COLUMNS = 5, SEAM_MIN_LAND = 128 };
// Shares agree within 10% of the stamped one, or 2 points where it is nearly
// bare and a handful of voxels decide it.
static const float SEAM_TOLERANCE = 0.10F;
static const float SEAM_FLOOR = 0.02F;

typedef struct {
  int Land;
  int Canopy;
} ShareCount;

// Land voxel columns of the biome in the collected column and those whose
// visible top is a leaf.
static void CountShare(const Collected *In, int Level, int X, int Z,
                       int BiomeId, uint64_t Seed, ShareCount *Out) {
  if (In->Count == 0) {
    return;
  }
  int Low = In->Y[0] * LOD_SECTION_SIZE;
  int High = (In->Y[In->Count - 1] * LOD_SECTION_SIZE) + LOD_SECTION_SIZE - 1;
  BlockID Ice = TerrainIceBlockId();
  int Step = 1 << Level;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      int CentreX = (((X * LOD_SECTION_SIZE) + I) * Step) + (Step / 2);
      int CentreZ = (((Z * LOD_SECTION_SIZE) + K) * Step) + (Step / 2);
      if (SampleBiomeAt(CentreX, GetTerrainTop(CentreX, CentreZ, Seed), CentreZ,
                        Seed, NULL) != BiomeId) {
        continue;
      }
      LodClass Top = LOD_CLASS_AIR;
      bool Wet = false;
      for (int Y = Low; Y <= High; Y++) {
        LodVoxel Voxel = LOD_VOXEL_AIR;
        (void)CollectedVoxel(In, I, Y, K, &Voxel);
        LodClass Class = VoxelClass(Voxel);
        Wet = Wet || Class == LOD_CLASS_WATER || LodVoxelBlock(Voxel) == Ice;
        Top = Class == LOD_CLASS_AIR ? Top : Class;
      }
      if (!Wet) {
        Out->Land++;
        Out->Canopy += Top == LOD_CLASS_LEAVES ? 1 : 0;
      }
    }
  }
}

static float ShareOf(const ShareCount *Count) {
  return Count->Land > 0 ? (float)Count->Canopy / (float)Count->Land : 0.0F;
}

// The last stamped level and the first tinted one show a canopy on the same
// share of each forest biome's land, so the ring between them does not change
// how wooded the land looks.
static bool TestCanopySeam(LodGenScratch *Scratch, Collected *Work,
                           const SpawnPoint *Spawn, uint64_t Seed) {
  int Stamped = CANOPY_STAMPED_LEVELS;
  int Tinted = CANOPY_STAMPED_LEVELS + 1;
  int Ratio = 1 << (Tinted - Stamped);
  bool Passed = true;
  int Measured = 0;
  for (size_t Idx = 0; Idx < sizeof(SEAM_BIOMES) / sizeof(SEAM_BIOMES[0]);
       Idx++) {
    int CentreX = 0;
    int CentreZ = 0;
    int BiomeId = FindBiomeByName(SEAM_BIOMES[Idx]);
    if (BiomeId < 0 ||
        !FindBiomeInterior(SEAM_BIOMES[Idx], Spawn, Seed, -INFINITY, INFINITY,
                           &CentreX, &CentreZ)) {
      LogInfo("LOD_TEST: canopy seam %s: not within reach", SEAM_BIOMES[Idx]);
      continue;
    }
    ShareCount Coarse = {0};
    ShareCount Fine = {0};
    int BaseX = LodFloorShift(CentreX, 4 + Tinted) - (SEAM_COLUMNS / 2);
    int BaseZ = LodFloorShift(CentreZ, 4 + Tinted) - (SEAM_COLUMNS / 2);
    for (int Dx = 0; Dx < SEAM_COLUMNS; Dx++) {
      for (int Dz = 0; Dz < SEAM_COLUMNS; Dz++) {
        Generate(Scratch, Work, Tinted, BaseX + Dx, BaseZ + Dz, Seed);
        CountShare(Work, Tinted, BaseX + Dx, BaseZ + Dz, BiomeId, Seed,
                   &Coarse);
      }
    }
    for (int Dx = 0; Dx < SEAM_COLUMNS * Ratio; Dx++) {
      for (int Dz = 0; Dz < SEAM_COLUMNS * Ratio; Dz++) {
        int FineX = (BaseX * Ratio) + Dx;
        int FineZ = (BaseZ * Ratio) + Dz;
        Generate(Scratch, Work, Stamped, FineX, FineZ, Seed);
        CountShare(Work, Stamped, FineX, FineZ, BiomeId, Seed, &Fine);
      }
    }
    float FineShare = ShareOf(&Fine);
    float CoarseShare = ShareOf(&Coarse);
    LogInfo("LOD_TEST: canopy seam %s at (%d, %d): L%d %.1f%% of %d land "
            "voxels, L%d %.1f%% of %d",
            SEAM_BIOMES[Idx], CentreX, CentreZ, Stamped, FineShare * PERCENT,
            Fine.Land, Tinted, CoarseShare * PERCENT, Coarse.Land);
    if (Coarse.Land < SEAM_MIN_LAND) {
      continue;
    }
    Measured++;
    char Text[CHECK_TEXT_CHARS];
    (void)snprintf(Text, sizeof(Text),
                   "%s canopy share L%d within %.0f%% of L%d", SEAM_BIOMES[Idx],
                   Tinted, SEAM_TOLERANCE * PERCENT, Stamped);
    Passed = Check(fabsf(CoarseShare - FineShare) <=
                       fmaxf(SEAM_TOLERANCE * FineShare, SEAM_FLOOR),
                   Text) &&
             Passed;
  }
  if (!Check(Measured > 0, "a forest biome measured across the canopy seam") ||
      !Passed) {
    return false;
  }
  LogInfo(
      "LOD_TEST: ok canopy share across the L%d / L%d seam on %d forest biomes",
      Stamped, Tinted, Measured);
  return true;
}

// --- synthetic light ----------------------------------------------------------

typedef struct {
  int OpenTops;
  int ShadedTops;
  int CanopyTops;
  int TintedTops;
  int BuriedChecked;
  int WaterChecked;
  int Bad;
} LightCount;

static void CountBad(LightCount *Out, bool Condition, const char *What, int Level,
                     int I, int Voxel, int K, LodVoxel Value) {
  if (Condition) {
    return;
  }
  if (Out->Bad < 4) {
    LogError("LOD_TEST: L%d column (%d, %d) voxel %d: %s (block %u, light %u)", Level,
             I, K, Voxel, What, (unsigned)LodVoxelBlock(Value), LodVoxelSkyLight(Value));
  }
  Out->Bad++;
}

// Class for the light checks: sea ice is see-through and solid like leaves,
// but it is the sea's surface and lit as water.
static LodClass LightClass(LodVoxel Voxel) {
  if (LodVoxelBlock(Voxel) == TerrainIceBlockId()) {
    return LOD_CLASS_WATER;
  }
  // Neither is a trunk the ground.
  return IsTrunk(Voxel) ? LOD_CLASS_COUNT : VoxelClass(Voxel);
}

// Highest voxel of the column of a class; INT_MIN when none.
static int HighestOfClass(const Collected *In, int I, int K, LodClass Class) {
  if (In->Count == 0) {
    return INT_MIN;
  }
  int Low = In->Y[0] * LOD_SECTION_SIZE;
  int High = (In->Y[In->Count - 1] * LOD_SECTION_SIZE) + LOD_SECTION_SIZE - 1;
  for (int Y = High; Y >= Low; Y--) {
    LodVoxel Voxel = LOD_VOXEL_AIR;
    (void)CollectedVoxel(In, I, Y, K, &Voxel);
    if (LightClass(Voxel) == Class) {
      return Y;
    }
  }
  return INT_MIN;
}

// The light the generator gives: canonical air, the top leaf 15 (the tinted
// top of levels 4+ 14), ground under a canopy shaded but not below the floor,
// open ground above the sea 15, water from 15 at the surface dimming to dark
// eight blocks down, and rock buried below its neighbours' tops 0.
static void CheckColumnLight(const Collected *In, int Level, LightCount *Out) {
  int Step = 1 << Level;
  int Low = In->Y[0] * LOD_SECTION_SIZE;
  int High = (In->Y[In->Count - 1] * LOD_SECTION_SIZE) + LOD_SECTION_SIZE - 1;
  for (int I = 1; I < LOD_SECTION_SIZE - 1; I++) {
    for (int K = 1; K < LOD_SECTION_SIZE - 1; K++) {
      int Ground = HighestOfClass(In, I, K, LOD_CLASS_OPAQUE);
      int Leaf = HighestOfClass(In, I, K, LOD_CLASS_LEAVES);
      int Lowest = Ground;
      static const int SIDES[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
      for (int Side = 0; Side < 4; Side++) {
        int Other = HighestOfClass(In, I + SIDES[Side][0], K + SIDES[Side][1],
                                   LOD_CLASS_OPAQUE);
        Lowest = (Other < Lowest) ? Other : Lowest;
      }
      for (int Y = Low; Y <= High; Y++) {
        LodVoxel Voxel = LOD_VOXEL_AIR;
        (void)CollectedVoxel(In, I, Y, K, &Voxel);
        LodClass Class = LightClass(Voxel);
        unsigned Light = LodVoxelSkyLight(Voxel);
        if (Class == LOD_CLASS_AIR) {
          CountBad(Out, Voxel == LOD_VOXEL_AIR, "air not canonical", Level, I, Y, K, Voxel);
        } else if (Class == LOD_CLASS_WATER) {
          int Depth = SEA_LEVEL - ((Y * Step) + (Step / 2));
          Out->WaterChecked++;
          CountBad(Out, (Depth > 0 || Light == LIGHT_FULL) &&
                            (Depth < DARK_WATER_BLOCKS || Light == 0U),
                   "water light off its depth", Level, I, Y, K, Voxel);
        } else if (Class == LOD_CLASS_OPAQUE && Y == Ground && Ground > Leaf &&
                   Ground * Step >= SEA_LEVEL) {
          Out->OpenTops++;
          CountBad(Out, Light == LIGHT_FULL, "open ground not 15", Level, I, Y, K, Voxel);
        } else if (Class == LOD_CLASS_OPAQUE && Y == Ground && Leaf > Ground &&
                   Level <= 3) {
          Out->ShadedTops++;
          CountBad(Out, Light < LIGHT_FULL && Light >= CANOPY_SHADE_FLOOR,
                   "ground under a canopy not shaded", Level, I, Y, K, Voxel);
        } else if (Class == LOD_CLASS_OPAQUE && Y < Ground && Y <= Lowest) {
          Out->BuriedChecked++;
          CountBad(Out, Light == 0U, "buried rock not dark", Level, I, Y, K, Voxel);
        } else if (Class == LOD_CLASS_LEAVES && Y == Leaf && Leaf > Ground) {
          bool Tinted = Level > 3;
          Out->CanopyTops += Tinted ? 0 : 1;
          Out->TintedTops += Tinted ? 1 : 0;
          CountBad(Out, Light == (Tinted ? (unsigned)TINTED_TOP_LIGHT : (unsigned)LIGHT_FULL),
                   "canopy top light", Level, I, Y, K, Voxel);
        }
      }
    }
  }
}

static bool TestSyntheticLight(LodGenScratch *Scratch, Collected *Work,
                               const SpawnPoint *Spawn, uint64_t Seed) {
  int ForestX = 0;
  int ForestZ = 0;
  int SeaX = 0;
  int SeaZ = 0;
  if (!Check(FindForestAndSea(Spawn, Seed, &ForestX, &ForestZ, &SeaX, &SeaZ),
             "a taiga and a deep ocean near spawn")) {
    return false;
  }
  LightCount Count = {0};
  for (int Level = 1; Level <= LOD_MAX_LEVEL; Level++) {
    int Sites[3][2] = {{ForestX, ForestZ}, {SeaX, SeaZ}, {Spawn->X, Spawn->Z}};
    for (int Site = 0; Site < 3; Site++) {
      Generate(Scratch, Work, Level, LodFloorShift(Sites[Site][0], 4 + Level),
               LodFloorShift(Sites[Site][1], 4 + Level), Seed);
      if (Work->Count > 0) {
        CheckColumnLight(Work, Level, &Count);
      }
    }
  }
  bool Passed = Check(Count.Bad == 0, "synthetic light follows the terrain") &&
                Check(Count.OpenTops > 0 && Count.ShadedTops > 0 && Count.CanopyTops > 0 &&
                          Count.TintedTops > 0 && Count.BuriedChecked > 0 &&
                          Count.WaterChecked > 0,
                      "every synthetic light case was seen");
  if (Passed) {
    LogInfo("LOD_TEST: ok synthetic light: %d open tops 15, %d shaded under canopies "
            "(5..14), %d canopy tops 15, %d tinted tops 14, %d water voxels by depth, "
            "%d buried voxels 0",
            Count.OpenTops, Count.ShadedTops, Count.CanopyTops, Count.TintedTops,
            Count.WaterChecked, Count.BuriedChecked);
  }
  return Passed;
}

// --- precedence ---------------------------------------------------------------

static bool EncodeFilled(LodSection *Out, LodVoxel Value, LodVoxel *Grid) {
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Grid[Idx] = Value;
  }
  // A second value keeps it from being uniform, so the adopt path is taken.
  Grid[LOD_SECTION_VOLUME - 1] = LOD_VOXEL_AIR;
  LodSectionInit(Out);
  return LodSectionEncode(Out, Grid);
}

static bool TestSyntheticPrecedence(const SpawnPoint *Spawn, uint64_t Seed) {
  Chunk *Work = ChunkCreateStandalone();
  LodVoxel *Grid = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME);
  LodVoxel *Before = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME);
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  LodStore Store;
  bool Passed = Check(Work != NULL && Grid != NULL && Before != NULL &&
                          LodStoreInit(&Store, &Config),
                      "precedence scratch allocation");
  if (!Passed) {
    free(Grid);
    free(Before);
    if (Work != NULL) {
      ChunkFreeStandalone(Work);
    }
    return false;
  }
  LodPatch8 Real;
  Passed = GenerateRealChunk(Work, LodFloorShift(Spawn->X, 4),
                             LodFloorShift(Spawn->Surface, 4),
                             LodFloorShift(Spawn->Z, 4), Seed, true);
  PatchOfChunk(Work, Grid, &Real);
  BlockID Stone = TerrainStoneBlockId();
  LodVoxel StoneVoxel = LodCanonicalVoxel(Stone, 0);

  // One real chunk in octant 0 of the level-1 section (0, 0, 0).
  Passed = Passed && Check(LodStoreWritePatch(&Store, 1, 0, 0, 0, &Real,
                                              LOD_ORIGIN_INGESTED) == LOD_WRITE_APPLIED,
                           "real chunk written");
  const LodSection *Level1 = LodStoreFind(&Store, 1, 0, 0, 0);
  Passed = Passed && Check(Level1 != NULL, "level-1 section exists");
  uint64_t Ingested = (Level1 != NULL) ? Level1->IngestedCells : 0U;
  if (Passed) {
    LodSectionDecode(Level1, Before);
  }
  LodSection Encoded;
  Passed = Passed && Check(EncodeFilled(&Encoded, StoneVoxel, Grid), "synthetic encode");
  int Pending = Store.PendingCount;
  int Hot = Store.HotLive;
  Passed = Passed &&
           Check(LodStoreWriteSynthetic(&Store, 1, 0, 0, 0, &Encoded, ~(uint64_t)0U) ==
                     LOD_WRITE_APPLIED,
                 "synthetic section over partly real data applies") &&
           Check(Level1->IngestedCells == Ingested && Ingested != 0U,
                 "real cells keep their provenance") &&
           Check(Level1->PresentCells == ~(uint64_t)0U, "synthetic cells present") &&
           Check(Store.PendingCount == Pending && Store.HotLive == Hot,
                 "a synthetic section neither propagates nor turns hot");
  bool RealKept = true;
  bool SynthLanded = true;
  for (int X = 0; Passed && X < LOD_SECTION_SIZE; X++) {
    for (int Y = 0; Y < LOD_SECTION_SIZE; Y++) {
      for (int Z = 0; Z < LOD_SECTION_SIZE; Z++) {
        bool InReal = X < LOD_PATCH_SIZE && Y < LOD_PATCH_SIZE && Z < LOD_PATCH_SIZE;
        LodVoxel Now = LodSectionGet(Level1, X, Y, Z);
        if (InReal) {
          RealKept = RealKept && Now == Before[LodVoxelIndex(X, Y, Z)];
        } else if (LodVoxelIndex(X, Y, Z) != LOD_SECTION_VOLUME - 1) {
          SynthLanded = SynthLanded && Now == StoneVoxel;
        }
      }
    }
  }
  Passed = Passed && Check(RealKept, "voxels of real cells unchanged") &&
           Check(SynthLanded, "voxels of the other cells are synthetic");
  LodSectionFree(&Encoded);

  // Every octant real: a synthetic section changes nothing.
  for (int Octant = 1; Passed && Octant < OCTANTS; Octant++) {
    Passed = LodStoreWritePatch(&Store, 1, Octant & 1, (Octant >> 1) & 1,
                                (Octant >> 2) & 1, &Real,
                                LOD_ORIGIN_INGESTED) == LOD_WRITE_APPLIED;
  }
  uint64_t Hash = LodStoreLevelHash(&Store, 1);
  Passed = Passed && Check(EncodeFilled(&Encoded, StoneVoxel, Grid), "synthetic encode") &&
           Check(LodStoreWriteSynthetic(&Store, 1, 0, 0, 0, &Encoded, ~(uint64_t)0U) ==
                     LOD_WRITE_SKIPPED_PRECEDENCE,
                 "synthetic section over real data is skipped") &&
           Check(LodStoreLevelHash(&Store, 1) == Hash, "skipped section changes nothing");
  LodSectionFree(&Encoded);

  // A synthetic-only section, then a real chunk into it: real wins.
  Passed = Passed && Check(EncodeFilled(&Encoded, StoneVoxel, Grid), "synthetic encode") &&
           Check(LodStoreWriteSynthetic(&Store, 1, SYNTH_SECTION, 0, SYNTH_SECTION,
                                        &Encoded, ~(uint64_t)0U) ==
                     LOD_WRITE_APPLIED,
                 "synthetic section into an empty slot applies") &&
           Check(LodStoreWritePatch(&Store, 1, SYNTH_CHUNK, 0, SYNTH_CHUNK, &Real,
                                    LOD_ORIGIN_INGESTED) ==
                     LOD_WRITE_APPLIED,
                 "real chunk over a synthetic section applies");
  const LodSection *Mixed = LodStoreFind(&Store, 1, SYNTH_SECTION, 0, SYNTH_SECTION);
  Passed = Passed && Check(Mixed != NULL && LodSectionGet(Mixed, 0, 0, 0) ==
                                                Real.Voxels[LodPatchIndex(0, 0, 0)],
                           "real data replaces synthetic data");
  LodSectionFree(&Encoded);
  LodStoreFree(&Store);
  free(Grid);
  free(Before);
  ChunkFreeStandalone(Work);
  if (Passed) {
    LogInfo("LOD_TEST: ok synthetic sections never replace real cells and real "
            "chunks replace synthetic ones");
  }
  return Passed;
}

bool RunLodGenSelfTest(void) {
  uint64_t Seed = GetWorldSeed();
  SpawnPoint Spawn = FindSpawnColumn(Seed);
  LodGenScratch *Scratch = LodGenScratchCreate();
  Collected Work;
  Collected Children[4];
  bool Ready = Scratch != NULL && CollectedInit(&Work);
  for (int Idx = 0; Idx < 4; Idx++) {
    Ready = CollectedInit(&Children[Idx]) && Ready;
  }
  bool Passed = Check(Ready, "generator scratch allocation");
  // Every test runs, so that one failure does not hide the next.
  if (Passed) {
    Passed = TestLatticeTop(Seed, Spawn.X, Spawn.Z);
    Passed = TestDeterminism(Scratch, &Work, &Spawn, Seed) && Passed;
    Passed = TestHierarchy(Scratch, &Work, Children, &Spawn, Seed) && Passed;
    Passed = TestSyntheticPrecedence(&Spawn, Seed) && Passed;
    Passed = TestLoneTrees() && Passed;
    Passed = TestSyntheticCanopies(Scratch, &Work, &Spawn, Seed) && Passed;
    Passed = TestCanopySeam(Scratch, &Work, &Spawn, Seed) && Passed;
    Passed = TestSyntheticLight(Scratch, &Work, &Spawn, Seed) && Passed;
    Passed = TestAgreement(Scratch, &Work, &Spawn, Seed) && Passed;
  }
  free(Work.Voxels);
  for (int Idx = 0; Idx < 4; Idx++) {
    free(Children[Idx].Voxels);
  }
  LodGenScratchFree(Scratch);
  return Passed;
}
