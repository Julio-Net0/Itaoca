#include "world/lod/lod_ingest.h"

#include "core/log.h"
#include "core/profiler.h"
#include "platform/os_time.h"

#include <stdlib.h>
#include <string.h>

enum {
  // Sections kept beyond the 1:1 disc at every level (the fill also wants
  // columns whose parent touches it), and beyond the LOD distance.
  DISC_RADIUS_MARGIN = 3,
  DISTANCE_RADIUS_MARGIN = 2,
  // Sections of a level the fill can want around the camera for a refine
  // factor F: parents within 2F of their widths, plus its margin.
  REFINE_RADIUS_MARGIN = 5,
  UNIFORM_QUEUE_INITIAL = 256,
  // Patches written to level 1 per batch: the frame's mesh uploads queue up to
  // this many before they are written, and queued uniform chunks are expanded
  // into patches this many at a time. 1 MB of patches, allocated once.
  BATCH_CAPACITY = 512,
  HASH_COMBINE_SHIFT = 7,
  // Pending sections propagated between clock reads.
  FLUSH_BATCH = 8,
  // Spare dense buffers kept once everything is compacted (64 KB).
  IDLE_POOL_KEEP = 4
};

// Main-thread time a frame may spend carrying changes up the levels and, with
// what is left, compacting hot sections; the rest waits for the next frame.
// Tight while the world is still loading, larger once it is idle.
#define FLUSH_BUDGET_BUSY_SECONDS 0.001
#define FLUSH_BUDGET_IDLE_SECONDS 0.004

typedef struct {
  int ChunkX;
  int ChunkY;
  int ChunkZ;
  BlockID BlockId;
  unsigned char BiomeMap[BIOME_CELLS_PER_CHUNK][BIOME_CELLS_PER_CHUNK]
                        [BIOME_CELLS_PER_CHUNK];
} QueuedUniform;

typedef struct {
  bool Enabled;
  LodStore Store;
  bool HasAnchor;
  int AnchorX;
  int AnchorY;
  int AnchorZ;
  int RenderDistance;
  // The LOD view the clipmap must hold (see ConfigForView).
  int LodDistance;
  int RefineFactor;
  // The view changed and the clipmap still has the old radii.
  bool ViewChanged;
  uint64_t IngestedChunks;
  uint64_t UniformChunks;
  uint64_t OutOfRange;
  uint64_t Failed;

  // Level-1 writes waiting for the frame's batch.
  LodPatch8 *BatchPatches;
  LodChunkWrite *BatchWrites;
  int BatchCount;

  QueuedUniform *Queue;
  int QueueCount;
  int QueueCapacity;
} LodIngestState;

static LodIngestState *GetIngestState(void) {
  static LodIngestState State;
  return &State;
}

static int CeilShift(int Value, int Shift) {
  return (Value + (1 << Shift) - 1) >> Shift;
}

// Each level holds the 1:1 disc (every chunk the world can load still lands
// in level 1 and carries up) and the LOD view: the columns within the LOD
// distance, below the top level only as far as the refine factor makes the
// renderer want them. A smaller view evicts what lies outside it, so the
// renderer, which draws what the store holds, never draws past the distance.
static void ConfigForView(int RenderDistance, int LodDistance, int RefineFactor,
                          LodStoreConfig *Config) {
  LodStoreDefaultConfig(Config);
  for (int Level = 1; Level <= LOD_MAX_LEVEL; Level++) {
    Config->Radius[Level] = 0;
    int Need = CeilShift(RenderDistance, Level) + DISC_RADIUS_MARGIN;
    if (LodDistance > 0) {
      int Reach = CeilShift(LodDistance, Level) + DISTANCE_RADIUS_MARGIN;
      if (Level < LOD_MAX_LEVEL && Reach > (2 * RefineFactor) + REFINE_RADIUS_MARGIN) {
        Reach = (2 * RefineFactor) + REFINE_RADIUS_MARGIN;
      }
      Need = (Reach > Need) ? Reach : Need;
    }
    if (Need > Config->Radius[Level]) {
      Config->Radius[Level] = Need;
    }
  }
  // Synthetic terrain arrives level by level (lod_fill.c), so only real data
  // is carried up.
  Config->RealPropagation = true;
}

