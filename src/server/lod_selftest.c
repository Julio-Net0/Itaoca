#include "server/lod_selftest.h"
#include "server/lod_cache_selftest.h"
#include "server/lod_gen_selftest.h"

#include "core/log.h"
#include "persistence/world_save.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/chunk_snapshot.h"
#include "world/feature.h"
#include "world/lod/lod_downsample.h"
#include "world/lod/lod_ingest.h"
#include "world/lod/lod_section.h"
#include "world/lod/lod_store.h"
#include "world/lod/lod_voxel.h"
#include "world/sky_light.h"
#include "world/surface.h"
#include "world/worldgen_column_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  TEST_CHUNKS = 8,
  TEST_PERMUTATIONS = 6,
  ORDER_HASH_LEVELS = 3,
  // The 2x2x2 group the rule cases build: input base (4, 4, 4), output (2, 2, 2).
  GROUP_BASE = 4,
  GROUP_OUT = 2,
  GROUP_MEMBERS = 8,
  TOP_GROUP_BASE = 14,
  TOP_GROUP_OUT = 7,
  // Tree and structure cases: the last grid row, a canopy filling rows
  // 0..TREE_CANOPY_TOP pierced by a trunk up to TREE_TRUNK_TOP, a canopy
  // TREE_LEAVES_LOW..TREE_LEAVES_HIGH rows above a tree's ground, and the
  // height of the wooden test structures.
  GRID_LAST = LOD_SECTION_SIZE - 1,
  TREE_CANOPY_TOP = 11,
  TREE_TRUNK_TOP = 10,
  TREE_LEAVES_LOW = 4,
  TREE_LEAVES_HIGH = 6,
  STRUCTURE_HEIGHT = 5,
  // Synthetic terrain: heights GROUND_BASE..GROUND_BASE+GROUND_RANGE-1 over a
  // 32-block tall pair of chunk layers, with water up to SYN_SEA.
  GROUND_BASE = 8,
  GROUND_RANGE = 14,
  SYN_SEA = 12,
  SOIL_DEPTH = 3,
  CANOPY_LOW = 2,
  CANOPY_HIGH = 4,
  CANOPY_SPACING = 3,
  CANOPY_ODDS = 5,
  FLOWER_ODDS = 4,
  BIOME_PATCH_SHIFT = 3,
  BIOME_VARIANTS = 4,
  // Clipmap check.
  SMALL_RADIUS = 2,
  FAR_CHUNK = 100000,
  OUT_OF_RANGE_CHUNK = 1000,
  EVICT_SPAN = 1,
  CHECK_TEXT_CHARS = 96,
  // Fused snapshot path check: noise grids on top of the synthetic chunks.
  NOISE_CHUNKS = 4,
  NOISE_BLOCK_KINDS = 9,
  NOISE_BIOMES = 23,
  // Hot-set limit the bounded-hot check runs with.
  SMALL_HOT_LIMIT = 2,
  BYTE_BITS = 8,
  // Light checks: a group's members lit 12 and 13, a lit ground row, and the
  // light under a shade that ingestion must carry up to level 3.
  VOTE_LIGHT_LOW = 12,
  VOTE_LIGHT_HIGH = 13,
  VOTE_LIGHT_MEAN = 13,
  VOTE_LOG_LIGHT = 15,
  // The member at the group's top far corner.
  TOP_CORNER_MEMBER = 7,
  SHADED_LIGHT = 9,
  GROUND_ROW = LOD_PATCH_SIZE - 1,
  LIGHT_LEVELS = 3,
  FACE_STEPS = 6
};

// The bits a 2x2x2 vote compares: block id and biome, no light.
#define VOXEL_KEY_MASK 0x00FFFFFFU

// Combined hash of levels 1-3 of the synthetic 2x2x2 chunk block. Changes only
// when the downsampling rule, the storage hash or the block ids change; update
// it deliberately in the same change.
#define LOD_EXPECTED_SYNTHETIC_HASH 0x8c96c4851adfab4aULL

#define LCG_MULTIPLIER 6364136223846793005ULL
#define LCG_INCREMENT 1442695040888963407ULL
#define COLUMN_MIX_X 0x9E3779B1U
#define COLUMN_MIX_Z 0x85EBCA77U
#define COLUMN_MIX_SHIFT 15U
#define LCG_OUTPUT_SHIFT 33U
#define COMBINE_MULTIPLIER 0x100000001B3ULL

typedef struct {
  BlockID Stone;
  BlockID Dirt;
  BlockID Grass;
  BlockID Sand;
  BlockID Water;
  BlockID Leaves;
  BlockID Glass;
  BlockID Flower;
  BlockID TallGrass;
  BlockID Log;
  BlockID Planks;
  BlockID Ice;
} TestBlocks;

typedef struct {
  TestBlocks Blocks;
  LodVoxel *Grid;
  LodPatch8 *Synthetic;
  LodPatch8 *Real;
  Chunk *Generated;
  ChunkSnapshot *Snapshot;
  int RealBase[3];
} LodTestScratch;

static bool Check(bool Condition, const char *What) {
  if (!Condition) {
    LogError("LOD_TEST: FAIL %s", What);
  }
  return Condition;
}

static void Ok(const char *What) { LogInfo("LOD_TEST: ok %s", What); }

static bool ResolveOne(const char *Name, BlockID *Out) {
  int Id = GetBlockIdByName(Name);
  if (Id <= 0) {
    LogError("LOD_TEST: FAIL block \"%s\" is not registered", Name);
    return false;
  }
  *Out = (BlockID)Id;
  return true;
}

static bool ResolveBlocks(TestBlocks *Out) {
  return ResolveOne("Stone", &Out->Stone) && ResolveOne("Dirt", &Out->Dirt) &&
         ResolveOne("Grass", &Out->Grass) && ResolveOne("Sand", &Out->Sand) &&
         ResolveOne("Water", &Out->Water) &&
         ResolveOne("Leaves", &Out->Leaves) &&
         ResolveOne("Glass", &Out->Glass) &&
         ResolveOne("allium", &Out->Flower) &&
         ResolveOne("TallGrass", &Out->TallGrass) &&
         ResolveOne("Oak", &Out->Log) && ResolveOne("oak_planks", &Out->Planks) &&
         ResolveOne("ice", &Out->Ice);
}

static LodVoxel Solid(BlockID Id) { return LodCanonicalVoxel(Id, 0); }

static void FillGrid(LodVoxel *Grid, LodVoxel Value) {
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Grid[Idx] = Value;
  }
}

static void SetMember(LodVoxel *Grid, int Base, int Member, LodVoxel Value) {
  Grid[LodVoxelIndex(Base + (Member & 1), Base + ((Member >> 1) & 1),
                     Base + ((Member >> 2) & 1))] = Value;
}

static LodVoxel ReduceAt(const LodVoxel *Grid, int OutX, int OutY, int OutZ) {
  LodPatch8 Patch;
  LodDownsampleVoxels(Grid, &Patch);
  return Patch.Voxels[LodPatchIndex(OutX, OutY, OutZ)];
}

// --- voxel format and classes -------------------------------------------

static bool TestVoxelFormat(void) {
  enum { SAMPLE_ID = 0xABCD, SAMPLE_BIOME = 0x5A, SAMPLE_SKY = 7, SAMPLE_BL = 3 };
  LodVoxel Packed = LodVoxelPack(SAMPLE_ID, SAMPLE_BIOME, SAMPLE_SKY, SAMPLE_BL);
  bool Passed =
      Check(LodVoxelBlock(Packed) == SAMPLE_ID &&
                LodVoxelBiome(Packed) == SAMPLE_BIOME &&
                LodVoxelSkyLight(Packed) == SAMPLE_SKY &&
                LodVoxelBlockLight(Packed) == SAMPLE_BL,
            "voxel pack/unpack round trip") &&
      Check(LodVoxelSkyLight(LodVoxelMake(1, 0)) == LOD_VOXEL_DEFAULT_SKY_LIGHT &&
                LodVoxelBlockLight(LodVoxelMake(1, 0)) ==
                    LOD_VOXEL_DEFAULT_BLOCK_LIGHT,
            "voxel default light") &&
      Check(LodVoxelBlock(LOD_VOXEL_AIR) == BLOCK_ID_AIR &&
                LodVoxelBiome(LOD_VOXEL_AIR) == 0,
            "canonical air voxel");
  if (Passed) {
    Ok("voxel format (16b id, 8b biome, 4b sky, 4b block light)");
  }
  return Passed;
}

static bool TestClasses(const TestBlocks *B) {
  bool Passed =
      Check(LodClassifyBlock(BLOCK_ID_AIR) == LOD_CLASS_AIR, "air class") &&
      Check(LodClassifyBlock(B->Stone) == LOD_CLASS_OPAQUE &&
                LodClassifyBlock(B->Dirt) == LOD_CLASS_OPAQUE &&
                LodClassifyBlock(B->Grass) == LOD_CLASS_OPAQUE,
            "opaque class") &&
      Check(LodClassifyBlock(B->Water) == LOD_CLASS_WATER, "water class") &&
      Check(LodClassifyBlock(B->Log) == LOD_CLASS_OPAQUE &&
                LodClassifyBlock(B->Planks) == LOD_CLASS_OPAQUE,
            "wood is opaque") &&
      Check(LodClassifyBlock(B->Leaves) == LOD_CLASS_LEAVES &&
                LodClassifyBlock(B->Glass) == LOD_CLASS_LEAVES &&
                LodClassifyBlock(B->Ice) == LOD_CLASS_LEAVES,
            "see-through solid class") &&
      Check(LodClassifyBlock(B->Flower) == LOD_CLASS_AIR &&
                LodClassifyBlock(B->TallGrass) == LOD_CLASS_AIR &&
                LodCanonicalVoxel(B->Flower, 3) == LOD_VOXEL_AIR,
            "cross plants become air");
  if (Passed) {
    Ok("block classes from the registry");
  }
  return Passed;
}

// --- the 2x2x2 rule --------------------------------------------------------

static bool ExpectGroup(LodVoxel *Grid, LodVoxel Expected, const char *What) {
  return Check(ReduceAt(Grid, GROUP_OUT, GROUP_OUT, GROUP_OUT) == Expected, What);
}

static bool TestClassPriority(const TestBlocks *B, LodVoxel *Grid) {
  FillGrid(Grid, LOD_VOXEL_AIR);
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M, Solid(B->Water));
  }
  SetMember(Grid, GROUP_BASE, 0, Solid(B->Stone));
  if (!ExpectGroup(Grid, Solid(B->Stone), "1 stone + 7 water gives stone")) {
    return false;
  }

  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M, Solid(B->Leaves));
  }
  SetMember(Grid, GROUP_BASE, GROUP_MEMBERS - 1, Solid(B->Water));
  if (!ExpectGroup(Grid, Solid(B->Leaves), "1 water + 7 leaves gives leaves")) {
    return false;
  }

  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M, Solid(B->Water));
  }
  SetMember(Grid, GROUP_BASE, 0, Solid(B->Glass));
  if (!ExpectGroup(Grid, Solid(B->Glass), "1 glass + 7 water gives glass")) {
    return false;
  }

  FillGrid(Grid, LOD_VOXEL_AIR);
  SetMember(Grid, GROUP_BASE, 3, Solid(B->Leaves));
  if (!ExpectGroup(Grid, Solid(B->Leaves), "1 leaves + 7 air gives leaves")) {
    return false;
  }

  FillGrid(Grid, LOD_VOXEL_AIR);
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M,
              LodCanonicalVoxel((M & 1) != 0 ? B->Flower : B->TallGrass, 1));
  }
  if (!ExpectGroup(Grid, LOD_VOXEL_AIR, "a group of cross plants gives air")) {
    return false;
  }
  Ok("tier priority solid (opaque, leaves) > water > air");
  return true;
}

