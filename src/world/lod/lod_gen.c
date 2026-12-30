#include "world/lod/lod_gen.h"

#include "core/hash.h"
#include "world/biome.h"
#include "world/chunk.h"
#include "world/feature.h"
#include "world/lod/lod_canopy.h"
#include "world/lod/lod_downsample.h"
#include "world/lod/lod_store.h"
#include "world/stone_filler.h"
#include "world/surface_rules.h"
#include "world/terrain_density.h"
#include "world/terrain_shape.h"
#include "world/worldgen_strata.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

enum {
  // Voxel columns of a section plus a one-column ring for neighbour tests.
  RING_COLUMNS = LOD_SECTION_SIZE + 2,
  // Shared corner samples around those columns.
  RING_CORNERS = RING_COLUMNS + 1,
  // Own corner samples: two per voxel column and axis.
  RING_OWN = RING_COLUMNS * 2,
  // Levels whose voxels sample their own footprint's corner columns; coarser
  // levels share corners between neighbouring voxels, at a quarter of the
  // probes.
  OWN_CORNER_MAX_LEVEL = 3,
  // Section rows kept below the lowest exposed voxel, so a coarser parent's
  // slightly lower cliff still finds rock to refine into.
  FLOOR_MARGIN_VOXELS = LOD_CELL_SIZE,
  SECTION_SHIFT = 4,
  // Below any overworld floor: the stand-in top of a column with no terrain.
  NO_TOP = -(1 << 20),
  // Levels whose canopies are stamped tree by tree from the feature grid;
  // coarser levels turn top voxels to leaves instead.
  CANOPY_STAMP_MAX_LEVEL = LOD_CANOPY_THIN_MAX_LEVEL,
  // Canopy voxels a column can hold above its top voxel.
  CANOPY_MASK_BITS = 64,
  // Synthetic sky light, the field the sky light engine gives the same
  // terrain as the real downsample reads it (the light a voxel's faces show):
  // open land and sea surface full, water dimming by two per block of depth,
  // a stamped canopy by two per leaf voxel above down to a floor, a tinted
  // canopy top slightly shaded, buried rock dark.
  SYNTHETIC_LIGHT_FULL = 15,
  SYNTHETIC_WATER_DIM = 2,
  SYNTHETIC_LEAF_DIM = 2,
  SYNTHETIC_CANOPY_FLOOR = 5,
  SYNTHETIC_FOLIAGE_TOP = 14
};

// Salt of the per-voxel canopy rolls of the tinted levels, independent of the
// structure grid's own salts.
#define CANOPY_TINT_SALT 0xC4A0B7F0E5700001ULL
#define CANOPY_ROLL_MASK 0xFFFFULL
#define CANOPY_ROLL_SCALE 65536.0F
#define CANOPY_ROLL_BITS 16U
#define CANOPY_PI 3.14159265F

typedef struct {
  // Terrain top (block Y) of the column, the highest of its four corners.
  int Top;
  // Mean of the four corners' tops (Top when a corner has none).
  int Mean;
  // Voxel index (absolute, level units) of the top.
  int TopVoxel;
  // Water level (block Y) of the column, the highest of the same corners.
  int Water;
  // The voxel holding the water level block row, the one a downsampled 1:1
  // water surface fills too, so generated and ingested water cover the same
  // shallows. Its top lies 2^L - 1 blocks above the 1:1 surface; lod.vert
  // moves it onto the 1:1 sea's top on every level, so the levels and the
  // chunks meet without a step.
  int WaterVoxel;
} ColumnTop;

typedef struct {
  const BiomeType *Surface;
  // The surface rule inputs at the column's centre block column.
  SurfaceColumn Ground;
  // Synthetic trees: bit N stands for voxel TopVoxel + 1 + N.
  uint64_t CanopyMask;
  uint64_t TrunkMask;
  int SurfaceBiome;
  int SeaBiome;
  // Lowest voxel index whose solid voxel has a non-solid side neighbour.
  int SideExposedAbove;
  // Highest voxel the column holds: its top, or the top of its canopy.
  int HighVoxel;
  // The leaf voxel of the canopy bits, or of the top voxel when CanopyTop; 0
  // before a tree sets it.
  LodVoxel CanopyLeaf;
  LodVoxel Trunk;
  // Slope from the neighbouring columns' tops, horizontal over vertical.
  float Slope;
  bool Frozen;
  bool CanopyTop;
} ColumnInfo;

struct LodGenScratch {
  // [RING_CORNERS]^2 shared or [RING_OWN]^2 own corner tops and water levels.
  int CornerTops[RING_OWN][RING_OWN];
  int CornerWater[RING_OWN][RING_OWN];
  ColumnTop Columns[RING_COLUMNS][RING_COLUMNS];
  ColumnInfo Info[LOD_SECTION_SIZE][LOD_SECTION_SIZE];
  LodCrownGrid Crowns;
  BlockID FillerRow[LOD_SECTION_SIZE];
  LodVoxel Voxels[LOD_SECTION_VOLUME];
  FillerCube Filler;
  int FillerChunkY;
  bool FillerValid;
};

LodGenScratch *LodGenScratchCreate(void) {
  LodGenScratch *Scratch = (LodGenScratch *)malloc(sizeof(LodGenScratch));
  if (Scratch != NULL) {
    Scratch->FillerValid = false;
  }
  return Scratch;
}

void LodGenScratchFree(LodGenScratch *Scratch) { free(Scratch); }

static int MinInt(int A, int B) { return (A < B) ? A : B; }
static int MaxInt(int A, int B) { return (A > B) ? A : B; }

