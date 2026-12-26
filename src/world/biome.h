#ifndef BIOME_H
#define BIOME_H

#include "core/color.h"
#include "core/tint.h"
#include <stdbool.h>
#include <stdint.h>

// Renderer-free, engine-free biome sampling.
//
// This header deliberately includes no chunk, world, or render header, and the
// sampling functions below are pure: they depend only on their arguments, the
// biome registry, and the terrain shape fields, all read-only once loaded.
// Compiling biome.c against core/noise, cJSON, core/fileio, the block registry,
// and world/terrain_shape is therefore enough to sample the exact biome
// function the game uses.
//
// A biome cell is described at its centre column by seven axes plus depth:
// the climate (world/climate.h: temperature, humidity and a sub-biome variant
// in [0, 1]) and the terrain class scalars of the lattice columns around it
// (elevation and coast distance in blocks, mountainness in [0, 1], and the
// water the column holds: 0 none, 1 river, 2 lake), and the continent's own
// coast distance before islands (SampleContinentCoast: negative on an island
// that the coast features raised from the sea). Elevation is the terrain
// before landform modifiers and rivers, the height the modifiers' own weights
// read, so a landform and its biome agree. Depth is PreliminaryFloor - Y:
// below the lowest level terrain noise can open, so a positive depth beyond
// the surface band is cave space, never a cliff face.
//
// Selection filters biomes by depth range, then picks the one whose declared
// axis ranges lie nearest the cell's axes (weighted squared gap). A sub-biome
// (a definition declaring "parents") takes no part in that contest: once a
// parent wins, the first of its sub-biomes, in id order, whose declared ranges
// all contain the cell's axes replaces it. A sub-biome is a box carved out of
// its parents' regions, so the parents' borders with every other biome stay
// where they were. Tuning lives in assets/biome_params.json and
// assets/biomes/*.json.

enum {
  BIOME_REGISTRY_SIZE = 64,
  MAX_BIOME_NAME_SIZE = 32,
  MAX_BIOME_FAMILY_SIZE = 16,
  // Upper bound on distinct flora kinds a single biome can scatter.
  MAX_BIOME_FLORA = 12,
  // Upper bound on distinct prefab structures a single biome can place.
  MAX_BIOME_STRUCTURES = 8,
  // Upper bound on the parents a sub-biome can be carved out of.
  MAX_BIOME_PARENTS = 4,
  // Upper bound on the surface patch kinds of a biome (world/surface_rules.h).
  MAX_BIOME_SURFACE_PATCHES = 3,
  // Upper bound on the blocks of a mixed surface patch.
  MAX_PATCH_MIX = 12,
  // Biome resolution: one biome id per BIOME_CELL_SIZE^3 block cell. Climate is
  // a low-frequency field, so storing one biome per block would cost 64x the
  // memory to record a value that barely changes across a cell.
  BIOME_CELL_SIZE = 4,
  // Returned when no biome matches a climate point.
  BIOME_FALLBACK_ID = 0
};

typedef enum {
  CLIMATE_TEMPERATURE = 0,
  CLIMATE_HUMIDITY,
  CLIMATE_VARIANT,
  CLIMATE_ELEVATION,
  CLIMATE_COAST,
  CLIMATE_MOUNTAIN,
  CLIMATE_WATER,
  CLIMATE_CONTINENT,
  CLIMATE_AXIS_COUNT
} ClimateAxis;

// Inclusive [Min, Max] band on one climate axis.
typedef struct {
  float Min;
  float Max;
} BiomeRange;

typedef struct {
  float Axes[CLIMATE_AXIS_COUNT];
  float Depth;
} BiomeClimate;

// Where a column lies against its biome's forest patches, for the ground
// cover: ANY for biomes without forest keys; EDGE within the foliage edge band
// around the patch border (world/surface_rules.h).
typedef enum {
  FLORA_ZONE_ANY = 0,
  FLORA_ZONE_CLEARING,
  FLORA_ZONE_EDGE,
  FLORA_ZONE_FOREST,
  FLORA_ZONE_COUNT
} FloraZone;

// One flora kind a biome can grow, with its relative selection weight. Block
// names are resolved to registry ids at load time so placement never compares
// strings. A two-block plant has a TopId above BlockId; where the cube has no
// room for the top it grows FallbackId instead (nothing when -1). Zone limits
// the kind to one ground cover zone; FLORA_ZONE_ANY grows in every zone.
typedef struct {
  int BlockId;
  int TopId;
  int FallbackId;
  int Weight;
  FloraZone Zone;
} BiomeFloraEntry;

// One surface patch kind: a block replacing the dry surface block on an area
// share Coverage of the biome, in patches drawn by world/surface_rules.h.
// A mixed patch draws MixCount blocks by weight instead (MixWeights are
// cumulative, the last one the total), in kinds a few blocks across.
typedef struct {
  int BlockId;
  float Coverage;
  int MixCount;
  int MixIds[MAX_PATCH_MIX];
  int MixWeights[MAX_PATCH_MIX];
} BiomeSurfacePatch;

