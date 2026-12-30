#include "world/lod/lod_downsample.h"

#include "world/block_system.h"
#include "world/lod/lod_canopy.h"

#include <string.h>

_Static_assert(CHUNK_SIZE == LOD_SECTION_SIZE,
               "a chunk downsamples through the section path");

enum {
  GROUP_MEMBERS = 8,
  FACE_NEIGHBOURS = 6,
  // Exposure score: a face toward a lower tier above the voxel weighs twice a
  // voxel's exposed side or bottom faces, so a surface layer seen from the sky
  // outvotes the rock beside it.
  EXPOSED_ABOVE_SCORE = 2,
  EXPOSED_SIDE_SCORE = 1
};

// Visibility tiers the 2x2x2 rule ranks by: a group with any voxel of a higher
// tier is represented by a voxel of that tier. Every solid cube (opaque or see
// through) shares the top tier, so the leaves of a canopy compete with the log
// inside it on how much of the group's surface they show, and sea ice stays
// over the water under it.
typedef enum { TIER_AIR = 0, TIER_WATER, TIER_SOLID } LodTier;

typedef struct {
  uint8_t ById[BLOCK_REGISTRY_SIZE];
  uint8_t TierById[BLOCK_REGISTRY_SIZE];
  bool FoliageById[BLOCK_REGISTRY_SIZE];
  uint8_t Unregistered;
  uint8_t UnregisteredTier;
} LodClassTable;

static LodClassTable *GetClassTable(void) {
  static LodClassTable Table;
  return &Table;
}

static uint8_t TierOfClass(LodClass Class) {
  switch (Class) {
  case LOD_CLASS_OPAQUE:
  case LOD_CLASS_LEAVES:
    return (uint8_t)TIER_SOLID;
  case LOD_CLASS_WATER:
    return (uint8_t)TIER_WATER;
  case LOD_CLASS_AIR:
  case LOD_CLASS_COUNT:
  default:
    return (uint8_t)TIER_AIR;
  }
}

static uint8_t TierOfBlock(BlockID Id) {
  const LodClassTable *Table = GetClassTable();
  if (Id < BLOCK_REGISTRY_SIZE) {
    return Table->TierById[Id];
  }
  return Table->UnregisteredTier;
}

static bool IsFoliage(LodVoxel Voxel) {
  BlockID Id = LodVoxelBlock(Voxel);
  return Id < BLOCK_REGISTRY_SIZE && GetClassTable()->FoliageById[Id];
}

static LodClass ClassifyDef(const BlockType *Def) {
  if (Def->IsSubmerged) {
    return ClassifyDef(GetBlockDef(Def->FluidId));
  }
  if (Def->RenderType == BLOCK_RENDER_CROSS) {
    return LOD_CLASS_AIR;
  }
  if (!Def->IsTransparent) {
    return LOD_CLASS_OPAQUE;
  }
  return Def->IsSolid ? LOD_CLASS_LEAVES : LOD_CLASS_WATER;
}

void LodDownsampleInit(void) {
  LodClassTable *Table = GetClassTable();
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table->ById[Id] = (uint8_t)ClassifyDef(GetBlockDef(Id));
  }
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table->FoliageById[Id] = Id != BLOCK_ID_AIR && BlockIsFoliage(GetBlockDef(Id));
  }
  // Air is decided by id, never by its definition.
  Table->ById[BLOCK_ID_AIR] = (uint8_t)LOD_CLASS_AIR;
  Table->Unregistered = (uint8_t)ClassifyDef(GetBlockDef(BLOCK_REGISTRY_SIZE));
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table->TierById[Id] = TierOfClass((LodClass)Table->ById[Id]);
  }
  Table->UnregisteredTier = TierOfClass((LodClass)Table->Unregistered);
}

LodClass LodClassifyBlock(BlockID Id) {
  const LodClassTable *Table = GetClassTable();
  if (Id < BLOCK_REGISTRY_SIZE) {
    return (LodClass)Table->ById[Id];
  }
  return (LodClass)Table->Unregistered;
}

LodVoxel LodCanonicalVoxel(BlockID Id, unsigned Biome) {
  BlockID Fluid = BlockSubmergedFluid(Id);
  if (Fluid != BLOCK_ID_AIR) {
    Id = Fluid;
  }
  if (LodClassifyBlock(Id) == LOD_CLASS_AIR) {
    return LOD_VOXEL_AIR;
  }
  return LodVoxelMake(Id, Biome);
}