// Columns of Below up to SurfaceY - 1, Top at SurfaceY, air above.
static void FillLayered(LodVoxel *Grid, LodVoxel Below, LodVoxel Top,
                        int SurfaceY) {
  for (int X = 0; X < LOD_SECTION_SIZE; X++) {
    for (int Y = 0; Y < LOD_SECTION_SIZE; Y++) {
      for (int Z = 0; Z < LOD_SECTION_SIZE; Z++) {
        LodVoxel Value = LOD_VOXEL_AIR;
        if (Y < SurfaceY) {
          Value = Below;
        } else if (Y == SurfaceY) {
          Value = Top;
        }
        Grid[LodVoxelIndex(X, Y, Z)] = Value;
      }
    }
  }
}

static bool TestThinSurface(const TestBlocks *B, LodVoxel *Grid) {
  FillLayered(Grid, Solid(B->Dirt), Solid(B->Grass), GROUP_BASE + 1);
  if (!ExpectGroup(Grid, Solid(B->Grass),
                   "4 dirt (y=0) + 4 grass (y=1) gives grass") ||
      !Check(ReduceAt(Grid, GROUP_OUT, 1, GROUP_OUT) == Solid(B->Dirt),
             "buried dirt group stays dirt")) {
    return false;
  }

  FillLayered(Grid, Solid(B->Stone), Solid(B->Sand), GROUP_BASE + 1);
  if (!ExpectGroup(Grid, Solid(B->Sand), "4 stone (y=0) + 4 sand (y=1) gives sand")) {
    return false;
  }

  // At the grid's top edge nothing above is known; height alone decides.
  FillLayered(Grid, Solid(B->Dirt), Solid(B->Grass), TOP_GROUP_BASE + 1);
  if (!Check(ReduceAt(Grid, GROUP_OUT, TOP_GROUP_OUT, GROUP_OUT) ==
                 Solid(B->Grass),
             "grass on the grid's top layer gives grass")) {
    return false;
  }

  // Buried and evenly split: frequency ties, so the lower block id wins.
  FillGrid(Grid, Solid(B->Stone));
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M, Solid((M & 1) != 0 ? B->Dirt : B->Stone));
  }
  BlockID Lower = (B->Dirt < B->Stone) ? B->Dirt : B->Stone;
  if (!ExpectGroup(Grid, Solid(Lower), "buried 4/4 tie gives the lower id")) {
    return false;
  }
  Ok("thin surface layers survive (grass over dirt, sand over stone)");
  return true;
}

// Fills the box [Lo, Hi] (inclusive, per axis) with Value.
static void FillBox(LodVoxel *Grid, const int Lo[3], const int Hi[3], LodVoxel Value) {
  for (int X = Lo[0]; X <= Hi[0]; X++) {
    for (int Y = Lo[1]; Y <= Hi[1]; Y++) {
      for (int Z = Lo[2]; Z <= Hi[2]; Z++) {
        Grid[LodVoxelIndex(X, Y, Z)] = Value;
      }
    }
  }
}

static bool TestCanopy(const TestBlocks *B, LodVoxel *Grid) {
  // A canopy edge: 6 leaves + 1 log + 1 air, open air around the group.
  FillGrid(Grid, LOD_VOXEL_AIR);
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    SetMember(Grid, GROUP_BASE, M, Solid(B->Leaves));
  }
  SetMember(Grid, GROUP_BASE, 0, Solid(B->Log));
  SetMember(Grid, GROUP_BASE, GROUP_MEMBERS - 1, LOD_VOXEL_AIR);
  if (!ExpectGroup(Grid, Solid(B->Leaves), "6 leaves + 1 log + 1 air gives leaves")) {
    return false;
  }

  // Deep inside a canopy nothing is exposed: the log scores 0 against the
  // leaves around it and the leaves outnumber it.
  FillGrid(Grid, Solid(B->Leaves));
  SetMember(Grid, GROUP_BASE, 0, Solid(B->Log));
  if (!ExpectGroup(Grid, Solid(B->Leaves), "1 log buried in leaves gives leaves")) {
    return false;
  }

  // A trunk through the canopy: a log column with leaves all around it, the
  // canopy topped by air. Every group the trunk crosses stays leaves.
  FillGrid(Grid, LOD_VOXEL_AIR);
  FillBox(Grid, (const int[3]){0, 0, 0}, (const int[3]){GRID_LAST, TREE_CANOPY_TOP, GRID_LAST},
          Solid(B->Leaves));
  FillBox(Grid, (const int[3]){GROUP_BASE, 0, GROUP_BASE},
          (const int[3]){GROUP_BASE, TREE_TRUNK_TOP, GROUP_BASE}, Solid(B->Log));
  for (int OutY = 0; OutY < LOD_PATCH_SIZE; OutY++) {
    LodVoxel Got = ReduceAt(Grid, GROUP_OUT, OutY, GROUP_OUT);
    if (Got == Solid(B->Log)) {
      char What[CHECK_TEXT_CHARS];
      (void)snprintf(What, sizeof(What), "trunk inside the canopy stays leaves (y %d)",
                     OutY);
      return Check(false, What);
    }
  }
  Ok("canopy leaves outvote the log inside them");
  return true;
}

static bool TestTreeBase(const TestBlocks *B, LodVoxel *Grid) {
  // Grass floor at y = GROUP_BASE over dirt, a log rising from the group's
  // member 2 position into a canopy above: 4 grass (y=0) + 1 log (y=1) + 3 air.
  FillLayered(Grid, Solid(B->Dirt), Solid(B->Grass), GROUP_BASE);
  FillBox(Grid, (const int[3]){0, GROUP_BASE + TREE_LEAVES_LOW, 0},
          (const int[3]){GRID_LAST, GROUP_BASE + TREE_LEAVES_HIGH, GRID_LAST},
          Solid(B->Leaves));
  FillBox(Grid, (const int[3]){GROUP_BASE, GROUP_BASE + 1, GROUP_BASE},
          (const int[3]){GROUP_BASE, GROUP_BASE + TREE_LEAVES_LOW, GROUP_BASE},
          Solid(B->Log));
  if (!ExpectGroup(Grid, Solid(B->Grass), "4 grass + 1 tree-base log + 3 air gives grass")) {
    return false;
  }

  // The same on a beach where the trunk ends right under the leaves: the log's
  // top face touches leaves, which no longer counts as exposed.
  FillLayered(Grid, Solid(B->Stone), Solid(B->Sand), GROUP_BASE);
  FillBox(Grid, (const int[3]){0, GROUP_BASE + 2, 0}, (const int[3]){GRID_LAST, GROUP_BASE + 3, GRID_LAST},
          Solid(B->Leaves));
  FillBox(Grid, (const int[3]){GROUP_BASE, GROUP_BASE + 1, GROUP_BASE},
          (const int[3]){GROUP_BASE, GROUP_BASE + 1, GROUP_BASE}, Solid(B->Log));
  if (!ExpectGroup(Grid, Solid(B->Sand), "4 sand + 1 log under leaves + 3 air gives sand")) {
    return false;
  }
  Ok("ground outvotes a tree-base log");
  return true;
}

static bool TestSeaIce(const TestBlocks *B, LodVoxel *Grid) {
  // Water up to y = GROUP_BASE, an ice sheet on y = GROUP_BASE + 1, air above.
  FillLayered(Grid, Solid(B->Water), Solid(B->Ice), GROUP_BASE + 1);
  if (!ExpectGroup(Grid, Solid(B->Ice), "4 water + 4 ice on top gives ice") ||
      !Check(ReduceAt(Grid, GROUP_OUT, 1, GROUP_OUT) == Solid(B->Water),
             "water under the ice stays water")) {
    return false;
  }
  Ok("surface ice survives over water");
  return true;
}

static bool TestWoodenStructures(const TestBlocks *B, LodVoxel *Grid) {
  // A 2x2 planks pillar standing on grass, through the whole group above it.
  FillLayered(Grid, Solid(B->Dirt), Solid(B->Grass), GROUP_BASE - 1);
  FillBox(Grid, (const int[3]){GROUP_BASE, GROUP_BASE, GROUP_BASE},
          (const int[3]){GROUP_BASE + 1, GROUP_BASE + STRUCTURE_HEIGHT, GROUP_BASE + 1},
          Solid(B->Planks));
  if (!ExpectGroup(Grid, Solid(B->Planks), "2x2 planks pillar gives planks")) {
    return false;
  }

  // A one-block planks wall: half of every group it crosses is planks, the
  // other half air.
  FillLayered(Grid, Solid(B->Dirt), Solid(B->Grass), GROUP_BASE - 1);
  FillBox(Grid, (const int[3]){0, GROUP_BASE, GROUP_BASE},
          (const int[3]){GRID_LAST, GROUP_BASE + STRUCTURE_HEIGHT, GROUP_BASE},
          Solid(B->Planks));
  if (!ExpectGroup(Grid, Solid(B->Planks), "planks wall over air gives planks")) {
    return false;
  }

  // A cabin in a forest: a planks wall beside leaves keeps its own groups.
  FillGrid(Grid, Solid(B->Leaves));
  FillBox(Grid, (const int[3]){0, 0, GROUP_BASE}, (const int[3]){GRID_LAST, GRID_LAST, GROUP_BASE + 1},
          Solid(B->Planks));
  if (!ExpectGroup(Grid, Solid(B->Planks), "planks inside a canopy keep planks")) {
    return false;
  }
  Ok("solid wooden structures survive");
  return true;
}

// --- storage ---------------------------------------------------------------

typedef struct {
  int Distinct;
  LodStorageMode Mode;
} StorageCase;

static size_t ExpectedHeap(const StorageCase *Case) {
  switch (Case->Mode) {
  case LOD_STORAGE_PACKED4:
    return ((size_t)Case->Distinct * sizeof(LodVoxel)) + (LOD_SECTION_VOLUME / 2);
  case LOD_STORAGE_PACKED8:
    return ((size_t)Case->Distinct * sizeof(LodVoxel)) + LOD_SECTION_VOLUME;
  case LOD_STORAGE_DENSE:
    return sizeof(LodVoxel) * LOD_SECTION_VOLUME;
  case LOD_STORAGE_UNIFORM:
  default:
    return 0;
  }
}