// One prefab structure a biome can place, with its relative selection weight.
// Prefab names are resolved to registry indices at load time so placement never
// compares strings.
typedef struct {
  int PrefabIndex;
  int Weight;
  // The prefab has a canopy: the forest keys roll it, not StructureDensity.
  bool Tree;
} BiomeStructureEntry;

// A biome definition with palette block names already resolved to registry ids
// at load time, so sampling never compares strings.
typedef struct {
  // An axis the definition leaves out spans everything and never adds distance.
  BiomeRange Ranges[CLIMATE_AXIS_COUNT];
  BiomeRange Depth;
  Color8 GrassTint;
  Color8 FoliageTint;
  Color8 WaterTint;
  // Pixel color in preview biome maps; alpha 0 when the definition has none.
  Color8 PreviewColor;
  int Id;
  int SurfaceBlockId;
  int SubsurfaceBlockId;
  int UnderwaterBlockId;
  int SubsurfaceDepth;
  // Replaces the surface, underwater, and subsurface blocks where the terrain
  // is steep; -1 when the biome declares none.
  int SteepBlockId;
  // Optional flora set: weighted kinds scattered on this biome's surface by the
  // feature pass. FloraCount 0 leaves the biome bare. FloraDensity is the
  // fraction of eligible surface columns that receive flora, in [0, 1].
  BiomeFloraEntry Flora[MAX_BIOME_FLORA];
  int FloraCount;
  int FloraTotalWeight;
  float FloraDensity;
  // Per ground cover zone: the share of eligible columns that grow flora
  // (FloraDensity unless "floraZones" sets it) and the summed weight of the
  // kinds that grow there.
  float FloraZoneDensity[FLORA_ZONE_COUNT];
  int FloraZoneWeight[FLORA_ZONE_COUNT];
  // Optional structure set: weighted prefabs stamped on this biome's surface by
  // the feature pass. StructureCount 0 leaves the biome bare. StructureDensity
  // is the fraction of eligible candidate columns that receive a structure, in
  // [0, 1], shared among the entries by weight.
  BiomeStructureEntry Structures[MAX_BIOME_STRUCTURES];
  int StructureCount;
  int StructureTotalWeight;
  float StructureDensity;
  // Summed weight of the tree entries.
  int TreeWeight;
  // Forest keys (world/surface_rules.h): on ForestShare of the biome's area a
  // candidate column grows a tree with chance ForestDensity, on the rest with
  // ClearingDensity. Without them (HasForest false) the trees keep their
  // weight share of StructureDensity everywhere.
  float ForestShare;
  float ForestDensity;
  float ClearingDensity;
  // Steepest lattice slope (horizontal over vertical) a tree stands on.
  float TreeMaxSlope;
  // Floor of the snow rule's mountain context on this biome's ground, in
  // [0, 1]: 1 gives the biome the mountain snow line off the mountains too
  // (world/surface_rules.h).
  float SnowMountain;
  // Optional surface patches (world/surface_rules.h), in declaration order.
  BiomeSurfacePatch Patches[MAX_BIOME_SURFACE_PATCHES];
  int PatchCount;
  // Optional underwater flora (world/feature.h): submerged kinds grown into
  // the water cell above floor blocks under at least UnderwaterFloraMinDepth
  // blocks of water, on UnderwaterFloraDensity of those columns.
  BiomeFloraEntry UnderwaterFlora[MAX_BIOME_FLORA];
  int UnderwaterFloraCount;
  int UnderwaterFloraTotalWeight;
  float UnderwaterFloraDensity;
  int UnderwaterFloraMinDepth;
  // Registry ids of the biomes this sub-biome is carved out of; ParentCount 0
  // for a biome that competes in the nearest-range selection itself.
  int ParentIds[MAX_BIOME_PARENTS];
  int ParentCount;
  // The flags sit together so they do not pad the struct.
  // Sea-level ocean water in this biome is ice.
  bool FrozenWater;
  // The definition has the forest keys.
  bool HasForest;
  // The patches also replace the top block of the floor under water.
  bool UnderwaterPatches;
  char Name[MAX_BIOME_NAME_SIZE];
  // Optional grouping for tools and coverage checks ("ocean", "coast",
  // "lowland", "highland", "peak", "water", "underground"); empty when
  // undeclared.
  char Family[MAX_BIOME_FAMILY_SIZE];
} BiomeType;

typedef struct {
  float AxisWeights[CLIMATE_AXIS_COUNT];
  // Slope (horizontal over vertical density gradient) above which a biome's
  // steep block replaces its palette layers.
  float SteepSlope;
} BiomeParams;

void InitBiomeRegistry(void);

// Load the shared climate tuning (axis weights, steep slope, and the climate
// fields of world/climate.h). Missing or malformed files leave the built-in
// defaults in place rather than failing.
void LoadBiomeParams(const char *FilePath);

