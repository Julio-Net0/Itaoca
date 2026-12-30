#ifndef WORLD_TERRAIN_SHAPE_H
#define WORLD_TERRAIN_SHAPE_H

#include "core/noise.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Large-scale terrain shape: the coast distance and the land relief
// (relief.h) feed nested cubic Hermite splines that give, per lattice column,
// the coast profile under the relief and how far 3D noise may displace the
// surface. Curves live in
// assets/worldgen/terrain_shape.json and noise parameters in
// assets/worldgen/noise.json; nothing here is compiled-in tuning beyond the
// fallback used when a file is missing or rejected.
//
// Shape is evaluated only at lattice columns (X and Z multiples of
// SHAPE_LATTICE_STEP); everything between is bilinear. Written during startup,
// before the chunk workers exist; read-only and lock-free afterwards.

enum {
  SHAPE_LATTICE_STEP = 4
};

// Upper bound on |3D terrain noise| used to bound density without sampling it.
// The library normalizes fractal output to about [-1, 1]; the margin keeps the
// bound safe, and the worldgen self-test checks it on its samples.
#define TERRAIN_NOISE_BOUND 1.1F

// The coordinates the splines read, and that biome selection and the landform
// modifiers take from a column. Weirdness is a plain noise the abyss floor
// spline reads; the rest come from the coast distance and the relief
// (relief.h).
typedef enum {
  SHAPE_COORD_WEIRDNESS = 0,
  // Signed distance to the nearest continent coast in blocks, positive inland.
  SHAPE_COORD_COAST,
  // Relief height added to the coast profile, in blocks.
  SHAPE_COORD_RELIEF,
  // Ruggedness after the land ramp, [0, 1].
  SHAPE_COORD_RUGGEDNESS,
  // Ruggedness times mountainness, [0, 1].
  SHAPE_COORD_MOUNTAIN,
  // The relief eroder's ridge/gully sign, [-1, 1] (> 0 on ridges).
  SHAPE_COORD_RIDGE,
  SHAPE_COORD_COUNT
} ShapeCoordinate;

// What water a lattice column holds besides the sea: none, a river channel or
// a lake (world/rivers.h).
typedef enum {
  COLUMN_WATER_NONE = 0,
  COLUMN_WATER_RIVER,
  COLUMN_WATER_LAKE
} ColumnWaterKind;

typedef struct {
  float Values[SHAPE_COORD_COUNT];
} ShapeCoords;

typedef struct {
  // Base height (coast profile plus relief), in blocks.
  float Base;
  // How far, in blocks, 3D noise may push the surface up or down.
  float Variation;
  // How far below Base no cave may open (see cave_fields.h).
  float ShellDepth;
  // Water surface in blocks: every open block at or below it holds water.
  // Sea level, or the level of the river channel holding the column.
  float WaterLevel;
  // The river bed material of a column inside a channel (RiverBed in
  // world/rivers.h), RIVER_BED_NONE elsewhere.
  int Bed;
  // How far the river's bank and sill rule raised Base to hold a higher water
  // level nearby, in blocks (0 when it did not).
  float Levee;
  // The terrain biome selection and the climate lapse read: Base before the
  // landform modifiers and rivers (the height the modifiers' own weights see),
  // with the column's coast distance, mountainness and water kind.
  float ClimateBase;
  float Coast;
  float Mountain;
  // The relief eroder's ridge/gully sign, [-1, 1] (> 0 on ridges, 0 where the
  // eroder is skipped); the surface rules read it.
  float Ridge;
  int WaterKind;
} ColumnShape;

// Installs the built-in fields and shape. Must run before the loaders.
void InitTerrainShape(void);

// Shape and 3D terrain noise fields from noise.json; missing entries keep their
// defaults.
void LoadTerrainNoise(const char *FilePath);

// Splines and ceiling taper from terrain_shape.json; a rejected file falls back
// to the built-in shape with the reason logged.
void LoadTerrainShape(const char *FilePath);

// The shape coordinates of a column without the relief's gully erosion
// (relief is the height before erosion, ridge is 0), for tools; the column
// shape uses the eroded ones.
ShapeCoords SampleShapeCoords(int GlobalX, int GlobalZ, uint64_t Seed);

// Signed coast distance at a block column, in blocks, positive on land: the
// continent field's first-order estimate (v - t) / |grad v| (t from the CDF
// tables, so the configured ocean share lies below it), blended from a 32-block
// grid, then the coast features of coast_features.h (coastline detail, fjords,
// islands), clamped to the configured range. Reads no shape spline, so spawn
// search can scan wide areas cheaply.
float SampleCoastDistance(int GlobalX, int GlobalZ, uint64_t Seed);

