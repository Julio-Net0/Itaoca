#include "world/sky_light.h"

#include "core/log.h"
#include "core/profiler.h"
#include "platform/os_time.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/world.h"

#include <stdlib.h>
#include <string.h>

// Propagation runs over flat cell indices (ChunkCellIndex) of lit chunks,
// addressed by world slot: a queue entry is (slot << CELL_BITS) | cell, and a
// removal or proposal entry carries a light value in four more bits. A step
// that leaves a chunk flips the axis bits of the cell and moves to the
// neighbouring slot, found through a per-operation cache.
//
// Every operation is the same two passes: a removal flood clears the cells
// whose light may have come from what changed and collects the lit cells
// around them, then a light flood raises cells from those, from the open sky
// next to the cleared ones, and from whatever the change itself adds. Both
// only ever enter lit chunks, so a chunk being generated is never touched.

enum {
  DIR_NEG_X = 0,
  DIR_POS_X,
  DIR_NEG_Y,
  DIR_POS_Y,
  DIR_NEG_Z,
  DIR_POS_Z,
  DIR_COUNT
};

enum {
  CELL_COUNT = CHUNK_SIZE * CHUNK_SIZE * CHUNK_SIZE,
  CELL_BITS = 12,
  CELL_MASK = CELL_COUNT - 1,
  FACE_CELLS = CHUNK_SIZE * CHUNK_SIZE,
  CHUNK_LAST = CHUNK_SIZE - 1,
  CELL_X_MASK = CHUNK_CELL_AXIS_MASK << CHUNK_CELL_X_SHIFT,
  CELL_Y_MASK = CHUNK_CELL_AXIS_MASK << CHUNK_CELL_Y_SHIFT,
  CELL_Z_MASK = CHUNK_CELL_AXIS_MASK,
  CELL_X_STEP = 1 << CHUNK_CELL_X_SHIFT,
  CELL_Y_STEP = 1 << CHUNK_CELL_Y_SHIFT,
  CELL_Z_STEP = 1,
  ENTRY_LIGHT_BITS = 4,
  ENTRY_LIGHT_MASK = 0xF,
  // The 3x3x3 chunk neighbourhood, offsets (-1..1) on each axis.
  NEIGHBOURHOOD_STRIDE_X = 9,
  NEIGHBOURHOOD_STRIDE_Y = 3,
  NEIGHBOURHOOD_SIZE = 27,
  NEIGHBOUR_CACHE_SIZE = 1024,
  NEIGHBOUR_CACHE_MASK = NEIGHBOUR_CACHE_SIZE - 1,
  NEIGHBOUR_UNRESOLVED = -2,
  NEIGHBOUR_NONE = -1,
  TOUCHED_TABLE_BITS = 13,
  TOUCHED_TABLE_SIZE = 1 << TOUCHED_TABLE_BITS,
  TOUCHED_TABLE_MASK = TOUCHED_TABLE_SIZE - 1,
  TOUCHED_TABLE_LIMIT = TOUCHED_TABLE_SIZE / 2,
  QUEUE_INITIAL_CAPACITY = 4096,
  HORIZONTAL_COUNT = 4,
  // Two cells per byte: a full bottom row of 15 reads 0xFF in every byte.
  FULL_LIGHT_PAIR = 0xFF,
  BOTTOM_ROW_BYTES = CHUNK_SIZE / 2,
  X_ROW_BYTES = CHUNK_SIZE * CHUNK_SIZE / 2
};

_Static_assert(CELL_COUNT == (int)CHUNK_VOLUME, "one cell index per block");
_Static_assert((size_t)MAX_ACTIVE_CHUNKS << CELL_BITS <= (size_t)UINT32_MAX + 1U,
               "a slot and a cell fit one 32-bit queue entry");

// Fibonacci hashing of a slot into the touched table: the golden-ratio
// multiplier spreads consecutive slots, and the top bits are kept.
#define TOUCHED_HASH_MULTIPLIER 2654435761U
#define WORD_BITS 32U

static const int DIR_STEP[DIR_COUNT][3] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0},
                                           {0, 1, 0},  {0, 0, -1}, {0, 0, 1}};
// Bits of the axis a direction moves along, and their value on the face it
// leaves the chunk through.
static const unsigned DIR_AXIS_MASK[DIR_COUNT] = {
    CELL_X_MASK, CELL_X_MASK, CELL_Y_MASK, CELL_Y_MASK, CELL_Z_MASK, CELL_Z_MASK};
static const unsigned DIR_EDGE[DIR_COUNT] = {0U, CELL_X_MASK, 0U,
                                             CELL_Y_MASK, 0U, CELL_Z_MASK};
static const int DIR_DELTA[DIR_COUNT] = {-CELL_X_STEP, CELL_X_STEP, -CELL_Y_STEP,
                                         CELL_Y_STEP,  -CELL_Z_STEP, CELL_Z_STEP};

typedef struct {
  int Slot;
  uint32_t Stamp;
  int Next[DIR_COUNT];
} NeighbourEntry;

typedef struct {
  int Slot;
  // NEIGHBOURHOOD bits of the chunks whose snapshot reads a changed cell.
  uint32_t Mask;
  int Bucket;
} TouchedChunk;

// An evicted chunk's light, which its lit neighbours may have taken: kept from
// SkyLightOnChunkEvicting until the evictions are processed, a single one at
// once or a whole UpdateWorld's together (SkyLightEndEvictions). Batched, the
// neighbours that leave in the same pass need no work at all.
typedef struct {
  int ChunkX;
  int ChunkY;
  int ChunkZ;
  // The column's top just before this eviction.
  int OldTop;
  // Byte offset of the light copy in EvictedLight (lit, not uniform only).
  size_t LightOffset;
  bool WasLit;
  bool Uniform;
  uint8_t UniformValue;
} EvictedChunk;

typedef struct {
  int ColumnX;
  int ColumnZ;
  int OldTop;
  size_t Order;
  bool HadColumn;
} CreatedColumn;

struct SkyLightEngine {
  uint32_t *Queue;
  size_t QueueHead;
  size_t QueueCount;
  size_t QueueCapacity;
  uint64_t *Removal;
  size_t RemovalHead;
  size_t RemovalCount;
  size_t RemovalCapacity;
  uint64_t *Proposed;
  size_t ProposedCount;
  size_t ProposedCapacity;
  TouchedChunk *Touched;
  size_t TouchedCount;
  size_t TouchedCapacity;
  size_t LastTouchedIndex;
  EvictedChunk *Evicted;
  size_t EvictedCount;
  size_t EvictedCapacity;
  uint8_t *EvictedLight;
  size_t EvictedLightBytes;
  size_t EvictedLightCapacity;
  CreatedColumn *Created;
  size_t CreatedCount;
  size_t CreatedCapacity;
  SkyLightStats Totals;
  int LastTouchedSlot;
  uint32_t Stamp;
  // The chunk being lit for the first time, -1 between those operations, and
  // its opacities once decoded (FreshDecoded): the floods read them instead
  // of the block storage. No mesh can have read its cells yet.
  int FreshSlot;
  int TouchedTable[TOUCHED_TABLE_SIZE];
  NeighbourEntry Cache[NEIGHBOUR_CACHE_SIZE];
  bool Failed;
  bool Batching;
  bool BatchingCreations;
  bool FreshDecoded;
  uint8_t FreshOpacity[CELL_COUNT];
};

// --- tables --------------------------------------------------------------------

static uint8_t *GetOpacityTable(void) {
  static uint8_t Table[BLOCK_REGISTRY_SIZE];
  return Table;
}

// Per cell, the NEIGHBOURHOOD bits of the chunks (itself and the face, edge
// and corner neighbours it touches) whose snapshot margins hold it.
static uint32_t *GetTouchMaskTable(void) {
  static uint32_t Table[CELL_COUNT];
  return Table;
}

static uint8_t ClassifyOpacity(int Id) {
  const BlockType *Def = GetBlockDef(Id);
  if (Def != (const BlockType *)0 && Def->Id == Id && Def->IsSubmerged) {
    return ClassifyOpacity(Def->FluidId);
  }
  if (Id == BLOCK_ID_AIR || Def == (const BlockType *)0 || Def->Id != Id ||
      Def->RenderType == BLOCK_RENDER_CROSS) {
    return SKY_LIGHT_OPACITY_CLEAR;
  }
  if (!Def->IsTransparent) {
    return SKY_LIGHT_OPACITY_OPAQUE;
  }
  return Def->IsSolid ? SKY_LIGHT_OPACITY_SEE_THROUGH : SKY_LIGHT_OPACITY_FLUID;
}

static int NeighbourhoodBit(int Dx, int Dy, int Dz) {
  return ((Dx + 1) * NEIGHBOURHOOD_STRIDE_X) + ((Dy + 1) * NEIGHBOURHOOD_STRIDE_Y) +
         (Dz + 1);
}