static void SampleCorner(LodGenScratch *S, int A, int B, int X, int Z,
                         uint64_t Seed) {
  int Top = GetTerrainTopOnLattice(X, Z, Seed);
  S->CornerTops[A][B] = (Top == INT_MIN) ? NO_TOP : Top;
  S->CornerWater[A][B] = GetColumnWaterLevel(X, Z, Seed);
}

// Column (A, B) from the corners (CornerA..CornerA+1, CornerB..CornerB+1).
static void SetColumn(LodGenScratch *S, int A, int B, int Level, int CornerA,
                      int CornerB) {
  int Top = MaxInt(MaxInt(S->CornerTops[CornerA][CornerB],
                          S->CornerTops[CornerA][CornerB + 1]),
                   MaxInt(S->CornerTops[CornerA + 1][CornerB],
                          S->CornerTops[CornerA + 1][CornerB + 1]));
  int Mean = Top;
  if (S->CornerTops[CornerA][CornerB] != NO_TOP &&
      S->CornerTops[CornerA][CornerB + 1] != NO_TOP &&
      S->CornerTops[CornerA + 1][CornerB] != NO_TOP &&
      S->CornerTops[CornerA + 1][CornerB + 1] != NO_TOP) {
    Mean =
        (S->CornerTops[CornerA][CornerB] + S->CornerTops[CornerA][CornerB + 1] +
         S->CornerTops[CornerA + 1][CornerB] +
         S->CornerTops[CornerA + 1][CornerB + 1]) /
        4;
  }
  int Water = MaxInt(MaxInt(S->CornerWater[CornerA][CornerB],
                            S->CornerWater[CornerA][CornerB + 1]),
                     MaxInt(S->CornerWater[CornerA + 1][CornerB],
                            S->CornerWater[CornerA + 1][CornerB + 1]));
  S->Columns[A][B] = (ColumnTop){.Top = Top,
                                 .Mean = Mean,
                                 .TopVoxel = LodFloorShift(Top, Level),
                                 .Water = Water,
                                 .WaterVoxel = LodFloorShift(Water, Level)};
}

// A voxel column is as high as the highest of its four corner samples. Up to
// OWN_CORNER_MAX_LEVEL those are the first and last block columns of its own
// footprint on each axis (at level 1, every column it covers); beyond, the
// corners shared with the neighbouring voxels, the far ones a block outside.
static void SampleColumnTops(LodGenScratch *S, int Level, int OriginX,
                             int OriginZ, uint64_t Seed, LodGenResult *Out) {
  int Step = 1 << Level;
  if (Level <= OWN_CORNER_MAX_LEVEL) {
    for (int A = 0; A < RING_OWN; A++) {
      for (int B = 0; B < RING_OWN; B++) {
        int X = (((A / 2) - 1) * Step) + (((A & 1) != 0) ? Step - 1 : 0);
        int Z = (((B / 2) - 1) * Step) + (((B & 1) != 0) ? Step - 1 : 0);
        SampleCorner(S, A, B, OriginX + X, OriginZ + Z, Seed);
      }
    }
    Out->TopSamples += RING_OWN * RING_OWN;
    for (int A = 0; A < RING_COLUMNS; A++) {
      for (int B = 0; B < RING_COLUMNS; B++) {
        SetColumn(S, A, B, Level, 2 * A, 2 * B);
      }
    }
    return;
  }
  for (int A = 0; A < RING_CORNERS; A++) {
    for (int B = 0; B < RING_CORNERS; B++) {
      SampleCorner(S, A, B, OriginX + ((A - 1) * Step),
                   OriginZ + ((B - 1) * Step), Seed);
    }
  }
  Out->TopSamples += RING_CORNERS * RING_CORNERS;
  for (int A = 0; A < RING_COLUMNS; A++) {
    for (int B = 0; B < RING_COLUMNS; B++) {
      SetColumn(S, A, B, Level, A, B);
    }
  }
}

// Slope from the neighbouring columns' tops, the ratio the generator takes
// from the density gradient (for a height field the two are the same).
static float ColumnSlope(const LodGenScratch *S, int A, int B, int Step) {
  float Run = (float)(2 * Step);
  float Gx = (float)(S->Columns[A + 1][B].Top - S->Columns[A - 1][B].Top) / Run;
  float Gz = (float)(S->Columns[A][B + 1].Top - S->Columns[A][B - 1].Top) / Run;
  return sqrtf((Gx * Gx) + (Gz * Gz));
}

// The block column of voxel column (I, K) the surface rules are read on, as
// offsets into its footprint: up to OWN_CORNER_MAX_LEVEL the highest of its
// own corners, the column Top was measured on, so the hollow (Base minus Top)
// and the dithers are that block column's own, as the chunks take them.
// Beyond, the corners are shared and the rules read the centre.
static void SurfacePoint(const LodGenScratch *S, int Level, int I, int K,
                         int *OutX, int *OutZ) {
  int Step = 1 << Level;
  *OutX = Step / 2;
  *OutZ = Step / 2;
  if (Level > OWN_CORNER_MAX_LEVEL) {
    return;
  }
  int Best = INT_MIN;
  for (int Corner = 0; Corner < 4; Corner++) {
    int Far = Corner & 1;
    int Right = Corner >> 1;
    int Top = S->CornerTops[(2 * (I + 1)) + Far][(2 * (K + 1)) + Right];
    if (Top > Best) {
      Best = Top;
      *OutX = (Far != 0) ? Step - 1 : 0;
      *OutZ = (Right != 0) ? Step - 1 : 0;
    }
  }
}