// Parse and register every .json in DirectoryPath. Must run after the block
// registry is loaded (palette names resolve against it) and before the chunk
// workers start (the registry must not be written while they sample it).
void LoadAllBiomeDefinitions(const char *DirectoryPath);

const BiomeType *GetBiomeDef(int BiomeId);
const BiomeParams *GetBiomeParams(void);
int GetLoadedBiomesCount(void);

// Deepest subsurface layer any biome slot declares. Terrain classification uses
// it to prove a cube lies entirely below every biome's palette layers.
int GetMaxBiomeSubsurfaceDepth(void);

// Centre coordinate of the biome cell containing Coord (any axis).
int BiomeCellCenter(int Coord);

// The axes of a column from its terrain class scalars: the climate at (X, Z)
// for that elevation and coast distance, then the scalars themselves; Depth
// is left 0. Dither adds the climate's per-column dither (biome cells do,
// the landform modifiers' weight lattice does not).
BiomeClimate BiomeClimateFromTerrain(int X, int Z, float Elevation, float Coast,
                                     float Mountain, int Water, bool Dither,
                                     uint64_t Seed);

// The axes of the biome cell column centred at (X, Z), from the four lattice
// columns around it (EvaluateColumnShape); Depth is left 0. Callers pass biome
// cell centre columns.
BiomeClimate SampleColumnClimate(int X, int Z, uint64_t Seed);

int ResolveBiome(const BiomeClimate *Climate);

// How decisively BiomeId wins at Climate: the square root of the nearest other
// depth-eligible biome's distance minus the square root of BiomeId's own.
// Positive inside the biome's selected region and continuous there; 0 on its
// border. Outside it the result is only guaranteed to be <= 0: the scan stops at
// the first biome at least as near. Sub-biomes are not competitors here, so a
// parent's margin stays continuous across the boxes carved out of it (a
// landform keyed on it carries into them), and a sub-biome itself always gets
// 0: landform modifiers key on biomes that compete in the selection.
float BiomeSelectionMargin(int BiomeId, const BiomeClimate *Climate);

// Registry id of the loaded biome named Name, or -1.
int FindBiomeByName(const char *Name);

// Depths over which the set of depth-eligible biomes equals the set at depth 0,
// so a surface resolution made at depth 0 holds for the whole band.
bool BiomeInSurfaceBand(int Depth);

// The biome at (X, Y, Z), evaluated at the centre of its biome cell exactly as
// terrain generation fills the biome map. OutClimate may be NULL.
int SampleBiomeAt(int X, int Y, int Z, uint64_t Seed, BiomeClimate *OutClimate);

// Biome tint for a face declaring Source. White for TINT_NONE or an unloaded
// biome, so an untinted face multiplies by 1 and keeps its current color.
Color8 GetBiomeTint(int BiomeId, TintSource Source);

enum {
  // Biome tints blend over a square of cells this many cells from the centre
  // on each side (5 x 5 cells, 20 blocks), so a border fades over about 20
  // blocks instead of one cell.
  BIOME_TINT_BLEND_RADIUS = 2,
  BIOME_TINT_BLEND_SIDE = (2 * BIOME_TINT_BLEND_RADIUS) + 1,
  // Largest cell grid BlendBiomeTints accepts on each side.
  BIOME_TINT_BLEND_MAX_GRID = 16
};

// The mean Source tint of every BIOME_TINT_BLEND_SIDE x BIOME_TINT_BLEND_SIDE
// window of a Width x Depth grid of biome ids (Ids[X * Depth + Z]), written to
// Out[X * (Depth - 2R) + Z] for the (Width - 2R) x (Depth - 2R) window centres.
// Each channel is rounded to nearest, so a window of one biome gives its
// declared tint exactly. Width and Depth lie in (2R, BIOME_TINT_BLEND_MAX_GRID].
void BlendBiomeTints(const unsigned char *Ids, int Width, int Depth,
                     TintSource Source, Color8 *Out);

// Locates the nearest cell of BiomeId within MaxRadius blocks from (StartX,
// StartZ): square rings 16 blocks apart out to 512 blocks, 64 apart out to 2048,
// then 256 apart. A ring sample where the target wins on a cheap climate (no
// landforms, rivers or rain shadow) is refined towards the start down to one
// biome cell, where the biome is resolved and confirmed with SampleBiomeAt.
// Rivers and lakes are resolved on the rings. A biome narrower than the ring
// step where it lies may be missed, and the result is the nearest hit the
// rings see, not always the exact nearest cell. Underground biomes are sampled
// 25 blocks below the surface. Deterministic; returns true if found, filling
// OutX, OutZ and OutDistance.
bool FindBiomeLocation(int BiomeId, int StartX, int StartZ, int MaxRadius,
                       uint64_t Seed, int *OutX, int *OutZ, float *OutDistance);

#endif