static void BuildTouchMasks(void) {
  uint32_t *Masks = GetTouchMaskTable();
  for (unsigned Cell = 0; Cell < (unsigned)CELL_COUNT; Cell++) {
    int Coord[3] = {(int)((Cell >> CHUNK_CELL_X_SHIFT) & CHUNK_CELL_AXIS_MASK),
                    (int)((Cell >> CHUNK_CELL_Y_SHIFT) & CHUNK_CELL_AXIS_MASK),
                    (int)(Cell & CHUNK_CELL_AXIS_MASK)};
    int Lo[3];
    int Hi[3];
    for (int Axis = 0; Axis < 3; Axis++) {
      Lo[Axis] = (Coord[Axis] == 0) ? -1 : 0;
      Hi[Axis] = (Coord[Axis] == CHUNK_LAST) ? 1 : 0;
    }
    uint32_t Mask = 0;
    for (int Dx = Lo[0]; Dx <= Hi[0]; Dx++) {
      for (int Dy = Lo[1]; Dy <= Hi[1]; Dy++) {
        for (int Dz = Lo[2]; Dz <= Hi[2]; Dz++) {
          Mask |= 1U << (unsigned)NeighbourhoodBit(Dx, Dy, Dz);
        }
      }
    }
    Masks[Cell] = Mask;
  }
}

void SkyLightInit(void) {
  uint8_t *Table = GetOpacityTable();
  int Clear = 0;
  int SeeThrough = 0;
  int Fluid = 0;
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table[Id] = ClassifyOpacity(Id);
    if (Id != BLOCK_ID_AIR && GetBlockDef(Id)->Id == Id) {
      Clear += (Table[Id] == SKY_LIGHT_OPACITY_CLEAR) ? 1 : 0;
      SeeThrough += (Table[Id] == SKY_LIGHT_OPACITY_SEE_THROUGH) ? 1 : 0;
      Fluid += (Table[Id] == SKY_LIGHT_OPACITY_FLUID) ? 1 : 0;
    }
  }
  BuildTouchMasks();
  LogInfo("SKY_LIGHT: opacity table: %d clear, %d see-through, %d fluid block ids",
          Clear, SeeThrough, Fluid);
}

static inline unsigned OpacityOf(BlockID Id) {
  return (Id < BLOCK_REGISTRY_SIZE) ? GetOpacityTable()[Id]
                                    : (unsigned)SKY_LIGHT_OPACITY_CLEAR;
}

unsigned SkyLightOpacity(BlockID Id) { return OpacityOf(Id); }

static inline unsigned CellOpacity(const Chunk *ChunkVal, unsigned Cell) {
  return OpacityOf(ChunkGetCell(ChunkVal, Cell));
}

static unsigned FaceBit(int Dir) { return 1U << (unsigned)Dir; }

// Cell (A, B) of a chunk's face Dir: A and B run over the two other axes in
// X, Y, Z order. The same (A, B) on the neighbour's opposite face is the cell
// across.
static unsigned FaceCell(int Dir, unsigned A, unsigned B) {
  switch (Dir / 2) {
  case 0:
    return DIR_EDGE[Dir] | (A << CHUNK_CELL_Y_SHIFT) | B;
  case 1:
    return (A << CHUNK_CELL_X_SHIFT) | DIR_EDGE[Dir] | B;
  default:
    return (A << CHUNK_CELL_X_SHIFT) | (B << CHUNK_CELL_Y_SHIFT) | DIR_EDGE[Dir];
  }
}

// --- engine lifecycle ------------------------------------------------------------

SkyLightEngine *SkyLightCreate(void) {
  SkyLightEngine *Engine = (SkyLightEngine *)calloc(1, sizeof(SkyLightEngine));
  if (Engine == (SkyLightEngine *)0) {
    LogError("SKY_LIGHT: no memory for the engine; chunks stay fully lit");
    return Engine;
  }
  Engine->LastTouchedSlot = -1;
  Engine->FreshSlot = -1;
  for (int Idx = 0; Idx < NEIGHBOUR_CACHE_SIZE; Idx++) {
    Engine->Cache[Idx].Slot = -1;
  }
  return Engine;
}

void SkyLightDestroy(SkyLightEngine *Engine) {
  if (Engine == (SkyLightEngine *)0) {
    return;
  }
  free(Engine->Queue);
  free(Engine->Removal);
  free(Engine->Proposed);
  free(Engine->Touched);
  free(Engine->Evicted);
  free(Engine->EvictedLight);
  free(Engine->Created);
  free(Engine);
}

static bool Reserve(void **Data, size_t *Capacity, size_t ElementSize,
                    size_t Needed) {
  if (Needed <= *Capacity) {
    return true;
  }
  size_t Grown = (*Capacity == 0) ? (size_t)QUEUE_INITIAL_CAPACITY : *Capacity;
  while (Grown < Needed) {
    Grown *= 2;
  }
  void *Resized = realloc(*Data, Grown * ElementSize);
  if (Resized == NULL) {
    return false;
  }
  *Data = Resized;
  *Capacity = Grown;
  return true;
}

static int SlotOf(const World *WorldVal, const Chunk *ChunkVal) {
  return (int)(ChunkVal - WorldVal->Chunks);
}

static uint32_t EntryKey(int Slot, unsigned Cell) {
  return ((uint32_t)Slot << CELL_BITS) | Cell;
}

static void PushLight(SkyLightEngine *Engine, int Slot, unsigned Cell) {
  if (!Reserve((void **)&Engine->Queue, &Engine->QueueCapacity, sizeof(uint32_t),
               Engine->QueueCount + 1)) {
    Engine->Failed = true;
    return;
  }
  Engine->Queue[Engine->QueueCount++] = EntryKey(Slot, Cell);
}

static uint64_t ValueEntry(int Slot, unsigned Cell, unsigned Value) {
  return ((uint64_t)EntryKey(Slot, Cell) << ENTRY_LIGHT_BITS) |
         (Value & ENTRY_LIGHT_MASK);
}

static void PushRemoval(SkyLightEngine *Engine, int Slot, unsigned Cell,
                        unsigned Old) {
  if (!Reserve((void **)&Engine->Removal, &Engine->RemovalCapacity,
               sizeof(uint64_t), Engine->RemovalCount + 1)) {
    Engine->Failed = true;
    return;
  }
  Engine->Removal[Engine->RemovalCount++] = ValueEntry(Slot, Cell, Old);
}

static void Propose(SkyLightEngine *Engine, int Slot, unsigned Cell,
                    unsigned Value) {
  if (Value == 0U) {
    return;
  }
  if (!Reserve((void **)&Engine->Proposed, &Engine->ProposedCapacity,
               sizeof(uint64_t), Engine->ProposedCount + 1)) {
    Engine->Failed = true;
    return;
  }
  Engine->Proposed[Engine->ProposedCount++] = ValueEntry(Slot, Cell, Value);
}

// --- touched chunks ----------------------------------------------------------------

static void MarkNeighbourhoodDirty(World *WorldVal, Chunk *ChunkVal,
                                   uint32_t Mask) {
  for (int Dx = -1; Dx <= 1; Dx++) {
    for (int Dy = -1; Dy <= 1; Dy++) {
      for (int Dz = -1; Dz <= 1; Dz++) {
        if ((Mask & (1U << (unsigned)NeighbourhoodBit(Dx, Dy, Dz))) == 0U) {
          continue;
        }
        if (Dx == 0 && Dy == 0 && Dz == 0) {
          WorldMarkChunkDirty(WorldVal, ChunkVal);
        } else {
          WorldMarkChunkDirty(WorldVal, GetChunkFromWorld(WorldVal, ChunkVal->ChunkX + Dx,
                                                          ChunkVal->ChunkY + Dy,
                                                          ChunkVal->ChunkZ + Dz));
        }
      }
    }
  }
}

static void Touch(SkyLightEngine *Engine, World *WorldVal, int Slot,
                  unsigned Cell) {
  uint32_t Mask = GetTouchMaskTable()[Cell];
  if (Slot == Engine->LastTouchedSlot) {
    Engine->Touched[Engine->LastTouchedIndex].Mask |= Mask;
    return;
  }
  int Bucket = (int)(((unsigned)Slot * TOUCHED_HASH_MULTIPLIER) >>
                     (WORD_BITS - (unsigned)TOUCHED_TABLE_BITS)) &
               TOUCHED_TABLE_MASK;
  while (Engine->TouchedTable[Bucket] != 0) {
    size_t Index = (size_t)Engine->TouchedTable[Bucket] - 1U;
    if (Engine->Touched[Index].Slot == Slot) {
      Engine->Touched[Index].Mask |= Mask;
      Engine->LastTouchedSlot = Slot;
      Engine->LastTouchedIndex = Index;
      return;
    }
    Bucket = (Bucket + 1) & TOUCHED_TABLE_MASK;
  }
  // A flood touching this many chunks marks the overflow at once and leaves
  // its arrays uncompacted; nothing is lost but the compaction.
  if (Engine->TouchedCount >= (size_t)TOUCHED_TABLE_LIMIT ||
      !Reserve((void **)&Engine->Touched, &Engine->TouchedCapacity,
               sizeof(TouchedChunk), Engine->TouchedCount + 1)) {
    MarkNeighbourhoodDirty(WorldVal, &WorldVal->Chunks[Slot], Mask);
    return;
  }
  size_t Index = Engine->TouchedCount++;
  Engine->Touched[Index] = (TouchedChunk){.Slot = Slot, .Mask = Mask, .Bucket = Bucket};
  Engine->TouchedTable[Bucket] = (int)Index + 1;
  Engine->LastTouchedSlot = Slot;
  Engine->LastTouchedIndex = Index;
}