static void FreeIngestState(LodIngestState *State) {
  if (State->Enabled) {
    LodStoreFree(&State->Store);
  }
  free(State->BatchPatches);
  free(State->BatchWrites);
  free(State->Queue);
  *State = (LodIngestState){0};
}

bool LodIngestInit(int RenderDistance, int LodDistance, int RefineFactor) {
  LodIngestState *State = GetIngestState();
  *State = (LodIngestState){0};
  LodStoreConfig Config;
  State->LodDistance = LodDistance;
  State->RefineFactor = RefineFactor;
  ConfigForView(RenderDistance, LodDistance, RefineFactor, &Config);
  State->BatchPatches =
      (LodPatch8 *)malloc(sizeof(LodPatch8) * (size_t)BATCH_CAPACITY);
  State->BatchWrites =
      (LodChunkWrite *)malloc(sizeof(LodChunkWrite) * (size_t)BATCH_CAPACITY);
  bool StoreReady = LodStoreInit(&State->Store, &Config);
  State->Enabled = StoreReady;
  if (!StoreReady || State->BatchPatches == NULL || State->BatchWrites == NULL) {
    FreeIngestState(State);
    LogWarn("LOD: could not allocate the LOD store; LOD stays off");
    return false;
  }
  State->RenderDistance = RenderDistance;
  LogInfo("LOD: ingestion enabled (level-1 radius %d sections, others %d)",
          Config.Radius[1], Config.Radius[2]);
  return true;
}

void LodIngestShutdown(void) { FreeIngestState(GetIngestState()); }

bool LodIngestEnabled(void) { return GetIngestState()->Enabled; }

void LodIngestUpdate(int ChunkX, int ChunkY, int ChunkZ, int RenderDistance) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return;
  }
  bool Moved = !State->HasAnchor || ChunkX != State->AnchorX ||
               ChunkY != State->AnchorY || ChunkZ != State->AnchorZ;
  bool Resized = State->ViewChanged || RenderDistance != State->RenderDistance;
  if (!Moved && !Resized) {
    return;
  }
  PROFILE_BEGIN(IngestStart);
  // New radii are applied together with the centre: the fill, which runs next,
  // keeps as done whatever is in range of the pair, so nothing else in range
  // of it may have been evicted.
  if (Resized) {
    LodStoreConfig Config;
    ConfigForView(RenderDistance, State->LodDistance, State->RefineFactor, &Config);
    LodStoreSetView(&State->Store, &Config, ChunkX, ChunkY, ChunkZ);
    State->RenderDistance = RenderDistance;
    State->ViewChanged = false;
  } else {
    LodStoreSetAnchor(&State->Store, ChunkX, ChunkY, ChunkZ);
  }
  State->HasAnchor = true;
  State->AnchorX = ChunkX;
  State->AnchorY = ChunkY;
  State->AnchorZ = ChunkZ;
  PROFILE_END(IngestStart, PROFILE_LOD_INGEST);
}

// Writes the batched patches into level 1, one decode and encode per section.
static void WriteBatch(LodIngestState *State) {
  if (State->BatchCount == 0) {
    return;
  }
  LodBatchResult Result;
  LodStoreWriteChunksDeferred(&State->Store, State->BatchWrites,
                              State->BatchCount, &Result);
  State->IngestedChunks += (uint64_t)State->BatchCount;
  State->OutOfRange += (uint64_t)Result.OutOfRange;
  State->Failed += (uint64_t)Result.Failed;
  State->BatchCount = 0;
}

// The next free batch slot, writing the batch first when it is full.
static int ReserveBatchSlot(LodIngestState *State, int ChunkX, int ChunkY,
                            int ChunkZ) {
  if (State->BatchCount == BATCH_CAPACITY) {
    WriteBatch(State);
  }
  int Slot = State->BatchCount++;
  State->BatchWrites[Slot] = (LodChunkWrite){.ChunkX = ChunkX,
                                             .ChunkY = ChunkY,
                                             .ChunkZ = ChunkZ,
                                             .Sequence = Slot,
                                             .Patch = &State->BatchPatches[Slot]};
  return Slot;
}