// One distinct (block, biome) among a group's top-tier members, with the votes
// of every member holding it. Light never splits a candidate: two grass
// voxels one light level apart are still one vote against a log.
typedef struct {
  LodVoxel Voxel;
  int Exposure;
  int Frequency;
  int MaxY;
} GroupCandidate;

// The bits a group votes on; the light bits above them are averaged instead.
#define LOD_VOXEL_KEY_MASK 0x00FFFFFFU

static LodVoxel VoxelKey(LodVoxel Voxel) { return Voxel & LOD_VOXEL_KEY_MASK; }

// Rounded to nearest, halves up, in integers so every platform agrees.
static unsigned RoundedMean(unsigned Numerator, unsigned Denominator) {
  return (Numerator + (Denominator / 2U)) / Denominator;
}

static int TierAt(const uint8_t *Tiers, int X, int Y, int Z) {
  return Tiers[LodVoxelIndex(X, Y, Z)];
}

// Faces of the voxel that touch a lower tier inside the input grid; faces on
// the grid's border count as unknown, never as exposed. A log inside leaves
// touches its own tier and scores 0; the leaves around it, touching air, score.
static int ExposureScore(const uint8_t *Tiers, int X, int Y, int Z, int Tier) {
  int Score = 0;
  if (Y + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X, Y + 1, Z) < Tier) {
    Score += EXPOSED_ABOVE_SCORE;
  }
  bool Side = (Y > 0 && TierAt(Tiers, X, Y - 1, Z) < Tier) ||
              (X > 0 && TierAt(Tiers, X - 1, Y, Z) < Tier) ||
              (X + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X + 1, Y, Z) < Tier) ||
              (Z > 0 && TierAt(Tiers, X, Y, Z - 1) < Tier) ||
              (Z + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X, Y, Z + 1) < Tier);
  if (Side) {
    Score += EXPOSED_SIDE_SCORE;
  }
  return Score;
}

// Strict order over the distinct values: summed exposure, then how many
// members hold the value, then the highest of them, then lowest block id, then
// lowest biome. Summing lets the surface a value shows decide, so one log among
// leaves or under a grass floor cannot outrank them by a single exposed face.
static bool CandidateBeats(const GroupCandidate *A, const GroupCandidate *B) {
  if (A->Exposure != B->Exposure) {
    return A->Exposure > B->Exposure;
  }
  if (A->Frequency != B->Frequency) {
    return A->Frequency > B->Frequency;
  }
  if (A->MaxY != B->MaxY) {
    return A->MaxY > B->MaxY;
  }
  BlockID IdA = LodVoxelBlock(A->Voxel);
  BlockID IdB = LodVoxelBlock(B->Voxel);
  if (IdA != IdB) {
    return IdA < IdB;
  }
  return LodVoxelBiome(A->Voxel) < LodVoxelBiome(B->Voxel);
}

// The sky light a winning value takes from the members holding it: their mean
// weighted by exposure (the faces a coarse voxel shows are the lit ones), or
// their plain mean when none is exposed inside the grid. Members that agree
// give their light unchanged, so uniform regions stay uniform.
static unsigned GroupLight(const LodVoxel *In, const uint8_t *Tiers,
                           const int Members[GROUP_MEMBERS], LodVoxel Key,
                           int BaseX, int BaseY, int BaseZ, int Tier) {
  unsigned Count = 0;
  unsigned Sum = 0;
  unsigned First = 0;
  bool Mixed = false;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    LodVoxel Value = In[Members[M]];
    if (Tiers[Members[M]] != Tier || VoxelKey(Value) != Key) {
      continue;
    }
    unsigned Light = LodVoxelSkyLight(Value);
    First = (Count == 0U) ? Light : First;
    Mixed = Mixed || Light != First;
    Sum += Light;
    Count++;
  }
  if (!Mixed) {
    return First;
  }
  unsigned WeightSum = 0;
  unsigned Weighted = 0;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    LodVoxel Value = In[Members[M]];
    if (Tiers[Members[M]] != Tier || VoxelKey(Value) != Key) {
      continue;
    }
    unsigned Weight = (unsigned)ExposureScore(Tiers, BaseX + (M & 1),
                                              BaseY + ((M >> 1) & 1),
                                              BaseZ + ((M >> 2) & 1), Tier);
    WeightSum += Weight;
    Weighted += Weight * LodVoxelSkyLight(Value);
  }
  return (WeightSum > 0U) ? RoundedMean(Weighted, WeightSum)
                          : RoundedMean(Sum, Count);
}