static void ResolveColumns(LodGenScratch *S, int Level, int OriginX,
                           int OriginZ, uint64_t Seed, LodGenResult *Out) {
  int Step = 1 << Level;
  int Half = Step / 2;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      const ColumnTop *Column = &S->Columns[I + 1][K + 1];
      int CentreX = OriginX + (I * Step) + Half;
      int CentreZ = OriginZ + (K * Step) + Half;
      int RuleX = 0;
      int RuleZ = 0;
      SurfacePoint(S, Level, I, K, &RuleX, &RuleZ);
      BiomeClimate Climate;
      int Biome = SampleBiomeAt(CentreX, Column->Top, CentreZ, Seed, &Climate);
      int SeaBiome = Biome;
      Out->BiomeSamples++;
      if (Column->TopVoxel < Column->WaterVoxel) {
        SeaBiome = SampleBiomeAt(CentreX, Column->Water, CentreZ, Seed, NULL);
        Out->BiomeSamples++;
      }
      int Lowest = MinInt(MinInt(S->Columns[I][K + 1].TopVoxel,
                                 S->Columns[I + 2][K + 1].TopVoxel),
                          MinInt(S->Columns[I + 1][K].TopVoxel,
                                 S->Columns[I + 1][K + 2].TopVoxel));
      SurfaceColumn Ground =
          SurfaceColumnSample(OriginX + (I * Step) + RuleX,
                              OriginZ + (K * Step) + RuleZ, Seed, &Climate);
      // The rules take the hollow as Base minus the surface row, Top here.
      // Beyond its own corners a column's Top stands far above the centre's
      // Base on every slope, which would read as a ridge and melt the snow:
      // shifting Base by Top - Mean measures it against the corners' mean.
      if (Level > OWN_CORNER_MAX_LEVEL) {
        Ground.Base += (float)(Column->Top - Column->Mean);
      }
      S->Info[I][K] = (ColumnInfo){.Surface = GetBiomeDef(Biome),
                                   .Ground = Ground,
                                   .SurfaceBiome = Biome,
                                   .SeaBiome = SeaBiome,
                                   .Frozen = GetBiomeDef(SeaBiome)->FrozenWater,
                                   .Slope = ColumnSlope(S, I + 1, K + 1, Step),
                                   .SideExposedAbove = Lowest};
    }
  }
}

// --- synthetic canopies -----------------------------------------------------
//
// Trees come from the structure pass's own grid and rolls (feature.h), placed
// on the terrain this generator already sampled: no extra terrain or biome
// probe.
//
//   - Levels 1-3: every grid candidate whose canopy reaches the section is
//     rolled like the structure pass rolls it, anchored on the nearest
//     terrain-top sample, and the prefab's own leaf and trunk voxels of level
//     1 (PrefabCrownColumn), turned the way the pass turns them, are stamped.
//     The grid is then halved up to the section's level by the rule the
//     downsample applies to real trees (lod_canopy.h), which decides where a
//     leaf takes the top voxel's place too.
//   - Levels 4+: a canopy is no taller than a voxel, so instead of standing a
//     leaf voxel over the ground (a tower 16-128 blocks tall) the top voxel
//     itself turns to leaves, with the chance a level-3 voxel over the same
//     ground shows a canopy (a Poisson draw from the tree density at the
//     voxel's centre and the biome's canopy sizes, rolled per voxel) and only
//     where the ground takes a tree, so the far land keeps the forest
//     patches, the clearings and the treeline. Heights stay the terrain's.
//
// Stamped canopies fill air only, never terrain, water or ice; the top voxel is
// the one terrain voxel a canopy takes.

static int FloorDivInt(int Numerator, int Denominator) {
  int Quotient = Numerator / Denominator;
  if ((Numerator % Denominator != 0) && ((Numerator < 0) != (Denominator < 0))) {
    Quotient--;
  }
  return Quotient;
}

static int ClampInt(int Value, int Low, int High) {
  return MinInt(MaxInt(Value, Low), High);
}

// Widest canopy of any loaded prefab, the scan margin around a section.
static int MaxCanopyRadius(void) {
  int Radius = 0;
  int Count = GetLoadedPrefabsCount();
  for (int Idx = 0; Idx < Count; Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Idx);
    if (PrefabVal != NULL && PrefabVal->Canopy.HasCanopy) {
      Radius = MaxInt(Radius, PrefabVal->Canopy.CanopyRadius);
    }
  }
  return Radius;
}

// Stamps the level-1 shape of one tree, anchored on the terrain top Base at
// column (WorldX, WorldZ), into the section's level-1 columns, and names its
// blocks in the voxel columns it reaches: the first tree's, or that of the tree
// standing in the column.
static void StampCanopy(LodGenScratch *S, int Level, int OriginX, int OriginZ,
                        int WorldX, int WorldZ, int Base, const Prefab *Tree,
                        int Orientation, unsigned Biome) {
  int Span = LodCrownSpan(Level);
  int Finer = Level - 1;
  int Anchor = Base + 1;
  int LowRow = LodFloorShift(Anchor, 1);
  int Phase = PrefabCrownPhase(Orientation, WorldX, Anchor, WorldZ);
  int HomeX = LodFloorShift(WorldX, 1) - LodFloorShift(OriginX, 1);
  int HomeZ = LodFloorShift(WorldZ, 1) - LodFloorShift(OriginZ, 1);
  LodVoxel Leaf = LodCanonicalVoxel(Tree->Canopy.CanopyBlock, Biome);
  LodVoxel Trunk = LodCanonicalVoxel(Tree->Canopy.TrunkBlock, Biome);
  for (int Idx = Tree->CrownStart[Phase]; Idx < Tree->CrownStart[Phase + 1]; Idx++) {
    const PrefabCrownColumn *Column = &Tree->Crown[Idx];
    int Dx = 0;
    int Dz = 0;
    PrefabCrownOffset(Column, Orientation, &Dx, &Dz);
    int X = HomeX + Dx;
    int Z = HomeZ + Dz;
    if (X < 0 || X >= Span || Z < 0 || Z >= Span) {
      continue;
    }
    int I = X >> Finer;
    int K = Z >> Finer;
    int Up = LowRow - (S->Crowns.BaseRow[I][K] * (1 << Finer));
    if (Up <= -PREFAB_CROWN_ROWS || Up >= CANOPY_MASK_BITS) {
      continue;
    }
    uint64_t Leaves = Column->Leaves;
    uint64_t Wood = Column->Wood;
    LodCrownColumn *Out = &S->Crowns.Columns[X][Z];
    Out->Leaves |= (Up >= 0) ? Leaves << (unsigned)Up : Leaves >> (unsigned)-Up;
    Out->Wood |= (Up >= 0) ? Wood << (unsigned)Up : Wood >> (unsigned)-Up;
    ColumnInfo *Info = &S->Info[I][K];
    if (Info->CanopyLeaf == 0U || (Dx == 0 && Dz == 0)) {
      Info->CanopyLeaf = Leaf;
      Info->Trunk = Trunk;
    }
  }
}