static void FillDistinct(LodVoxel *Grid, int Distinct) {
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Grid[Idx] = LodVoxelMake((BlockID)(1 + (Idx % Distinct)),
                             (unsigned)(Idx % Distinct) & LOD_VOXEL_BIOME_MASK);
  }
}

static bool SectionMatches(const LodSection *Section, const LodVoxel *Grid) {
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    int X = Idx / (LOD_SECTION_SIZE * LOD_SECTION_SIZE);
    int Y = (Idx / LOD_SECTION_SIZE) % LOD_SECTION_SIZE;
    int Z = Idx % LOD_SECTION_SIZE;
    if (LodSectionGet(Section, X, Y, Z) != Grid[Idx]) {
      return false;
    }
  }
  return true;
}

static bool TestStorage(LodVoxel *Grid) {
  static const StorageCase CASES[] = {
      {1, LOD_STORAGE_UNIFORM},  {2, LOD_STORAGE_PACKED4},
      {16, LOD_STORAGE_PACKED4}, {17, LOD_STORAGE_PACKED8},
      {256, LOD_STORAGE_PACKED8}, {257, LOD_STORAGE_DENSE},
      {LOD_SECTION_VOLUME, LOD_STORAGE_DENSE}};
  int CaseCount = (int)(sizeof(CASES) / sizeof(CASES[0]));

  LodSection Section;
  LodSectionInit(&Section);
  // Up through every form and back down again on one section, so each
  // transition between forms is exercised in both directions.
  for (int Step = 0; Step < (2 * CaseCount) - 1; Step++) {
    int CaseIdx = (Step < CaseCount) ? Step : (2 * CaseCount) - 2 - Step;
    const StorageCase *Case = &CASES[CaseIdx];
    FillDistinct(Grid, Case->Distinct);
    char What[CHECK_TEXT_CHARS];
    (void)snprintf(What, sizeof(What), "storage with %d distinct values",
                   Case->Distinct);
    if (!Check(LodSectionEncode(&Section, Grid), What) ||
        !Check(Section.Mode == Case->Mode, What) ||
        !Check(LodSectionHeapBytes(&Section) == ExpectedHeap(Case), What) ||
        !Check(SectionMatches(&Section, Grid), What)) {
      LodSectionFree(&Section);
      return false;
    }
  }
  LodSectionFree(&Section);
  Ok("storage round trip uniform <-> packed4 <-> packed8 <-> dense");
  return true;
}

// --- synthetic terrain -----------------------------------------------------

static uint32_t ColumnNoise(int X, int Z) {
  uint32_t Hash = ((uint32_t)X * COLUMN_MIX_X) ^ ((uint32_t)Z * COLUMN_MIX_Z);
  return Hash ^ (Hash >> COLUMN_MIX_SHIFT);
}

static BlockID SyntheticBlock(const TestBlocks *B, int X, int Y, int Z) {
  uint32_t Noise = ColumnNoise(X, Z);
  int Height = GROUND_BASE + (int)(Noise % (uint32_t)GROUND_RANGE);
  if (Y < Height - SOIL_DEPTH) {
    return B->Stone;
  }
  if (Y < Height) {
    return B->Dirt;
  }
  if (Y == Height) {
    return (Height <= SYN_SEA) ? B->Sand : B->Grass;
  }
  if (Y <= SYN_SEA) {
    return B->Water;
  }
  if (Y == Height + 1 && (Noise >> BYTE_BITS) % FLOWER_ODDS == 0U) {
    return B->TallGrass;
  }
  bool Canopy = ColumnNoise(X / CANOPY_SPACING, Z / CANOPY_SPACING) %
                    CANOPY_ODDS ==
                0U;
  if (Canopy && Y >= Height + CANOPY_LOW && Y <= Height + CANOPY_HIGH) {
    return B->Leaves;
  }
  return BLOCK_ID_AIR;
}

static void SyntheticChunkPatch(const TestBlocks *B, LodVoxel *Grid, int ChunkX,
                                int ChunkY, int ChunkZ, LodPatch8 *Out) {
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        int Wx = (ChunkX * CHUNK_SIZE) + X;
        int Wy = (ChunkY * CHUNK_SIZE) + Y;
        int Wz = (ChunkZ * CHUNK_SIZE) + Z;
        unsigned Biome = (unsigned)(((Wx >> BIOME_PATCH_SHIFT) +
                                     (Wz >> BIOME_PATCH_SHIFT)) &
                                    (BIOME_VARIANTS - 1));
        Grid[LodVoxelIndex(X, Y, Z)] =
            LodCanonicalVoxel(SyntheticBlock(B, Wx, Wy, Wz), Biome);
      }
    }
  }
  LodDownsampleSection(Grid, 1, Out);
}

static void ChunkOfIndex(const int Base[3], int Idx, int Out[3]) {
  Out[0] = Base[0] + (Idx & 1);
  Out[1] = Base[1] + ((Idx >> 1) & 1);
  Out[2] = Base[2] + ((Idx >> 2) & 1);
}

static uint64_t StoreHash(const LodStore *Store, int MaxLevel) {
  uint64_t Hash = 0;
  for (int Level = 1; Level <= MaxLevel; Level++) {
    Hash = (Hash ^ LodStoreLevelHash(Store, Level)) * COMBINE_MULTIPLIER;
  }
  return Hash;
}

static void MakeOrder(int Permutation, int Order[TEST_CHUNKS]) {
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    Order[Idx] = (Permutation == 1) ? TEST_CHUNKS - 1 - Idx : Idx;
  }
  if (Permutation < 2) {
    return;
  }
  uint64_t State = (uint64_t)Permutation;
  for (int Idx = TEST_CHUNKS - 1; Idx > 0; Idx--) {
    State = (State * LCG_MULTIPLIER) + LCG_INCREMENT;
    int Pick = (int)((State >> LCG_OUTPUT_SHIFT) % (uint64_t)(Idx + 1));
    int Swap = Order[Idx];
    Order[Idx] = Order[Pick];
    Order[Pick] = Swap;
  }
}

// Fresh store, the 8 patches written in the permutation's order.
static bool IngestPermutation(const LodPatch8 *Patches, const int Base[3],
                              int Permutation, LodStore *Out) {
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  if (!LodStoreInit(Out, &Config)) {
    return Check(false, "store allocation");
  }
  int Order[TEST_CHUNKS];
  MakeOrder(Permutation, Order);
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    int ChunkPos[3];
    ChunkOfIndex(Base, Order[Idx], ChunkPos);
    LodWriteResult Result = LodStoreWriteChunk(
        Out, ChunkPos[0], ChunkPos[1], ChunkPos[2], &Patches[Order[Idx]],
        LOD_ORIGIN_INGESTED);
    if (!Check(Result == LOD_WRITE_APPLIED, "ingest write applied")) {
      LodStoreFree(Out);
      return false;
    }
  }
  return true;
}

// Every permutation must give the identity order's hash at levels 1..Levels.
static bool CheckOrderIndependence(const LodPatch8 *Patches, const int Base[3],
                                   int Levels, uint64_t *OutHash) {
  uint64_t Reference = 0;
  for (int Perm = 0; Perm < TEST_PERMUTATIONS; Perm++) {
    LodStore Store;
    if (!IngestPermutation(Patches, Base, Perm, &Store)) {
      return false;
    }
    uint64_t Hash = StoreHash(&Store, Levels);
    LodStoreFree(&Store);
    if (Perm == 0) {
      Reference = Hash;
    } else if (Hash != Reference) {
      LogError("LOD_TEST: FAIL ingestion order %d gives hash %016llx, identity "
               "gives %016llx",
               Perm, (unsigned long long)Hash, (unsigned long long)Reference);
      return false;
    }
  }
  *OutHash = Reference;
  return true;
}

static bool TestSyntheticHash(LodTestScratch *S) {
  static const int BASE[3] = {0, 0, 0};
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    int ChunkPos[3];
    ChunkOfIndex(BASE, Idx, ChunkPos);
    SyntheticChunkPatch(&S->Blocks, S->Grid, ChunkPos[0], ChunkPos[1], ChunkPos[2],
                        &S->Synthetic[Idx]);
  }
  uint64_t Hash = 0;
  if (!CheckOrderIndependence(S->Synthetic, BASE, ORDER_HASH_LEVELS, &Hash)) {
    return false;
  }
  if (Hash != LOD_EXPECTED_SYNTHETIC_HASH) {
    LogError("LOD_TEST: FAIL synthetic hash %016llx, expected %016llx",
             (unsigned long long)Hash,
             (unsigned long long)LOD_EXPECTED_SYNTHETIC_HASH);
    return false;
  }
  LogInfo("LOD_TEST: ok fixed synthetic hash %016llx over levels 1-3, same for "
          "%d ingestion orders",
          (unsigned long long)Hash, TEST_PERMUTATIONS);
  return true;
}

// --- real terrain ------------------------------------------------------------

static bool GenerateRealChunk(Chunk *Out, int ChunkX, int ChunkY, int ChunkZ,
                              uint64_t Seed) {
  const ColumnEntry *Column = ColumnCacheLookup(
      GetColumnCache(COLUMN_CACHE_MAIN_SLOT), ChunkX, ChunkZ, Seed);
  if (Column == NULL) {
    return false;
  }
  // A private copy: the feature pass looks up neighbouring columns in the
  // main-thread cache, which may reuse the slot Column points into.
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
  PlaceChunkFeatures(Out, GetColumnCache(COLUMN_CACHE_MAIN_SLOT), true);
  PlaceChunkFlora(Out, &SLocal);
  return true;
}

// The snapshot the mesher would capture, interior only (margins stay air).
static void SnapshotFromChunk(const Chunk *Source, ChunkSnapshot *Out) {
  memset(Out, 0, sizeof(*Out));
  Out->ChunkX = Source->ChunkX;
  Out->ChunkY = Source->ChunkY;
  Out->ChunkZ = Source->ChunkZ;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        Out->Blocks[X + 1][Y + 1][Z + 1] = ChunkGetLocal(Source, X, Y, Z);
      }
    }
  }
  for (int Cx = 0; Cx < BIOME_CELLS_PER_CHUNK; Cx++) {
    for (int Cy = 0; Cy < BIOME_CELLS_PER_CHUNK; Cy++) {
      for (int Cz = 0; Cz < BIOME_CELLS_PER_CHUNK; Cz++) {
        Out->BiomeCells[Cx + SNAPSHOT_BIOME_MARGIN][Cy][Cz + SNAPSHOT_BIOME_MARGIN] =
            Source->BiomeMap[Cx][Cy][Cz];
        Out->BiomeCellPresent[Cx + SNAPSHOT_BIOME_MARGIN][Cy][Cz + SNAPSHOT_BIOME_MARGIN] = 1;
      }
    }
  }
}

static void PatchFromChunk(const Chunk *Source, LodVoxel *Grid, LodPatch8 *Out) {
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        Grid[LodVoxelIndex(X, Y, Z)] = LodCanonicalVoxel(
            ChunkGetLocal(Source, X, Y, Z),
            GetChunkBiomeAtLocal(Source, X, Y, Z));
      }
    }
  }
  LodDownsampleSection(Grid, 1, Out);
}

