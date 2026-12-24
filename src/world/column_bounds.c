#include "world/column_bounds.h"
#include "core/hash.h"
#include "world/chunk.h"
#include "world/feature.h"
#include "world/worldgen_column_cache.h"
#include "platform/os_time.h"
#include "world/chunk_worker.h"
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
  REACH_KEY_SHIFT = 16U,
  RAISED_TOPS_INITIAL_CAPACITY = 256,
  // Grown at half full, which keeps probe runs short.
  RAISED_TOPS_LOAD_DIVISOR = 2,
  // Any other pass than a chunk crossing (a teleport, the first pass) that
  // lacks at least this many columns shares them with the workers. A crossing
  // adds one disc edge, mostly prefetched, and always runs on the caller, so
  // it pays no count of what is missing.
  PARALLEL_MIN_COLUMNS = 64,
  // Columns per side of one parallel item. A square keeps the lattice corners
  // its columns share inside one worker's shape memo.
  PARALLEL_TILE = 8
};

static int FloorDivInt(int Value, int Divisor) {
  int Quotient = Value / Divisor;
  if ((Value % Divisor) != 0 && Value < 0) {
    Quotient--;
  }
  return Quotient;
}

static int WrapIndex(int Value) {
  int Rem = Value % COLUMN_BOUNDS_SIDE;
  return (Rem < 0) ? Rem + COLUMN_BOUNDS_SIDE : Rem;
}

void ColumnBoundsInit(ColumnBoundsTable *Table) {
  memset(Table, 0, sizeof(*Table));
}

static ColumnBoundsEntry *SlotFor(ColumnBoundsTable *Table, int ColumnX,
                                  int ColumnZ) {
  size_t Index = ((size_t)WrapIndex(ColumnX) * COLUMN_BOUNDS_SIDE) +
                 (size_t)WrapIndex(ColumnZ);
  return &Table->Entries[Index];
}

static bool SlotHolds(const ColumnBoundsEntry *Entry, int ColumnX,
                      int ColumnZ) {
  return Entry->Valid && Entry->ColumnX == ColumnX && Entry->ColumnZ == ColumnZ;
}

// Evaluates the column into Entry. Pure in (column, seed).
static void FillEntry(ColumnBoundsEntry *Entry, int ColumnX, int ColumnZ,
                      uint64_t Seed) {
  float High = 0.0F;
  float Low = 0.0F;
  int WaterHigh = 0;
  ColumnDensityBounds(ColumnX, ColumnZ, Seed, &High, &Low, &WaterHigh);
  *Entry = (ColumnBoundsEntry){.ColumnX = ColumnX,
                               .ColumnZ = ColumnZ,
                               .HighBlock = (int16_t)floorf(High),
                               .LowBlock = (int16_t)floorf(Low),
                               .WaterHigh = (int16_t)WaterHigh,
                               .LayerKey = 0U,
                               .Valid = true};
}

// Returns the column's entry, evaluating it when the slot holds another
// column or nothing. Reports whether it had to evaluate.
static ColumnBoundsEntry *Resolve(ColumnBoundsTable *Table, int ColumnX,
                                  int ColumnZ, bool *OutComputed) {
  ColumnBoundsEntry *Entry = SlotFor(Table, ColumnX, ColumnZ);
  if (SlotHolds(Entry, ColumnX, ColumnZ)) {
    *OutComputed = false;
    return Entry;
  }
  FillEntry(Entry, ColumnX, ColumnZ, Table->Seed);
  Table->Computed++;
  *OutComputed = true;
  return Entry;
}

// The disc one ColumnBoundsEnsure pass covers, and how far its centre moved
// from the last pass's.
typedef struct {
  int Span;
  int SpanSq;
  int ShiftX;
  int ShiftZ;
  bool Shifted;
} EnsurePass;

// Whether the pass visits the column at Dx, Dz from its centre: inside its
// disc, and not inside the last pass's disc when it moved by one column at
// most.
static bool PassVisits(const EnsurePass *Pass, int Dx, int Dz) {
  if ((Dx * Dx) + (Dz * Dz) > Pass->SpanSq) {
    return false;
  }
  int OldDx = Dx + Pass->ShiftX;
  int OldDz = Dz + Pass->ShiftZ;
  return !Pass->Shifted || (OldDx * OldDx) + (OldDz * OldDz) > Pass->SpanSq;
}