// The terrain top a tree anchored at (DeltaX, DeltaZ) from the origin stands
// on: the corner sample of its voxel column nearest to it, which is its own
// column at level 1.
static int AnchorTop(const LodGenScratch *S, int Level, int A, int B, int DeltaX,
                     int DeltaZ) {
  if (Level > OWN_CORNER_MAX_LEVEL) {
    return S->Columns[A][B].Top;
  }
  int Step = 1 << Level;
  int OffsetX = DeltaX - ((A - 1) * Step);
  int OffsetZ = DeltaZ - ((B - 1) * Step);
  int Far = (2 * OffsetX >= Step) ? 1 : 0;
  int Right = (2 * OffsetZ >= Step) ? 1 : 0;
  return S->CornerTops[(2 * A) + Far][(2 * B) + Right];
}

static void StampCanopies(LodGenScratch *S, int Level, int OriginX, int OriginZ,
                          uint64_t Seed) {
  int Reach = MaxCanopyRadius();
  if (Reach == 0) {
    return;
  }
  int WaterDepth = MaxPrefabReach().WaterDepth;
  int Width = LOD_SECTION_SIZE << Level;
  int MinX = OriginX - Reach;
  int MaxX = OriginX + Width - 1 + Reach;
  int MinZ = OriginZ - Reach;
  int MaxZ = OriginZ + Width - 1 + Reach;
  int CellMinX = FloorDivInt(MinX, FEATURE_GRID_CELL_SIZE);
  int CellMaxX = FloorDivInt(MaxX, FEATURE_GRID_CELL_SIZE);
  int CellMinZ = FloorDivInt(MinZ, FEATURE_GRID_CELL_SIZE);
  int CellMaxZ = FloorDivInt(MaxZ, FEATURE_GRID_CELL_SIZE);
  for (int CellX = CellMinX; CellX <= CellMaxX; CellX++) {
    for (int CellZ = CellMinZ; CellZ <= CellMaxZ; CellZ++) {
      int WorldX = 0;
      int WorldZ = 0;
      FeatureCellCandidate(CellX, CellZ, Seed, &WorldX, &WorldZ);
      if (WorldX < MinX || WorldX > MaxX || WorldZ < MinZ || WorldZ > MaxZ) {
        continue;
      }
      // Its own voxel column, or the nearest one sampled when it stands
      // beyond the one-column ring.
      int A = ClampInt(LodFloorShift(WorldX - OriginX, Level) + 1, 0, RING_COLUMNS - 1);
      int B = ClampInt(LodFloorShift(WorldZ - OriginZ, Level) + 1, 0, RING_COLUMNS - 1);
      int Base = AnchorTop(S, Level, A, B, WorldX - OriginX, WorldZ - OriginZ);
      int Water = GetColumnWaterLevel(WorldX, WorldZ, Seed);
      if (Water - Base > WaterDepth) {
        continue;
      }
      const ColumnInfo *Home =
          &S->Info[ClampInt(A - 1, 0, LOD_SECTION_SIZE - 1)][ClampInt(B - 1, 0, LOD_SECTION_SIZE - 1)];
      FeatureGround Ground = {.Column = &Home->Ground,
                              .Surface = Base,
                              .WaterLevel = Water,
                              .Slope = Home->Slope};
      const Prefab *Tree =
          FeatureRollStructure(WorldX, WorldZ, Home->Surface, &Ground, Seed);
      if (Tree == NULL || !Tree->Canopy.HasCanopy ||
          !PrefabAnchorTakesWater(Tree, Base, Water)) {
        continue;
      }
      StampCanopy(S, Level, OriginX, OriginZ, WorldX, WorldZ, Base, Tree,
                  FeatureOrientation(Tree, WorldX, WorldZ, Seed),
                  (unsigned)Home->SurfaceBiome);
    }
  }
}

enum {
  CANOPY_STAMP_STEP = 1 << CANOPY_STAMP_MAX_LEVEL,
  CANOPY_SMALL_COLUMNS = CANOPY_STAMP_STEP * CANOPY_STAMP_STEP / 2,
  VOXEL_CORNERS = 4
};

// Mean drop, per unit of slope, from the highest corner of a stamped level's
// voxel, which sets its top voxel, to the corner a neighbouring tree stands
// on: half the voxel's corner span times the mean of |cos| + |sin| (4 / pi).
#define CANOPY_DROP_PER_SLOPE (0.5F * (float)(CANOPY_STAMP_STEP - 1) * 4.0F / CANOPY_PI)