// Block and biome of every voxel equal; light is left to the light checks.
static bool PatchKeysEqual(const LodPatch8 *A, const LodPatch8 *B) {
  for (int Idx = 0; Idx < LOD_PATCH_VOLUME; Idx++) {
    if ((A->Voxels[Idx] & VOXEL_KEY_MASK) != (B->Voxels[Idx] & VOXEL_KEY_MASK)) {
      return false;
    }
  }
  return true;
}

// An odd base puts the 2x2x2 block across level-1 section borders, so the
// order test covers writes into several sections and their parents.
static int OddBaseCovering(int Coord) { return (LodFloorShift(Coord - 1, 1) * 2) + 1; }

static bool BuildRealPatches(LodTestScratch *S) {
  uint64_t Seed = GetWorldSeed();
  SpawnPoint Spawn = FindSpawnColumn(Seed);
  S->RealBase[0] = OddBaseCovering(LodFloorShift(Spawn.X, 4));
  S->RealBase[1] = OddBaseCovering(LodFloorShift(Spawn.Surface, 4));
  S->RealBase[2] = OddBaseCovering(LodFloorShift(Spawn.Z, 4));

  int SolidBlocks = 0;
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    int ChunkPos[3];
    ChunkOfIndex(S->RealBase, Idx, ChunkPos);
    if (!Check(GenerateRealChunk(S->Generated, ChunkPos[0], ChunkPos[1], ChunkPos[2], Seed),
               "real chunk generation")) {
      return false;
    }
    SolidBlocks += S->Generated->SolidBlockCount;
    PatchFromChunk(S->Generated, S->Grid, &S->Real[Idx]);

    LodPatch8 ViaSnapshot;
    SnapshotFromChunk(S->Generated, S->Snapshot);
    LodDownsampleSnapshot(S->Snapshot, &ViaSnapshot);
    if (!Check(PatchKeysEqual(&ViaSnapshot, &S->Real[Idx]),
               "snapshot path equals the chunk path (block and biome)")) {
      return false;
    }
  }
  LogInfo("LOD_TEST: ok 8 real chunks at (%d, %d, %d) near spawn, %d solid "
          "blocks, snapshot path equals chunk path",
          S->RealBase[0], S->RealBase[1], S->RealBase[2], SolidBlocks);
  return true;
}

static void LogStoreStats(const LodStore *Store, const char *Label) {
  LodStoreStats Stats;
  LodStoreGetStats(Store, &Stats);
  char Levels[CHECK_TEXT_CHARS] = {0};
  size_t Used = 0;
  for (int Level = 1; Level <= LOD_MAX_LEVEL && Used < sizeof(Levels); Level++) {
    int Wrote = snprintf(Levels + Used, sizeof(Levels) - Used, "%sL%d %d",
                         (Level > 1) ? ", " : "", Level,
                         Stats.SectionsPerLevel[Level]);
    if (Wrote < 0) {
      break;
    }
    Used += (size_t)Wrote;
  }
  LogInfo("LOD_TEST: %s: %d sections (%s); uniform %d, packed4 %d, packed8 %d, "
          "dense %d; %zu bytes (%zu sections, %zu table)",
          Label, Stats.Sections, Levels,
          Stats.SectionsPerMode[LOD_STORAGE_UNIFORM],
          Stats.SectionsPerMode[LOD_STORAGE_PACKED4],
          Stats.SectionsPerMode[LOD_STORAGE_PACKED8],
          Stats.SectionsPerMode[LOD_STORAGE_DENSE], Stats.TotalBytes,
          Stats.SectionBytes, Stats.TableBytes);
}

// Writing every chunk deferred and flushing once must equal writing and
// propagating them one at a time.
static bool TestDeferredEqualsImmediate(LodTestScratch *S) {
  LodStore Immediate;
  if (!IngestPermutation(S->Real, S->RealBase, 0, &Immediate)) {
    return false;
  }
  uint64_t Expected = StoreHash(&Immediate, LOD_MAX_LEVEL);
  LodStoreFree(&Immediate);

  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  LodStore Deferred;
  if (!Check(LodStoreInit(&Deferred, &Config), "store allocation")) {
    return false;
  }
  int Order[TEST_CHUNKS];
  MakeOrder(TEST_PERMUTATIONS - 1, Order);
  bool Passed = true;
  for (int Idx = 0; Idx < TEST_CHUNKS && Passed; Idx++) {
    int ChunkPos[3];
    ChunkOfIndex(S->RealBase, Order[Idx], ChunkPos);
    Passed = Check(LodStoreWritePatchDeferred(&Deferred, 1, ChunkPos[0],
                                              ChunkPos[1], ChunkPos[2],
                                              &S->Real[Order[Idx]],
                                              LOD_ORIGIN_INGESTED) ==
                       LOD_WRITE_APPLIED,
                   "deferred write applied");
  }
  Passed = Passed && Check(LodStoreFlush(&Deferred), "flush") &&
           Check(Deferred.PendingCount == 0, "flush empties the pending set") &&
           Check(StoreHash(&Deferred, LOD_MAX_LEVEL) == Expected,
                 "one flush after 8 deferred writes equals 8 immediate writes");
  LodStoreFree(&Deferred);

  // The batch path: every chunk first written as stone, then (later Sequence,
  // earlier in the array) with its real patch; the later write must win.
  LodPatch8 Stone;
  LodPatchFill(&Stone, Solid(S->Blocks.Stone));
  LodChunkWrite Writes[2 * TEST_CHUNKS];
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    int ChunkPos[3];
    ChunkOfIndex(S->RealBase, Order[Idx], ChunkPos);
    Writes[Idx] = (LodChunkWrite){.ChunkX = ChunkPos[0],
                                  .ChunkY = ChunkPos[1],
                                  .ChunkZ = ChunkPos[2],
                                  .Sequence = TEST_CHUNKS + Idx,
                                  .Patch = &S->Real[Order[Idx]]};
    Writes[TEST_CHUNKS + Idx] = (LodChunkWrite){.ChunkX = ChunkPos[0],
                                                .ChunkY = ChunkPos[1],
                                                .ChunkZ = ChunkPos[2],
                                                .Sequence = Idx,
                                                .Patch = &Stone};
  }
  LodStore Batched;
  if (!Check(LodStoreInit(&Batched, &Config), "store allocation")) {
    return false;
  }
  LodBatchResult Result;
  LodStoreWriteChunksDeferred(&Batched, Writes, 2 * TEST_CHUNKS, &Result);
  Passed = Passed &&
           Check(Result.Applied == 2 * TEST_CHUNKS && Result.Failed == 0 &&
                     Result.OutOfRange == 0,
                 "batch writes applied") &&
           Check(LodStoreFlush(&Batched), "batch flush") &&
           Check(StoreHash(&Batched, LOD_MAX_LEVEL) == Expected,
                 "a batch with superseded writes equals immediate writes");
  LodStoreFree(&Batched);
  if (Passed) {
    Ok("deferred and batched writes with a single flush equal immediate "
       "propagation");
  }
  return Passed;
}

// A snapshot holding Ids (a callback per cell) and per-cell biomes, interior
// only, like the mesher's capture.
typedef BlockID (*CellBlockFn)(const TestBlocks *B, int X, int Y, int Z);

static void FillSnapshot(ChunkSnapshot *Snap, const TestBlocks *B,
                         CellBlockFn Block, int ChunkX, int ChunkY, int ChunkZ,
                         unsigned BiomeSalt) {
  memset(Snap, 0, sizeof(*Snap));
  Snap->ChunkX = ChunkX;
  Snap->ChunkY = ChunkY;
  Snap->ChunkZ = ChunkZ;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        Snap->Blocks[X + 1][Y + 1][Z + 1] =
            Block(B, (ChunkX * CHUNK_SIZE) + X, (ChunkY * CHUNK_SIZE) + Y,
                  (ChunkZ * CHUNK_SIZE) + Z);
      }
    }
  }
  for (int Cx = 0; Cx < BIOME_CELLS_PER_CHUNK; Cx++) {
    for (int Cy = 0; Cy < BIOME_CELLS_PER_CHUNK; Cy++) {
      for (int Cz = 0; Cz < BIOME_CELLS_PER_CHUNK; Cz++) {
        Snap->BiomeCells[Cx + SNAPSHOT_BIOME_MARGIN][Cy][Cz + SNAPSHOT_BIOME_MARGIN] = (unsigned char)(
            ColumnNoise(Cx + (int)BiomeSalt, (Cy * BIOME_CELLS_PER_CHUNK) + Cz) %
            (uint32_t)NOISE_BIOMES);
        Snap->BiomeCellPresent[Cx + SNAPSHOT_BIOME_MARGIN][Cy][Cz + SNAPSHOT_BIOME_MARGIN] = 1;
      }
    }
  }
}

// Every block kind the rule distinguishes, scattered with no structure, so
// most groups are mixed and every tie-break is exercised.
static BlockID NoiseBlock(const TestBlocks *B, int X, int Y, int Z) {
  BlockID Kinds[NOISE_BLOCK_KINDS] = {
      BLOCK_ID_AIR, B->Stone,  B->Dirt,   B->Grass,    B->Sand,
      B->Water,     B->Leaves, B->Flower, B->TallGrass};
  uint32_t Noise = ColumnNoise(X + (Y * CHUNK_SIZE), Z - Y);
  return Kinds[Noise % (uint32_t)NOISE_BLOCK_KINDS];
}

// The per-voxel reference: canonical voxels with their own biome, through
// LodDownsampleSection.
static void ReferencePatch(const ChunkSnapshot *Snap, LodVoxel *Grid,
                           LodPatch8 *Out) {
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        Grid[LodVoxelIndex(X, Y, Z)] =
            LodCanonicalVoxel(Snap->Blocks[X + 1][Y + 1][Z + 1],
                              SnapshotLocalBiome(Snap, X, Y, Z));
      }
    }
  }
  LodDownsampleSection(Grid, 1, Out);
}

// Noise sky light over the whole snapshot, margins included.
static void FillSnapshotLight(ChunkSnapshot *Snap, unsigned Salt) {
  for (int X = 0; X < SNAPSHOT_BLOCK_SPAN; X++) {
    for (int Y = 0; Y < SNAPSHOT_BLOCK_SPAN; Y++) {
      for (int Z = 0; Z < SNAPSHOT_BLOCK_SPAN; Z++) {
        Snap->SkyLight[X][Y][Z] = (uint8_t)(ColumnNoise(X + (int)Salt, (Y * SNAPSHOT_BLOCK_SPAN) + Z) %
                                            (uint32_t)(LOD_VOXEL_LIGHT_MAX + 1));
      }
    }
  }
}

