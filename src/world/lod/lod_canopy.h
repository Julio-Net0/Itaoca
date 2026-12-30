#ifndef WORLD_LOD_LOD_CANOPY_H
#define WORLD_LOD_LOD_CANOPY_H

#include "world/lod/lod_section.h"

#include <stdbool.h>
#include <stdint.h>

// How trees shrink with the level of detail. "Any member wins", the rule for
// terrain, gives a lone tree 1.5 times its area at level 1, 2.7 times at level 2
// and 5 times at level 3. On these levels a 2x2x2 group whose solid members are
// all foliage therefore keeps a leaf voxel only when
//
//   - at least LodCanopyMinMembers of them are, which leaves a forest the
//     share of the land its crowns really cover, or
//   - no other group around it, corners included, shows the tree better, so
//     that a tree never vanishes: it keeps the group holding the most of it,
//     over wood and terrain in the same group if need be.
//
// Wood is never thinned, so crowns stay on their trunks. The neighbours are
// those inside the 16^3 input the group belongs to, as for the exposure vote.
// From level 4 on the generator tints the ground instead of raising canopies,
// so the coarser levels keep the plain rule.
//
// The rule runs in two places that meet on screen: on voxels when real chunks
// are downsampled (lod_downsample.c), and on bit masks of whole columns when
// synthetic terrain stamps its trees (lod_gen.c): level 1 once per prefab, for
// the tree standing alone (prefab.c), the coarser levels here.

enum {
  LOD_CANOPY_THIN_MIN_LEVEL = 1,
  LOD_CANOPY_THIN_MAX_LEVEL = 3,
  // Leaf members a group needs at level 1, and on the thinned levels above it.
  // Crowns are airy: at level 1 two leaf blocks in eight already look like the
  // tree, while a voxel of the coarser levels stands for a denser piece of it.
  LOD_CANOPY_MIN_BLOCKS = 2,
  LOD_CANOPY_MIN_VOXELS = 3,
  // Level-1 columns per axis of a section of the coarsest thinned level.
  LOD_CANOPY_GRID = LOD_SECTION_SIZE << (LOD_CANOPY_THIN_MAX_LEVEL - 1)
};

static inline bool LodCanopyThinned(int Level) {
  return Level >= LOD_CANOPY_THIN_MIN_LEVEL && Level <= LOD_CANOPY_THIN_MAX_LEVEL;
}

static inline int LodCanopyMinMembers(int Level) {
  return (Level == LOD_CANOPY_THIN_MIN_LEVEL) ? LOD_CANOPY_MIN_BLOCKS : LOD_CANOPY_MIN_VOXELS;
}

// The trees over one voxel column: bit N stands for its base row + N.
typedef struct {
  uint64_t Leaves;
  uint64_t Wood;
} LodCrownColumn;

typedef struct {
  LodCrownColumn Columns[LOD_CANOPY_GRID][LOD_CANOPY_GRID];
  // Per voxel column of the section, in its own level: the row that bit 0 of
  // its columns stands for, the one holding the terrain top, and the block row
  // the terrain reaches on average.
  int BaseRow[LOD_SECTION_SIZE][LOD_SECTION_SIZE];
  int GroundBlock[LOD_SECTION_SIZE][LOD_SECTION_SIZE];
} LodCrownGrid;

// Level-1 columns per axis of a level-Level section.
static inline int LodCrownSpan(int Level) { return LOD_SECTION_SIZE << (Level - 1); }

// Clears the columns a level-Level section uses.
void LodCrownGridClear(LodCrownGrid *Grid, int Level);

// Halves the level-1 columns of a level-Level section until they are the
// section's own, thinning the crowns on the way. The result is in the first
// LOD_SECTION_SIZE columns per axis; a leaf in bit 0 takes the place of the
// terrain's top voxel.
void LodCrownGridReduce(LodCrownGrid *Grid, int Level);

#endif