static bool SetCell(SkyLightEngine *Engine, World *WorldVal, int Slot,
                    unsigned Cell, unsigned Value) {
  if (!ChunkSetSkyLightCell(&WorldVal->Chunks[Slot], Cell, Value)) {
    Engine->Failed = true;
    return false;
  }
  Touch(Engine, WorldVal, Slot, Cell);
  return true;
}

// --- neighbours ----------------------------------------------------------------

// The lit chunk across face Dir of the chunk in Slot, or NEIGHBOUR_NONE.
static int NeighbourSlot(SkyLightEngine *Engine, World *WorldVal, int Slot,
                         int Dir) {
  NeighbourEntry *Entry = &Engine->Cache[(unsigned)Slot & NEIGHBOUR_CACHE_MASK];
  if (Entry->Slot != Slot || Entry->Stamp != Engine->Stamp) {
    Entry->Slot = Slot;
    Entry->Stamp = Engine->Stamp;
    for (int Each = 0; Each < DIR_COUNT; Each++) {
      Entry->Next[Each] = NEIGHBOUR_UNRESOLVED;
    }
  }
  if (Entry->Next[Dir] == NEIGHBOUR_UNRESOLVED) {
    const Chunk *ChunkVal = &WorldVal->Chunks[Slot];
    const Chunk *Next = GetChunkFromWorld(WorldVal, ChunkVal->ChunkX + DIR_STEP[Dir][0],
                                          ChunkVal->ChunkY + DIR_STEP[Dir][1],
                                          ChunkVal->ChunkZ + DIR_STEP[Dir][2]);
    Entry->Next[Dir] = (Next != (const Chunk *)0 && Next->SkyLightReady)
                           ? SlotOf(WorldVal, Next)
                           : NEIGHBOUR_NONE;
  }
  return Entry->Next[Dir];
}

static bool StepCell(SkyLightEngine *Engine, World *WorldVal, int Slot,
                     unsigned Cell, int Dir, int *OutSlot, unsigned *OutCell) {
  unsigned Axis = DIR_AXIS_MASK[Dir];
  if ((Cell & Axis) != DIR_EDGE[Dir]) {
    *OutSlot = Slot;
    *OutCell = (unsigned)((int)Cell + DIR_DELTA[Dir]);
    return true;
  }
  int Next = NeighbourSlot(Engine, WorldVal, Slot, Dir);
  if (Next < 0) {
    return false;
  }
  *OutSlot = Next;
  *OutCell = Cell ^ Axis;
  return true;
}

// --- floods ----------------------------------------------------------------------

static inline unsigned FloodOpacity(const SkyLightEngine *Engine, const Chunk *ChunkVal,
                                    int Slot, unsigned Cell) {
  if (Slot == Engine->FreshSlot && Engine->FreshDecoded) {
    return Engine->FreshOpacity[Cell];
  }
  return CellOpacity(ChunkVal, Cell);
}

static void RunLight(SkyLightEngine *Engine, World *WorldVal) {
  while (Engine->QueueHead < Engine->QueueCount) {
    uint32_t Entry = Engine->Queue[Engine->QueueHead++];
    int Slot = (int)(Entry >> CELL_BITS);
    unsigned Cell = Entry & CELL_MASK;
    unsigned Light = ChunkGetSkyLightCell(&WorldVal->Chunks[Slot], Cell);
    if (Light <= 1U) {
      continue;
    }
    for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
      int NextSlot = 0;
      unsigned NextCell = 0;
      if (!StepCell(Engine, WorldVal, Slot, Cell, Dir, &NextSlot, &NextCell)) {
        continue;
      }
      const Chunk *Next = &WorldVal->Chunks[NextSlot];
      // Light loses at least one per step but a full beam going down: a
      // neighbour this bright already takes nothing, so no block is read.
      unsigned Current = ChunkGetSkyLightCell(Next, NextCell);
      if (Light <= Current + ((Dir == DIR_NEG_Y) ? 0U : 1U)) {
        continue;
      }
      unsigned Value = SkyLightContribution(
          Light, FloodOpacity(Engine, Next, NextSlot, NextCell), Dir == DIR_NEG_Y);
      if (Value > Current && SetCell(Engine, WorldVal, NextSlot, NextCell, Value)) {
        Engine->Totals.CellsRaised++;
        PushLight(Engine, NextSlot, NextCell);
      }
    }
  }
}

// A neighbour no brighter than what a cleared cell could have given it may
// have taken its light from there, and is cleared in turn; a brighter one has
// another source and seeds the light flood that follows.
static void RunRemoval(SkyLightEngine *Engine, World *WorldVal) {
  while (Engine->RemovalHead < Engine->RemovalCount) {
    uint64_t Entry = Engine->Removal[Engine->RemovalHead++];
    unsigned Old = (unsigned)(Entry & ENTRY_LIGHT_MASK);
    uint32_t Key = (uint32_t)(Entry >> ENTRY_LIGHT_BITS);
    int Slot = (int)(Key >> CELL_BITS);
    unsigned Cell = Key & CELL_MASK;
    const Chunk *ChunkVal = &WorldVal->Chunks[Slot];
    for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
      int NextSlot = 0;
      unsigned NextCell = 0;
      if (!StepCell(Engine, WorldVal, Slot, Cell, Dir, &NextSlot, &NextCell)) {
        // Across a face whose neighbour is not lit: open sky taken there
        // gives the cleared cell its light back.
        if ((ChunkVal->SkyLightSkyFaces & FaceBit(Dir)) != 0U) {
          Propose(Engine, Slot, Cell,
                  SkyLightContribution(SKY_LIGHT_FULL, CellOpacity(ChunkVal, Cell),
                                       Dir == DIR_POS_Y));
        }
        continue;
      }
      const Chunk *Next = &WorldVal->Chunks[NextSlot];
      unsigned Light = ChunkGetSkyLightCell(Next, NextCell);
      if (Light == 0U) {
        continue;
      }
      unsigned Fed = SkyLightContribution(Old, CellOpacity(Next, NextCell),
                                          Dir == DIR_NEG_Y);
      if (Light <= Fed) {
        if (SetCell(Engine, WorldVal, NextSlot, NextCell, 0U)) {
          Engine->Totals.CellsCleared++;
          PushRemoval(Engine, NextSlot, NextCell, Light);
        }
      } else {
        PushLight(Engine, NextSlot, NextCell);
      }
    }
  }
}

static void ApplyProposals(SkyLightEngine *Engine, World *WorldVal) {
  for (size_t Idx = 0; Idx < Engine->ProposedCount; Idx++) {
    uint64_t Entry = Engine->Proposed[Idx];
    unsigned Value = (unsigned)(Entry & ENTRY_LIGHT_MASK);
    uint32_t Key = (uint32_t)(Entry >> ENTRY_LIGHT_BITS);
    int Slot = (int)(Key >> CELL_BITS);
    unsigned Cell = Key & CELL_MASK;
    if (Value > ChunkGetSkyLightCell(&WorldVal->Chunks[Slot], Cell) &&
        SetCell(Engine, WorldVal, Slot, Cell, Value)) {
      Engine->Totals.CellsRaised++;
      PushLight(Engine, Slot, Cell);
    }
  }
  Engine->ProposedCount = 0;
}

static void BeginOp(SkyLightEngine *Engine) {
  Engine->QueueHead = 0;
  Engine->QueueCount = 0;
  Engine->RemovalHead = 0;
  Engine->RemovalCount = 0;
  Engine->ProposedCount = 0;
  // Readiness may have changed since the last operation.
  Engine->Stamp++;
}

static void FinishOp(SkyLightEngine *Engine, World *WorldVal) {
  RunRemoval(Engine, WorldVal);
  ApplyProposals(Engine, WorldVal);
  RunLight(Engine, WorldVal);
  for (size_t Idx = 0; Idx < Engine->TouchedCount; Idx++) {
    const TouchedChunk *Entry = &Engine->Touched[Idx];
    Chunk *ChunkVal = &WorldVal->Chunks[Entry->Slot];
    (void)ChunkCompactSkyLight(ChunkVal);
    if (Entry->Slot != Engine->FreshSlot) {
      MarkNeighbourhoodDirty(WorldVal, ChunkVal, Entry->Mask);
    }
    Engine->TouchedTable[Entry->Bucket] = 0;
  }
  Engine->TouchedCount = 0;
  Engine->LastTouchedSlot = -1;
}