// Area a crown fills on the coarsest stamped level among other trees, by the
// block columns it shades: a fit to the shares that level shows in the forest
// biomes (TestCanopySeam). A crown fills about a voxel whatever its size. One
// shading less than half a voxel fills less, and none when it is thin, under
// two leaves to a column: a neighbour takes its voxel. Trees close together
// fill more than each would.
#define CANOPY_AREA_BASE 56.0F
#define CANOPY_AREA_PER_COLUMN 0.4F
#define CANOPY_AREA_PER_SMALL_COLUMN 1.5F
#define CANOPY_CROWDING 0.0075F
// Area around a tree in which a bigger one would take its voxel.
#define CANOPY_ALONE_AREA (4.0F * (float)(CANOPY_STAMP_STEP * CANOPY_STAMP_STEP))

// A biome's canopy-bearing share of its structure set.
typedef struct {
  const BiomeType *Biome;
  // Weighted means per height above the anchor's cell, over the leaves at it
  // or above: the area of the coarsest stamped level a crown fills among
  // others, and the area it fills alone, never less than a voxel.
  float CrownArea[PREFAB_CANOPY_HEIGHTS];
  float AloneArea[PREFAB_CANOPY_HEIGHTS];
  int Weight;
  // Deepest water a canopy prefab of the biome anchors under.
  int WaterDepth;
} BiomeCanopy;

static float CrownArea(const PrefabCanopy *Canopy, int Columns) {
  if (Columns >= CANOPY_SMALL_COLUMNS) {
    return CANOPY_AREA_BASE + (CANOPY_AREA_PER_COLUMN * (float)Columns);
  }
  bool Thin = Canopy->CanopyLeafCount < 2 * Canopy->CanopyColumnsAbove[0];
  return Thin ? 0.0F : CANOPY_AREA_PER_SMALL_COLUMN * (float)Columns;
}

static void MeasureBiomeCanopy(const BiomeType *Biome, BiomeCanopy *Out) {
  *Out = (BiomeCanopy){.Biome = Biome};
  if (Biome->StructureCount <= 0 || Biome->StructureTotalWeight <= 0) {
    return;
  }
  const float VOXEL_AREA = (float)(CANOPY_STAMP_STEP * CANOPY_STAMP_STEP);
  int Count = MinInt(Biome->StructureCount, MAX_BIOME_STRUCTURES);
  for (int Idx = 0; Idx < Count; Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Biome->Structures[Idx].PrefabIndex);
    int Weight = Biome->Structures[Idx].Weight;
    if (PrefabVal == NULL || !PrefabVal->Canopy.HasCanopy || Weight <= 0) {
      continue;
    }
    Out->Weight += Weight;
    Out->WaterDepth = MaxInt(Out->WaterDepth, PrefabVal->MaxWaterDepth);
    for (int Y = 0; Y < PREFAB_CANOPY_HEIGHTS; Y++) {
      int Columns = PrefabVal->Canopy.CanopyColumnsAbove[Y];
      if (Columns == 0) {
        break;
      }
      float Area = CrownArea(&PrefabVal->Canopy, Columns);
      Out->CrownArea[Y] += (float)Weight * Area;
      Out->AloneArea[Y] += (float)Weight * fmaxf(Area, VOXEL_AREA);
    }
  }
  for (int Y = 0; Y < PREFAB_CANOPY_HEIGHTS && Out->Weight > 0; Y++) {
    Out->CrownArea[Y] /= (float)Out->Weight;
    Out->AloneArea[Y] /= (float)Out->Weight;
  }
}

// The chance that a voxel of the coarsest stamped level whose terrain top
// lies at Top on ground of slope Slope shows a canopy over this biome, where a
// feature candidate grows a tree with chance TreeDensity: a Poisson draw over
// the area a tree fills there. Neighbouring trees stand on lower corners than
// the one setting the top voxel, the more so the steeper the ground, and what
// is left of them below that voxel is hidden. Tinting coarser top voxels with
// it keeps the far land as leafy as the stamped ring nearer in.
static float CanopyChance(const BiomeCanopy *Stats, float TreeDensity, int Top,
                          float Slope) {
  int Offset = (int)((unsigned)Top & (unsigned)(CANOPY_STAMP_STEP - 1));
  int Hidden = MaxInt((int)lroundf(Slope * CANOPY_DROP_PER_SLOPE) - Offset, 0);
  if (Hidden >= PREFAB_CANOPY_HEIGHTS) {
    return 0.0F;
  }
  const float CELL_AREA = (float)(FEATURE_GRID_CELL_SIZE * FEATURE_GRID_CELL_SIZE);
  float Alone = expf(-TreeDensity * CANOPY_ALONE_AREA / CELL_AREA);
  float Area = Stats->CrownArea[Hidden];
  Area *= 1.0F + (CANOPY_CROWDING * TreeDensity * Area);
  Area += fmaxf(Stats->AloneArea[Hidden] - Area, 0.0F) * Alone;
  // Trees stand one to a grid cell, which spreads them more evenly than a
  // Poisson draw: a crown is taken to cover half of every cell it reaches.
  const float HALF = 0.5F;
  return 1.0F - powf(1.0F - (HALF * fminf(TreeDensity, 1.0F)), Area / (HALF * CELL_AREA));
}

// The canopy prefab drawn by Roll from the biome's canopy-bearing weights.
static const Prefab *PickCanopyPrefab(const BiomeCanopy *Stats, uint64_t Roll) {
  const BiomeType *Biome = Stats->Biome;
  int Count = MinInt(Biome->StructureCount, MAX_BIOME_STRUCTURES);
  int Left = (int)(Roll % (uint64_t)Stats->Weight);
  for (int Idx = 0; Idx < Count; Idx++) {
    const Prefab *PrefabVal = GetPrefabByIndex(Biome->Structures[Idx].PrefabIndex);
    int Weight = Biome->Structures[Idx].Weight;
    if (PrefabVal == NULL || !PrefabVal->Canopy.HasCanopy || Weight <= 0) {
      continue;
    }
    Left -= Weight;
    if (Left < 0) {
      return PrefabVal;
    }
  }
  return NULL;
}

