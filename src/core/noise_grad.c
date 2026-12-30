#include "core/noise_grad.h"
#include "core/hash.h"

// Rational simplex skew F = SKEW_P / SKEW_Q, a continued-fraction convergent of
// (sqrt(3) - 1) / 2 accurate to 2e-7. The unskew factor G = F / (1 + 2F) is its
// exact inverse, so the lattice stays continuous; the triangles are equilateral
// to within 1e-7. Lattice numerators stay below 2^63 for |X|, |Z| <= 2^40.
enum { SKEW_P = 571, SKEW_Q = 1560 };

static const double UNSKEW = (double)SKEW_P / (double)(SKEW_Q + (2 * SKEW_P));

// Squared kernel radius. Kept just under the smallest squared triangle height
// of the rational lattice (0.49999979), so a corner's kernel is zero before the
// point leaves the simplices that share that corner.
static const double KERNEL_RADIUS_SQ = 0.4999997;

// Scales the kernel sum into [-1, 1]. The bound of sum(t^4 * |d|) over a
// simplex, gradients aligned with every corner offset, is 0.0100802.
static const double SIMPLEX_NORM = 99.0;

enum { GRADIENT_COUNT = 24 };

// Unit gradients at multiples of 15 degrees, written as literals so no platform
// libm decides their last bit.
static const double GRADIENTS[GRADIENT_COUNT][2] = {
    {1.0, 0.0},
    {0.96592582628906831, 0.25881904510252074},
    {0.86602540378443865, 0.5},
    {0.70710678118654752, 0.70710678118654752},
    {0.5, 0.86602540378443865},
    {0.25881904510252074, 0.96592582628906831},
    {0.0, 1.0},
    {-0.25881904510252074, 0.96592582628906831},
    {-0.5, 0.86602540378443865},
    {-0.70710678118654752, 0.70710678118654752},
    {-0.86602540378443865, 0.5},
    {-0.96592582628906831, 0.25881904510252074},
    {-1.0, 0.0},
    {-0.96592582628906831, -0.25881904510252074},
    {-0.86602540378443865, -0.5},
    {-0.70710678118654752, -0.70710678118654752},
    {-0.5, -0.86602540378443865},
    {-0.25881904510252074, -0.96592582628906831},
    {0.0, -1.0},
    {0.25881904510252074, -0.96592582628906831},
    {0.5, -0.86602540378443865},
    {0.70710678118654752, -0.70710678118654752},
    {0.86602540378443865, -0.5},
    {0.96592582628906831, -0.25881904510252074}};

// Octave rotations from Pythagorean triples (cos = A / C, sin = B / C): exact
// in integer arithmetic, with angles spread so no two octaves share lattice
// directions.
static const int64_t ROTATIONS[NOISE_GRAD_MAX_OCTAVES][3] = {
    {4, 3, 5},     {5, 12, 13},   {15, -8, 17}, {7, 24, 25},
    {21, -20, 29}, {12, 35, 37},  {-9, 40, 41}, {45, -28, 53},
    {3, -4, 5},    {-12, 5, 13},  {8, 15, 17},  {24, -7, 25},
    {20, 21, 29},  {-35, 12, 37}, {40, 9, 41},  {28, 45, 53}};

void NoiseSplitCell(int64_t Value, double Offset, int64_t Period,
                    double InvPeriod, int64_t *Cell, double *Fraction) {
  // The estimate is off by at most one cell; the integer remainder settles it.
  int64_t Base = NoiseFloorToInt((double)Value * InvPeriod);
  int64_t Remainder = Value - (Base * Period);
  if (Remainder < 0) {
    Base--;
    Remainder += Period;
  } else if (Remainder >= Period) {
    Base++;
    Remainder -= Period;
  }
  double Local = ((double)Remainder + Offset) * InvPeriod;
  int64_t Whole = NoiseFloorToInt(Local);
  Local -= (double)Whole;
  Base += Whole;
  // (Rem + Offset) / Period can round up to exactly 1 for a remainder one
  // short of the period.
  if (Local >= 1.0) {
    Local -= 1.0;
    Base++;
  }
  *Cell = Base;
  *Fraction = Local;
}

typedef struct {
  double ValueSum;
  double DxSum;
  double DySum;
} KernelSum;

static void AddCorner(KernelSum *Sum, int64_t I, int64_t J, uint64_t Seed,
                      double Dx, double Dy) {
  double Falloff = KERNEL_RADIUS_SQ - (Dx * Dx) - (Dy * Dy);
  if (Falloff <= 0.0) {
    return;
  }
  const unsigned int INDEX_SHIFT = 32U;
  uint64_t Hash = NoiseLatticeHash(I, J, Seed);
  uint64_t Index = ((Hash >> INDEX_SHIFT) * GRADIENT_COUNT) >> INDEX_SHIFT;
  double Gx = GRADIENTS[Index][0];
  double Gy = GRADIENTS[Index][1];
  double Dot = (Gx * Dx) + (Gy * Dy);
  double Falloff2 = Falloff * Falloff;
  double Falloff4 = Falloff2 * Falloff2;
  // d/dd of t^4 with t = r^2 - d.d is -8 t^3 d.
  const double KERNEL_SLOPE = 8.0;
  double Slope = KERNEL_SLOPE * Falloff2 * Falloff * Dot;
  Sum->ValueSum += Falloff4 * Dot;
  Sum->DxSum += (Falloff4 * Gx) - (Slope * Dx);
  Sum->DySum += (Falloff4 * Gy) - (Slope * Dy);
}