// --- face transitions ----------------------------------------------------------------

// The cells of face Face that open sky across it could have lit are cleared.
static void ClearSkyFace(SkyLightEngine *Engine, World *WorldVal, int Slot,
                         int Face) {
  const Chunk *ChunkVal = &WorldVal->Chunks[Slot];
  // Dark throughout, or full sky beside sky (which gives at most 14 sideways):
  // nothing the sky across could have lit.
  if (ChunkVal->SkyLight == (uint8_t *)0 &&
      (ChunkVal->UniformSkyLight == 0U ||
       (Face != DIR_POS_Y && ChunkVal->UniformSkyLight == SKY_LIGHT_FULL))) {
    return;
  }
  for (unsigned A = 0; A < CHUNK_SIZE; A++) {
    for (unsigned B = 0; B < CHUNK_SIZE; B++) {
      unsigned Cell = FaceCell(Face, A, B);
      unsigned Light = ChunkGetSkyLightCell(ChunkVal, Cell);
      if (Light == 0U) {
        continue;
      }
      unsigned FromSky = SkyLightContribution(
          SKY_LIGHT_FULL, CellOpacity(ChunkVal, Cell), Face == DIR_POS_Y);
      if (Light <= FromSky && SetCell(Engine, WorldVal, Slot, Cell, 0U)) {
        Engine->Totals.CellsCleared++;
        PushRemoval(Engine, Slot, Cell, Light);
      }
    }
  }
}

static void ProposeSkyFace(SkyLightEngine *Engine, const World *WorldVal,
                           int Slot, int Face) {
  const Chunk *ChunkVal = &WorldVal->Chunks[Slot];
  // Opaque throughout, or already full: nothing open sky can raise.
  if ((ChunkVal->IsUniform &&
       OpacityOf(ChunkVal->UniformBlockId) >= SKY_LIGHT_OPACITY_OPAQUE) ||
      (ChunkVal->SkyLight == (uint8_t *)0 &&
       ChunkVal->UniformSkyLight == SKY_LIGHT_FULL)) {
    return;
  }
  for (unsigned A = 0; A < CHUNK_SIZE; A++) {
    for (unsigned B = 0; B < CHUNK_SIZE; B++) {
      unsigned Cell = FaceCell(Face, A, B);
      Propose(Engine, Slot, Cell,
              SkyLightContribution(SKY_LIGHT_FULL, CellOpacity(ChunkVal, Cell),
                                   Face == DIR_POS_Y));
    }
  }
}

// Light flowing out of lit chunk From through its face Face into the lit chunk
// Into beyond it: each pair of face cells once, every raised cell queued. The
// same as queueing From's face cells when their other neighbours are settled
// (they lie in From, or in a chunk lit before), at a sixth of the checks.
static void FlowAcrossFace(SkyLightEngine *Engine, World *WorldVal, int FromSlot,
                           int Face, int IntoSlot) {
  const Chunk *From = &WorldVal->Chunks[FromSlot];
  const Chunk *Into = &WorldVal->Chunks[IntoSlot];
  if ((From->SkyLight == (uint8_t *)0 && From->UniformSkyLight <= 1U) ||
      (Into->SkyLight == (uint8_t *)0 && Into->UniformSkyLight == SKY_LIGHT_FULL) ||
      (Into->IsUniform &&
       OpacityOf(Into->UniformBlockId) >= SKY_LIGHT_OPACITY_OPAQUE)) {
    return;
  }
  bool Down = Face == DIR_NEG_Y;
  // Light loses at least one per step except a full beam going down, so a
  // pair raises nothing unless the source beats the target by that much; most
  // pairs (sky beside sky, rock beside rock) end there, before any block read.
  unsigned Margin = Down ? 0U : 1U;
  for (unsigned A = 0; A < CHUNK_SIZE; A++) {
    for (unsigned B = 0; B < CHUNK_SIZE; B++) {
      unsigned Light = ChunkGetSkyLightCell(From, FaceCell(Face, A, B));
      if (Light <= 1U) {
        continue;
      }
      unsigned Cell = FaceCell(Face ^ 1, A, B);
      unsigned Current = ChunkGetSkyLightCell(Into, Cell);
      if (Light <= Current + Margin) {
        continue;
      }
      unsigned Value =
          SkyLightContribution(Light, FloodOpacity(Engine, Into, IntoSlot, Cell), Down);
      if (Value > Current && SetCell(Engine, WorldVal, IntoSlot, Cell, Value)) {
        Engine->Totals.CellsRaised++;
        PushLight(Engine, IntoSlot, Cell);
      }
    }
  }
}

// Changes the reading of the unlit position across face Face of a lit chunk
// between open sky and darkness.
static void SetSkyFace(SkyLightEngine *Engine, World *WorldVal, Chunk *ChunkVal,
                       int Face, bool Sky) {
  bool WasSky = (ChunkVal->SkyLightSkyFaces & FaceBit(Face)) != 0U;
  if (WasSky == Sky) {
    return;
  }
  int Slot = SlotOf(WorldVal, ChunkVal);
  if (Sky) {
    ChunkVal->SkyLightSkyFaces = (uint8_t)(ChunkVal->SkyLightSkyFaces | FaceBit(Face));
    ProposeSkyFace(Engine, WorldVal, Slot, Face);
  } else {
    ChunkVal->SkyLightSkyFaces = (uint8_t)(ChunkVal->SkyLightSkyFaces & ~FaceBit(Face));
    ClearSkyFace(Engine, WorldVal, Slot, Face);
  }
}

// The unlit position (X, Y, Z) now reads as sky or darkness to every lit
// chunk beside it.
static void SetPositionSky(SkyLightEngine *Engine, World *WorldVal, int X, int Y,
                           int Z, bool Sky) {
  for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
    Chunk *Next = GetChunkFromWorld(WorldVal, X + DIR_STEP[Dir][0],
                                    Y + DIR_STEP[Dir][1], Z + DIR_STEP[Dir][2]);
    if (Next != (Chunk *)0 && Next->SkyLightReady) {
      SetSkyFace(Engine, WorldVal, Next, Dir ^ 1, Sky);
    }
  }
}

// --- lighting a chunk -------------------------------------------------------------------

static bool BottomRowFull(const Chunk *Above) {
  const uint8_t *Light = Above->SkyLight;
  if (Light == (const uint8_t *)0) {
    return Above->UniformSkyLight == SKY_LIGHT_FULL;
  }
  for (int X = 0; X < CHUNK_SIZE; X++) {
    const uint8_t *Row = Light + ((size_t)X * X_ROW_BYTES);
    for (int Byte = 0; Byte < BOTTOM_ROW_BYTES; Byte++) {
      if (Row[Byte] != FULL_LIGHT_PAIR) {
        return false;
      }
    }
  }
  return true;
}

// Opacity of every cell of a chunk in flat order, read once per storage form
// rather than branching on it for each cell.
static void DecodeOpacities(const Chunk *ChunkVal, uint8_t Out[CELL_COUNT]) {
  const uint8_t *Table = GetOpacityTable();
  if (ChunkVal->Blocks != (DenseBlockBuffer *)0) {
    const BlockID *Cells = &(*ChunkVal->Blocks)[0][0][0];
    for (int Cell = 0; Cell < CELL_COUNT; Cell++) {
      BlockID Id = Cells[Cell];
      Out[Cell] = (Id < BLOCK_REGISTRY_SIZE) ? Table[Id] : (uint8_t)SKY_LIGHT_OPACITY_CLEAR;
    }
    return;
  }
  const PackedBlockBuffer *Packed = ChunkVal->Packed;
  if (Packed != (PackedBlockBuffer *)0) {
    uint8_t Slots[PACKED_PALETTE_CAPACITY] = {0};
    for (int Slot = 0; Slot < Packed->PaletteCount; Slot++) {
      Slots[Slot] = (uint8_t)OpacityOf(Packed->Palette[Slot]);
    }
    const uint8_t *Bytes = &Packed->Indices[0][0][0];
    for (size_t Byte = 0; Byte < (size_t)CELL_COUNT / 2U; Byte++) {
      unsigned Pair = Bytes[Byte];
      Out[Byte * 2U] = Slots[Pair & PACKED_INDEX_MASK];
      Out[(Byte * 2U) + 1U] = Slots[Pair >> PACKED_INDEX_BITS];
    }
    return;
  }
  memset(Out, (int)OpacityOf(ChunkVal->UniformBlockId), CELL_COUNT);
}