// The level-1 light rule written out directly: the members holding the
// winning block that light can reach (the cell itself or a face neighbour not
// opaque) give the brightest of those cells, and the voxel takes their
// rounded mean, 0 when none is reached.
static unsigned ReferenceGroupLight(const ChunkSnapshot *Snap, BlockID Winner,
                                    int BaseX, int BaseY, int BaseZ) {
  static const int STEPS[FACE_STEPS][3] = {{-1, 0, 0}, {1, 0, 0},  {0, -1, 0},
                                           {0, 1, 0},  {0, 0, -1}, {0, 0, 1}};
  unsigned Sum = 0;
  unsigned Count = 0;
  for (int Dx = 0; Dx < 2; Dx++) {
    for (int Dy = 0; Dy < 2; Dy++) {
      for (int Dz = 0; Dz < 2; Dz++) {
        int X = BaseX + Dx + 1;
        int Y = BaseY + Dy + 1;
        int Z = BaseZ + Dz + 1;
        if (Snap->Blocks[X][Y][Z] != Winner) {
          continue;
        }
        bool Reached = SkyLightOpacity(Snap->Blocks[X][Y][Z]) < SKY_LIGHT_OPACITY_OPAQUE;
        unsigned Best = Reached ? Snap->SkyLight[X][Y][Z] : 0U;
        for (int Step = 0; Step < FACE_STEPS; Step++) {
          int Nx = X + STEPS[Step][0];
          int Ny = Y + STEPS[Step][1];
          int Nz = Z + STEPS[Step][2];
          if (SkyLightOpacity(Snap->Blocks[Nx][Ny][Nz]) < SKY_LIGHT_OPACITY_OPAQUE) {
            Reached = true;
            Best = (Snap->SkyLight[Nx][Ny][Nz] > Best) ? Snap->SkyLight[Nx][Ny][Nz] : Best;
          }
        }
        if (Reached) {
          Sum += Best;
          Count++;
        }
      }
    }
  }
  return (Count > 0U) ? (Sum + (Count / 2U)) / Count : 0U;
}

static bool TestFusedSnapshotPath(LodTestScratch *S) {
  int Checked = 0;
  int LitVoxels = 0;
  for (int Kind = 0; Kind < 2; Kind++) {
    CellBlockFn Block = (Kind == 0) ? SyntheticBlock : NoiseBlock;
    int Count = (Kind == 0) ? TEST_CHUNKS : NOISE_CHUNKS;
    for (int Idx = 0; Idx < Count; Idx++) {
      FillSnapshot(S->Snapshot, &S->Blocks, Block, Idx & 1, (Idx >> 1) & 1,
                   (Idx >> 2) & 1, (unsigned)((Kind * TEST_CHUNKS) + Idx));
      FillSnapshotLight(S->Snapshot, (unsigned)((Kind * TEST_CHUNKS) + Idx));
      LodPatch8 Fused;
      LodPatch8 Reference;
      LodDownsampleSnapshot(S->Snapshot, &Fused);
      ReferencePatch(S->Snapshot, S->Grid, &Reference);
      if (!Check(PatchKeysEqual(&Fused, &Reference),
                 "fused snapshot downsample equals the per-voxel rule")) {
        return false;
      }
      for (int X = 0; X < LOD_PATCH_SIZE; X++) {
        for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
          for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
            LodVoxel Voxel = Fused.Voxels[LodPatchIndex(X, Y, Z)];
            unsigned Expected = LOD_VOXEL_DEFAULT_SKY_LIGHT;
            if (Voxel != LOD_VOXEL_AIR) {
              Expected = ReferenceGroupLight(S->Snapshot, LodVoxelBlock(Voxel), X * 2,
                                             Y * 2, Z * 2);
              LitVoxels += (Expected > 0U) ? 1 : 0;
            }
            if (!Check(LodVoxelSkyLight(Voxel) == Expected &&
                           LodVoxelBlockLight(Voxel) == LOD_VOXEL_DEFAULT_BLOCK_LIGHT,
                       "level-1 light is the exposed members' mean surface light")) {
              return false;
            }
          }
        }
      }
      Checked++;
    }
  }
  LogInfo("LOD_TEST: ok fused snapshot downsample equals the per-voxel rule on "
          "%d chunks (terrain and noise, varied biomes); level-1 light matches the "
          "reference on every voxel (%d lit)",
          Checked, LitVoxels);
  return true;
}

// --- sky light through the levels -------------------------------------------

static LodVoxel Lit(BlockID Id, unsigned Light) {
  return LodVoxelPack(Id, 0, Light, LOD_VOXEL_DEFAULT_BLOCK_LIGHT);
}

// Two grass members lit 12 and 13 beside one log lit 15, every member equally
// exposed: grass must vote as one value (two members against one) and take
// their exposure-weighted mean, 12.5 rounded to 13. Split by light, the three
// values would tie and the light would be one member's, not the mean.
static bool TestLightVoting(const TestBlocks *B, LodVoxel *Grid) {
  FillGrid(Grid, LOD_VOXEL_AIR);
  SetMember(Grid, GROUP_BASE, 0, Lit(B->Grass, VOTE_LIGHT_LOW));
  SetMember(Grid, GROUP_BASE, 1, Lit(B->Grass, VOTE_LIGHT_HIGH));
  SetMember(Grid, GROUP_BASE, 4, Lit(B->Log, VOTE_LOG_LIGHT));
  LodVoxel Won = ReduceAt(Grid, GROUP_OUT, GROUP_OUT, GROUP_OUT);
  bool Passed = Check(LodVoxelBlock(Won) == B->Grass,
                      "members differing only in light vote as one value") &&
                Check(LodVoxelSkyLight(Won) == VOTE_LIGHT_MEAN,
                      "the winner takes the exposure-weighted mean of its members");

  // All one block, lit alike: unchanged; lit unevenly: still that block.
  FillGrid(Grid, Lit(B->Stone, 0));
  Passed = Passed && Check(ReduceAt(Grid, GROUP_OUT, GROUP_OUT, GROUP_OUT) == Lit(B->Stone, 0),
                           "uniform dark rock stays uniform dark rock");
  SetMember(Grid, GROUP_BASE, TOP_CORNER_MEMBER, Lit(B->Stone, SHADED_LIGHT));
  Won = ReduceAt(Grid, GROUP_OUT, GROUP_OUT, GROUP_OUT);
  Passed = Passed && Check(LodVoxelBlock(Won) == B->Stone && LodVoxelSkyLight(Won) <= SHADED_LIGHT,
                           "one lit member does not split rock");
  if (Passed) {
    Ok("2x2x2 vote groups by (block, biome): light 12/13 grass beats a log as one "
       "candidate and takes the weighted mean 13");
  }
  return Passed;
}

// Every air voxel of every section is the one canonical value.
static bool AirIsCanonical(const LodStore *Store, LodVoxel *Grid) {
  for (int Idx = 0; Idx < Store->Capacity; Idx++) {
    const LodStoreSlot *Slot = &Store->Slots[Idx];
    if (Slot->Level <= 0) {
      continue;
    }
    LodSectionDecode(Slot->Section, Grid);
    for (int Voxel = 0; Voxel < LOD_SECTION_VOLUME; Voxel++) {
      if (LodClassifyBlock(LodVoxelBlock(Grid[Voxel])) == LOD_CLASS_AIR &&
          Grid[Voxel] != LOD_VOXEL_AIR) {
        return false;
      }
    }
  }
  return true;
}

// A lit ground row under air, open on one half (15) and shaded on the other
// (9), with dark rock under it: ingested, the light must reach levels 1-3
// unchanged on the ground's top voxels, rock stay 0, air stay canonical.
static bool TestLightPropagation(const TestBlocks *B, LodVoxel *Grid) {
  LodPatch8 Ground;
  LodPatch8 Air;
  LodPatchFill(&Air, LOD_VOXEL_AIR);
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  LodStore Store;
  if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
    return false;
  }
  bool Passed = true;
  for (int Idx = 0; Idx < TEST_CHUNKS && Passed; Idx++) {
    int ChunkPos[3];
    static const int ORIGIN[3] = {0, 0, 0};
    ChunkOfIndex(ORIGIN, Idx, ChunkPos);
    for (int X = 0; X < LOD_PATCH_SIZE; X++) {
      for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
        for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
          // Level-1 x of the voxel within the 2x2x2 chunk block.
          int SectionX = (ChunkPos[0] * LOD_PATCH_SIZE) + X;
          unsigned Light = (SectionX < LOD_PATCH_SIZE) ? (unsigned)LOD_VOXEL_LIGHT_MAX
                                                       : (unsigned)SHADED_LIGHT;
          Ground.Voxels[LodPatchIndex(X, Y, Z)] =
              (Y == GROUND_ROW) ? Lit(B->Grass, Light) : Lit(B->Stone, 0);
        }
      }
    }
    Passed = Check(LodStoreWriteChunk(&Store, ChunkPos[0], ChunkPos[1], ChunkPos[2],
                                      (ChunkPos[1] == 0) ? &Ground : &Air,
                                      LOD_ORIGIN_INGESTED) == LOD_WRITE_APPLIED,
                   "lit ground write applied");
  }
  for (int Level = 1; Level <= LIGHT_LEVELS && Passed; Level++) {
    const LodSection *Section = LodStoreFind(&Store, Level, 0, 0, 0);
    // The 32-block block spans 32 >> Level voxels at this level; the ground's
    // top voxel row is the highest one under the middle.
    int Span = (2 * CHUNK_SIZE) >> Level;
    int Top = (Span / 2) - 1;
    LodVoxel Open = (Section != NULL) ? LodSectionGet(Section, 0, Top, 0) : 0U;
    LodVoxel Shade = (Section != NULL) ? LodSectionGet(Section, Span - 1, Top, 0) : 0U;
    LodVoxel Rock = (Section != NULL) ? LodSectionGet(Section, 0, 0, 0) : 0U;
    LodVoxel Above = (Section != NULL) ? LodSectionGet(Section, 0, Top + 1, 0) : 0U;
    Passed = Check(Section != NULL, "every level holds the lit ground") &&
             Check(LodVoxelBlock(Open) == B->Grass &&
                       LodVoxelSkyLight(Open) == LOD_VOXEL_LIGHT_MAX,
                   "open ground keeps 15 up the levels") &&
             Check(LodVoxelBlock(Shade) == B->Grass && LodVoxelSkyLight(Shade) == SHADED_LIGHT,
                   "shaded ground keeps its light up the levels") &&
             Check(LodVoxelBlock(Rock) == B->Stone && LodVoxelSkyLight(Rock) == 0U,
                   "buried rock stays dark") &&
             Check(Above == LOD_VOXEL_AIR, "air over the ground is canonical");
  }
  Passed = Passed && Check(AirIsCanonical(&Store, Grid),
                           "every air voxel of every level is LOD_VOXEL_AIR");
  LodStoreFree(&Store);
  if (Passed) {
    Ok("sky light carried through levels 1-3 (open 15, shade 9, rock 0), air "
       "canonical everywhere");
  }
  return Passed;
}