// The winning (block, biome) of a 2x2x2 group with its light bits clear, or
// LOD_VOXEL_AIR. Tier receives the winner's tier.
static LodVoxel ReduceGroupKey(const LodVoxel *In, const uint8_t *Tiers,
                               const int Members[GROUP_MEMBERS], int BaseX,
                               int BaseY, int BaseZ, int *OutTier) {
  int Best = TIER_AIR;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    if (Tiers[Members[M]] > Best) {
      Best = Tiers[Members[M]];
    }
  }
  *OutTier = Best;
  if (Best == TIER_AIR) {
    return LOD_VOXEL_AIR;
  }

  // The winner is one of the best-tier members, so when they all hold one
  // value (solid rock, open water: most groups) the vote cannot change it.
  LodVoxel Single = 0;
  bool HaveSingle = false;
  bool Mixed = false;
  for (int M = 0; M < GROUP_MEMBERS && !Mixed; M++) {
    if (Tiers[Members[M]] != Best) {
      continue;
    }
    if (!HaveSingle) {
      Single = VoxelKey(In[Members[M]]);
      HaveSingle = true;
    } else if (VoxelKey(In[Members[M]]) != Single) {
      Mixed = true;
    }
  }
  if (!Mixed) {
    return Single;
  }

  GroupCandidate Candidates[GROUP_MEMBERS];
  int Count = 0;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    if (Tiers[Members[M]] != Best) {
      continue;
    }
    int X = BaseX + (M & 1);
    int Y = BaseY + ((M >> 1) & 1);
    int Z = BaseZ + ((M >> 2) & 1);
    LodVoxel Value = VoxelKey(In[Members[M]]);
    int Slot = 0;
    while (Slot < Count && Candidates[Slot].Voxel != Value) {
      Slot++;
    }
    if (Slot == Count) {
      Candidates[Slot] =
          (GroupCandidate){.Voxel = Value, .Exposure = 0, .Frequency = 0, .MaxY = Y};
      Count++;
    }
    GroupCandidate *Candidate = &Candidates[Slot];
    Candidate->Exposure += ExposureScore(Tiers, X, Y, Z, Best);
    Candidate->Frequency++;
    Candidate->MaxY = (Y > Candidate->MaxY) ? Y : Candidate->MaxY;
  }
  int Winner = 0;
  for (int Slot = 1; Slot < Count; Slot++) {
    if (CandidateBeats(&Candidates[Slot], &Candidates[Winner])) {
      Winner = Slot;
    }
  }
  return Candidates[Winner].Voxel;
}

static void GroupMembers(int BaseX, int BaseY, int BaseZ,
                         int Members[GROUP_MEMBERS]) {
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    Members[M] = LodVoxelIndex(BaseX + (M & 1), BaseY + ((M >> 1) & 1),
                               BaseZ + ((M >> 2) & 1));
  }
}

// The voxel rule: the winning (block, biome) with the light of the members
// holding it.
static LodVoxel ReduceGroup(const LodVoxel *In, const uint8_t *Tiers, int BaseX,
                            int BaseY, int BaseZ) {
  int Members[GROUP_MEMBERS];
  GroupMembers(BaseX, BaseY, BaseZ, Members);
  int Tier = TIER_AIR;
  LodVoxel Key = ReduceGroupKey(In, Tiers, Members, BaseX, BaseY, BaseZ, &Tier);
  if (Key == LOD_VOXEL_AIR) {
    return LOD_VOXEL_AIR;
  }
  unsigned Light = GroupLight(In, Tiers, Members, Key, BaseX, BaseY, BaseZ, Tier);
  return Key | ((LodVoxel)Light << LOD_VOXEL_SKY_SHIFT);
}

