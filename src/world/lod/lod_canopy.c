#include "world/lod/lod_canopy.h"

#include "world/lod/lod_store.h"

#include <string.h>

enum {
  // Groups per axis of a 16^3 downsampling input.
  BLOCK_GROUPS = LOD_SECTION_SIZE / 2,
  BLOCK_GROUP_SHIFT = 3,
  GROUP_COLUMNS = 4,
  COUNT_PLANES = 4,
  MASK_BITS = 64,
  // Above any count of leaf members: a group kept by the volume rule.
  HELD_RANK = 9
};

// One column of 2x2x2 groups; bit N of every mask is group row Base + N.
typedef struct {
  uint64_t Any;
  uint64_t Held;
  uint64_t Wood;
  // Leaf members per row as a bit-sliced number.
  uint64_t Count[COUNT_PLANES];
  int Base;
} GroupColumn;

typedef struct {
  GroupColumn At[BLOCK_GROUPS][BLOCK_GROUPS];
} GroupBlock;

void LodCrownGridClear(LodCrownGrid *Grid, int Level) {
  int Span = LodCrownSpan(Level);
  for (int A = 0; A < Span; A++) {
    memset(Grid->Columns[A], 0, sizeof(LodCrownColumn) * (size_t)Span);
  }
}

#define EVEN_BITS 0x5555555555555555ULL

// Packs the even bits of Mask into its low half.
static uint64_t PackEven(uint64_t Mask) {
  static const uint64_t KEEP[] = {0x3333333333333333ULL, 0x0F0F0F0F0F0F0F0FULL,
                                  0x00FF00FF00FF00FFULL, 0x0000FFFF0000FFFFULL,
                                  0x00000000FFFFFFFFULL};
  Mask &= EVEN_BITS;
  for (unsigned Step = 0; Step < sizeof(KEEP) / sizeof(KEEP[0]); Step++) {
    Mask = (Mask | (Mask >> (1U << Step))) & KEEP[Step];
  }
  return Mask;
}

static uint64_t ShiftRows(uint64_t Mask, int Up) {
  if (Up >= MASK_BITS || Up <= -MASK_BITS) {
    return 0;
  }
  return (Up >= 0) ? Mask << (unsigned)Up : Mask >> (unsigned)-Up;
}

typedef struct {
  uint64_t Sum;
  uint64_t Carry;
} BitSum;

static BitSum AddBits(uint64_t A, uint64_t B, uint64_t C) {
  return (BitSum){.Sum = A ^ B ^ C, .Carry = (A & B) | (C & (A ^ B))};
}

// Rows below Count.
static uint64_t RowsBelow(int Count) {
  if (Count <= 0) {
    return 0;
  }
  return (Count >= MASK_BITS) ? ~(uint64_t)0U : ((uint64_t)1U << (unsigned)Count) - 1U;
}