// One parallel pass: the square around the disc cut into PARALLEL_TILE tiles,
// one item each. Every column of the disc has a slot of its own (the caller
// checks the disc fits the table), and only the item whose tile holds the
// column reads or writes that slot, so items never share one; the table is
// otherwise only read (Seed) until the batch has returned.
typedef struct {
  ColumnBoundsTable *Table;
  EnsurePass Pass;
  int CenterX;
  int CenterZ;
  int TilesPerSide;
  atomic_int Evaluated;
} EnsureBatch;

static void EnsureTile(void *Ctx, int Index) {
  EnsureBatch *Batch = (EnsureBatch *)Ctx;
  int Span = Batch->Pass.Span;
  int FirstDx = -Span + ((Index / Batch->TilesPerSide) * PARALLEL_TILE);
  int FirstDz = -Span + ((Index % Batch->TilesPerSide) * PARALLEL_TILE);
  int EndDx = (FirstDx + PARALLEL_TILE <= Span) ? FirstDx + PARALLEL_TILE
                                                : Span + 1;
  int EndDz = (FirstDz + PARALLEL_TILE <= Span) ? FirstDz + PARALLEL_TILE
                                                : Span + 1;
  int Evaluated = 0;
  for (int Dx = FirstDx; Dx < EndDx; Dx++) {
    for (int Dz = FirstDz; Dz < EndDz; Dz++) {
      if (!PassVisits(&Batch->Pass, Dx, Dz)) {
        continue;
      }
      int ColumnX = Batch->CenterX + Dx;
      int ColumnZ = Batch->CenterZ + Dz;
      ColumnBoundsEntry *Entry = SlotFor(Batch->Table, ColumnX, ColumnZ);
      if (!SlotHolds(Entry, ColumnX, ColumnZ)) {
        FillEntry(Entry, ColumnX, ColumnZ, Batch->Table->Seed);
        Evaluated++;
      }
    }
  }
  atomic_fetch_add(&Batch->Evaluated, Evaluated);
}