// Whether a tree of the biome anchors on ground at Top under water level
// Water, as PrefabAnchorTakesWater decides for its prefabs.
static bool CanopyAnchorTakes(const BiomeCanopy *Stats, int Top, int Water) {
  return (Stats->WaterDepth > 0) ? Water - Top <= Stats->WaterDepth : Top > Water;
}

static uint64_t CanopyHash(int Level, int VoxelX, int VoxelZ, uint64_t Seed) {
  const uint64_t PRIME_X = 0x9E3779B97F4A7C15ULL;
  const uint64_t PRIME_Z = 0xC2B2AE3D27D4EB4FULL;
  uint64_t Hash = SplitMix64(Seed ^ CANOPY_TINT_SALT ^ (uint64_t)(uint32_t)Level);
  Hash = SplitMix64(Hash ^ ((uint64_t)(uint32_t)VoxelX * PRIME_X));
  return SplitMix64(Hash ^ ((uint64_t)(uint32_t)VoxelZ * PRIME_Z));
}

static void TintCanopies(LodGenScratch *S, int Level, int X, int Z, uint64_t Seed) {
  BiomeCanopy Stats = {.Biome = NULL};
  int Step = 1 << Level;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      ColumnInfo *Info = &S->Info[I][K];
      const ColumnTop *Column = &S->Columns[I + 1][K + 1];
      if (Info->Surface != Stats.Biome) {
        MeasureBiomeCanopy(Info->Surface, &Stats);
      }
      if (Stats.Weight == 0 || !CanopyAnchorTakes(&Stats, Column->Top, Column->Water)) {
        continue;
      }
      int VoxelX = (X * LOD_SECTION_SIZE) + I;
      int VoxelZ = (Z * LOD_SECTION_SIZE) + K;
      // The ground thins the anchors before their canopies overlap, as each
      // stamped tree is kept or dropped on its own; so do the corners under
      // water, where no tree anchors.
      int Dry = 0;
      for (int Corner = 0; Corner < VOXEL_CORNERS; Corner++) {
        int A = I + 1 + (Corner & 1);
        int B = K + 1 + (Corner >> 1);
        Dry += CanopyAnchorTakes(&Stats, S->CornerTops[A][B], S->CornerWater[A][B]) ? 1 : 0;
      }
      float Keep = SurfaceTreeKeep(Info->Surface, &Info->Ground, Column->Top,
                                   Column->Water, Info->Slope) *
                   ((float)Dry / (float)VOXEL_CORNERS);
      if (Keep <= 0.0F) {
        continue;
      }
      float Chance = CanopyChance(
          &Stats,
          Keep * SurfaceTreeDensity(Info->Surface, &Info->Ground, (VoxelX * Step) + (Step / 2),
                                    (VoxelZ * Step) + (Step / 2), Seed),
          Column->Top, Info->Slope);
      uint64_t Hash = CanopyHash(Level, VoxelX, VoxelZ, Seed);
      if ((float)(Hash & CANOPY_ROLL_MASK) / CANOPY_ROLL_SCALE >= Chance) {
        continue;
      }
      const Prefab *Tree = PickCanopyPrefab(&Stats, Hash >> CANOPY_ROLL_BITS);
      if (Tree != NULL) {
        Info->CanopyLeaf =
            LodCanonicalVoxel(Tree->Canopy.CanopyBlock, (unsigned)Info->SurfaceBiome);
        Info->CanopyTop = true;
      }
    }
  }
}

// Stamps the trees of a section and thins them the way the downsample thins
// the real ones.
static void RaiseCanopies(LodGenScratch *S, int Level, int OriginX, int OriginZ,
                          uint64_t Seed) {
  LodCrownGridClear(&S->Crowns, Level);
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      S->Crowns.BaseRow[I][K] = S->Columns[I + 1][K + 1].TopVoxel;
      S->Crowns.GroundBlock[I][K] = S->Columns[I + 1][K + 1].Mean;
    }
  }
  StampCanopies(S, Level, OriginX, OriginZ, Seed);
  LodCrownGridReduce(&S->Crowns, Level);
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      const LodCrownColumn *Crown = &S->Crowns.Columns[I][K];
      const ColumnTop *Column = &S->Columns[I + 1][K + 1];
      ColumnInfo *Info = &S->Info[I][K];
      Info->CanopyMask = Crown->Leaves >> 1U;
      Info->TrunkMask = (Crown->Wood & ~Crown->Leaves) >> 1U;
      Info->CanopyTop =
          Level > 1 && (Crown->Leaves & 1U) != 0U && Column->Top >= Column->Water;
    }
  }
}

static void PlaceCanopies(LodGenScratch *S, int Level, int X, int Z, int OriginX,
                          int OriginZ, uint64_t Seed) {
  if (Level <= CANOPY_STAMP_MAX_LEVEL) {
    RaiseCanopies(S, Level, OriginX, OriginZ, Seed);
  } else {
    TintCanopies(S, Level, X, Z, Seed);
  }
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      ColumnInfo *Info = &S->Info[I][K];
      int High = S->Columns[I + 1][K + 1].TopVoxel;
      for (uint64_t Mask = Info->CanopyMask | Info->TrunkMask; Mask != 0U; Mask >>= 1U) {
        High++;
      }
      Info->HighVoxel = High;
    }
  }
}

