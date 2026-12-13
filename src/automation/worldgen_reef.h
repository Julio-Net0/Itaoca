#ifndef AUTOMATION_WORLDGEN_REEF_H
#define AUTOMATION_WORLDGEN_REEF_H

#include <stdbool.h>

enum {
  WORLDGEN_REEF_MIN_SITES = 1,
  WORLDGEN_REEF_MAX_SITES = 16,
  WORLDGEN_REEF_ERROR_CHARS = 256
};

// Reef floor statistics from the real generator. Up to Sites Coral Reef sites
// are located from start points spread over a 65536-block window centred on
// (CenterX, CenterZ), at least 1024 blocks apart; around each one a 128 x 128
// block window is generated in scratch chunks that never reach the world
// (terrain, structure pass, flora), and every column whose floor lies under
// water in Coral Reef is tallied:
//   <Name>_reef.json
//     sites       the located sites
//     columns     reef floor columns
//     floor       terrain floor block counts (before the structure pass)
//     top         top block counts after the structure pass (coral heads)
//     coralRun    p25 / p50 / p75 of the runs of non-sand floor along x
//     plants      columns with a submerged plant over the top block, those
//                 under less than 2 blocks of water, and counts per block
//     heads       columns a structure raised above the floor, and those under
//                 less than 3 blocks of water
//     airPockets  air cells beside a submerged block inside its cube
//     timing      structure and flora time per generated cube
// Runs synchronously on the calling thread. On failure returns false with a
// reason in Error.
bool WorldgenReefWrite(const char *OutDir, const char *Name, int CenterX,
                       int CenterZ, int Sites, char *Error, int ErrorSize);

#endif