void LodDownsampleVoxels(const LodVoxel In[LOD_SECTION_VOLUME], LodPatch8 *Out) {
  uint8_t Tiers[LOD_SECTION_VOLUME];
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Tiers[Idx] = TierOfBlock(LodVoxelBlock(In[Idx]));
  }
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        Out->Voxels[LodPatchIndex(X, Y, Z)] =
            ReduceGroup(In, Tiers, X * 2, Y * 2, Z * 2);
      }
    }
  }
}

// Makes the members of the group at patch voxel (X, Y, Z) that are not Foliage
// count as air; Saved gives their tiers back.
static void HideKind(const LodVoxel *In, uint8_t *Tiers, int X, int Y, int Z, bool Foliage,
                     uint8_t Saved[GROUP_MEMBERS]) {
  int Members[GROUP_MEMBERS];
  GroupMembers(X * 2, Y * 2, Z * 2, Members);
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    Saved[M] = Tiers[Members[M]];
    if (IsFoliage(In[Members[M]]) != Foliage) {
      Tiers[Members[M]] = (uint8_t)TIER_AIR;
    }
  }
}

static void ShowKind(uint8_t *Tiers, int X, int Y, int Z, const uint8_t Saved[GROUP_MEMBERS]) {
  int Members[GROUP_MEMBERS];
  GroupMembers(X * 2, Y * 2, Z * 2, Members);
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    Tiers[Members[M]] = Saved[M];
  }
}

// Whether no patch voxel around Idx ranks above it, the later one on a tie.
static bool IsCrownPeak(const uint8_t Rank[LOD_PATCH_VOLUME], int X, int Y, int Z) {
  int Idx = LodPatchIndex(X, Y, Z);
  for (int Nx = (X > 0) ? X - 1 : 0; Nx <= X + 1 && Nx < LOD_PATCH_SIZE; Nx++) {
    for (int Ny = (Y > 0) ? Y - 1 : 0; Ny <= Y + 1 && Ny < LOD_PATCH_SIZE; Ny++) {
      for (int Nz = (Z > 0) ? Z - 1 : 0; Nz <= Z + 1 && Nz < LOD_PATCH_SIZE; Nz++) {
        int Other = LodPatchIndex(Nx, Ny, Nz);
        if (Rank[Other] > Rank[Idx] || (Rank[Other] == Rank[Idx] && Other > Idx)) {
          return false;
        }
      }
    }
  }
  return true;
}

// The solid members of every group of an input: its foliage and the rest.
typedef struct {
  uint8_t Leaves[LOD_PATCH_VOLUME];
  uint8_t Others[LOD_PATCH_VOLUME];
} CrownCounts;

static void CountCrowns(const LodVoxel *In, const uint8_t *Tiers, CrownCounts *Out) {
  *Out = (CrownCounts){0};
  for (int X = 0; X < LOD_SECTION_SIZE; X++) {
    for (int Y = 0; Y < LOD_SECTION_SIZE; Y++) {
      for (int Z = 0; Z < LOD_SECTION_SIZE; Z++) {
        int Idx = LodVoxelIndex(X, Y, Z);
        int Group = LodPatchIndex(X / 2, Y / 2, Z / 2);
        if (IsFoliage(In[Idx])) {
          Out->Leaves[Group]++;
        } else if (Tiers[Idx] == TIER_SOLID) {
          Out->Others[Group]++;
        }
      }
    }
  }
}

// What the rule of lod_canopy.h makes of a group the plain rule reduced.
typedef enum {
  CROWN_KEPT = 0,
  // Reduced again over its foliage alone, or over everything else.
  CROWN_LEAVES_ONLY,
  CROWN_NO_LEAVES
} CrownVerdict;