void LodIngestChunkPatch(int ChunkX, int ChunkY, int ChunkZ,
                         const LodPatch8 *Patch) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return;
  }
  PROFILE_BEGIN(IngestStart);
  int Slot = ReserveBatchSlot(State, ChunkX, ChunkY, ChunkZ);
  State->BatchPatches[Slot] = *Patch;
  PROFILE_END(IngestStart, PROFILE_LOD_INGEST);
}

void LodIngestUniformChunk(const Chunk *ChunkVal) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return;
  }
  // All air, whatever storage form an edit left it in, or one block id.
  BlockID BlockId = BLOCK_ID_AIR;
  if (ChunkVal->SolidBlockCount != 0) {
    if (!ChunkVal->IsUniform) {
      return;
    }
    BlockId = ChunkVal->UniformBlockId;
  }
  if (State->QueueCount == State->QueueCapacity) {
    int Capacity = (State->QueueCapacity > 0) ? State->QueueCapacity * 2
                                              : UNIFORM_QUEUE_INITIAL;
    QueuedUniform *Grown = (QueuedUniform *)realloc(
        State->Queue, (size_t)Capacity * sizeof(QueuedUniform));
    if (Grown == NULL) {
      State->Failed++;
      return;
    }
    State->Queue = Grown;
    State->QueueCapacity = Capacity;
  }
  QueuedUniform *Entry = &State->Queue[State->QueueCount++];
  Entry->ChunkX = ChunkVal->ChunkX;
  Entry->ChunkY = ChunkVal->ChunkY;
  Entry->ChunkZ = ChunkVal->ChunkZ;
  Entry->BlockId = BlockId;
  memcpy(Entry->BiomeMap, ChunkVal->BiomeMap, sizeof(Entry->BiomeMap));
}

void LodIngestFlush(bool WorldBusy) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled ||
      (State->BatchCount == 0 && State->QueueCount == 0 &&
       State->Store.PendingCount == 0 && State->Store.HotLive == 0)) {
    return;
  }
  PROFILE_BEGIN(IngestStart);
  // One budget for the whole flush: the level-1 writes below are never
  // deferred (order and memory), so propagation gets what they leave.
  double Deadline = OsGetTimeSeconds() + (WorldBusy ? FLUSH_BUDGET_BUSY_SECONDS
                                                    : FLUSH_BUDGET_IDLE_SECONDS);
  // The frame's mesh uploads first, then the chunks the mesher resolved
  // without a job, which are the newer state of any chunk in both.
  WriteBatch(State);
  for (int Idx = 0; Idx < State->QueueCount; Idx++) {
    const QueuedUniform *Entry = &State->Queue[Idx];
    int Slot =
        ReserveBatchSlot(State, Entry->ChunkX, Entry->ChunkY, Entry->ChunkZ);
    LodDownsampleUniformChunk(Entry->BlockId, Entry->BiomeMap,
                              &State->BatchPatches[Slot]);
  }
  State->UniformChunks += (uint64_t)State->QueueCount;
  State->QueueCount = 0;
  WriteBatch(State);

  // Propagation first, at least one batch per frame so the backlog always
  // shrinks; compaction only with the time left, since a section compacted
  // while writes still reach it would just turn hot again.
  if (State->Store.PendingCount > 0) {
    do {
      if (!LodStoreFlushSome(&State->Store, FLUSH_BATCH)) {
        State->Failed++;
      }
    } while (State->Store.PendingCount > 0 && OsGetTimeSeconds() < Deadline);
  }
  while (State->Store.PendingCount == 0 && State->Store.HotLive > 0 &&
         OsGetTimeSeconds() < Deadline) {
    if (!LodStoreCompactSome(&State->Store, FLUSH_BATCH)) {
      State->Failed++;
      break;
    }
  }
  if (State->Store.PendingCount == 0 && State->Store.HotLive == 0) {
    LodStoreTrimPool(&State->Store, IDLE_POOL_KEEP);
  }
  PROFILE_END(IngestStart, PROFILE_LOD_INGEST);
}

LodWriteResult LodIngestWriteSynthetic(int Level, int X, int Y, int Z,
                                       LodSection *Encoded, uint64_t PresentCells) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return LOD_WRITE_OUT_OF_RANGE;
  }
  return LodStoreWriteSynthetic(&State->Store, Level, X, Y, Z, Encoded,
                                PresentCells);
}