int ColumnBoundsEnsure(ColumnBoundsTable *Table, int CenterX, int CenterZ,
                       int Radius, uint64_t Seed) {
  if (Table->Seed != Seed) {
    size_t Count = sizeof(Table->Entries) / sizeof(Table->Entries[0]);
    for (size_t Idx = 0; Idx < Count; Idx++) {
      Table->Entries[Idx].Valid = false;
    }
    Table->Seed = Seed;
    Table->EnsuredValid = false;
  }

  // A structure rooted up to Footprint blocks outside a column can stamp into
  // it, so its anchors lie in the columns that far around.
  PrefabReach Reach = MaxPrefabReach();
  Table->ReachColumns = (Reach.Footprint + CHUNK_SIZE - 1) / CHUNK_SIZE;
  Table->ReachAbove = Reach.Above;
  // Never 0, which marks an answer as absent.
  Table->LayerKey = (((uint32_t)Table->ReachColumns << REACH_KEY_SHIFT) |
                     (uint32_t)Table->ReachAbove) + 1U;

  int Span = Radius + Table->ReachColumns;
  // A column inside the last pass's disc was resolved by it. Its slot can only
  // have gone to a column outside both discs since (the table is wider than
  // any disc), and Resolve evaluates it again on demand if so; skipping it
  // here only moves that rare cost to its first query.
  int ShiftX = CenterX - Table->EnsuredX;
  int ShiftZ = CenterZ - Table->EnsuredZ;
  EnsurePass Pass = {.Span = Span,
                     .SpanSq = Span * Span,
                     .ShiftX = ShiftX,
                     .ShiftZ = ShiftZ,
                     .Shifted = Table->EnsuredValid &&
                                Table->EnsuredSpan == Span &&
                                abs(ShiftX) <= 1 && abs(ShiftZ) <= 1};

  // A disc wider than the table would give two of its columns one slot, which
  // parallel items must never share.
  int Missing = 0;
  if (!Pass.Shifted && ChunkWorkerThreadCount() > 0 &&
      (2 * Span) + 1 <= COLUMN_BOUNDS_SIDE) {
    for (int Dx = -Span; Dx <= Span && Missing < PARALLEL_MIN_COLUMNS; Dx++) {
      for (int Dz = -Span; Dz <= Span; Dz++) {
        if (PassVisits(&Pass, Dx, Dz) &&
            !SlotHolds(SlotFor(Table, CenterX + Dx, CenterZ + Dz),
                       CenterX + Dx, CenterZ + Dz)) {
          Missing++;
        }
      }
    }
  }

  int Evaluated = 0;
  if (Missing >= PARALLEL_MIN_COLUMNS) {
    // A teleport or the first pass: the whole disc, a few thousand columns at
    // tens of microseconds each, spread over the workers.
    int TilesPerSide = ((2 * Span) + PARALLEL_TILE) / PARALLEL_TILE;
    EnsureBatch Batch = {.Table = Table,
                         .Pass = Pass,
                         .CenterX = CenterX,
                         .CenterZ = CenterZ,
                         .TilesPerSide = TilesPerSide};
    atomic_init(&Batch.Evaluated, 0);
    ChunkWorkerParallelFor(EnsureTile, &Batch, TilesPerSide * TilesPerSide);
    Evaluated = atomic_load(&Batch.Evaluated);
    Table->Computed += (uint64_t)Evaluated;
  } else {
    // Row by row, so neighbouring columns meet their shared lattice corners
    // while the shape memo still holds them.
    for (int Dx = -Span; Dx <= Span; Dx++) {
      for (int Dz = -Span; Dz <= Span; Dz++) {
        if (!PassVisits(&Pass, Dx, Dz)) {
          continue;
        }
        bool Computed = false;
        (void)Resolve(Table, CenterX + Dx, CenterZ + Dz, &Computed);
        Evaluated += Computed ? 1 : 0;
      }
    }
  }
  Table->EnsuredX = CenterX;
  Table->EnsuredZ = CenterZ;
  Table->EnsuredSpan = Span;
  Table->EnsuredValid = true;
  Table->PrefetchCursor = 0;
  Table->PrefetchDone = false;
  return Evaluated;
}

// Outside the disc of radius sqrt(SpanSq), but inside it once the centre
// moves by at most one column on each axis.
static bool ColumnNextToDisc(int Dx, int Dz, int SpanSq) {
  if ((Dx * Dx) + (Dz * Dz) <= SpanSq) {
    return false;
  }
  for (int ShiftX = -1; ShiftX <= 1; ShiftX++) {
    for (int ShiftZ = -1; ShiftZ <= 1; ShiftZ++) {
      int MovedX = Dx - ShiftX;
      int MovedZ = Dz - ShiftZ;
      if ((MovedX * MovedX) + (MovedZ * MovedZ) <= SpanSq) {
        return true;
      }
    }
  }
  return false;
}

// The ring lies within Span + sqrt(2) of the centre. Two columns share a slot
// only COLUMN_BOUNDS_SIDE apart, so while the ring's diameter stays below that
// it never takes the slot of a disc column; a structure reach wide enough to
// break that just goes without the prefetch.
int ColumnBoundsPrefetch(ColumnBoundsTable *Table, int BudgetMicros) {
  if (!Table->EnsuredValid || Table->PrefetchDone) {
    return 0;
  }
  int Span = Table->EnsuredSpan;
  int SpanSq = Span * Span;
  int Outer = Span + 1;
  if ((2 * Outer) >= COLUMN_BOUNDS_SIDE) {
    Table->PrefetchDone = true;
    return 0;
  }
  int Side = (2 * Outer) + 1;
  int Total = Side * Side;
  const double SECONDS_PER_MICRO = 1e-6;
  double Deadline = OsGetTimeSeconds() + (BudgetMicros * SECONDS_PER_MICRO);
  int Evaluated = 0;
  // Row by row, as ColumnBoundsEnsure walks, for the shape memo. The clock is
  // read after each evaluated column, which costs tens of microseconds against
  // well under one for the read.
  while (Table->PrefetchCursor < Total) {
    int Idx = Table->PrefetchCursor++;
    int Dx = (Idx / Side) - Outer;
    int Dz = (Idx % Side) - Outer;
    if (!ColumnNextToDisc(Dx, Dz, SpanSq)) {
      continue;
    }
    bool Computed = false;
    (void)Resolve(Table, Table->EnsuredX + Dx, Table->EnsuredZ + Dz,
                  &Computed);
    if (Computed) {
      Evaluated++;
      if (OsGetTimeSeconds() >= Deadline) {
        break;
      }
    }
  }
  Table->PrefetchDone = Table->PrefetchCursor >= Total;
  return Evaluated;
}