// Plain is the patch the plain rule gives, light or none.
static void JudgeCrowns(const LodVoxel Plain[LOD_PATCH_VOLUME], const CrownCounts *Counts,
                        int MinMembers, uint8_t Verdicts[LOD_PATCH_VOLUME]) {
  uint8_t Rank[LOD_PATCH_VOLUME];
  for (int Idx = 0; Idx < LOD_PATCH_VOLUME; Idx++) {
    bool Held = Counts->Leaves[Idx] > 0U && IsFoliage(Plain[Idx]) &&
                (Counts->Others[Idx] > 0U || Counts->Leaves[Idx] >= MinMembers);
    Rank[Idx] = Held ? (uint8_t)(GROUP_MEMBERS + 1) : Counts->Leaves[Idx];
  }
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        int Idx = LodPatchIndex(X, Y, Z);
        Verdicts[Idx] = (uint8_t)CROWN_KEPT;
        if (Rank[Idx] == 0U || Rank[Idx] > GROUP_MEMBERS) {
          continue;
        }
        if (IsCrownPeak(Rank, X, Y, Z)) {
          Verdicts[Idx] = (uint8_t)CROWN_LEAVES_ONLY;
        } else if (Counts->Others[Idx] == 0U) {
          Verdicts[Idx] = (uint8_t)CROWN_NO_LEAVES;
        }
      }
    }
  }
}

void LodDownsampleSection(const LodVoxel In[LOD_SECTION_VOLUME], int Level,
                          LodPatch8 *Out) {
  LodDownsampleVoxels(In, Out);
  bool Any = false;
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME && !Any; Idx++) {
    Any = IsFoliage(In[Idx]);
  }
  if (!Any || !LodCanopyThinned(Level)) {
    return;
  }
  uint8_t Tiers[LOD_SECTION_VOLUME];
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Tiers[Idx] = TierOfBlock(LodVoxelBlock(In[Idx]));
  }
  CrownCounts Counts;
  uint8_t Verdicts[LOD_PATCH_VOLUME];
  CountCrowns(In, Tiers, &Counts);
  JudgeCrowns(Out->Voxels, &Counts, LodCanopyMinMembers(Level), Verdicts);
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        int Idx = LodPatchIndex(X, Y, Z);
        if (Verdicts[Idx] == CROWN_KEPT) {
          continue;
        }
        uint8_t Saved[GROUP_MEMBERS];
        HideKind(In, Tiers, X, Y, Z, Verdicts[Idx] == CROWN_LEAVES_ONLY, Saved);
        Out->Voxels[Idx] = ReduceGroup(In, Tiers, X * 2, Y * 2, Z * 2);
        ShowKind(Tiers, X, Y, Z, Saved);
      }
    }
  }
}

// Per snapshot cell, OPEN_CELL_BIT when light can stand in it (any class but
// opaque cubes: the cells the sky light engine gives an opacity below
// SKY_LIGHT_OPACITY_OPAQUE) and then its light in the low bits; 0 for an
// opaque cell. Resolved once per snapshot instead of once per member and face,
// with which snapshot layers hold any light: a group whose members and their
// face neighbours all lie in dark layers gets 0 without being looked at.
enum { OPEN_CELL_BIT = 0x10, CELL_LIGHT_MASK = 0x0F };

typedef struct {
  uint8_t Cell[SNAPSHOT_BLOCK_SPAN][SNAPSHOT_BLOCK_SPAN][SNAPSHOT_BLOCK_SPAN];
  bool LitLayer[SNAPSHOT_BLOCK_SPAN];
} SnapshotLightView;

// One snapshot cell of the view (snapshot coordinates).
static void SetViewCell(SnapshotLightView *View, const ChunkSnapshot *Snap, int X,
                        int Y, int Z, bool Open) {
  unsigned Light = Snap->SkyLight[X][Y][Z];
  View->Cell[X][Y][Z] = Open ? (uint8_t)(OPEN_CELL_BIT | Light) : 0U;
  View->LitLayer[Y] = View->LitLayer[Y] || (Open && Light != 0U);
}

// The six face margins; the interior is set while its tiers are taken, and
// the edges and corners are never read (a member's face neighbours are).
static void ResolveViewMargins(const ChunkSnapshot *Snap, SnapshotLightView *View) {
  enum { LAST = SNAPSHOT_BLOCK_SPAN - 1 };
  for (int A = 1; A < LAST; A++) {
    for (int B = 1; B < LAST; B++) {
      const int CELLS[FACE_NEIGHBOURS][3] = {{0, A, B}, {LAST, A, B}, {A, 0, B},
                               {A, LAST, B}, {A, B, 0}, {A, B, LAST}};
      for (int Face = 0; Face < FACE_NEIGHBOURS; Face++) {
        int X = CELLS[Face][0];
        int Y = CELLS[Face][1];
        int Z = CELLS[Face][2];
        SetViewCell(View, Snap, X, Y, Z,
                    LodClassifyBlock(Snap->Blocks[X][Y][Z]) != LOD_CLASS_OPAQUE);
      }
    }
  }
}