// The section rows from just below the lowest exposed voxel to the highest
// solid, leaf or water voxel.
static void ColumnRange(const LodGenScratch *S, int Level, int *OutFirst,
                        int *OutLast) {
  int Low = INT_MAX;
  int High = INT_MIN;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      const ColumnTop *Column = &S->Columns[I + 1][K + 1];
      Low = MinInt(Low, MinInt(Column->TopVoxel, S->Info[I][K].SideExposedAbove + 1));
      High = MaxInt(High, MaxInt(S->Info[I][K].HighVoxel, Column->WaterVoxel));
    }
  }
  int First = LodFloorShift(Low - FLOOR_MARGIN_VOXELS, SECTION_SHIFT);
  int Last = LodFloorShift(High, SECTION_SHIFT);
  if (Last - First + 1 > LOD_GEN_MAX_SECTIONS) {
    First = Last - LOD_GEN_MAX_SECTIONS + 1;
  }
  *OutFirst = First;
  *OutLast = Last;
}

// Layer filler of one block row, taken at the column's centre: pockets and ore
// veins are left out, they would only be noise at this scale.
static BlockID FillerAt(LodGenScratch *S, int CentreX, int Y, int CentreZ,
                        uint64_t Seed) {
  StratumGenerator Stratum = ResolveStratum(Y);
  if (Stratum == STRATUM_GEN_VOID) {
    return BLOCK_ID_AIR;
  }
  if (Stratum != STRATUM_GEN_OVERWORLD) {
    return TerrainStoneBlockId();
  }
  int ChunkY = LodFloorShift(Y, SECTION_SHIFT);
  if (!S->FillerValid || S->FillerChunkY != ChunkY) {
    FillerCubeInit(&S->Filler, LodFloorShift(CentreX, SECTION_SHIFT), ChunkY,
                   LodFloorShift(CentreZ, SECTION_SHIFT), Seed);
    S->FillerChunkY = ChunkY;
    S->FillerValid = true;
  }
  BlockID Row = S->Filler.RowBlock[Y - (ChunkY * LOD_SECTION_SIZE)];
  return (Row != 0) ? Row : FillerBlockAt(&S->Filler, CentreX, Y, CentreZ);
}

// Light at DepthBlocks below the water surface block (0 or less: at or above
// it).
static unsigned DepthLight(int DepthBlocks) {
  int Light = SYNTHETIC_LIGHT_FULL - (SYNTHETIC_WATER_DIM * MaxInt(DepthBlocks, 0));
  return (unsigned)MaxInt(Light, 0);
}

// Light under LeavesAbove synthetic leaf voxels.
static unsigned CanopyShade(int LeavesAbove) {
  return (unsigned)MaxInt(SYNTHETIC_LIGHT_FULL - (SYNTHETIC_LEAF_DIM * LeavesAbove),
                          SYNTHETIC_CANOPY_FLOOR);
}

// Canopy voxels of the mask above bit Bit.
static int LeavesAbove(uint64_t Mask, int Bit) {
  if (Bit + 1 >= CANOPY_MASK_BITS) {
    return 0;
  }
  return __builtin_popcountll(Mask >> (unsigned)(Bit + 1));
}

// Light the faces of an exposed solid voxel show: the water in front of it
// below the water level, the canopy over the top voxel, open sky otherwise.
static unsigned SolidLight(const ColumnInfo *Info, const ColumnTop *Column,
                           int Voxel, int Step) {
  if (Voxel == Column->TopVoxel) {
    if (Column->Top < Column->Water) {
      return DepthLight(Column->Water - Column->Top);
    }
    return (Info->CanopyMask != 0U)
               ? CanopyShade(__builtin_popcountll(Info->CanopyMask))
               : (unsigned)SYNTHETIC_LIGHT_FULL;
  }
  if (Voxel == Column->TopVoxel - 1 && Info->CanopyTop) {
    return CanopyShade(1);
  }
  return DepthLight(Column->Water - ((Voxel * Step) + Step - 1));
}

static LodVoxel FluidVoxel(const ColumnInfo *Info, bool WaterSurface) {
  BlockID Id = (Info->Frozen && WaterSurface)
                   ? TerrainIceBlockId()
                   : TerrainFluidBlock(CAVE_FLUID_WATER);
  return LodCanonicalVoxel(Id, (unsigned)Info->SeaBiome);
}

static LodVoxel SolidVoxel(const LodGenScratch *S, const ColumnInfo *Info,
                           const ColumnTop *Column, int Row, int Voxel,
                           int Step) {
  const BiomeType *Biome = Info->Surface;
  BlockID Id = S->FillerRow[Row];
  // The top voxel shows its top block; deeper voxels the block at their own
  // top row, the member an exposed side face would show.
  int Y = (Column->TopVoxel == Voxel) ? Column->Top : (Voxel * Step) + Step - 1;
  int Depth = Column->Top - Y;
  if (Depth < Biome->SubsurfaceDepth) {
    int Rule = SurfaceRuleBlock(Biome, &Info->Ground, Depth, Y, Column->Water,
                                Info->Slope);
    if (Rule == SURFACE_RULE_ROCK) {
      // The section row's filler, never an ore, as the chunks expose it.
      if (Biome->SteepBlockId >= 0) {
        Id = (BlockID)Biome->SteepBlockId;
      } else if (FillerOreKindOf(Id) >= 0) {
        Id = TerrainStoneBlockId();
      }
    } else if (Rule != SURFACE_RULE_DEFAULT) {
      Id = (BlockID)Rule;
    } else {
      Id = TerrainPaletteBlock(Biome, Depth, Y, Column->Water,
                               Info->Slope > GetBiomeParams()->SteepSlope,
                               Info->Ground.Bed);
    }
  }
  return LodCanonicalVoxel(Id, (unsigned)Info->SurfaceBiome);
}