// The vertical pass: each column from the light entering its top down, a full
// beam kept through clear cells. Then queues what can spread sideways inside
// the chunk: the beam cells beside a column whose beam stops higher, and the
// dimmed cells beside a darker one. What crosses into the lit neighbours is
// the caller's (FlowAcrossFace).
// A chunk of one block under light entering every column alike: one column's
// profile, replicated. Every column then holds the same light at each height,
// so nothing can spread sideways inside it.
static bool LightUniformColumns(SkyLightEngine *Engine, Chunk *ChunkVal,
                                unsigned In) {
  unsigned Opacity = OpacityOf(ChunkVal->UniformBlockId);
  uint8_t Profile[CHUNK_SIZE];
  bool Uniform = true;
  for (int Y = CHUNK_LAST; Y >= 0; Y--) {
    In = SkyLightContribution(In, Opacity, true);
    Profile[Y] = (uint8_t)In;
    Uniform = Uniform && Profile[Y] == Profile[CHUNK_LAST];
  }
  if (Uniform) {
    ChunkFillSkyLight(ChunkVal, Profile[CHUNK_LAST]);
    return true;
  }
  uint8_t *Light = ChunkEnsureSkyLight(ChunkVal);
  if (Light == (uint8_t *)0) {
    Engine->Failed = true;
    ChunkFillSkyLight(ChunkVal, Profile[CHUNK_LAST]);
    return true;
  }
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      unsigned Pair = (unsigned)Profile[Y] | ((unsigned)Profile[Y] << CHUNK_SKY_LIGHT_BITS);
      memset(Light + (ChunkCellIndex(X, Y, 0) >> 1U), (int)Pair, BOTTOM_ROW_BYTES);
    }
  }
  return true;
}

static void LightColumns(SkyLightEngine *Engine, Chunk *ChunkVal, int Slot,
                         const Chunk *Above, bool SkyAbove) {
  bool EvenTop = Above == (const Chunk *)0 || Above->SkyLight == (uint8_t *)0;
  // With an even top, the light every column takes in from above.
  unsigned EvenIn = SkyAbove ? (unsigned)SKY_LIGHT_FULL : 0U;
  if (Above != (const Chunk *)0) {
    EvenIn = Above->UniformSkyLight;
  }
  if (ChunkVal->IsUniform && EvenTop) {
    (void)LightUniformColumns(Engine, ChunkVal, EvenIn);
    return;
  }
  // No column takes in any light: the pass below would leave every cell at 0
  // and queue no seed, so its fill of 0 is all it would do, without the decode.
  if (EvenTop && EvenIn == 0U) {
    ChunkFillSkyLight(ChunkVal, 0);
    return;
  }
  uint8_t Values[CELL_COUNT];
  uint8_t BeamBottom[CHUNK_SIZE][CHUNK_SIZE];
  const uint8_t *Opacities = Engine->FreshOpacity;
  unsigned Lowest = SKY_LIGHT_FULL;
  unsigned Highest = 0;
  DecodeOpacities(ChunkVal, Engine->FreshOpacity);
  Engine->FreshDecoded = true;
  // Below the first dark cell a column stays dark: those cells keep the 0.
  memset(Values, 0, sizeof(Values));
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Z = 0; Z < CHUNK_SIZE; Z++) {
      unsigned In = 0;
      if (Above != (const Chunk *)0) {
        In = ChunkGetSkyLight(Above, X, 0, Z);
      } else if (SkyAbove) {
        In = SKY_LIGHT_FULL;
      }
      int Bottom = CHUNK_SIZE;
      bool Beam = true;
      for (int Y = CHUNK_LAST; Y >= 0 && In > 0U; Y--) {
        unsigned Cell = ChunkCellIndex(X, Y, Z);
        unsigned Light = SkyLightContribution(In, Opacities[Cell], true);
        Values[Cell] = (uint8_t)Light;
        if (Beam && Light == SKY_LIGHT_FULL) {
          Bottom = Y;
        } else {
          Beam = false;
        }
        Highest = (Light > Highest) ? Light : Highest;
        In = Light;
      }
      // A column lit to its bottom cell holds its lowest light there; one
      // that ran dark (or got nothing) holds 0.
      unsigned Last = (In > 0U) ? (unsigned)Values[ChunkCellIndex(X, 0, Z)] : 0U;
      Lowest = (Last < Lowest) ? Last : Lowest;
      BeamBottom[X][Z] = (uint8_t)Bottom;
    }
  }

  if (Lowest == Highest) {
    ChunkFillSkyLight(ChunkVal, Lowest);
  } else {
    uint8_t *Light = ChunkEnsureSkyLight(ChunkVal);
    if (Light == (uint8_t *)0) {
      Engine->Failed = true;
      ChunkFillSkyLight(ChunkVal, Highest);
      return;
    }
    for (size_t Byte = 0; Byte < CHUNK_SKY_LIGHT_BYTES; Byte++) {
      Light[Byte] = (uint8_t)((unsigned)Values[Byte * 2U] |
                              ((unsigned)Values[(Byte * 2U) + 1U] << CHUNK_SKY_LIGHT_BITS));
    }
  }

  static const int SIDES[HORIZONTAL_COUNT][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Z = 0; Z < CHUNK_SIZE; Z++) {
      int Bottom = BeamBottom[X][Z];
      int Reach = Bottom;
      bool Inside[HORIZONTAL_COUNT];
      for (int Side = 0; Side < HORIZONTAL_COUNT; Side++) {
        int Nx = X + SIDES[Side][0];
        int Nz = Z + SIDES[Side][1];
        Inside[Side] = Nx >= 0 && Nx < CHUNK_SIZE && Nz >= 0 && Nz < CHUNK_SIZE;
        if (Inside[Side] && BeamBottom[Nx][Nz] > Reach) {
          Reach = BeamBottom[Nx][Nz];
        }
      }
      // Candidates: the beam cells beside a column whose beam stops higher,
      // and every dimmed cell under the beam. One is queued only when it can
      // raise a horizontal neighbour (above, its light came from there; below,
      // the vertical pass already gave it), so beam cells beside the ground
      // of a slope cost nothing.
      for (int Y = 0; Y < Reach; Y++) {
        unsigned Cell = ChunkCellIndex(X, Y, Z);
        unsigned Light = Values[Cell];
        if (Light <= 1U || (Y >= Bottom && Light != SKY_LIGHT_FULL)) {
          continue;
        }
        for (int Side = 0; Side < HORIZONTAL_COUNT; Side++) {
          if (!Inside[Side]) {
            continue;
          }
          unsigned Next = ChunkCellIndex(X + SIDES[Side][0], Y, Z + SIDES[Side][1]);
          if (SkyLightContribution(Light, Opacities[Next], false) > Values[Next]) {
            PushLight(Engine, Slot, Cell);
            break;
          }
        }
      }
    }
  }
}

static bool CanLight(World *WorldVal, const Chunk *ChunkVal) {
  if (ChunkVal->SkyLightReady || !ChunkVal->IsGenerated ||
      ChunkVal->IsGenerating || ChunkVal->TerrainJustGenerated) {
    return false;
  }
  const Chunk *Above = GetChunkFromWorld(WorldVal, ChunkVal->ChunkX,
                                         ChunkVal->ChunkY + 1, ChunkVal->ChunkZ);
  return Above == (const Chunk *)0 || Above->SkyLightReady;
}

static void RecordTime(double Start, double *Total) {
  *Total += OsGetTimeSeconds() - Start;
#ifdef MINEGAME_PROFILE
  ProfilerRecord(PROFILE_SKY_LIGHT, Start);
#endif
}