// One octave of unit-period simplex noise at an exact lattice position; the
// building block the layers sum.
static NoiseGrad NoiseGradSimplex(const NoiseGradOctave *Octave, int64_t X,
                                  int64_t Z, double OffsetX, double OffsetZ) {
  int64_t RotA = Octave->RotA;
  int64_t RotB = Octave->RotB;
  const int64_t SKEW_SUM = SKEW_Q + SKEW_P;

  // Rotated coordinates scaled by C, then skewed and scaled by Q: integers, so
  // the skewed cell index is an exact floor division by Q * C * Period.
  int64_t RotU = (RotA * X) - (RotB * Z);
  int64_t RotV = (RotB * X) + (RotA * Z);
  double RotOffsetU = ((double)RotA * OffsetX) - ((double)RotB * OffsetZ);
  double RotOffsetV = ((double)RotB * OffsetX) + ((double)RotA * OffsetZ);

  int64_t CellU = 0;
  int64_t CellV = 0;
  double FracU = 0.0;
  double FracV = 0.0;
  NoiseSplitCell((RotU * SKEW_SUM) + (RotV * SKEW_P),
                 (RotOffsetU * (double)SKEW_SUM) + (RotOffsetV * (double)SKEW_P),
                 Octave->CellSize, Octave->InvCellSize, &CellU, &FracU);
  NoiseSplitCell((RotV * SKEW_SUM) + (RotU * SKEW_P),
                 (RotOffsetV * (double)SKEW_SUM) + (RotOffsetU * (double)SKEW_P),
                 Octave->CellSize, Octave->InvCellSize, &CellV, &FracV);

  double Unskew = (FracU + FracV) * UNSKEW;
  double X0 = FracU - Unskew;
  double Y0 = FracV - Unskew;
  int64_t StepU = (FracU > FracV) ? 1 : 0;
  int64_t StepV = 1 - StepU;

  KernelSum Sum = {0.0, 0.0, 0.0};
  AddCorner(&Sum, CellU, CellV, Octave->Seed, X0, Y0);
  AddCorner(&Sum, CellU + StepU, CellV + StepV, Octave->Seed,
            X0 - (double)StepU + UNSKEW, Y0 - (double)StepV + UNSKEW);
  AddCorner(&Sum, CellU + 1, CellV + 1, Octave->Seed,
            X0 - 1.0 + (UNSKEW + UNSKEW), Y0 - 1.0 + (UNSKEW + UNSKEW));

  // Back from lattice units (rotated, one period per unit) to blocks.
  double Scale = Octave->GradientScale;
  NoiseGrad Out;
  Out.Value = Sum.ValueSum * SIMPLEX_NORM;
  Out.Dx = ((Sum.DxSum * (double)RotA) + (Sum.DySum * (double)RotB)) * Scale;
  Out.Dz = ((Sum.DySum * (double)RotA) - (Sum.DxSum * (double)RotB)) * Scale;
  return Out;
}

void NoiseGradPrepareLayer(NoiseGradLayer *Out,
                           const NoiseGradLayerParams *Params, uint64_t Seed) {
  const uint64_t SHIFT_SALT = 0x5348494654ULL;
  const uint64_t MASK20 = 0xFFFFFULL;
  const uint64_t MASK12 = 0xFFFULL;
  const int64_t HALF_RANGE = 0x80000;
  const double FRACTION_STEPS = 4096.0;
  const unsigned int SHIFT_Z = 20U;
  const unsigned int SHIFT_FX = 40U;
  const unsigned int SHIFT_FZ = 52U;

  int Count = Params->Octaves;
  if (Count < 0) {
    Count = 0;
  }
  if (Count > NOISE_GRAD_MAX_OCTAVES) {
    Count = NOISE_GRAD_MAX_OCTAVES;
  }
  const double DEFAULT_LACUNARITY = 2.0;
  const double ROUND_HALF = 0.5;
  double Lacunarity =
      (Params->Lacunarity > 1.0) ? Params->Lacunarity : DEFAULT_LACUNARITY;
  double Period = (double)((Params->Wavelength > 0) ? Params->Wavelength : 1);
  double Amplitude = 1.0;
  double AmplitudeSum = 0.0;
  for (int Index = 0; Index < Count; Index++) {
    NoiseGradOctave *Octave = &Out->Octaves[Index];
    int64_t Rounded = (int64_t)(Period + ROUND_HALF);
    Octave->Period = (Rounded > 0) ? Rounded : 1;
    Octave->RotA = ROTATIONS[Index][0];
    Octave->RotB = ROTATIONS[Index][1];
    Octave->RotC = ROTATIONS[Index][2];
    Octave->CellSize = SKEW_Q * Octave->RotC * Octave->Period;
    Octave->InvCellSize = 1.0 / (double)Octave->CellSize;
    Octave->GradientScale =
        SIMPLEX_NORM / ((double)Octave->RotC * (double)Octave->Period);
    Octave->Seed = SplitMix64(Seed + (uint64_t)Index);
    Octave->Weight = Amplitude;
    AmplitudeSum += Amplitude;
    Amplitude *= Params->Gain;
    Period /= Lacunarity;
  }
  for (int Index = 0; Index < Count; Index++) {
    Out->Octaves[Index].Weight /= AmplitudeSum;
  }
  Out->Count = Count;
  Out->Ridged = Params->Ridged;

  uint64_t Shift = SplitMix64(Seed ^ SHIFT_SALT);
  Out->ShiftX = (int64_t)(Shift & MASK20) - HALF_RANGE;
  Out->ShiftZ = (int64_t)((Shift >> SHIFT_Z) & MASK20) - HALF_RANGE;
  Out->ShiftFx = (double)((Shift >> SHIFT_FX) & MASK12) / FRACTION_STEPS;
  Out->ShiftFz = (double)((Shift >> SHIFT_FZ) & MASK12) / FRACTION_STEPS;
}