// Fills one section; returns whether any voxel is not air and the present
// cells through OutPresent.
static bool FillSection(LodGenScratch *S, int Level, int SectionY,
                        int CentreX, int CentreZ, uint64_t Seed,
                        uint64_t *OutPresent) {
  int Step = 1 << Level;
  int BaseVoxel = SectionY * LOD_SECTION_SIZE;
  // Rows that can hold rock under the surface layers resolve their filler
  // once, not once per column.
  int HighestTop = INT_MIN;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      HighestTop = MaxInt(HighestTop, S->Columns[I + 1][K + 1].TopVoxel);
    }
  }
  for (int Row = 0; Row < LOD_SECTION_SIZE; Row++) {
    int Voxel = BaseVoxel + Row;
    S->FillerRow[Row] = (Voxel <= HighestTop)
                            ? FillerAt(S, CentreX, (Voxel * Step) + Step - 1,
                                       CentreZ, Seed)
                            : BLOCK_ID_AIR;
  }

  uint64_t Present = 0;
  bool Any = false;
  for (int I = 0; I < LOD_SECTION_SIZE; I++) {
    for (int K = 0; K < LOD_SECTION_SIZE; K++) {
      const ColumnTop *Column = &S->Columns[I + 1][K + 1];
      const ColumnInfo *Info = &S->Info[I][K];
      if (Info->HighVoxel < BaseVoxel && Column->WaterVoxel < BaseVoxel) {
        for (int Row = 0; Row < LOD_SECTION_SIZE; Row++) {
          S->Voxels[LodVoxelIndex(I, Row, K)] = LOD_VOXEL_AIR;
        }
        continue;
      }
      for (int Row = 0; Row < LOD_SECTION_SIZE; Row++) {
        int Voxel = BaseVoxel + Row;
        LodVoxel Value = LOD_VOXEL_AIR;
        bool Shown = false;
        unsigned Light = 0;
        unsigned Drop16 = 0;
        if (Voxel > Column->TopVoxel) {
          int Bit = Voxel - Column->TopVoxel - 1;
          if (Voxel <= Column->WaterVoxel) {
            Value = FluidVoxel(Info, Voxel == Column->WaterVoxel);
            Shown = true;
            Light = DepthLight(Column->Water - ((Voxel * Step) + (Step / 2)));
            // A river or lake surface between voxel lines: the drop below
            // the voxel's top, floored to sixteenths so the mesh never
            // lowers it below the 1:1 surface.
            if (Voxel == Column->WaterVoxel && Column->Water != SEA_LEVEL) {
              int Drop = ((Voxel + 1) * Step) - (Column->Water + 1);
              Drop16 = (unsigned)((Drop * LOD_VOXEL_DROP_STEPS) / Step);
            }
          } else if (Bit < CANOPY_MASK_BITS &&
                     ((Info->CanopyMask >> (unsigned)Bit) & 1U) != 0U) {
            Value = Info->CanopyLeaf;
            Shown = true;
            Light = CanopyShade(LeavesAbove(Info->CanopyMask, Bit));
          } else if (Bit < CANOPY_MASK_BITS &&
                     ((Info->TrunkMask >> (unsigned)Bit) & 1U) != 0U) {
            Value = Info->Trunk;
            Shown = true;
            Light = CanopyShade(LeavesAbove(Info->CanopyMask, Bit));
          }
        } else if (Voxel == Column->TopVoxel && Info->CanopyTop) {
          Value = Info->CanopyLeaf;
          Shown = true;
          Light = (Level > CANOPY_STAMP_MAX_LEVEL) ? SYNTHETIC_FOLIAGE_TOP : SYNTHETIC_LIGHT_FULL;
        } else {
          Value = SolidVoxel(S, Info, Column, Row, Voxel, Step);
          Shown = Voxel == Column->TopVoxel || Voxel > Info->SideExposedAbove;
          bool UnderCrown = Level <= CANOPY_STAMP_MAX_LEVEL && Info->CanopyTop &&
                            Voxel == Column->TopVoxel - 1;
          Light = (Shown || UnderCrown) ? SolidLight(Info, Column, Voxel, Step) : 0U;
        }
        if (Value != LOD_VOXEL_AIR) {
          Value = LodVoxelWithWaterDrop(LodVoxelWithSkyLight(Value, Light),
                                        Drop16);
        }
        S->Voxels[LodVoxelIndex(I, Row, K)] = Value;
        if (Value != LOD_VOXEL_AIR) {
          Any = true;
          if (Shown) {
            Present |= LodCellBit(I / LOD_CELL_SIZE, Row / LOD_CELL_SIZE,
                                  K / LOD_CELL_SIZE);
          }
        }
      }
    }
  }
  *OutPresent = Present;
  return Any;
}

void LodGenerateColumn(LodGenScratch *Scratch, int Level, int X, int Z,
                       uint64_t Seed, LodGenEmit Emit, void *User,
                       LodGenResult *Out) {
  *Out = (LodGenResult){.FirstY = 1, .LastY = 0};
  int Width = LOD_SECTION_SIZE << Level;
  int OriginX = X * Width;
  int OriginZ = Z * Width;
  int CentreX = OriginX + (Width / 2);
  int CentreZ = OriginZ + (Width / 2);
  Scratch->FillerValid = false;

  SampleColumnTops(Scratch, Level, OriginX, OriginZ, Seed, Out);
  ResolveColumns(Scratch, Level, OriginX, OriginZ, Seed, Out);
  PlaceCanopies(Scratch, Level, X, Z, OriginX, OriginZ, Seed);
  ColumnRange(Scratch, Level, &Out->FirstY, &Out->LastY);
  for (int SectionY = Out->FirstY; SectionY <= Out->LastY; SectionY++) {
    uint64_t Present = 0;
    if (!FillSection(Scratch, Level, SectionY, CentreX, CentreZ, Seed, &Present)) {
      Out->AirSkipped++;
      continue;
    }
    Emit(User, SectionY, Scratch->Voxels, Present);
    Out->Emitted++;
  }
}