bool ColumnBoundsPrefetchPending(const ColumnBoundsTable *Table) {
  return Table->EnsuredValid && !Table->PrefetchDone;
}

// Mirrors the structure pass's skip test (CubeOutOfReach): a structure anchors
// on a terrain top, which never lies above its column's BoundHigh, and is
// stamped up to ReachAbove blocks over the cell above it. Terrain itself is
// classified air only above max(BoundHigh, highest water level). Flora sits one block
// over the surface, inside the structure term.
static void ResolveLayers(ColumnBoundsTable *Table, ColumnBoundsEntry *Own) {
  int Top = (Own->HighBlock > Own->WaterHigh) ? Own->HighBlock : Own->WaterHigh;
  int LowBlock = Own->LowBlock;
  int ColumnX = Own->ColumnX;
  int ColumnZ = Own->ColumnZ;

  int Reach = Table->ReachColumns;
  for (int Dx = -Reach; Dx <= Reach; Dx++) {
    for (int Dz = -Reach; Dz <= Reach; Dz++) {
      bool Computed = false;
      // May refill a slot, though never Own's: the table is wider than any
      // neighbourhood the reach can span.
      const ColumnBoundsEntry *Near =
          Resolve(Table, ColumnX + Dx, ColumnZ + Dz, &Computed);
      int StructureTop = Near->HighBlock + 1 + Table->ReachAbove;
      Top = (StructureTop > Top) ? StructureTop : Top;
    }
  }

  // Own may have moved under a refill only if the reach exceeds the table; it
  // is looked up again rather than trusted.
  bool Computed = false;
  ColumnBoundsEntry *Entry = Resolve(Table, ColumnX, ColumnZ, &Computed);
  Entry->TopLayer = (int16_t)FloorDivInt(Top, CHUNK_SIZE);
  Entry->BottomLayer = (int16_t)FloorDivInt(LowBlock, CHUNK_SIZE);
  Entry->LayerKey = Table->LayerKey;
}

static const ColumnBoundsEntry *ResolveWithLayers(ColumnBoundsTable *Table,
                                                  int ColumnX, int ColumnZ) {
  bool Computed = false;
  ColumnBoundsEntry *Entry = Resolve(Table, ColumnX, ColumnZ, &Computed);
  if (Entry->LayerKey != Table->LayerKey || Table->LayerKey == 0U) {
    ResolveLayers(Table, Entry);
    Entry = Resolve(Table, ColumnX, ColumnZ, &Computed);
  }
  return Entry;
}

int ColumnBoundsTopLayer(ColumnBoundsTable *Table, int ColumnX, int ColumnZ) {
  return ResolveWithLayers(Table, ColumnX, ColumnZ)->TopLayer;
}

void ColumnBoundsLayers(ColumnBoundsTable *Table, int ColumnX, int ColumnZ,
                        int *OutTop, int *OutBottom) {
  const ColumnBoundsEntry *Entry = ResolveWithLayers(Table, ColumnX, ColumnZ);
  *OutTop = Entry->TopLayer;
  *OutBottom = Entry->BottomLayer;
}