LodWriteResult LodIngestWriteCached(int Level, int X, int Y, int Z,
                                    LodSection *Encoded, uint64_t PresentCells,
                                    uint64_t IngestedCells, bool GeneratedColumn) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return LOD_WRITE_OUT_OF_RANGE;
  }
  return LodStoreWriteCached(&State->Store, Level, X, Y, Z, Encoded, PresentCells,
                             IngestedCells, GeneratedColumn);
}

void LodIngestMarkGenerated(int Level, int X, int Y, int Z) {
  LodIngestState *State = GetIngestState();
  if (State->Enabled) {
    LodStoreMarkGenerated(&State->Store, Level, X, Y, Z);
  }
}

void LodIngestSetEvictHook(LodEvictHook Hook, void *User) {
  LodIngestState *State = GetIngestState();
  if (State->Enabled) {
    LodStoreSetEvictHook(&State->Store, Hook, User);
  }
}

void LodIngestFlushAll(void) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return;
  }
  LodIngestFlush(false);
  if (!LodStoreFlush(&State->Store)) {
    State->Failed++;
  }
}

void LodIngestSetView(int LodDistance, int RefineFactor) {
  LodIngestState *State = GetIngestState();
  if (!State->Enabled ||
      (LodDistance == State->LodDistance && RefineFactor == State->RefineFactor)) {
    return;
  }
  State->LodDistance = LodDistance;
  State->RefineFactor = RefineFactor;
  State->ViewChanged = true;
}

LodStore *LodIngestMutableStore(void) {
  LodIngestState *State = GetIngestState();
  return State->Enabled ? &State->Store : NULL;
}

bool LodIngestColumnInRange(int Level, int X, int Z) {
  const LodIngestState *State = GetIngestState();
  return State->Enabled && LodStoreInRange(&State->Store, Level, X, 0, Z);
}

bool LodIngestIdle(void) {
  const LodIngestState *State = GetIngestState();
  return !State->Enabled ||
         (State->BatchCount == 0 && State->QueueCount == 0 &&
          State->Store.PendingCount == 0 && State->Store.HotLive == 0);
}

int LodIngestPendingCount(void) {
  const LodIngestState *State = GetIngestState();
  return State->Enabled ? State->BatchCount + State->QueueCount +
                              State->Store.PendingCount + State->Store.HotLive
                        : 0;
}

void LodIngestGetStats(LodIngestStats *Out) {
  const LodIngestState *State = GetIngestState();
  *Out = (LodIngestStats){0};
  Out->Enabled = State->Enabled;
  if (!State->Enabled) {
    return;
  }
  LodStoreGetStats(&State->Store, &Out->Store);
  Out->IngestedChunks = State->IngestedChunks;
  Out->UniformChunks = State->UniformChunks;
  Out->OutOfRange = State->OutOfRange;
  Out->Failed = State->Failed;
  Out->TotalBytes = LodIngestBytes();
  Out->BufferBytes = Out->TotalBytes - Out->Store.TotalBytes;
}

uint64_t LodIngestContentHash(void) {
  const LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return 0;
  }
  uint64_t Hash = 0;
  for (int Level = 1; Level <= LOD_MAX_LEVEL; Level++) {
    Hash = (Hash << (unsigned)HASH_COMBINE_SHIFT) ^
           (Hash >> (unsigned)HASH_COMBINE_SHIFT) ^
           LodStoreLevelHash(&State->Store, Level);
  }
  return Hash;
}

const LodStore *LodIngestStore(void) {
  const LodIngestState *State = GetIngestState();
  return State->Enabled ? &State->Store : NULL;
}

int LodIngestSectionCount(void) {
  const LodIngestState *State = GetIngestState();
  return State->Enabled ? State->Store.Count : 0;
}

size_t LodIngestBytes(void) {
  const LodIngestState *State = GetIngestState();
  if (!State->Enabled) {
    return 0U;
  }
  return LodStoreBytes(&State->Store) +
         ((sizeof(LodPatch8) + sizeof(LodChunkWrite)) * (size_t)BATCH_CAPACITY) +
         ((size_t)State->QueueCapacity * sizeof(QueuedUniform));
}

uint64_t LodIngestChunkCount(void) { return GetIngestState()->IngestedChunks; }