// The light the faces of block (X, Y, Z) of the snapshot show: the brightest of
// the cell itself (when light can stand in it) and its six neighbours, the
// margins included. Exposed when any of those can hold light at all; a block
// buried among opaque ones is not.
static unsigned BlockSurfaceLight(const SnapshotLightView *View, int X, int Y,
                                  int Z, bool *OutExposed) {
  int Sx = X + 1;
  int Sy = Y + 1;
  int Sz = Z + 1;
  unsigned Cells[FACE_NEIGHBOURS + 1] = {
      View->Cell[Sx][Sy][Sz],     View->Cell[Sx - 1][Sy][Sz], View->Cell[Sx + 1][Sy][Sz],
      View->Cell[Sx][Sy - 1][Sz], View->Cell[Sx][Sy + 1][Sz], View->Cell[Sx][Sy][Sz - 1],
      View->Cell[Sx][Sy][Sz + 1]};
  unsigned Any = 0;
  unsigned Best = 0;
  for (int Idx = 0; Idx <= FACE_NEIGHBOURS; Idx++) {
    Any |= Cells[Idx];
    unsigned Light = Cells[Idx] & CELL_LIGHT_MASK;
    Best = (Light > Best) ? Light : Best;
  }
  *OutExposed = (Any & OPEN_CELL_BIT) != 0U;
  return Best;
}

// Level 0 -> 1 light of the winning block of the group at (BaseX, BaseY,
// BaseZ): the rounded mean surface light of the members holding it that are
// exposed, 0 when all of them are buried.
static unsigned SnapshotGroupLight(const ChunkSnapshot *Snap,
                                   const SnapshotLightView *View, BlockID Winner,
                                   int BaseX, int BaseY, int BaseZ) {
  // Snapshot layers BaseY .. BaseY + 3 hold the members (+1, +2) and the cells
  // above and below them.
  if (!View->LitLayer[BaseY] && !View->LitLayer[BaseY + 1] &&
      !View->LitLayer[BaseY + 2] && !View->LitLayer[BaseY + 3]) {
    return 0U;
  }
  unsigned Sum = 0;
  unsigned Count = 0;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    int X = BaseX + (M & 1);
    int Y = BaseY + ((M >> 1) & 1);
    int Z = BaseZ + ((M >> 2) & 1);
    if (Snap->Blocks[X + 1][Y + 1][Z + 1] != Winner) {
      continue;
    }
    bool Exposed = false;
    unsigned Light = BlockSurfaceLight(View, X, Y, Z, &Exposed);
    if (Exposed) {
      Sum += Light;
      Count++;
    }
  }
  return (Count > 0U) ? RoundedMean(Sum, Count) : 0U;
}

// The block each group of a snapshot's own cells becomes, crowns thinned.
static void ReduceSnapshotIds(const LodVoxel Ids[LOD_SECTION_VOLUME],
                              uint8_t Tiers[LOD_SECTION_VOLUME], bool Foliage,
                              LodVoxel Out[LOD_PATCH_VOLUME]) {
  CrownCounts Counts;
  uint8_t Verdicts[LOD_PATCH_VOLUME];
  int Passes = (Foliage && LodCanopyThinned(1)) ? 2 : 1;
  for (int Pass = 0; Pass < Passes; Pass++) {
    if (Pass == 1) {
      CountCrowns(Ids, Tiers, &Counts);
      JudgeCrowns(Out, &Counts, LodCanopyMinMembers(1), Verdicts);
    }
    for (int X = 0; X < LOD_PATCH_SIZE; X++) {
      for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
        for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
          int Idx = LodPatchIndex(X, Y, Z);
          uint8_t Saved[GROUP_MEMBERS];
          if (Pass == 1) {
            if (Verdicts[Idx] == CROWN_KEPT) {
              continue;
            }
            HideKind(Ids, Tiers, X, Y, Z, Verdicts[Idx] == CROWN_LEAVES_ONLY, Saved);
          }
          int Members[GROUP_MEMBERS];
          GroupMembers(X * 2, Y * 2, Z * 2, Members);
          int Tier = TIER_AIR;
          Out[Idx] = ReduceGroupKey(Ids, Tiers, Members, X * 2, Y * 2, Z * 2, &Tier);
          if (Pass == 1) {
            ShowKind(Tiers, X, Y, Z, Saved);
          }
        }
      }
    }
  }
}