static void LightChunk(SkyLightEngine *Engine, World *WorldVal, Chunk *ChunkVal) {
  double Start = OsGetTimeSeconds();
  int Slot = SlotOf(WorldVal, ChunkVal);
  int X = ChunkVal->ChunkX;
  int Y = ChunkVal->ChunkY;
  int Z = ChunkVal->ChunkZ;
  // Every neighbour present, lit or not, then the lit ones.
  Chunk *Present[DIR_COUNT];
  Chunk *Neighbours[DIR_COUNT];
  for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
    Present[Dir] = GetChunkFromWorld(WorldVal, X + DIR_STEP[Dir][0],
                                     Y + DIR_STEP[Dir][1], Z + DIR_STEP[Dir][2]);
    Neighbours[Dir] = (Present[Dir] != (Chunk *)0 && Present[Dir]->SkyLightReady)
                          ? Present[Dir]
                          : (Chunk *)0;
  }
  const Chunk *Above = Present[DIR_POS_Y];
  bool SkyAbove = (Above == (const Chunk *)0) && WorldIsUnloadedSky(WorldVal, X, Y + 1, Z);
  bool FullBeam = (Above != (const Chunk *)0) ? BottomRowFull(Above) : SkyAbove;
  unsigned Opacity = ChunkVal->IsUniform ? OpacityOf(ChunkVal->UniformBlockId)
                                         : (unsigned)SKY_LIGHT_OPACITY_OPAQUE + 1U;
  // Open air under open sky: lit 15 throughout, which is exactly what a
  // neighbour that took this position as sky already read from it.
  bool FullSky = (Opacity == SKY_LIGHT_OPACITY_CLEAR) && FullBeam;

  BeginOp(Engine);
  for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
    Chunk *Next = Neighbours[Dir];
    if (Next == (Chunk *)0) {
      continue;
    }
    int Back = Dir ^ 1;
    if ((Next->SkyLightSkyFaces & FaceBit(Back)) == 0U) {
      continue;
    }
    Next->SkyLightSkyFaces = (uint8_t)(Next->SkyLightSkyFaces & ~FaceBit(Back));
    if (!FullSky) {
      ClearSkyFace(Engine, WorldVal, SlotOf(WorldVal, Next), Back);
    }
  }
  // Before the chunk counts as lit, so clearing never enters it.
  RunRemoval(Engine, WorldVal);

  ChunkVal->SkyLightReady = true;
  ChunkVal->SkyLightSkyFaces = 0;
  Engine->Stamp++;
  Engine->Totals.ChunksLit++;
  Engine->FreshSlot = Slot;
  Engine->FreshDecoded = false;

  if (FullSky) {
    ChunkFillSkyLight(ChunkVal, SKY_LIGHT_FULL);
  } else if (Opacity == SKY_LIGHT_OPACITY_OPAQUE) {
    ChunkFillSkyLight(ChunkVal, 0);
  } else {
    LightColumns(Engine, ChunkVal, Slot, Above, SkyAbove);
  }
  // Across the faces both ways: into the lit neighbours (the vertical pass
  // already took everything the chunk above gives), and from them. Nothing
  // flows into a full sky chunk or out of a dark one.
  for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
    if (Neighbours[Dir] == (Chunk *)0) {
      continue;
    }
    int NextSlot = SlotOf(WorldVal, Neighbours[Dir]);
    if (Dir != DIR_POS_Y) {
      FlowAcrossFace(Engine, WorldVal, Slot, Dir, NextSlot);
    }
    if (Dir != DIR_POS_Y && !FullSky && Opacity != SKY_LIGHT_OPACITY_OPAQUE) {
      FlowAcrossFace(Engine, WorldVal, NextSlot, Dir ^ 1, Slot);
    }
  }

  for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
    if (Neighbours[Dir] != (Chunk *)0) {
      continue;
    }
    int Nx = X + DIR_STEP[Dir][0];
    int Ny = Y + DIR_STEP[Dir][1];
    int Nz = Z + DIR_STEP[Dir][2];
    // A neighbour present but not lit is read as dark until it is lit itself
    // and gives its own light; only absent sky gives light from outside.
    bool Sky = (Dir == DIR_POS_Y)
                   ? SkyAbove
                   : (Present[Dir] == (Chunk *)0 && WorldIsUnloadedSky(WorldVal, Nx, Ny, Nz));
    if (!Sky) {
      continue;
    }
    ChunkVal->SkyLightSkyFaces = (uint8_t)(ChunkVal->SkyLightSkyFaces | FaceBit(Dir));
    if (Dir != DIR_POS_Y && !FullSky) {
      ProposeSkyFace(Engine, WorldVal, Slot, Dir);
    }
  }

  FinishOp(Engine, WorldVal);
  Engine->FreshSlot = -1;
  Engine->FreshDecoded = false;
  // Its generation already dirtied it and its 26 neighbours, none of which can
  // have meshed against it since: the mesher waits for it to be lit. Changed
  // cells of lit chunks were marked by FinishOp.
  WorldMarkChunkDirty(WorldVal, ChunkVal);
  RecordTime(Start, &Engine->Totals.SecondsLit);
}

// Lights the chunk when it can be, then every generated chunk below that was
// waiting on it.
static void TryLightChunk(SkyLightEngine *Engine, World *WorldVal, Chunk *ChunkVal) {
  if (!CanLight(WorldVal, ChunkVal)) {
    return;
  }
  LightChunk(Engine, WorldVal, ChunkVal);
  int X = ChunkVal->ChunkX;
  int Z = ChunkVal->ChunkZ;
  // The chunk above each one below is the one just lit, so only its own
  // state decides.
  for (int Y = ChunkVal->ChunkY - 1;; Y--) {
    Chunk *Below = GetChunkFromWorld(WorldVal, X, Y, Z);
    if (Below == (Chunk *)0 || Below->SkyLightReady || !Below->IsGenerated ||
        Below->IsGenerating || Below->TerrainJustGenerated) {
      break;
    }
    LightChunk(Engine, WorldVal, Below);
  }
}

// Without an engine every chunk is taken as lit by open sky throughout.
static void LightUniformly(Chunk *ChunkVal) {
  if (!ChunkVal->SkyLightReady) {
    ChunkFillSkyLight(ChunkVal, SKY_LIGHT_FULL);
    ChunkVal->SkyLightReady = true;
  }
}

void SkyLightOnChunkGenerated(World *WorldVal, Chunk *ChunkVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0) {
    LightUniformly(ChunkVal);
    return;
  }
  TryLightChunk(Engine, WorldVal, ChunkVal);
}

// --- loaded set changes --------------------------------------------------------------

// Every lit chunk of the column beside (X, Z) in direction Dir whose layer
// lies in Lo..Hi re-reads the position of column (X, Z) beside it.
static void SetColumnSideSky(SkyLightEngine *Engine, World *WorldVal, int X, int Z,
                             int Dir, int Lo, int Hi, bool Sky) {
  int Nx = X + DIR_STEP[Dir][0];
  int Nz = Z + DIR_STEP[Dir][2];
  int Top = 0;
  if (!WorldGetLoadedColumnTop(WorldVal, Nx, Nz, &Top)) {
    return;
  }
  int Last = (Hi < Top) ? Hi : Top;
  for (int Y = Lo; Y <= Last; Y++) {
    Chunk *Next = GetChunkFromWorld(WorldVal, Nx, Y, Nz);
    if (Next != (Chunk *)0 && Next->SkyLightReady) {
      SetSkyFace(Engine, WorldVal, Next, Dir ^ 1, Sky);
    }
  }
}

static const int HORIZONTAL_DIRS[HORIZONTAL_COUNT] = {DIR_NEG_X, DIR_POS_X,
                                                     DIR_NEG_Z, DIR_POS_Z};

static int CompareCreatedColumns(const void *Lhs, const void *Rhs) {
  const CreatedColumn *A = (const CreatedColumn *)Lhs;
  const CreatedColumn *B = (const CreatedColumn *)Rhs;
  if (A->ColumnX != B->ColumnX) {
    return (A->ColumnX < B->ColumnX) ? -1 : 1;
  }
  if (A->ColumnZ != B->ColumnZ) {
    return (A->ColumnZ < B->ColumnZ) ? -1 : 1;
  }
  if (A->Order != B->Order) {
    return (A->Order < B->Order) ? -1 : 1;
  }
  return 0;
}

static void ApplyColumnCreation(SkyLightEngine *Engine, World *WorldVal, int X,
                                int Z, bool HadColumn, int OldTop, int NewTop) {
  if (!HadColumn) {
    // The column held nothing, which reads as dark; above its new top it is
    // open sky now.
    for (int Side = 0; Side < HORIZONTAL_COUNT; Side++) {
      SetColumnSideSky(Engine, WorldVal, X, Z, HORIZONTAL_DIRS[Side],
                       NewTop + 1, INT32_MAX, true);
    }
    return;
  }
  // Positions in an unloaded gap below NewTop now read as rock; newly created
  // chunks inside the range stay as sky until LightChunk reconciles them.
  for (int Gap = OldTop + 1; Gap < NewTop; Gap++) {
    if (GetChunkFromWorld(WorldVal, X, Gap, Z) == (Chunk *)0) {
      SetPositionSky(Engine, WorldVal, X, Gap, Z, false);
    }
  }
}

static void ProcessCreations(SkyLightEngine *Engine, World *WorldVal) {
  size_t Count = Engine->CreatedCount;
  if (Count == 0) {
    return;
  }
  double Start = OsGetTimeSeconds();
  qsort(Engine->Created, Count, sizeof(CreatedColumn), CompareCreatedColumns);
  BeginOp(Engine);
  size_t First = 0;
  while (First < Count) {
    const CreatedColumn *Earliest = &Engine->Created[First];
    size_t Next = First + 1;
    while (Next < Count &&
           Engine->Created[Next].ColumnX == Earliest->ColumnX &&
           Engine->Created[Next].ColumnZ == Earliest->ColumnZ) {
      Next++;
    }
    int NewTop = 0;
    if (WorldGetLoadedColumnTop(WorldVal, Earliest->ColumnX, Earliest->ColumnZ,
                                &NewTop) &&
        (!Earliest->HadColumn || NewTop > Earliest->OldTop + 1)) {
      ApplyColumnCreation(Engine, WorldVal, Earliest->ColumnX, Earliest->ColumnZ,
                          Earliest->HadColumn, Earliest->OldTop, NewTop);
    }
    First = Next;
  }
  FinishOp(Engine, WorldVal);
  Engine->CreatedCount = 0;
  RecordTime(Start, &Engine->Totals.SecondsCreations);
}