// The groups of the four columns at In, whose terrain reaches the finer row
// Ground.
static void CountGroup(LodCrownColumn *const In[GROUP_COLUMNS], int Base, int Ground,
                       int MinMembers, GroupColumn *Out) {
  *Out = (GroupColumn){.Base = Base};
  uint64_t Leaves = In[0]->Leaves | In[1]->Leaves | In[2]->Leaves | In[3]->Leaves;
  uint64_t Wood = In[0]->Wood | In[1]->Wood | In[2]->Wood | In[3]->Wood;
  if (Wood != 0U) {
    // Inside one finer voxel the leaves hide the wood.
    Wood = (In[0]->Wood & ~In[0]->Leaves) | (In[1]->Wood & ~In[1]->Leaves) |
           (In[2]->Wood & ~In[2]->Leaves) | (In[3]->Wood & ~In[3]->Leaves);
    Out->Wood = PackEven(Wood | (Wood >> 1U));
  }
  if (Leaves == 0U) {
    return;
  }
  uint64_t Low[GROUP_COLUMNS];
  uint64_t High[GROUP_COLUMNS];
  for (int Idx = 0; Idx < GROUP_COLUMNS; Idx++) {
    Low[Idx] = In[Idx]->Leaves & EVEN_BITS;
    High[Idx] = (In[Idx]->Leaves >> 1U) & EVEN_BITS;
  }
  BitSum A = AddBits(Low[0], Low[1], Low[2]);
  BitSum B = AddBits(High[0], High[1], High[2]);
  BitSum Ones = AddBits(A.Sum, B.Sum, Low[3]);
  BitSum Last = AddBits(Ones.Sum, High[3], 0);
  BitSum Twos = AddBits(A.Carry, B.Carry, Ones.Carry);
  BitSum TwosLast = AddBits(Twos.Sum, Last.Carry, 0);
  BitSum Fours = AddBits(Twos.Carry, TwosLast.Carry, 0);
  Out->Count[0] = PackEven(Last.Sum);
  Out->Count[1] = PackEven(TwosLast.Sum);
  Out->Count[2] = PackEven(Fours.Sum);
  Out->Count[3] = PackEven(Fours.Carry);
  uint64_t Four = Out->Count[2] | Out->Count[3];
  uint64_t Two = Four | Out->Count[1];
  uint64_t Three = Four | (Out->Count[1] & Out->Count[0]);
  uint64_t Enough = (MinMembers >= 4) ? Four : Three;
  uint64_t OnGround = (MinMembers >= 4) ? Three : Two;
  Out->Any = Two | Out->Count[0];
  // Two leaves show more faces than the wood they surround and win the vote,
  // and so do a few over the ground: one less than keeps a group of their own.
  // Where the ground fills the group's upper half too, there is no room for
  // them.
  int GroundRow = LodFloorShift(Ground, 1);
  int Land = GroundRow - Base + (((Ground & 1) != 0) ? 1 : 0);
  uint64_t Soil = RowsBelow(GroundRow - Base + 1);
  Out->Held = ((Enough & ~Out->Wood & ~Soil) | (Two & Out->Wood & ~Soil) | (OnGround & Soil)) &
              ~RowsBelow(Land);
}

static int RankAt(const GroupColumn *Column, int Bit) {
  unsigned Shift = (unsigned)Bit;
  if (((Column->Held >> Shift) & 1U) != 0U) {
    return HELD_RANK;
  }
  int Rank = 0;
  for (int Plane = 0; Plane < COUNT_PLANES; Plane++) {
    Rank |= (int)((Column->Count[Plane] >> Shift) & 1U) << Plane;
  }
  return Rank;
}

// Rows of the column that hold leaves within one group of a kept group, as far
// as the 16^3 inputs reach.
static uint64_t NearHeld(const GroupBlock *Block, int A, int B) {
  const GroupColumn *Column = &Block->At[A][B];
  // Rows whose upper neighbour lies in the same input.
  const uint64_t BELOW_TOP = 0x7F7F7F7F7F7F7F7FULL;
  const unsigned PERIOD = BLOCK_GROUPS;
  unsigned Phase = (unsigned)Column->Base & (PERIOD - 1U);
  uint64_t HasUpper = (Phase == 0U)
                          ? BELOW_TOP
                          : (BELOW_TOP >> Phase) | (BELOW_TOP << (unsigned)(MASK_BITS - (int)Phase));
  uint64_t HasLower = (HasUpper << 1U) | ((Phase != 0U) ? 1U : 0U);
  uint64_t Near = 0;
  for (int Da = -1; Da <= 1; Da++) {
    for (int Db = -1; Db <= 1; Db++) {
      if (A + Da < 0 || A + Da >= BLOCK_GROUPS || B + Db < 0 || B + Db >= BLOCK_GROUPS) {
        continue;
      }
      const GroupColumn *Other = &Block->At[A + Da][B + Db];
      if (Other->Held == 0U) {
        continue;
      }
      int Up = Other->Base - Column->Base;
      Near |= ShiftRows(Other->Held, Up) | (ShiftRows(Other->Held, Up - 1) & HasUpper) |
              (ShiftRows(Other->Held, Up + 1) & HasLower);
    }
  }
  return Near;
}