// The rule run on raw block ids instead of voxels. Every 2x2x2 group lies in
// one 4^3 biome cell, so the members that can win share a biome and comparing
// ids ranks them exactly as comparing their voxels would; an id is below 2^16,
// so it never equals LOD_VOXEL_AIR, the value an all-air group returns. The
// voxel is packed once per group, with the cell's biome.
void LodDownsampleSnapshot(const ChunkSnapshot *Snap, LodPatch8 *Out) {
  _Static_assert(BIOME_CELL_SIZE == 2 * 2, "a 2x2x2 group must fit a biome cell");
  LodVoxel Ids[LOD_SECTION_VOLUME];
  uint8_t Tiers[LOD_SECTION_VOLUME];
  SnapshotLightView View;
  memset(&View, 0, sizeof(View));
  bool Foliage = false;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        BlockID Id = Snap->Blocks[X + 1][Y + 1][Z + 1];
        int Idx = LodVoxelIndex(X, Y, Z);
        Ids[Idx] = Id;
        Tiers[Idx] = TierOfBlock(Id);
        Foliage = Foliage || IsFoliage(Id);
        SetViewCell(&View, Snap, X + 1, Y + 1, Z + 1,
                    LodClassifyBlock(Id) != LOD_CLASS_OPAQUE);
      }
    }
  }
  ResolveViewMargins(Snap, &View);
  LodVoxel Winners[LOD_PATCH_VOLUME];
  ReduceSnapshotIds(Ids, Tiers, Foliage, Winners);
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        LodVoxel Winner = Winners[LodPatchIndex(X, Y, Z)];
        LodVoxel Value = LOD_VOXEL_AIR;
        if (Winner != LOD_VOXEL_AIR) {
          // The chunk's own biome cells sit SNAPSHOT_BIOME_MARGIN in from the
          // snapshot origin on X and Z, exactly where SnapshotLocalBiome
          // reads them.
          unsigned Biome = Snap->BiomeCells[(X / 2) + SNAPSHOT_BIOME_MARGIN][Y / 2]
                                           [(Z / 2) + SNAPSHOT_BIOME_MARGIN];
          unsigned Light = SnapshotGroupLight(Snap, &View, (BlockID)Winner,
                                              X * 2, Y * 2, Z * 2);
          Value = LodVoxelPack((BlockID)Winner, Biome, Light,
                               LOD_VOXEL_DEFAULT_BLOCK_LIGHT);
        }
        Out->Voxels[LodPatchIndex(X, Y, Z)] = Value;
      }
    }
  }
}

void LodPatchFill(LodPatch8 *Out, LodVoxel Value) {
  for (int Idx = 0; Idx < LOD_PATCH_VOLUME; Idx++) {
    Out->Voxels[Idx] = Value;
  }
}

// Every 2x2x2 group lies inside one biome cell and holds one value, so the
// rule returns that value: the cell's canonical voxel, dark, since the only
// solid chunks that come here are sealed rock with nothing lit around them.
void LodDownsampleUniformChunk(
    BlockID Id,
    const unsigned char BiomeMap[BIOME_CELLS_PER_CHUNK][BIOME_CELLS_PER_CHUNK]
                                [BIOME_CELLS_PER_CHUNK],
    LodPatch8 *Out) {
  if (LodClassifyBlock(Id) == LOD_CLASS_AIR) {
    LodPatchFill(Out, LOD_VOXEL_AIR);
    return;
  }
  enum { PATCH_PER_BIOME_CELL = LOD_PATCH_SIZE / BIOME_CELLS_PER_CHUNK };
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        unsigned Biome = BiomeMap[X / PATCH_PER_BIOME_CELL]
                                 [Y / PATCH_PER_BIOME_CELL]
                                 [Z / PATCH_PER_BIOME_CELL];
        Out->Voxels[LodPatchIndex(X, Y, Z)] =
            LodVoxelPack(Id, Biome, 0, LOD_VOXEL_DEFAULT_BLOCK_LIGHT);
      }
    }
  }
}
