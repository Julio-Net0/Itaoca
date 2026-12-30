#include "render/eye_medium.h"
#include "core/color.h"
#include "core/tint.h"
#include "world/biome.h"
#include "world/block_system.h"
#include "world/cave_fields.h"
#include "world/chunk.h"
#include "world/worldgen_strata.h"
#include <math.h>
#include <stdbool.h>

// How far one sees under water, in blocks, and how much of the biome's water
// tint the water in the distance has.
#define WATER_VIEW_DISTANCE 96.0F
#define WATER_COLOR_SCALE 0.80F

// The water's colour darkens as exp(-d * (rate + curve * d)) at d blocks below
// the sea: about a third is left at 90 and 4 percent at 200. It follows the
// eye's height alone, so no overhang or shore makes it jump.
#define WATER_SINK_RATE 0.0068F
#define WATER_SINK_CURVE 0.0000466F

#define COLOR_CHANNEL_MAX_F 255.0F
#define CELL_HALF 0.5F

enum {
  // The cell corners around the eye, and the biome cells their blends read.
  CORNERS = 2,
  GRID = CORNERS + (2 * BIOME_TINT_BLEND_RADIUS),
  CHANNELS = 3
};

// The biome cell whose centre lies at or before a block position, and how far
// the position is from that centre to the next one.
static int CellBefore(float Position, float *OutFraction) {
  float Cells = ((Position + BLOCK_HALF_SIZE) / (float)BIOME_CELL_SIZE) - CELL_HALF;
  float Before = floorf(Cells);
  *OutFraction = Cells - Before;
  return (int)Before;
}

// Adds one layer of cells' blended water tint at the eye to OutTint.
static void AddLayerTint(World *WorldVal, const int Cell[3], const float Fraction[3],
                         unsigned char Fallback, float Weight, float OutTint[3]) {
  unsigned char Ids[GRID * GRID];
  Color8 Corners[CORNERS * CORNERS];
  for (int X = 0; X < GRID; X++) {
    for (int Z = 0; Z < GRID; Z++) {
      Ids[(X * GRID) + Z] = GetBiomeCellFromWorld(
          WorldVal, Cell[0] + X - BIOME_TINT_BLEND_RADIUS, Cell[1],
          Cell[2] + Z - BIOME_TINT_BLEND_RADIUS, Fallback);
    }
  }
  BlendBiomeTints(Ids, GRID, GRID, TINT_WATER, Corners);
  for (int X = 0; X < CORNERS; X++) {
    for (int Z = 0; Z < CORNERS; Z++) {
      float Share = Weight * ((X == 0) ? 1.0F - Fraction[0] : Fraction[0]) *
                    ((Z == 0) ? 1.0F - Fraction[2] : Fraction[2]);
      Color8 Tint = Corners[(X * CORNERS) + Z];
      OutTint[0] += Share * (float)Tint.R / COLOR_CHANNEL_MAX_F;
      OutTint[1] += Share * (float)Tint.G / COLOR_CHANNEL_MAX_F;
      OutTint[2] += Share * (float)Tint.B / COLOR_CHANNEL_MAX_F;
    }
  }
}

static bool IsWaterBlock(BlockID Id) {
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  return Water != BLOCK_ID_AIR && (Id == Water || BlockSubmergedFluid(Id) == Water);
}

RenderMedium GetEyeMedium(World *WorldVal, Vec3 Eye) {
  RenderMedium Result = {0};
  Vec3 Block = {floorf(Eye.x + BLOCK_HALF_SIZE), floorf(Eye.y + BLOCK_HALF_SIZE),
                floorf(Eye.z + BLOCK_HALF_SIZE)};
  if (!IsWaterBlock((BlockID)GetBlockIDFromWorld(WorldVal, Block))) {
    return Result;
  }
  float Fraction[3];
  int Cell[3] = {CellBefore(Eye.x, &Fraction[0]), CellBefore(Eye.y, &Fraction[1]),
                 CellBefore(Eye.z, &Fraction[2])};
  unsigned char Own = GetBiomeCellFromWorld(
      WorldVal, (int)floorf(Block.x / (float)BIOME_CELL_SIZE),
      (int)floorf(Block.y / (float)BIOME_CELL_SIZE),
      (int)floorf(Block.z / (float)BIOME_CELL_SIZE), 0U);
  float Tint[3] = {0.0F, 0.0F, 0.0F};
  AddLayerTint(WorldVal, Cell, Fraction, Own, 1.0F - Fraction[1], Tint);
  Cell[1]++;
  AddLayerTint(WorldVal, Cell, Fraction, Own, Fraction[1], Tint);

  float Depth = fmaxf((float)SEA_LEVEL - Eye.y, 0.0F);
  float Scale = WATER_COLOR_SCALE *
                expf(-Depth * (WATER_SINK_RATE + (WATER_SINK_CURVE * Depth)));
  Result.Distance = WATER_VIEW_DISTANCE;
  for (int Channel = 0; Channel < CHANNELS; Channel++) {
    Result.Color[Channel] = Tint[Channel] * Scale;
  }
  return Result;
}