bool ColumnBoundsPeekTopLayer(const ColumnBoundsTable *Table, int ColumnX,
                              int ColumnZ, int *OutTop) {
  size_t Index = ((size_t)WrapIndex(ColumnX) * COLUMN_BOUNDS_SIDE) +
                 (size_t)WrapIndex(ColumnZ);
  const ColumnBoundsEntry *Entry = &Table->Entries[Index];
  if (!Entry->Valid || Entry->ColumnX != ColumnX ||
      Entry->ColumnZ != ColumnZ || Entry->LayerKey != Table->LayerKey) {
    return false;
  }
  *OutTop = Entry->TopLayer;
  return true;
}

int ColumnBoundsBottomLayer(ColumnBoundsTable *Table, int ColumnX,
                            int ColumnZ) {
  return ResolveWithLayers(Table, ColumnX, ColumnZ)->BottomLayer;
}

// ---------------------------------------------------------------------------
// Raised tops
// ---------------------------------------------------------------------------

void RaisedTopsInit(RaisedTopMap *Map) {
  *Map = (RaisedTopMap){.Slots = (RaisedTopEntry *)0,
                        .Capacity = 0,
                        .Count = 0,
                        .Version = 0U};
}

void RaisedTopsFree(RaisedTopMap *Map) {
  free(Map->Slots);
  RaisedTopsInit(Map);
}

static int RaisedHome(int ColumnX, int ColumnZ, int Capacity) {
  const unsigned int HALF_BITS = 32U;
  uint64_t Packed = ((uint64_t)(uint32_t)ColumnX << HALF_BITS) |
                    (uint64_t)(uint32_t)ColumnZ;
  return (int)(SplitMix64(Packed) % (uint64_t)Capacity);
}

static RaisedTopEntry *RaisedFind(RaisedTopEntry *Slots, int Capacity,
                                  int ColumnX, int ColumnZ) {
  int Index = RaisedHome(ColumnX, ColumnZ, Capacity);
  while (Slots[Index].Used &&
         (Slots[Index].ColumnX != ColumnX || Slots[Index].ColumnZ != ColumnZ)) {
    Index = (Index + 1) % Capacity;
  }
  return &Slots[Index];
}

static bool RaisedGrow(RaisedTopMap *Map) {
  int Capacity = (Map->Capacity == 0) ? RAISED_TOPS_INITIAL_CAPACITY
                                      : Map->Capacity * 2;
  RaisedTopEntry *Slots =
      (RaisedTopEntry *)calloc((size_t)Capacity, sizeof(RaisedTopEntry));
  if (Slots == (RaisedTopEntry *)0) {
    return false;
  }
  for (int Idx = 0; Idx < Map->Capacity; Idx++) {
    const RaisedTopEntry *Old = &Map->Slots[Idx];
    if (Old->Used) {
      *RaisedFind(Slots, Capacity, Old->ColumnX, Old->ColumnZ) = *Old;
    }
  }
  free(Map->Slots);
  Map->Slots = Slots;
  Map->Capacity = Capacity;
  return true;
}

bool RaisedTopsRaise(RaisedTopMap *Map, int ColumnX, int ColumnZ, int Layer) {
  if ((Map->Count + 1) * RAISED_TOPS_LOAD_DIVISOR > Map->Capacity &&
      !RaisedGrow(Map)) {
    return false;
  }
  RaisedTopEntry *Entry = RaisedFind(Map->Slots, Map->Capacity, ColumnX, ColumnZ);
  if (Entry->Used && Entry->TopLayer >= Layer) {
    return false;
  }
  if (!Entry->Used) {
    Map->Count++;
  }
  *Entry = (RaisedTopEntry){.ColumnX = ColumnX,
                            .ColumnZ = ColumnZ,
                            .TopLayer = Layer,
                            .Used = true};
  Map->Version++;
  return true;
}

bool RaisedTopsGet(const RaisedTopMap *Map, int ColumnX, int ColumnZ,
                   int *OutLayer) {
  if (Map->Count == 0) {
    return false;
  }
  const RaisedTopEntry *Entry =
      RaisedFind(Map->Slots, Map->Capacity, ColumnX, ColumnZ);
  if (!Entry->Used) {
    return false;
  }
  *OutLayer = Entry->TopLayer;
  return true;
}