void SkyLightOnChunkCreated(World *WorldVal, const Chunk *ChunkVal,
                            bool HadColumn, int OldTop) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  int X = ChunkVal->ChunkX;
  int Y = ChunkVal->ChunkY;
  int Z = ChunkVal->ChunkZ;
  if (Engine == (SkyLightEngine *)0 || (HadColumn && Y <= OldTop)) {
    return;
  }
  if (Engine->BatchingCreations) {
    if (!Reserve((void **)&Engine->Created, &Engine->CreatedCapacity,
                 sizeof(CreatedColumn), Engine->CreatedCount + 1)) {
      Engine->Failed = true;
      return;
    }
    Engine->Created[Engine->CreatedCount] =
        (CreatedColumn){.ColumnX = X,
                        .ColumnZ = Z,
                        .OldTop = OldTop,
                        .Order = Engine->CreatedCount,
                        .HadColumn = HadColumn};
    Engine->CreatedCount++;
    return;
  }
  if (HadColumn && Y <= OldTop + 1) {
    return;
  }
  double Start = OsGetTimeSeconds();
  BeginOp(Engine);
  ApplyColumnCreation(Engine, WorldVal, X, Z, HadColumn, OldTop, Y);
  FinishOp(Engine, WorldVal);
  RecordTime(Start, &Engine->Totals.SecondsCreations);
}

void SkyLightBeginCreations(World *WorldVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine != (SkyLightEngine *)0) {
    Engine->BatchingCreations = true;
  }
}

void SkyLightEndCreations(World *WorldVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0) {
    return;
  }
  Engine->BatchingCreations = false;
  ProcessCreations(Engine, WorldVal);
}

void SkyLightOnChunkEvicting(World *WorldVal, Chunk *ChunkVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0) {
    return;
  }
  if (!Reserve((void **)&Engine->Evicted, &Engine->EvictedCapacity,
               sizeof(EvictedChunk), Engine->EvictedCount + 1)) {
    Engine->Failed = true;
    return;
  }
  EvictedChunk Record = {.ChunkX = ChunkVal->ChunkX,
                         .ChunkY = ChunkVal->ChunkY,
                         .ChunkZ = ChunkVal->ChunkZ,
                         .OldTop = ChunkVal->ChunkY,
                         .LightOffset = 0,
                         .WasLit = ChunkVal->SkyLightReady,
                         .Uniform = ChunkVal->SkyLight == (uint8_t *)0,
                         .UniformValue = ChunkVal->UniformSkyLight};
  (void)WorldGetLoadedColumnTop(WorldVal, ChunkVal->ChunkX, ChunkVal->ChunkZ,
                                &Record.OldTop);
  const uint8_t *Source = ChunkVal->SkyLight;
  if (Record.WasLit && Source != (const uint8_t *)0) {
    if (!Reserve((void **)&Engine->EvictedLight, &Engine->EvictedLightCapacity, 1U,
                 Engine->EvictedLightBytes + CHUNK_SKY_LIGHT_BYTES)) {
      // Without its light the neighbours cannot be told what they lose; read
      // as full sky, whatever it could have lit is cleared and relit.
      Engine->Failed = true;
      Record.Uniform = true;
      Record.UniformValue = SKY_LIGHT_FULL;
    } else {
      Record.LightOffset = Engine->EvictedLightBytes;
      memcpy(Engine->EvictedLight + Record.LightOffset, Source,
             CHUNK_SKY_LIGHT_BYTES);
      Engine->EvictedLightBytes += CHUNK_SKY_LIGHT_BYTES;
    }
  }
  Engine->Evicted[Engine->EvictedCount++] = Record;
}

static unsigned EvictedLightAt(const SkyLightEngine *Engine,
                               const EvictedChunk *Record, unsigned Cell) {
  if (Record->Uniform) {
    return Record->UniformValue;
  }
  const uint8_t *Light = Engine->EvictedLight + Record->LightOffset;
  return ((unsigned)Light[Cell >> 1U] >> ((Cell & 1U) * CHUNK_SKY_LIGHT_BITS)) &
         CHUNK_SKY_LIGHT_MASK;
}

// What a lit neighbour read from an evicted lit chunk through face Back of its
// own becomes what the position reads as now: the cells it could have lit are
// cleared, and open sky there proposes its own light.
static void ReplaceEvictedFace(SkyLightEngine *Engine, World *WorldVal,
                               const EvictedChunk *Record, int Dir, Chunk *Next,
                               bool Sky) {
  int Back = Dir ^ 1;
  int Slot = SlotOf(WorldVal, Next);
  bool FromAbove = Back == DIR_POS_Y;
  if (Record->Uniform && ((Sky && Record->UniformValue == SKY_LIGHT_FULL) ||
                          (!Sky && Record->UniformValue == 0U))) {
    return;
  }
  // A neighbour lit uniformly above anything the evicted chunk could give it,
  // or dark throughout, has nothing to clear.
  unsigned MostAcross =
      Record->Uniform ? (unsigned)Record->UniformValue : (unsigned)SKY_LIGHT_FULL;
  unsigned MostOld =
      SkyLightContribution(MostAcross, SKY_LIGHT_OPACITY_CLEAR, FromAbove);
  bool NothingToClear =
      Next->SkyLight == (uint8_t *)0 &&
      (Next->UniformSkyLight == 0U || Next->UniformSkyLight > MostOld);
  for (unsigned A = 0; A < CHUNK_SIZE && !NothingToClear; A++) {
    for (unsigned B = 0; B < CHUNK_SIZE; B++) {
      unsigned Cell = FaceCell(Back, A, B);
      unsigned Opacity = CellOpacity(Next, Cell);
      unsigned Across = EvictedLightAt(Engine, Record, FaceCell(Dir, A, B));
      unsigned Old = SkyLightContribution(Across, Opacity, FromAbove);
      unsigned New =
          Sky ? SkyLightContribution(SKY_LIGHT_FULL, Opacity, FromAbove) : 0U;
      if (New >= Old) {
        continue;
      }
      unsigned Light = ChunkGetSkyLightCell(Next, Cell);
      if (Light > 0U && Light <= Old && SetCell(Engine, WorldVal, Slot, Cell, 0U)) {
        Engine->Totals.CellsCleared++;
        PushRemoval(Engine, Slot, Cell, Light);
      }
    }
  }
  if (Sky) {
    ProposeSkyFace(Engine, WorldVal, Slot, Back);
  }
}

// The column of evicted chunks, once, with its top before the evictions: the
// highest any of its records saw.
typedef struct {
  int ColumnX;
  int ColumnZ;
  int OldTop;
} EvictedColumn;

static int CompareEvictedColumns(const void *Lhs, const void *Rhs) {
  const EvictedColumn *A = (const EvictedColumn *)Lhs;
  const EvictedColumn *B = (const EvictedColumn *)Rhs;
  if (A->ColumnX != B->ColumnX) {
    return (A->ColumnX < B->ColumnX) ? -1 : 1;
  }
  if (A->ColumnZ != B->ColumnZ) {
    return (A->ColumnZ < B->ColumnZ) ? -1 : 1;
  }
  return 0;
}

// A column's top moved: positions between the new top and the old one are
// above it now (sky), or, with the column emptied, the sky over the old top
// reads as nothing loaded (dark). Evicted positions were already settled.
static void ReadColumnAfterEvictions(SkyLightEngine *Engine, World *WorldVal,
                                     const EvictedColumn *Column) {
  int Top = 0;
  if (!WorldGetLoadedColumnTop(WorldVal, Column->ColumnX, Column->ColumnZ, &Top)) {
    for (int Side = 0; Side < HORIZONTAL_COUNT; Side++) {
      SetColumnSideSky(Engine, WorldVal, Column->ColumnX, Column->ColumnZ,
                       HORIZONTAL_DIRS[Side], Column->OldTop + 1, INT32_MAX, false);
    }
    return;
  }
  for (int Gap = Top + 1; Gap <= Column->OldTop; Gap++) {
    SetPositionSky(Engine, WorldVal, Column->ColumnX, Gap, Column->ColumnZ, true);
  }
}

