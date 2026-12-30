#ifndef CORE_NOISE_GRAD_H
#define CORE_NOISE_GRAD_H

#include <stdbool.h>
#include <stdint.h>

// 2D simplex gradient noise with analytic derivatives, exact at any distance.
//
// A position is an int64 block coordinate plus a double offset (sub-block
// position, warp displacement). Every octave has an integer period in blocks
// and is rotated by a Pythagorean-triple angle, and the simplex skew is a
// rational number, so the lattice cell of a position comes from exact integer
// division and only the in-cell fraction is a floating-point value. Values and
// gradients therefore keep full precision at +-3e7 blocks and beyond, and a
// warp offset moves the fraction, never the absolute coordinate.
//
// All arithmetic is IEEE double with basic operations only (no libm, no
// contraction), so every platform computes bit-identical results.

enum { NOISE_GRAD_MAX_OCTAVES = 16 };

typedef struct {
  double Value;
  double Dx;
  double Dz;
} NoiseGrad;

typedef struct {
  int64_t Wavelength; // blocks per cycle of the first, coarsest octave
  int Octaves;
  double Lacunarity;
  double Gain;
  bool Ridged; // each octave contributes 1 - 2|n| instead of n
} NoiseGradLayerParams;

typedef struct {
  NoiseGradLayerParams Main;
  // Domain warp: two independent fBm layers displace the position by
  // WarpAmplitude blocks times their value. Off when WarpAmplitude is 0 or the
  // warp layer has no octave.
  NoiseGradLayerParams Warp;
  double WarpAmplitude;
} NoiseGradParams;

typedef struct {
  int64_t Period;
  int64_t RotA; // rotation cos = RotA / RotC, sin = RotB / RotC
  int64_t RotB;
  int64_t RotC;
  // Skewed lattice cell size in integer coordinate units, and its reciprocal.
  int64_t CellSize;
  double InvCellSize;
  double GradientScale; // lattice units to blocks, with the normalization
  uint64_t Seed;
  double Weight;
} NoiseGradOctave;

typedef struct {
  NoiseGradOctave Octaves[NOISE_GRAD_MAX_OCTAVES];
  int Count;
  bool Ridged;
  // Per-seed shift of the domain, so the world origin is not a lattice point.
  int64_t ShiftX;
  int64_t ShiftZ;
  double ShiftFx;
  double ShiftFz;
} NoiseGradLayer;

// A parameter set prepared for one seed. Read-only once prepared, so any number
// of threads may sample it.
typedef struct {
  NoiseGradLayer Main;
  NoiseGradLayer WarpX;
  NoiseGradLayer WarpZ;
  double WarpAmplitude;
  bool HasWarp;
} NoiseGradNoise;

void NoiseGradPrepareLayer(NoiseGradLayer *Out,
                           const NoiseGradLayerParams *Params, uint64_t Seed);
void NoiseGradPrepare(NoiseGradNoise *Out, const NoiseGradParams *Params,
                      uint64_t Seed);

// fBm output lies in [-1, 1]; the gradient is per block.
NoiseGrad NoiseGradSampleLayer(const NoiseGradLayer *Layer, int64_t X,
                               int64_t Z, double OffsetX, double OffsetZ);
NoiseGrad NoiseGradSample(const NoiseGradNoise *Noise, int64_t X, int64_t Z,
                          double OffsetX, double OffsetZ);

// floor() for |Value| < 2^63. Baseline x86-64 has no SSE4.1 round
// instruction, so libm floor would be a call; truncation plus a fix-up is
// exact and inline.
static inline int64_t NoiseFloorToInt(double Value) {
  int64_t Truncated = (int64_t)Value;
  return ((double)Truncated > Value) ? Truncated - 1 : Truncated;
}

// Splits Value + Offset (Offset any finite double) into a cell index of size
// Period and a fraction in [0, 1). InvPeriod is 1.0 / Period: the cell index
// stays exact (a reciprocal estimate corrected by integer remainder), without
// a 64-bit division. Requires |Value| < 2^62.
void NoiseSplitCell(int64_t Value, double Offset, int64_t Period,
                    double InvPeriod, int64_t *Cell, double *Fraction);

// Lattice hash shared by the toolkit: 64 well-mixed bits per (I, J, Seed).
static inline uint64_t NoiseLatticeHash(int64_t I, int64_t J, uint64_t Seed) {
  const uint64_t PRIME_I = 0x9E3779B97F4A7C15ULL;
  const uint64_t PRIME_J = 0xC2B2AE3D27D4EB4FULL;
  const uint64_t MIX = 0xD6E8FEB86659FD93ULL;
  const unsigned int SHIFT = 32U;
  uint64_t Hash = ((uint64_t)I * PRIME_I) ^ ((uint64_t)J * PRIME_J) ^ Seed;
  Hash ^= Hash >> SHIFT;
  Hash *= MIX;
  Hash ^= Hash >> SHIFT;
  Hash *= MIX;
  return Hash ^ (Hash >> SHIFT);
}

#endif
