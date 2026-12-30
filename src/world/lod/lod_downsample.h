#ifndef WORLD_LOD_LOD_DOWNSAMPLE_H
#define WORLD_LOD_LOD_DOWNSAMPLE_H

#include "world/chunk_snapshot.h"
#include "world/lod/lod_section.h"
#include "world/lod/lod_voxel.h"

// Halving a 16^3 grid of voxels into an 8^3 patch, one output voxel per 2x2x2
// group. The same rule turns a chunk into its level-1 patch and a level-L
// section into its share of the level-(L+1) section above it.
//
// The rule reads nothing but the 16^3 input (for a chunk, its snapshot: the
// light its border blocks show comes from the one-block margin), never a
// neighbouring section, so a patch is a pure function of its own source and
// the result of ingesting many chunks does not depend on their order.
// Thread-safe once LodDownsampleInit and SkyLightInit have run.
//
// The 2x2x2 vote ranks (block, biome) values; sky light never splits a vote.
// The winner takes the light of the members holding it: at level 0 -> 1 the
// mean light the exposed ones show (the brightest of the cell and its six
// neighbours), above that the exposure-weighted mean of their voxels' light.

// Visibility classes. The rule ranks them in tiers: solid cubes (OPAQUE and
// LEAVES) over WATER over AIR, and a group with any voxel of a higher tier is
// represented by a voxel of that tier; inside the tier the distinct values
// vote by the surface they expose (see lod_downsample.c). Foliage alone in its
// group has to fill enough of it up to level 3 (see lod_canopy.h). Cross-shaped
// plants fall to AIR, since a 2^L block cube of flowers would only add noise.
typedef enum {
  LOD_CLASS_AIR = 0,
  // See-through solid cubes: leaves, glass, ice.
  LOD_CLASS_LEAVES,
  // Translucent non-solid cubes: water.
  LOD_CLASS_WATER,
  LOD_CLASS_OPAQUE,
  LOD_CLASS_COUNT
} LodClass;

enum {
  LOD_PATCH_SIZE = LOD_SECTION_SIZE / 2,
  LOD_PATCH_VOLUME = LOD_PATCH_SIZE * LOD_PATCH_SIZE * LOD_PATCH_SIZE
};

// [X][Y][Z], Z contiguous; 2 KB.
typedef struct {
  LodVoxel Voxels[LOD_PATCH_VOLUME];
} LodPatch8;

static inline int LodPatchIndex(int X, int Y, int Z) {
  return (X * LOD_PATCH_SIZE * LOD_PATCH_SIZE) + (Y * LOD_PATCH_SIZE) + Z;
}

// Builds the class of every registered block id from its definition. Main
// thread, after the block registry is loaded and before any downsampling.
void LodDownsampleInit(void);

LodClass LodClassifyBlock(BlockID Id);

// The voxel a block becomes: air-class blocks collapse to LOD_VOXEL_AIR.
LodVoxel LodCanonicalVoxel(BlockID Id, unsigned Biome);

// Level 0 -> 1: the snapshot's own 16^3 cells; the margins only for light.
void LodDownsampleSnapshot(const ChunkSnapshot *Snap, LodPatch8 *Out);

// Level 0 -> 1 for a chunk held as one block id (all air, or uniform rock
// the mesher skips): the patch LodDownsampleSnapshot would give, without a
// snapshot. BiomeMap is the chunk's own.
void LodDownsampleUniformChunk(
    BlockID Id,
    const unsigned char BiomeMap[BIOME_CELLS_PER_CHUNK][BIOME_CELLS_PER_CHUNK]
                                [BIOME_CELLS_PER_CHUNK],
    LodPatch8 *Out);

void LodPatchFill(LodPatch8 *Out, LodVoxel Value);

// The rule itself, on canonical voxels indexed like a section, no crown thinned.
void LodDownsampleVoxels(const LodVoxel In[LOD_SECTION_VOLUME], LodPatch8 *Out);

// A section of level Level - 1 (canonical voxels of a chunk for level 1) into
// its patch of level Level: the rule, with crowns thinned on the levels
// LodCanopyThinned names (lod_canopy.h).
void LodDownsampleSection(const LodVoxel In[LOD_SECTION_VOLUME], int Level,
                          LodPatch8 *Out);

#endif