// Whether no group around the one at (A, B, Bit) holds more leaves, the
// farther one along the axes on a tie.
static bool IsPeak(const GroupBlock *Block, int A, int B, int Bit) {
  int Row = Block->At[A][B].Base + Bit;
  int Rank = RankAt(&Block->At[A][B], Bit);
  int Input = LodFloorShift(Row, BLOCK_GROUP_SHIFT);
  for (int Da = -1; Da <= 1; Da++) {
    for (int Db = -1; Db <= 1; Db++) {
      if (A + Da < 0 || A + Da >= BLOCK_GROUPS || B + Db < 0 || B + Db >= BLOCK_GROUPS) {
        continue;
      }
      const GroupColumn *Other = &Block->At[A + Da][B + Db];
      if (Other->Any == 0U) {
        continue;
      }
      for (int Dy = -1; Dy <= 1; Dy++) {
        int OtherBit = Row + Dy - Other->Base;
        if ((Da == 0 && Db == 0 && Dy == 0) || OtherBit < 0 || OtherBit >= MASK_BITS ||
            LodFloorShift(Row + Dy, BLOCK_GROUP_SHIFT) != Input) {
          continue;
        }
        int OtherRank = RankAt(Other, OtherBit);
        bool Later = Da > 0 || (Da == 0 && (Dy > 0 || (Dy == 0 && Db > 0)));
        if (OtherRank > Rank || (OtherRank == Rank && Later)) {
          return false;
        }
      }
    }
  }
  return true;
}

static void ThinColumn(const GroupBlock *Block, int A, int B, LodCrownColumn *Out) {
  const GroupColumn *Column = &Block->At[A][B];
  uint64_t Leaves = Column->Held;
  uint64_t Open = Column->Any & ~Column->Held;
  if (Open != 0U) {
    Open &= ~NearHeld(Block, A, B);
  }
  for (; Open != 0U; Open &= Open - 1U) {
    int Bit = __builtin_ctzll(Open);
    if (IsPeak(Block, A, B, Bit)) {
      Leaves |= (uint64_t)1U << (unsigned)Bit;
    }
  }
  *Out = (LodCrownColumn){.Leaves = Leaves, .Wood = Column->Wood & ~Leaves};
}

// Halves the Groups * 2 columns per axis of level Level - 1 into Groups of
// level Level, one 16^3 input footprint at a time.
static void ReduceOnce(LodCrownGrid *Grid, int Level, int Groups) {
  int ToSection = LodFloorShift(Groups, 4);
  int Finer = 0;
  while ((ToSection >> Finer) > 1) {
    Finer++;
  }
  GroupBlock Block;
  for (int BlockA = 0; BlockA < Groups; BlockA += BLOCK_GROUPS) {
    for (int BlockB = 0; BlockB < Groups; BlockB += BLOCK_GROUPS) {
      uint64_t Any = 0;
      for (int A = 0; A < BLOCK_GROUPS; A++) {
        for (int B = 0; B < BLOCK_GROUPS; B++) {
          int I = BlockA + A;
          int K = BlockB + B;
          size_t InA = (size_t)2 * (size_t)I;
          size_t InB = (size_t)2 * (size_t)K;
          LodCrownColumn *Upper = Grid->Columns[InA];
          LodCrownColumn *Lower = Grid->Columns[InA + 1];
          LodCrownColumn *Members[GROUP_COLUMNS] = {&Upper[InB], &Upper[InB + 1],
                                                    &Lower[InB], &Lower[InB + 1]};
          int BaseRow = Grid->BaseRow[I >> Finer][K >> Finer];
          int Ground = LodFloorShift(Grid->GroundBlock[I >> Finer][K >> Finer], Level - 1);
          // The section's own base row holds the terrain top by definition.
          Ground = (Finer == 0 && Ground < 2 * BaseRow) ? 2 * BaseRow : Ground;
          CountGroup(Members, BaseRow * (1 << Finer), Ground, LodCanopyMinMembers(Level),
                     &Block.At[A][B]);
          Any |= Block.At[A][B].Any | Block.At[A][B].Wood;
        }
      }
      for (int A = 0; A < BLOCK_GROUPS; A++) {
        for (int B = 0; B < BLOCK_GROUPS; B++) {
          LodCrownColumn *Out = &Grid->Columns[BlockA + A][BlockB + B];
          if (Any == 0U) {
            *Out = (LodCrownColumn){0};
          } else {
            ThinColumn(&Block, A, B, Out);
          }
        }
      }
    }
  }
}

void LodCrownGridReduce(LodCrownGrid *Grid, int Level) {
  for (int To = 2; To <= Level; To++) {
    ReduceOnce(Grid, To, LOD_SECTION_SIZE << (Level - To));
  }
}