// The continent field's own signed coast distance at the column, before the
// coast features (no fjords, archipelagos or hotspot islands): smooth over
// kilometres, for fields that must not follow every island shore.
float SampleContinentCoast(int GlobalX, int GlobalZ, uint64_t Seed);

// Deepest point the base height spline can reach (its lowest numeric value),
// for consumers that must bound the ocean floor, such as the LOD hand-off.
float GetShapeFloorBound(void);

// The base height and coast distance of a lattice column before landform
// modifiers and rivers: the terrain the river network drains.
void EvaluatePreRiverColumn(int LatticeX, int LatticeZ, uint64_t Seed,
                            float *OutBase, float *OutCoast);

// The base height of a lattice column with its landform modifiers, before
// rivers: the ground a sink lake floods or leaves dry.
float EvaluateLandformBase(int LatticeX, int LatticeZ, uint64_t Seed);

// The one shape function: the column cache, the preliminary surface, and the
// density probe all call it, so they cannot diverge.
ColumnShape EvaluateColumnShape(int LatticeX, int LatticeZ, uint64_t Seed);

// The same column before the landform modifiers and rivers (splines and
// relief only, at sea level); for the modifier weights, tools and the
// self-test. OutCoords, when not NULL,
// receives the eroded shape coordinates the column was built from.
ColumnShape EvaluateColumnShapeUnmodified(int LatticeX, int LatticeZ,
                                          uint64_t Seed, ShapeCoords *OutCoords);

float GetCeilingTaper(void);

// The preliminary surface: the bilinear blend of Base between the four lattice
// columns around a block column, floored. A pure 2D estimate of the surface
// that biome depth, structure checks, spawn search, and /biome all read.
int GetPreliminarySurface(int GlobalX, int GlobalZ, uint64_t Seed);

// The preliminary floor: the same blend of Base - TERRAIN_NOISE_BOUND *
// Variation, floored. No terrain air (as opposed to cave air) can lie below it,
// so biome depth is measured from here.
int GetPreliminaryFloor(int GlobalX, int GlobalZ, uint64_t Seed);

// The water level of a block column: the same rule as the column cache, from
// the four lattice corners around it. Every 1:1, probe, spawn, feature and
// far LOD reader of water goes through this or the cached copy.
int GetColumnWaterLevel(int GlobalX, int GlobalZ, uint64_t Seed);

// Water surfaces are flat: every block column of a lattice cell takes the
// highest of the cell's four corner levels, floored. Interpolating instead
// would slope the water and leave bank columns dry beside a raised river
// corner; the maximum only steps at lattice cell edges.
static inline int ColumnWaterLevelFromCorners(float V00, float V10, float V01,
                                              float V11) {
  float High = (V00 > V10) ? V00 : V10;
  float Far = (V01 > V11) ? V01 : V11;
  return (int)floorf((High > Far) ? High : Far);
}

// Lowest level 3D noise may open at a lattice column; one expression shared by
// the pure floor and the column cache so both give the same float.
static inline float ShapeFloorLevel(float Base, float Variation) {
  return Base - (TERRAIN_NOISE_BOUND * Variation);
}

// The 3D terrain field n3, with its vertical scale applied to Y.
float SampleTerrainNoise3D(int X, int Y, int Z, uint64_t Seed);

// Reads a noise field description (kind, fractal, octaves, frequency,
// lacunarity, gain, improveXZ) from a JSON object, keeping Desc's values for
// anything absent; shared by every worldgen loader of noise.json.
struct cJSON;
void ReadNoiseFieldDesc(const struct cJSON *Object, NoiseFieldDesc *Desc,
                        const char *FilePath);

// Verifies every spline reproduces each numeric control point at its location
// and is continuous there. On failure writes a description and returns false.
bool TerrainShapeSelfCheck(char *Failure, int FailureSize, int *OutChecked);

// Bilinear blend of the four lattice-corner values around a block column. One
// definition shared by the pure preliminary surface and the column cache, so
// both produce bit-identical floats.
static inline float ShapeBilinear(float V00, float V10, float V01, float V11,
                                  float Fx, float Fz) {
  float Low = V00 + ((V10 - V00) * Fx);
  float High = V01 + ((V11 - V01) * Fx);
  return Low + ((High - Low) * Fz);
}

#endif