static void ReadEvictedColumns(SkyLightEngine *Engine, World *WorldVal) {
  size_t Count = Engine->EvictedCount;
  EvictedColumn *Columns = (EvictedColumn *)malloc(Count * sizeof(EvictedColumn));
  if (Columns == (EvictedColumn *)0) {
    Engine->Failed = true;
    return;
  }
  for (size_t Idx = 0; Idx < Count; Idx++) {
    Columns[Idx] = (EvictedColumn){.ColumnX = Engine->Evicted[Idx].ChunkX,
                                   .ColumnZ = Engine->Evicted[Idx].ChunkZ,
                                   .OldTop = Engine->Evicted[Idx].OldTop};
  }
  qsort(Columns, Count, sizeof(EvictedColumn), CompareEvictedColumns);
  size_t First = 0;
  while (First < Count) {
    EvictedColumn Merged = Columns[First];
    size_t Next = First + 1;
    while (Next < Count && CompareEvictedColumns(&Columns[Next], &Merged) == 0) {
      Merged.OldTop =
          (Columns[Next].OldTop > Merged.OldTop) ? Columns[Next].OldTop : Merged.OldTop;
      Next++;
    }
    ReadColumnAfterEvictions(Engine, WorldVal, &Merged);
    First = Next;
  }
  free(Columns);
}

static void ProcessEvictions(SkyLightEngine *Engine, World *WorldVal) {
  size_t Count = Engine->EvictedCount;
  if (Count == 0) {
    return;
  }
  double Start = OsGetTimeSeconds();
  Engine->Totals.Evictions += Count;
  BeginOp(Engine);
  for (size_t Idx = 0; Idx < Count; Idx++) {
    const EvictedChunk *Record = &Engine->Evicted[Idx];
    bool Sky = WorldIsUnloadedSky(WorldVal, Record->ChunkX, Record->ChunkY,
                                  Record->ChunkZ);
    for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
      Chunk *Next = GetChunkFromWorld(WorldVal, Record->ChunkX + DIR_STEP[Dir][0],
                                      Record->ChunkY + DIR_STEP[Dir][1],
                                      Record->ChunkZ + DIR_STEP[Dir][2]);
      if (Next == (Chunk *)0 || !Next->SkyLightReady) {
        continue;
      }
      int Back = Dir ^ 1;
      if (!Record->WasLit) {
        SetSkyFace(Engine, WorldVal, Next, Back, Sky);
        continue;
      }
      if (Sky) {
        Next->SkyLightSkyFaces = (uint8_t)(Next->SkyLightSkyFaces | FaceBit(Back));
      } else {
        Next->SkyLightSkyFaces = (uint8_t)(Next->SkyLightSkyFaces & ~FaceBit(Back));
      }
      ReplaceEvictedFace(Engine, WorldVal, Record, Dir, Next, Sky);
    }
  }
  ReadEvictedColumns(Engine, WorldVal);
  FinishOp(Engine, WorldVal);
  RecordTime(Start, &Engine->Totals.SecondsEvictions);

  // Generated chunks below were waiting on the ones that left. Lighting them
  // records nothing new, so the list is read to the end before it is cleared.
  for (size_t Idx = 0; Idx < Count; Idx++) {
    const EvictedChunk *Record = &Engine->Evicted[Idx];
    Chunk *Below = GetChunkFromWorld(WorldVal, Record->ChunkX, Record->ChunkY - 1,
                                     Record->ChunkZ);
    if (Below != (Chunk *)0) {
      TryLightChunk(Engine, WorldVal, Below);
    }
  }
  Engine->EvictedCount = 0;
  Engine->EvictedLightBytes = 0;
}

void SkyLightOnChunkRemoved(World *WorldVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0 || Engine->Batching) {
    return;
  }
  ProcessEvictions(Engine, WorldVal);
}

void SkyLightBeginEvictions(World *WorldVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine != (SkyLightEngine *)0) {
    Engine->Batching = true;
  }
}

void SkyLightEndEvictions(World *WorldVal) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0) {
    return;
  }
  Engine->Batching = false;
  ProcessEvictions(Engine, WorldVal);
}

void SkyLightOnBlockChange(World *WorldVal, Chunk *ChunkVal, int LocalX,
                           int LocalY, int LocalZ, BlockID OldId,
                           BlockID NewId) {
  SkyLightEngine *Engine = WorldVal->SkyLight;
  if (Engine == (SkyLightEngine *)0 || !ChunkVal->SkyLightReady) {
    return;
  }
  unsigned Before = OpacityOf(OldId);
  unsigned After = OpacityOf(NewId);
  if (Before == After) {
    return;
  }
  int Slot = SlotOf(WorldVal, ChunkVal);
  unsigned Cell = ChunkCellIndex(LocalX, LocalY, LocalZ);
  unsigned Light = ChunkGetSkyLightCell(ChunkVal, Cell);
  // A dark cell gave nothing, so making it denser takes nothing away.
  if (After > Before && Light == 0U) {
    return;
  }
  double Start = OsGetTimeSeconds();
  BeginOp(Engine);
  Engine->Totals.BlockChanges++;
  if (After > Before) {
    if (SetCell(Engine, WorldVal, Slot, Cell, 0U)) {
      Engine->Totals.CellsCleared++;
      PushRemoval(Engine, Slot, Cell, Light);
    }
  } else {
    for (int Dir = 0; Dir < DIR_COUNT; Dir++) {
      int NextSlot = 0;
      unsigned NextCell = 0;
      if (StepCell(Engine, WorldVal, Slot, Cell, Dir, &NextSlot, &NextCell)) {
        PushLight(Engine, NextSlot, NextCell);
      } else if ((ChunkVal->SkyLightSkyFaces & FaceBit(Dir)) != 0U) {
        Propose(Engine, Slot, Cell,
                SkyLightContribution(SKY_LIGHT_FULL, After, Dir == DIR_POS_Y));
      }
    }
  }
  FinishOp(Engine, WorldVal);
  RecordTime(Start, &Engine->Totals.SecondsEdits);
}

// --- tests and diagnostics -----------------------------------------------------------

void SkyLightRelightAll(World *WorldVal, bool Reverse) {
  for (int Idx = 0; Idx < WorldVal->ChunkCount; Idx++) {
    if (WorldVal->SlotInUse[Idx]) {
      ChunkFreeSkyLight(&WorldVal->Chunks[Idx]);
    }
  }
  for (int Step = 0; Step < WorldVal->ChunkCount; Step++) {
    int Idx = Reverse ? WorldVal->ChunkCount - 1 - Step : Step;
    if (!WorldVal->SlotInUse[Idx]) {
      continue;
    }
    Chunk *ChunkVal = &WorldVal->Chunks[Idx];
    if (WorldVal->SkyLight == (SkyLightEngine *)0) {
      if (ChunkVal->IsGenerated) {
        LightUniformly(ChunkVal);
      }
      continue;
    }
    TryLightChunk(WorldVal->SkyLight, WorldVal, ChunkVal);
  }
}

void SkyLightGetStats(const World *WorldVal, SkyLightStats *Out) {
  const SkyLightEngine *Engine = WorldVal->SkyLight;
  SkyLightStats Stats = {0};
  if (Engine != (const SkyLightEngine *)0) {
    Stats = Engine->Totals;
    Stats.Failed = Engine->Failed;
  } else {
    Stats.Failed = true;
  }
  Stats.GeneratedChunks = 0;
  Stats.ReadyChunks = 0;
  Stats.ArrayChunks = 0;
  Stats.HeapBytes = 0;
  for (int Idx = 0; Idx < WorldVal->ChunkCount; Idx++) {
    if (!WorldVal->SlotInUse[Idx]) {
      continue;
    }
    const Chunk *ChunkVal = &WorldVal->Chunks[Idx];
    Stats.GeneratedChunks += ChunkVal->IsGenerated ? 1 : 0;
    Stats.ReadyChunks += ChunkVal->SkyLightReady ? 1 : 0;
    if (ChunkVal->SkyLight != (uint8_t *)0) {
      Stats.ArrayChunks++;
      Stats.HeapBytes += CHUNK_SKY_LIGHT_BYTES;
    }
  }
  *Out = Stats;
}

static int FloorDivChunk(int Value) {
  int Quotient = Value / CHUNK_SIZE;
  if ((Value % CHUNK_SIZE) != 0 && Value < 0) {
    Quotient--;
  }
  return Quotient;
}

unsigned GetSkyLightFromWorld(World *WorldVal, int BlockX, int BlockY, int BlockZ) {
  int ChunkX = FloorDivChunk(BlockX);
  int ChunkY = FloorDivChunk(BlockY);
  int ChunkZ = FloorDivChunk(BlockZ);
  const Chunk *ChunkVal = GetChunkFromWorld(WorldVal, ChunkX, ChunkY, ChunkZ);
  if (ChunkVal == (const Chunk *)0) {
    return WorldIsUnloadedRock(WorldVal, ChunkX, ChunkY, ChunkZ) ? 0U
                                                                 : (unsigned)SKY_LIGHT_FULL;
  }
  if (!ChunkVal->SkyLightReady) {
    return SKY_LIGHT_FULL;
  }
  return ChunkGetSkyLight(ChunkVal, BlockX - (ChunkX * CHUNK_SIZE),
                          BlockY - (ChunkY * CHUNK_SIZE),
                          BlockZ - (ChunkZ * CHUNK_SIZE));
}