// Sections stay DENSE while writes arrive and are compacted later: the content
// hash must not depend on whether a section is hot, and once compacted every
// section must hold exactly the storage an immediate write would have given.
static bool TestHotSections(LodTestScratch *S) {
  LodStore Immediate;
  if (!IngestPermutation(S->Real, S->RealBase, 0, &Immediate)) {
    return false;
  }
  uint64_t Expected = StoreHash(&Immediate, LOD_MAX_LEVEL);
  LodStoreStats Reference;
  LodStoreGetStats(&Immediate, &Reference);
  LodStoreFree(&Immediate);

  bool Passed = true;
  for (int Bounded = 0; Bounded < 2 && Passed; Bounded++) {
    LodStoreConfig Config;
    LodStoreDefaultConfig(&Config);
    if (Bounded != 0) {
      Config.HotLimit = SMALL_HOT_LIMIT;
    }
    LodStore Store;
    if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
      return false;
    }
    int MaxHot = 0;
    for (int Idx = 0; Idx < TEST_CHUNKS && Passed; Idx++) {
      int ChunkPos[3];
      ChunkOfIndex(S->RealBase, Idx, ChunkPos);
      Passed = Check(LodStoreWritePatchDeferred(&Store, 1, ChunkPos[0],
                                                ChunkPos[1], ChunkPos[2],
                                                &S->Real[Idx],
                                                LOD_ORIGIN_INGESTED) ==
                         LOD_WRITE_APPLIED,
                     "hot write applied");
      MaxHot = (Store.HotLive > MaxHot) ? Store.HotLive : MaxHot;
    }
    while (Passed && Store.PendingCount > 0) {
      Passed = Check(LodStoreFlushSome(&Store, Store.PendingCount),
                     "propagation without compaction");
      MaxHot = (Store.HotLive > MaxHot) ? Store.HotLive : MaxHot;
    }
    LodStoreStats Hot;
    LodStoreGetStats(&Store, &Hot);
    Passed = Passed &&
             Check(StoreHash(&Store, LOD_MAX_LEVEL) == Expected,
                   "hot sections hash like compacted ones") &&
             Check(Bounded == 0 || MaxHot <= SMALL_HOT_LIMIT,
                   "the hot set never exceeds its limit");
    if (Bounded == 0) {
      Passed = Passed && Check(Hot.HotSections > 0 &&
                                   Hot.SectionsPerMode[LOD_STORAGE_DENSE] > 0,
                               "unbounded writes leave sections hot");
    }
    Passed = Passed && Check(LodStoreCompactAll(&Store), "compaction");
    LodStoreStats Compacted;
    LodStoreGetStats(&Store, &Compacted);
    Passed =
        Passed && Check(Compacted.HotSections == 0, "compaction empties the hot set") &&
        Check(StoreHash(&Store, LOD_MAX_LEVEL) == Expected,
              "compaction keeps the content hash") &&
        Check(Compacted.SectionBytes == Reference.SectionBytes &&
                  memcmp(Compacted.SectionsPerMode, Reference.SectionsPerMode,
                         sizeof(Reference.SectionsPerMode)) == 0,
              "compacted storage equals an immediate write's") &&
        Check(LodStoreBytes(&Store) == Compacted.TotalBytes,
              "running byte count matches after compaction");
    if (Passed) {
      LogInfo("LOD_TEST: ok %s hot set: peak %d dense sections, hash and "
              "compacted storage (%zu bytes) equal immediate writes",
              (Bounded != 0) ? "bounded" : "unbounded", MaxHot,
              Compacted.SectionBytes);
    }
    LodStoreFree(&Store);
  }
  return Passed;
}

static bool TestRealOrder(LodTestScratch *S) {
  uint64_t Hash = 0;
  if (!CheckOrderIndependence(S->Real, S->RealBase, LOD_MAX_LEVEL, &Hash)) {
    return false;
  }
  LodStore Store;
  if (!IngestPermutation(S->Real, S->RealBase, 0, &Store)) {
    return false;
  }
  LogStoreStats(&Store, "real 2x2x2 chunks");
  LodStoreFree(&Store);
  LogInfo("LOD_TEST: ok real terrain hash %016llx over levels 1-%d, same for %d "
          "ingestion orders",
          (unsigned long long)Hash, LOD_MAX_LEVEL, TEST_PERMUTATIONS);
  return true;
}

// --- uniform fast path ---------------------------------------------------------

// The patch of a chunk the mesher never builds (uniform rock, all air) must be
// the one its snapshot would have produced.
static bool TestUniformFastPath(LodTestScratch *S) {
  enum { BIOME_STRIDE_Y = 2, BIOME_STRIDE_Z = 3, BIOME_MODULUS = 7 };
  Chunk *Uniform = S->Generated;
  BlockID Ids[2] = {S->Blocks.Stone, BLOCK_ID_AIR};
  for (int Case = 0; Case < 2; Case++) {
    ChunkResetStorage(Uniform, Ids[Case]);
    for (int X = 0; X < BIOME_CELLS_PER_CHUNK; X++) {
      for (int Y = 0; Y < BIOME_CELLS_PER_CHUNK; Y++) {
        for (int Z = 0; Z < BIOME_CELLS_PER_CHUNK; Z++) {
          Uniform->BiomeMap[X][Y][Z] = (unsigned char)(
              (X + (BIOME_STRIDE_Y * Y) + (BIOME_STRIDE_Z * Z)) % BIOME_MODULUS);
        }
      }
    }
    LodPatch8 ViaSnapshot;
    LodPatch8 Fast;
    SnapshotFromChunk(Uniform, S->Snapshot);
    LodDownsampleSnapshot(S->Snapshot, &ViaSnapshot);
    LodDownsampleUniformChunk(Ids[Case], Uniform->BiomeMap, &Fast);
    if (!Check(memcmp(&ViaSnapshot, &Fast, sizeof(LodPatch8)) == 0,
               "uniform fast path equals the snapshot path")) {
      return false;
    }
  }
  Ok("uniform fast path (rock with varied biomes, air) equals the snapshot path");
  return true;
}

// --- edits -------------------------------------------------------------------

static void FillPatch(LodPatch8 *Patch, LodVoxel Value) {
  for (int Idx = 0; Idx < LOD_PATCH_VOLUME; Idx++) {
    Patch->Voxels[Idx] = Value;
  }
}

// Voxel of the level-Level section that holds the chunk's lowest corner block.
static const LodSection *SectionOfChunk(const LodStore *Store, int Level,
                                        const int ChunkPos[3], int Voxel[3]) {
  int Section[3];
  for (int Axis = 0; Axis < 3; Axis++) {
    Section[Axis] = LodFloorShift(ChunkPos[Axis], Level);
    int Block = ChunkPos[Axis] * CHUNK_SIZE;
    Voxel[Axis] = LodFloorShift(Block, Level) - (Section[Axis] * LOD_SECTION_SIZE);
  }
  return LodStoreFind(Store, Level, Section[0], Section[1], Section[2]);
}

static bool AllUniformAir(const LodStore *Store) {
  for (int Idx = 0; Idx < Store->Capacity; Idx++) {
    const LodStoreSlot *Slot = &Store->Slots[Idx];
    if (Slot->Level > 0 && (Slot->Section->Mode != LOD_STORAGE_UNIFORM ||
                            Slot->Section->Uniform != LOD_VOXEL_AIR)) {
      return false;
    }
  }
  return true;
}

static bool TestEditPropagation(const TestBlocks *B, const int Base[3]) {
  LodPatch8 *Air = (LodPatch8 *)malloc(sizeof(LodPatch8) * TEST_CHUNKS);
  if (!Check(Air != NULL, "edit scratch allocation")) {
    return false;
  }
  for (int Idx = 0; Idx < TEST_CHUNKS; Idx++) {
    FillPatch(&Air[Idx], LOD_VOXEL_AIR);
  }
  LodStore Store;
  bool Passed = IngestPermutation(Air, Base, 0, &Store);
  if (!Passed) {
    free(Air);
    return false;
  }

  int Edited[3];
  ChunkOfIndex(Base, 0, Edited);
  uint32_t Revisions[LOD_MAX_LEVEL + 1] = {0};
  for (int Level = 1; Level <= LOD_MAX_LEVEL && Passed; Level++) {
    int Voxel[3];
    const LodSection *Section = SectionOfChunk(&Store, Level, Edited, Voxel);
    Passed = Check(Section != NULL, "every level holds the edited chunk");
    Revisions[Level] = (Section != NULL) ? Section->Revision : 0;
  }

  LodPatch8 Stone;
  FillPatch(&Stone, Solid(B->Stone));
  Passed = Passed && Check(LodStoreWriteChunk(&Store, Edited[0], Edited[1],
                                              Edited[2], &Stone,
                                              LOD_ORIGIN_INGESTED) ==
                               LOD_WRITE_APPLIED,
                           "stone edit applied");
  for (int Level = 1; Level <= LOD_MAX_LEVEL && Passed; Level++) {
    int Voxel[3];
    const LodSection *Section = SectionOfChunk(&Store, Level, Edited, Voxel);
    Passed = Check(Section->Revision == Revisions[Level] + 1U &&
                       Section->Dirty &&
                       LodSectionGet(Section, Voxel[0], Voxel[1], Voxel[2]) ==
                           Solid(B->Stone),
                   "stone edit reaches every level up to the top");
    Revisions[Level] = Section->Revision;
  }

  Passed = Passed && Check(LodStoreWriteChunk(&Store, Edited[0], Edited[1],
                                              Edited[2], &Air[0],
                                              LOD_ORIGIN_INGESTED) ==
                               LOD_WRITE_APPLIED,
                           "air edit applied");
  for (int Level = 1; Level <= LOD_MAX_LEVEL && Passed; Level++) {
    int Voxel[3];
    const LodSection *Section = SectionOfChunk(&Store, Level, Edited, Voxel);
    Passed = Check(Section->Revision == Revisions[Level] + 1U,
                   "air edit reaches every level up to the top");
  }
  Passed = Passed && Check(AllUniformAir(&Store),
                           "every section is uniform air again");
  LodStoreFree(&Store);
  free(Air);
  if (Passed) {
    Ok("edit propagates through levels 1-7 and clears back to uniform air");
  }
  return Passed;
}

// Editing one chunk of an ingested block must leave the store exactly as
// ingesting the edited data from scratch does.
static bool TestIncrementalEqualsRebuild(LodTestScratch *S) {
  LodPatch8 *Edited = (LodPatch8 *)malloc(sizeof(LodPatch8) * TEST_CHUNKS);
  if (!Check(Edited != NULL, "rebuild scratch allocation")) {
    return false;
  }
  memcpy(Edited, S->Real, sizeof(LodPatch8) * TEST_CHUNKS);
  enum { EDITED_CHUNK = 5 };
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = LOD_PATCH_SIZE / 2; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        Edited[EDITED_CHUNK].Voxels[LodPatchIndex(X, Y, Z)] =
            Solid(S->Blocks.Glass);
      }
    }
  }

  LodStore Incremental;
  LodStore Rebuilt;
  bool Passed = IngestPermutation(S->Real, S->RealBase, 0, &Incremental);
  if (Passed) {
    int ChunkPos[3];
    ChunkOfIndex(S->RealBase, EDITED_CHUNK, ChunkPos);
    Passed = Check(LodStoreWriteChunk(&Incremental, ChunkPos[0], ChunkPos[1], ChunkPos[2],
                                      &Edited[EDITED_CHUNK],
                                      LOD_ORIGIN_INGESTED) == LOD_WRITE_APPLIED,
                   "incremental edit applied");
    if (IngestPermutation(Edited, S->RealBase, 3, &Rebuilt)) {
      Passed = Passed && Check(StoreHash(&Incremental, LOD_MAX_LEVEL) ==
                                   StoreHash(&Rebuilt, LOD_MAX_LEVEL),
                               "incremental edit equals a rebuild");
      LodStoreFree(&Rebuilt);
    } else {
      Passed = false;
    }
    LodStoreFree(&Incremental);
  }
  free(Edited);
  if (Passed) {
    Ok("incremental edit of real terrain equals a rebuild at every level");
  }
  return Passed;
}

