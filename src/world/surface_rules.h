#ifndef WORLD_SURFACE_RULES_H
#define WORLD_SURFACE_RULES_H

#include "world/biome.h"
#include "world/terrain_shape.h"
#include <stdbool.h>
#include <stdint.h>

// Surface rules: the palette layers of dry land read the terrain instead of
// the biome alone.
//
//   - Soil depth: the biome's subsurface depth thins with mountainness and
//     with the square of the slope (faster on eroder ridges, slower in
//     gullies), down to bare rock.
//   - Steep blocks are rock in every land biome.
//   - Snow: a surface block is snow where the lapse-corrected temperature at
//     its own height, made colder in eroder gullies and in hollows below the
//     lattice surface and warmer on ridges, bumps and slopes, falls below the
//     snow line.
//   - Sea shores within a dithered band above the water take the biome's
//     underwater block (gravel on slopes); river and lake banks the river bed.
//   - Patches: up to MAX_BIOME_SURFACE_PATCHES blocks replace the surface
//     block on area shares a biome declares, drawn from two patch noises. A
//     mixed patch draws its share and its blocks from two finer mix noises
//     sampled per column instead. A biome with underwater patches lays them
//     on its floor under the water and keeps its dry surface plain.
//   - Trees: a foliage field, uniform in [0, 1] and lowered by the
//     mountainness, draws forest patches on the area share a biome declares;
//     a tree needs ground no steeper than the biome allows that the rules
//     leave under soil, and thins out towards the mountain snow line.
//
// Every input is a pure function of (X, Z, Seed) and the lattice: the chunk
// fill reads the corner values its column entry stores, the LOD and the tools
// evaluate the same corners, so both give the same block. Tuning lives in
// assets/worldgen/surface.json; written during startup only, read-only and
// lock-free afterwards.

// What a lattice column contributes to the surface rules.
typedef struct {
  float Base;
  float Ridge;
  float Mountain;
  float PatchA;
  float PatchB;
} SurfaceCorner;

// The surface inputs of one block column.
typedef struct {
  // Gradient of the bilinear lattice Base at the column, horizontal over
  // vertical.
  float Slope;
  // The bilinear lattice Base: the smooth surface the 3D noise moves the
  // ground around, so a ground block below it lies in a hollow.
  float Base;
  // Eroder ridge sign (> 0 ridge, < 0 gully) and mountainness, bilinear.
  float Ridge;
  float Mountain;
  float PatchA;
  float PatchB;
  // The biome cell's climate temperature, the elevation it was taken at and
  // the coast distance.
  float Temperature;
  float Elevation;
  float Coast;
  // Per-column dithers in [0, 1).
  float SoilJitter;
  float SnowJitter;
  float ShoreJitter;
  float PatchJitter;
  // River bed of the lattice cell (RiverBed), RIVER_BED_NONE outside rivers.
  int Bed;
  // The column and seed, for the mix noises a mixed patch samples.
  int X;
  int Z;
  uint64_t Seed;
} SurfaceColumn;

// What SurfaceRuleBlock decides for a block.
enum {
  // The caller's palette as before (wet surfaces, underground biomes).
  SURFACE_RULE_DEFAULT = -1,
  // Rock: the biome's steep block, or the stone filler without ores.
  SURFACE_RULE_ROCK = -2
};

void InitSurfaceRules(void);

// surface.json. Runs after the biome definitions and the block registry are
// loaded: patch shares become noise thresholds per biome here.
void LoadSurfaceRules(const char *FilePath);

// The corner values of lattice column (X, Z) from its shape.
SurfaceCorner SurfaceCornerAt(const ColumnShape *Shape, int X, int Z,
                              uint64_t Seed);

// The river bed of a lattice cell: that of the first corner (x first, then z)
// whose water level floors to the cell's level, as the column entry stores it.
int SurfaceCellBed(const float Water[4], const int Bed[4], int CellWater);

// Block column (X, Z) inside the lattice cell whose corners are Corners
// (order (0,0), (1,0), (0,1), (1,1)), at fractions Fx, Fz of the cell.
// Climate is the biome cell's climate.
SurfaceColumn SurfaceColumnFromCorners(const SurfaceCorner Corners[4], float Fx,
                                       float Fz, const BiomeClimate *Climate,
                                       int Bed, int X, int Z, uint64_t Seed);

// The same from the pure samplers: evaluates the lattice cell around (X, Z).
SurfaceColumn SurfaceColumnSample(int X, int Z, uint64_t Seed,
                                  const BiomeClimate *Climate);

// SurfaceRuleBlock for a palette block whose surface is at or below the water
// level + 1, which needs no column inputs: rock where steep, else the palette.
int SurfaceRuleWetBlock(const BiomeType *Biome, float Slope);

// The block of a solid palette block Depth blocks below the column's top at
// GlobalY (0 <= Depth < Biome->SubsurfaceDepth): a block id, or
// SURFACE_RULE_DEFAULT / SURFACE_RULE_ROCK. Slope is the terrain slope at the
// block (horizontal over vertical); above the biome steep slope the block is
// rock. The top block under the water takes the patches of a biome with
// underwater patches.
int SurfaceRuleBlock(const BiomeType *Biome, const SurfaceColumn *Column,
                     int Depth, int GlobalY, int WaterLevel, float Slope);

// Whether BlockId is one of Biome's patch blocks (the flora pass grows on
// them as on the surface block).
bool SurfaceIsPatchBlock(const BiomeType *Biome, int BlockId);

// The snow block the rules place, for tools.
int SurfaceSnowBlockId(void);

// The foliage field at block column (X, Z), uniform in [0, 1].
float SurfaceFoliage(int X, int Z, uint64_t Seed);

// The ground cover zone of a column of Biome whose foliage value is Foliage
// (SurfaceFoliage) and mountainness Mountain.
FloraZone SurfaceFloraZone(const BiomeType *Biome, float Foliage,
                           float Mountain);

// The chance that a feature candidate at block column (X, Z) of Biome grows a
// tree: the biome's forestDensity inside its forest patches, clearingDensity
// outside, blended over the patch edge; the trees' weight share of
// structureDensity for a biome without forest keys.
float SurfaceTreeDensity(const BiomeType *Biome, const SurfaceColumn *Column,
                         int X, int Z, uint64_t Seed);

// The share of trees the ground block at SurfaceY, whose terrain slope is
// Slope, keeps: none above the biome's treeMaxSlope on the lattice, on a steep
// block, on bare rock or, on the mountains, on snow; fewer towards that slope
// limit and, below the mountain snow line, over the treeline margin.
float SurfaceTreeKeep(const BiomeType *Biome, const SurfaceColumn *Column,
                      int SurfaceY, int WaterLevel, float Slope);

// Whether a tree stands there, Roll in [0, 1) deciding which of the thinned
// trees stay.
bool SurfaceTreeGround(const BiomeType *Biome, const SurfaceColumn *Column,
                       int SurfaceY, int WaterLevel, float Slope, float Roll);

#endif