void NoiseGradPrepare(NoiseGradNoise *Out, const NoiseGradParams *Params,
                      uint64_t Seed) {
  const uint64_t WARP_X_SALT = 0x5741525058ULL;
  const uint64_t WARP_Z_SALT = 0x574152505AULL;
  NoiseGradPrepareLayer(&Out->Main, &Params->Main, Seed);
  NoiseGradPrepareLayer(&Out->WarpX, &Params->Warp,
                        SplitMix64(Seed ^ WARP_X_SALT));
  NoiseGradPrepareLayer(&Out->WarpZ, &Params->Warp,
                        SplitMix64(Seed ^ WARP_Z_SALT));
  Out->WarpAmplitude = Params->WarpAmplitude;
  Out->HasWarp = Params->WarpAmplitude != 0.0 && Out->WarpX.Count > 0;
}

NoiseGrad NoiseGradSampleLayer(const NoiseGradLayer *Layer, int64_t X,
                               int64_t Z, double OffsetX, double OffsetZ) {
  NoiseGrad Sum = {0.0, 0.0, 0.0};
  int64_t ShiftedX = X + Layer->ShiftX;
  int64_t ShiftedZ = Z + Layer->ShiftZ;
  double ShiftedOffsetX = OffsetX + Layer->ShiftFx;
  double ShiftedOffsetZ = OffsetZ + Layer->ShiftFz;
  for (int Index = 0; Index < Layer->Count; Index++) {
    const NoiseGradOctave *Octave = &Layer->Octaves[Index];
    NoiseGrad Sample = NoiseGradSimplex(Octave, ShiftedX, ShiftedZ,
                                        ShiftedOffsetX, ShiftedOffsetZ);
    if (Layer->Ridged) {
      // 1 - 2|n|: crests where n crosses zero. The gradient is one-sided
      // exactly on a crest.
      const double RIDGE_SLOPE = 2.0;
      double Sign = (Sample.Value < 0.0) ? 1.0 : -1.0;
      double Magnitude = (Sample.Value < 0.0) ? -Sample.Value : Sample.Value;
      Sample.Value = 1.0 - (RIDGE_SLOPE * Magnitude);
      Sample.Dx *= RIDGE_SLOPE * Sign;
      Sample.Dz *= RIDGE_SLOPE * Sign;
    }
    Sum.Value += Octave->Weight * Sample.Value;
    Sum.Dx += Octave->Weight * Sample.Dx;
    Sum.Dz += Octave->Weight * Sample.Dz;
  }
  return Sum;
}

NoiseGrad NoiseGradSample(const NoiseGradNoise *Noise, int64_t X, int64_t Z,
                          double OffsetX, double OffsetZ) {
  if (!Noise->HasWarp) {
    return NoiseGradSampleLayer(&Noise->Main, X, Z, OffsetX, OffsetZ);
  }
  double Amplitude = Noise->WarpAmplitude;
  NoiseGrad WarpX = NoiseGradSampleLayer(&Noise->WarpX, X, Z, OffsetX, OffsetZ);
  NoiseGrad WarpZ = NoiseGradSampleLayer(&Noise->WarpZ, X, Z, OffsetX, OffsetZ);
  NoiseGrad Main = NoiseGradSampleLayer(&Noise->Main, X, Z,
                                        OffsetX + (Amplitude * WarpX.Value),
                                        OffsetZ + (Amplitude * WarpZ.Value));
  // Chain rule through the warp's Jacobian I + Amplitude * d(warp)/d(x, z).
  NoiseGrad Out;
  Out.Value = Main.Value;
  Out.Dx = (Main.Dx * (1.0 + (Amplitude * WarpX.Dx))) +
           (Main.Dz * (Amplitude * WarpZ.Dx));
  Out.Dz = (Main.Dx * (Amplitude * WarpX.Dz)) +
           (Main.Dz * (1.0 + (Amplitude * WarpZ.Dz)));
  return Out;
}