// --- precedence ------------------------------------------------------------

static bool TestPrecedence(LodTestScratch *S) {
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  LodStore Store;
  if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
    return false;
  }
  LodPatch8 Stone;
  LodPatch8 Air;
  FillPatch(&Stone, Solid(S->Blocks.Stone));
  FillPatch(&Air, LOD_VOXEL_AIR);
  const LodPatch8 *Real = &S->Real[0];

  bool Passed =
      Check(LodStoreWriteChunk(&Store, 0, 0, 0, Real, LOD_ORIGIN_INGESTED) ==
                LOD_WRITE_APPLIED,
            "real write applied");
  uint64_t Before = StoreHash(&Store, LOD_MAX_LEVEL);
  Passed = Passed &&
           Check(LodStoreWriteChunk(&Store, 0, 0, 0, &Stone,
                                    LOD_ORIGIN_SYNTHETIC) ==
                     LOD_WRITE_SKIPPED_PRECEDENCE,
                 "synthetic write over real data is skipped") &&
           Check(StoreHash(&Store, LOD_MAX_LEVEL) == Before,
                 "skipped write changes nothing");

  const LodSection *Level1 = LodStoreFind(&Store, 1, 0, 0, 0);
  Passed = Passed &&
           Check(LodStoreWriteChunk(&Store, 1, 0, 0, &Stone,
                                    LOD_ORIGIN_SYNTHETIC) == LOD_WRITE_APPLIED,
                 "synthetic write into an empty octant applies") &&
           Check(Level1 != NULL && LodSectionGet(Level1, LOD_PATCH_SIZE, 0, 0) ==
                                       Solid(S->Blocks.Stone),
                 "synthetic data landed") &&
           Check(LodStoreWriteChunk(&Store, 1, 0, 0, &Air,
                                    LOD_ORIGIN_INGESTED) == LOD_WRITE_APPLIED,
                 "real write replaces synthetic data") &&
           Check(LodSectionGet(Level1, LOD_PATCH_SIZE, 0, 0) == LOD_VOXEL_AIR,
                 "real data landed") &&
           Check(LodStoreWriteChunk(&Store, 1, 0, 0, &Stone,
                                    LOD_ORIGIN_SYNTHETIC) ==
                     LOD_WRITE_SKIPPED_PRECEDENCE,
                 "synthetic write over replaced data is skipped");

  // A level-2 synthetic patch over the octant whose first two cells came from
  // the real chunks: only the other six cells take it.
  const LodSection *Level2 = LodStoreFind(&Store, 2, 0, 0, 0);
  LodVoxel RealCorner =
      (Level2 != NULL) ? LodSectionGet(Level2, 0, 0, 0) : LOD_VOXEL_AIR;
  Passed = Passed &&
           Check(LodStoreWritePatch(&Store, 2, 0, 0, 0, &Stone,
                                    LOD_ORIGIN_SYNTHETIC) == LOD_WRITE_APPLIED,
                 "partial synthetic level-2 write applies") &&
           Check(LodSectionGet(Level2, 0, 0, 0) == RealCorner,
                 "level-2 cell from real data kept") &&
           Check(LodSectionGet(Level2, 0, LOD_CELL_SIZE, 0) ==
                     Solid(S->Blocks.Stone),
                 "level-2 cell without real data took the synthetic patch");
  LodStoreFree(&Store);
  if (Passed) {
    Ok("real data takes precedence over synthetic data per 4^3 cell");
  }
  return Passed;
}

// --- clipmap ----------------------------------------------------------------

static bool TestClipmap(const TestBlocks *B) {
  LodStoreConfig Config;
  for (int Level = 0; Level <= LOD_MAX_LEVEL; Level++) {
    Config.Radius[Level] = SMALL_RADIUS;
    Config.VerticalRadius[Level] = SMALL_RADIUS;
  }
  LodStore Store;
  if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
    return false;
  }
  LodStoreSetAnchor(&Store, 0, 0, 0);
  LodPatch8 Stone;
  FillPatch(&Stone, Solid(B->Stone));

  bool Passed = Check(LodStoreWriteChunk(&Store, OUT_OF_RANGE_CHUNK, 0, 0, &Stone,
                                         LOD_ORIGIN_INGESTED) ==
                          LOD_WRITE_OUT_OF_RANGE,
                      "write outside the clipmap is refused");
  for (int X = -EVICT_SPAN; X <= EVICT_SPAN && Passed; X++) {
    for (int Y = -1; Y <= 1 && Passed; Y++) {
      for (int Z = -EVICT_SPAN; Z <= EVICT_SPAN && Passed; Z++) {
        Passed = Check(LodStoreWriteChunk(&Store, X, Y, Z, &Stone,
                                          LOD_ORIGIN_INGESTED) ==
                           LOD_WRITE_APPLIED,
                       "write inside the clipmap applies");
      }
    }
  }
  LodStoreStats Before;
  LodStoreGetStats(&Store, &Before);
  LogStoreStats(&Store, "clipmap before eviction");
  Passed = Passed && Check(LodStoreBytes(&Store) == Before.TotalBytes,
                           "running byte count matches a full walk");

  LodStoreSetAnchor(&Store, FAR_CHUNK, 0, FAR_CHUNK);
  LodStoreStats After;
  LodStoreGetStats(&Store, &After);
  Passed = Passed && Check(Before.Sections > 0, "clipmap filled") &&
           Check(After.Sections == 0 && After.SectionBytes == 0 &&
                     Store.HeapBytes == 0 &&
                     LodStoreBytes(&Store) == After.TotalBytes,
                 "moving the anchor away evicts every section") &&
           Check(After.Evicted == (uint64_t)Before.Sections,
                 "eviction count matches");
  LogStoreStats(&Store, "clipmap after eviction");
  LodStoreFree(&Store);
  Passed = Passed && Check(Store.Slots == NULL && Store.Count == 0,
                           "store released");
  if (Passed) {
    LogInfo("LOD_TEST: ok clipmap refuses out-of-range writes and evicts %d "
            "sections (%zu bytes) to zero",
            Before.Sections, Before.SectionBytes);
  }
  return Passed;
}

// Takes the content of an evicted section, as the disk cache's hook does.
static void TakeEvicted(void *User, LodStoreKey Key, LodSection *Section) {
  (void)Key;
  int *Taken = (int *)User;
  LodSection Held;
  LodSectionInit(&Held);
  LodSectionAdoptContent(&Held, Section);
  LodSectionFree(&Held);
  (*Taken)++;
}

// Evicting sections that are still hot must take them out of the hot count,
// also when the evict hook moves their content out: a count that never returns
// to 0 keeps the ingest busy in every frame.
static bool TestHotEviction(const TestBlocks *B) {
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  LodPatch8 Stone;
  FillPatch(&Stone, LOD_VOXEL_AIR);
  Stone.Voxels[0] = Solid(B->Stone);
  bool Passed = true;
  for (int Hooked = 0; Hooked < 2 && Passed; Hooked++) {
    LodStore Store;
    if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
      return false;
    }
    int Taken = 0;
    if (Hooked != 0) {
      LodStoreSetEvictHook(&Store, TakeEvicted, &Taken);
    }
    // The second round writes at the new anchor, over the stale list entries.
    int Evicted = 0;
    for (int Round = 0; Round < 2 && Passed; Round++) {
      int Centre = Round * FAR_CHUNK;
      LodStoreSetAnchor(&Store, Centre, 0, Centre);
      Passed = Check(LodStoreWritePatchDeferred(&Store, 1, Centre, 0, Centre, &Stone,
                                                LOD_ORIGIN_INGESTED) ==
                             LOD_WRITE_APPLIED &&
                         LodStoreFlushSome(&Store, LOD_MAX_LEVEL),
                     "hot write before an eviction") &&
               Check(Store.HotLive > 0 && Store.HotLive == Store.Count,
                     "every written section is hot");
      Evicted += Store.Count;
      LodStoreSetAnchor(&Store, Centre + FAR_CHUNK, 0, Centre + FAR_CHUNK);
      Passed = Passed && Check(Store.Count == 0 && Store.HotLive == 0,
                               "evicting hot sections empties the hot count") &&
               Check(Store.HeapBytes == 0, "evicted hot sections leave no bytes");
    }
    Passed = Passed && Check(Taken == ((Hooked != 0) ? Evicted : 0),
                             "the hook got every evicted section");
    LodStoreFree(&Store);
  }
  if (Passed) {
    Ok("evicting hot sections empties the hot count, with and without a hook");
  }
  return Passed;
}

// A view that shrinks in the frame the centre moves must be applied with the
// move. Evicting around the old centre first loses sections the fill goes on
// counting as done, so their parents stay coarse for good.
static bool TestViewChange(const TestBlocks *B) {
  // Each change puts the level-Level section Offset sections along x from the
  // first centre out of range; the second centre is that section's.
  static const struct {
    const char *Name;
    int Render[2];
    int Distance[2];
    int Refine[2];
    int Level;
    int Offset;
  } CASES[] = {{"quality", {8, 8}, {512, 512}, {16, 4}, 1, 24},
               {"LOD distance", {8, 8}, {512, 128}, {16, 16}, 5, 12},
               {"render distance", {32, 8}, {0, 0}, {8, 8}, 1, 12}};
  enum { AT_REST, WITH_A_MOVE, UNDONE, VARIANTS };
  LodPatch8 Stone;
  FillPatch(&Stone, Solid(B->Stone));
  bool Passed = true;
  for (int Idx = 0; Idx < (int)(sizeof(CASES) / sizeof(CASES[0])); Idx++) {
    int Level = CASES[Idx].Level;
    int Offset = CASES[Idx].Offset;
    for (int Variant = AT_REST; Variant < VARIANTS; Variant++) {
      if (!Check(LodIngestInit(CASES[Idx].Render[0], CASES[Idx].Distance[0],
                               CASES[Idx].Refine[0]),
                 "ingestion allocation")) {
        return false;
      }
      LodStore *Store = LodIngestMutableStore();
      LodIngestUpdate(0, 0, 0, CASES[Idx].Render[0]);
      bool Written = Check(LodStoreWritePatchDeferred(Store, Level, 2 * Offset, 0, 0,
                                                      &Stone, LOD_ORIGIN_INGESTED) ==
                               LOD_WRITE_APPLIED,
                           "write before a view change");
      LodIngestSetView(CASES[Idx].Distance[1], CASES[Idx].Refine[1]);
      int Render = CASES[Idx].Render[1];
      if (Variant == UNDONE) {
        LodIngestSetView(CASES[Idx].Distance[0], CASES[Idx].Refine[0]);
        Render = CASES[Idx].Render[0];
      }
      // The chunk of the section, so it is in range of the new centre.
      int Centre = (Variant == WITH_A_MOVE) ? Offset * (1 << Level) : 0;
      LodIngestUpdate(Centre, 0, 0, Render);
      bool Resident = LodStoreFind(Store, Level, Offset, 0, 0) != NULL;
      bool Right = Written && Resident == (Variant != AT_REST);
      if (!Right) {
        LogError("LOD_TEST: FAIL %s change, variant %d: a view change evicts what is "
                 "out of the new view, and only that",
                 CASES[Idx].Name, Variant);
      }
      Passed = Right && Passed;
      LodIngestShutdown();
    }
  }
  if (Passed) {
    Ok("a view change is applied together with the move of the same frame");
  }
  return Passed;
}

