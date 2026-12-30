#ifndef WORLD_RELIEF_H
#define WORLD_RELIEF_H

#include <stdbool.h>
#include <stdint.h>

// Land relief on top of the coast profile (worldgen v2):
//
// - Ruggedness G in [0, 1]: mostly long, bending mountain belts (a slow warped
//   field folded as 1 - |n| and cut into segments), plus a few isolated
//   massifs and a light coastal-range bias. G is 0 over the plains.
// - Relief macro r in [-1, 1]: a signed field whose zero lines are the valley
//   floors (future rivers); mountainness = (r^2 + r^4) / 2 rises between them,
//   so ridges and valleys come out as one coherent network.
// - Height = G * (uplift + mountainHeight * mountainness)
//            + hills * (1 - mountainness), all faded in by a land ramp on the
//   coast distance S, so open ocean gets none; hotspot-chain islands get a
//   volcanic cone from their own coast distance.
// - Gullies: the slope-aligned eroder of core/noise_eroder.h (periods 512 down
//   to 16) on top of that height, its delta scaled by G * mountainness and
//   skipped where that mask is ~0. Its host slope is the height's analytic
//   gradient, so it costs no extra noise samples.
//
// G changes over kilometres, so it is evaluated on a coarse grid and blended
// bilinearly; that blend is the canonical value for every caller. Noise fields
// live in assets/worldgen/noise.json, parameters in assets/worldgen/relief.json.
// Written during startup, read-only afterwards.

typedef struct {
  // Height added to the coast profile before erosion, in blocks.
  float Height;
  // Analytic gradient of Height per block, without the coast terms.
  float SlopeX;
  float SlopeZ;
  // Eroder delta added on top of Height (0 until ApplyReliefEroder), blocks.
  float Erosion;
  // Eroder ridge/gully sign in [-1, 1]: > 0 on ridges, < 0 in gullies, 0
  // where the eroder is skipped.
  float Ridge;
  // Ruggedness after the land ramp and coastal bias, [0, 1].
  float Rugged;
  // Rugged * mountainness, [0, 1]: how much of a column is mountain.
  float Mountain;
  // The relief macro r, [-1, 1].
  float Macro;
} ReliefSample;

void InitRelief(void);

// Relief noise fields from noise.json; missing entries keep defaults.
void LoadReliefNoise(const char *FilePath);

// Parameters from relief.json; a missing or rejected file leaves flat land
// (no relief), with the reason logged.
void LoadRelief(const char *FilePath);

// The relief macro noise before its soft clip, at a block column: zero along
// the valley lines, so the river network places its nodes where it is small.
float SampleReliefMacroNoise(int X, int Z, uint64_t Seed);

// Ruggedness G before the land ramp and coastal bias, at a block column.
float SampleRuggedness(int X, int Z, uint64_t Seed);

// The relief at a block column whose final coast distance is Coast and whose
// hotspot-chain coast distance is HotspotCoast (very negative off the chains).
ReliefSample SampleRelief(int X, int Z, uint64_t Seed, float Coast,
                          float HotspotCoast);

// Adds the gully erosion to Sample (Erosion and Ridge) where its mask allows.
// Separate from SampleRelief so the biome axes, which only need the relief
// before erosion, do not pay for it.
void ApplyReliefEroder(int X, int Z, uint64_t Seed, ReliefSample *Sample);

// Soft ceiling on the final land height: unchanged up to capStart, then
// compressed so it approaches capStart + capRange but never reaches it.
float ReliefSoftCap(float Height);

#endif