// A write is journaled for exactly the sections whose mesh reads what changed:
// none for sky light, the section alone for an inner voxel, and for a border
// voxel also the neighbours whose margin holds it. A section that comes back
// after an eviction never repeats the revision it had.
static bool TestMeshJournal(const TestBlocks *B) {
  // LodJournalEntry.Around bits, named by offset: N -1, O 0, P +1.
  enum {
    NNN = 1 << 0, NNO = 1 << 1, NON = 1 << 3, NOO = 1 << 4, NOP = 1 << 5,
    ONN = 1 << 9, ONO = 1 << 10, OON = 1 << 12, OOO = 1 << 13, OOP = 1 << 14,
    POO = 1 << 22,
    BIOME = 2,
    APART = 8,
    MIDDLE = 7, LAST = 15,
    // The biome margin covers the voxels 0 to 5 and 10 to 15.
    LOW_IN = 5, LOW_OUT = 6, HIGH_OUT = 9, HIGH_IN = 10,
    DROP = 5
  };
  LodVoxel Stone = LodVoxelMake(B->Stone, BIOME);
  LodVoxel Dirt = LodVoxelMake(B->Dirt, BIOME);
  LodVoxel OtherBiome = LodVoxelMake(B->Stone, BIOME + 1);
  struct {
    const char *What;
    int Level;
    int Voxel[3];
    LodVoxel Value;
    unsigned Around;
    bool FromAir;
  } Cases[] = {
      {"sky light", 1, {0, 0, 0}, LodVoxelWithSkyLight(Stone, 3), 0},
      {"inner block", 1, {1, LAST - 1, MIDDLE}, Dirt, OOO},
      {"edge block", 1, {0, MIDDLE, LAST}, Dirt, OOO | NOO | OOP | NOP},
      {"corner block", 2, {0, 0, 0}, Dirt,
       OOO | NOO | ONO | OON | NNO | NON | ONN | NNN},
      {"inner biome", 1, {LOW_OUT, 0, HIGH_OUT}, OtherBiome, OOO},
      {"margin biome", 1, {LOW_IN, 0, HIGH_IN}, OtherBiome, OOO | NOO | OOP},
      {"level-2 border biome", 2, {0, 0, 0}, OtherBiome, OOO},
      // Air holds biome 0 (Plains): only the block tells the two apart.
      {"margin air to Plains", 1, {LOW_IN, MIDDLE, HIGH_IN},
       LodVoxelMake(B->Stone, 0), OOO | NOO | OOP, true},
      {"border water drop", 1, {0, 0, 0}, LodVoxelWithWaterDrop(Stone, DROP), OOO}};
  LodStoreConfig Config;
  LodStoreDefaultConfig(&Config);
  bool Passed = true;
  for (size_t Case = 0; Case < sizeof(Cases) / sizeof(Cases[0]) && Passed; Case++) {
    LodStore Store;
    if (!Check(LodStoreInit(&Store, &Config), "store allocation")) {
      return false;
    }
    LodStoreSetAnchor(&Store, 0, 0, 0);
    int Level = Cases[Case].Level;
    const int *Voxel = Cases[Case].Voxel;
    LodPatch8 Patch;
    FillPatch(&Patch, Stone);
    for (int Octant = 0; Octant < TEST_CHUNKS; Octant++) {
      (void)LodStoreWritePatchDeferred(&Store, Level, Octant & 1, (Octant >> 1) & 1,
                                       (Octant >> 2) & 1, &Patch, LOD_ORIGIN_INGESTED);
    }
    if (Cases[Case].FromAir) {
      Patch.Voxels[LodPatchIndex(Voxel[0] % LOD_PATCH_SIZE, Voxel[1] % LOD_PATCH_SIZE,
                                 Voxel[2] % LOD_PATCH_SIZE)] = LOD_VOXEL_AIR;
      (void)LodStoreWritePatchDeferred(
          &Store, Level, Voxel[0] / LOD_PATCH_SIZE, Voxel[1] / LOD_PATCH_SIZE,
          Voxel[2] / LOD_PATCH_SIZE, &Patch, LOD_ORIGIN_INGESTED);
    }
    const LodSection *Section = LodStoreFind(&Store, Level, 0, 0, 0);
    uint64_t Seq = Store.JournalSeq;
    uint32_t Revision = (Section != NULL) ? Section->Revision : 0U;
    Patch.Voxels[LodPatchIndex(Voxel[0] % LOD_PATCH_SIZE, Voxel[1] % LOD_PATCH_SIZE,
                               Voxel[2] % LOD_PATCH_SIZE)] = Cases[Case].Value;
    LodWriteResult Result = LodStoreWritePatchDeferred(
        &Store, Level, Voxel[0] / LOD_PATCH_SIZE, Voxel[1] / LOD_PATCH_SIZE,
        Voxel[2] / LOD_PATCH_SIZE, &Patch, LOD_ORIGIN_INGESTED);
    uint32_t Bump = (Cases[Case].Around != 0U) ? 1U : 0U;
    Passed = Check(Section != NULL && Result == LOD_WRITE_APPLIED &&
                       LodSectionGet(Section, Voxel[0], Voxel[1], Voxel[2]) ==
                           Cases[Case].Value &&
                       Section->Revision == Revision + Bump &&
                       Store.JournalSeq == Seq + Bump &&
                       (Bump == 0U || Store.Journal[Seq].Around == Cases[Case].Around),
                   Cases[Case].What);

    // An air section replaces the edge its side neighbours repeat on level 1.
    FillPatch(&Patch, LOD_VOXEL_AIR);
    Seq = Store.JournalSeq;
    (void)LodStoreWritePatchDeferred(&Store, Level, APART, 0, 0, &Patch,
                                     LOD_ORIGIN_INGESTED);
    Passed = Passed && Check(Store.JournalSeq == Seq + 1U &&
                                 Store.Journal[Seq].Around ==
                                     ((Level == 1) ? (NOO | POO | OON | OOP) : 0U),
                             "a new air section reaches the biome margins only");

    Revision = (Section != NULL) ? Section->Revision : 0U;
    LodStoreSetAnchor(&Store, FAR_CHUNK, 0, 0);
    LodStoreSetAnchor(&Store, 0, 0, 0);
    FillPatch(&Patch, Stone);
    (void)LodStoreWritePatchDeferred(&Store, Level, 0, 0, 0, &Patch,
                                     LOD_ORIGIN_INGESTED);
    Section = LodStoreFind(&Store, Level, 0, 0, 0);
    Passed = Passed && Check(Section != NULL && Section->Revision > Revision,
                             "a section written after its eviction has a new revision");
    LodStoreFree(&Store);
  }
  if (Passed) {
    Ok("writes are journaled for the sections whose mesh reads the change");
  }
  return Passed;
}

// ---------------------------------------------------------------------------

static void FreeScratch(LodTestScratch *S) {
  free(S->Grid);
  free(S->Synthetic);
  free(S->Real);
  free(S->Snapshot);
  if (S->Generated != NULL) {
    ChunkFreeStandalone(S->Generated);
  }
}

// Every test runs, so that one failure does not hide the next; only those that
// read the real patches need them to have been built.
static bool RunTests(LodTestScratch *S) {
  bool Passed = TestVoxelFormat();
  Passed = TestClasses(&S->Blocks) && Passed;
  Passed = TestClassPriority(&S->Blocks, S->Grid) && Passed;
  Passed = TestThinSurface(&S->Blocks, S->Grid) && Passed;
  Passed = TestCanopy(&S->Blocks, S->Grid) && Passed;
  Passed = TestTreeBase(&S->Blocks, S->Grid) && Passed;
  Passed = TestSeaIce(&S->Blocks, S->Grid) && Passed;
  Passed = TestWoodenStructures(&S->Blocks, S->Grid) && Passed;
  Passed = TestStorage(S->Grid) && Passed;
  Passed = TestSyntheticHash(S) && Passed;
  bool HaveReal = BuildRealPatches(S);
  Passed = HaveReal && Passed;
  Passed = (!HaveReal || TestRealOrder(S)) && Passed;
  Passed = TestUniformFastPath(S) && Passed;
  Passed = TestFusedSnapshotPath(S) && Passed;
  Passed = TestLightVoting(&S->Blocks, S->Grid) && Passed;
  Passed = TestLightPropagation(&S->Blocks, S->Grid) && Passed;
  Passed = (!HaveReal || TestDeferredEqualsImmediate(S)) && Passed;
  Passed = (!HaveReal || TestHotSections(S)) && Passed;
  Passed = TestEditPropagation(&S->Blocks, S->RealBase) && Passed;
  Passed = (!HaveReal || TestIncrementalEqualsRebuild(S)) && Passed;
  Passed = (!HaveReal || TestPrecedence(S)) && Passed;
  Passed = TestClipmap(&S->Blocks) && Passed;
  Passed = TestHotEviction(&S->Blocks) && Passed;
  Passed = TestViewChange(&S->Blocks) && Passed;
  Passed = TestMeshJournal(&S->Blocks) && Passed;
  Passed = RunLodGenSelfTest() && Passed;
  Passed = RunLodCacheSelfTest() && Passed;
  return Passed;
}

bool RunLodSelfTest(void) {
  LodDownsampleInit();
  LodTestScratch S = {
      .Grid = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME),
      .Synthetic = (LodPatch8 *)malloc(sizeof(LodPatch8) * TEST_CHUNKS),
      .Real = (LodPatch8 *)malloc(sizeof(LodPatch8) * TEST_CHUNKS),
      .Generated = ChunkCreateStandalone(),
      .Snapshot = (ChunkSnapshot *)malloc(sizeof(ChunkSnapshot))};
  bool Passed = Check(S.Grid != NULL && S.Synthetic != NULL && S.Real != NULL &&
                          S.Generated != NULL && S.Snapshot != NULL,
                      "scratch allocation") &&
                ResolveBlocks(&S.Blocks);

  Passed = Passed && RunTests(&S);
  FreeScratch(&S);
  return Passed;
}
