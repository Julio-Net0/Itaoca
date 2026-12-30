#include "render/lod_renderer.h"

#include "core/log.h"
#include "core/profiler.h"
#include "platform/os_time.h"
#include "render/lod_plants.h"
#include "render/renderer.h"
#include "render/voxel_mesher.h"
#include "world/chunk_worker.h"
#include "world/lod/lod_fill.h"
#include "world/lod/lod_ingest.h"
#include "world/lod/lod_quality.h"
#include "world/lod/lod_store.h"
#include "world/terrain_shape.h"
#include "world/worldgen_strata.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
  COVERAGE_SPAN = RENDER_LOD_COVERAGE_SPAN,
  COVERAGE_MASK = RENDER_LOD_COVERAGE_SPAN - 1,
  COVERAGE_WORDS = RENDER_LOD_COVERAGE_WORDS,
  COVERAGE_BIAS = RENDER_LOD_COVERAGE_LAYER_BIAS,
  COVERAGE_LAYERS = RENDER_LOD_COVERAGE_LAYERS,
  WORD_BITS = 32,
  // Coverage is consulted only this close to the camera, in chunks: the GPU
  // side does the same, which keeps the toroidal grid unambiguous.
  COVERAGE_RANGE = 255,
  // Covered columns are also counted per cell of CELL_COLUMNS^2 columns, so a
  // far section's footprint is resolved per cell instead of per column.
  CELL_SHIFT = 4,
  CELL_COLUMNS = 1 << CELL_SHIFT,
  CELL_FULL = CELL_COLUMNS * CELL_COLUMNS,
  CELL_SPAN = RENDER_LOD_COVERAGE_SPAN >> CELL_SHIFT,
  CELL_MASK = CELL_SPAN - 1,
  // Per-column flags: the column counts as 1:1 (see RefreshColumn), and its top
  // terrain chunk left while chunks under it stay.
  COLUMN_READY = 1,
  COLUMN_STRIPPED = 2,
  CACHE_INITIAL = 4096,
  MAX_DRAWS = 65536,
  // Section mesh jobs in flight at most (see the mesh jobs below): about
  // 19 KB of prepared input each.
  MESH_JOB_SLOTS = 128,
  JOB_FREE = 0,
  JOB_QUEUED = 1,
  JOB_READY = 2,
  // Eviction rounds allowed for one selection anchor (camera chunk, store and
  // coverage unchanged) while sections starve; past them the starved wait
  // for the anchor to change, so a full arena can never loop.
  MAX_EVICTION_ROUNDS = 4,
  // A round frees this many times the starved section's vertices, the slack
  // covering pages the freed meshes leave scattered.
  EVICTION_SLACK = 2,
  // Cached meshes not drawn for this many frames, or whose section is gone,
  // are freed; the cache is swept every EVICT_INTERVAL frames.
  EVICT_INTERVAL = 64,
  EVICT_AGE = 600,
  OCTANTS = 8,
  CELLS_PER_OCTANT_AXIS = 2,
  SLOT_EMPTY = 0,
  SLOT_TOMBSTONE = -1,
  LOAD_NUMERATOR = 3,
  LOAD_DENOMINATOR = 4,
  // Runs kept free for a section's translucent faces (one per direction) and
  // for cutout faces, which LOD sections never hold but would get one run.
  TRANSLUCENT_RUN_RESERVE = 6,
  CUTOUT_RUN_RESERVE = 1,
  // The packed vertex's face normal (see ChunkVertex).
  VERTEX_NORMAL_SHIFT = 27,
  VERTEX_NORMAL_MASK = 7,
  HALF_SECTION = LOD_SECTION_SIZE / 2,
  // Sections the selection walk reaches (selected or refined), kept to find
  // where neighbouring regions are drawn at different levels.
  WALK_SET_INITIAL = 65536,
  WALK_LEVEL_SHIFT = 61,
  WALK_Y_SHIFT = 52,
  WALK_X_SHIFT = 27,
  WALK_Z_SHIFT = 2,
  WALK_Y_BITS = 9,
  WALK_XZ_BITS = 25,
  WALK_KIND_MASK = 3,
  // Above this walked section count, consecutive streaming updates without a
  // camera chunk crossing pace full octree re-walks while continuing to collect
  // and submit mesh jobs every frame.
  WALK_PACE_THRESHOLD = 4096,
  WALK_PACE_FRAMES = 6,
  // Skirted border halo ahead of the 1:1 rim on level 1 (pre-warms skirts
  // before 1:1 coverage steps into the adjacent section) and inner-rim margin
  // for prefetching hidden level-1 sections before columns leave 1:1.
  BESIDE_COVERAGE_MARGIN = 2,
  INNER_RIM_MARGIN = 2,
  DEFERRED_FREE_CAPACITY = MESH_JOB_SLOTS * (WALK_PACE_FRAMES + 2)
};

typedef enum { WALK_NONE = 0, WALK_SELECTED, WALK_REFINED } WalkKind;

#define WALK_KEY_MASK (~UINT64_C(3))

// Main-thread time a pass spends taking finished mesh jobs into the arena and
// preparing sections for new ones, together; each step always allows one, so
// every pass makes progress.
#define MESH_BUDGET_SECONDS 0.002
#define CULL_STATS_INTERVAL 0.5
// Blocks are centred on integers, so a box of blocks starts half a block low.
#define BLOCK_CENTRE_OFFSET 0.5F
// Margin subtracted from the 1:1 far clip plane when checking whether a covered
// section can still cross it: absorbs rounding the camera to its chunk centre.
#define NEAR_FAR_SELECT_MARGIN 32.0F
// Around the 1:1 hand-off sphere a section refines while it is within this
// many of its own widths of the sphere, whatever the quality: level 1 meets
// the 1:1 cut and each coarser level starts twice as far out, until the
// quality's own choice is finer again. A coarse level right at the cut
// shows as a step along it, worse the lower the quality.
#define HAND_OFF_REFINE 2.0F
// Depth below the sea surface, and below the camera, past which terrain seen
// through water is fully dark; the hand-off band ignores ocean floor deeper
// than both. Margin under the shape's lowest Base for the 3D noise.
#define HAND_OFF_VISIBLE_WATER_DEPTH 64.0F
#define HAND_OFF_FLOOR_MARGIN 16.0F
#define CACHE_HASH_X 0x9E3779B97F4A7C15ULL
#define CACHE_HASH_Y 0xC2B2AE3D27D4EB4FULL
#define CACHE_HASH_Z 0x165667B19E3779F9ULL
#define CACHE_HASH_LEVEL 0x27D4EB2F165667C5ULL
#define CACHE_HASH_SHIFT 29U

// Lowest terrain the hand-off band is measured for: the ocean floor, no
// deeper than the worldgen shape allows, and only as deep as it can be seen
// through water from the sea surface or from the camera. Deeper ground is
// hidden under the 1:1 area or seen only through caves.
static float HandOffTerrainFloor(float CameraY) {
  float Visible = fminf((float)SEA_LEVEL, CameraY) - HAND_OFF_VISIBLE_WATER_DEPTH;
  return fmaxf(GetShapeFloorBound() - HAND_OFF_FLOOR_MARGIN, Visible);
}

typedef enum {
  COVERAGE_NONE = 0,
  COVERAGE_PARTIAL,
  COVERAGE_FULL
} SectionCoverage;

typedef struct {
  int32_t X;
  int32_t Y;
  int32_t Z;
  // 1..LOD_MAX_LEVEL when used, SLOT_EMPTY or SLOT_TOMBSTONE otherwise.
  int32_t Level;
  uint32_t Revision;
  RenderLodMesh Mesh;
  int VertexCount;
  uint32_t LastFrame;
  // Squared distance from the camera's chunk centre at the last selection.
  float DistSq;
  // A neighbour changed since the mesh was built: its border faces may be off.
  bool Stale;
  // The mesh carries skirts: only border draws use them, so only their
  // sections pay for them.
  bool Skirted;
  // Kept only to stand in for its children (see SelectSection), not drawn:
  // the first to go when the arena is full.
  bool Retained;
  // The mesh holds see-through faces, which the blended pass draws.
  bool Blended;
  // A mesh was built, possibly empty; an entry made for a section whose
  // first job is still running holds none.
  bool Built;
  // The mesh job running for the section, or -1.
  int16_t Job;
} CacheEntry;

// A section mesh is made in three steps on two kinds of thread, like a chunk
// mesh (see renderer.c):
//   main   claim a slot, prepare the section's input from the store, queue it
//   worker mesh the input in the worker's mesher scratch, copy the vertices out
//   main   build the face runs, upload them, update the cache entry
// Only the main thread ever reads the store: a worker reads its slot's input
// and nothing else. The stage hands a slot between the threads.
typedef struct {
  atomic_int Stage;
  int32_t Level;
  int32_t X;
  int32_t Y;
  int32_t Z;
  // The section's revision the input was prepared from.
  uint32_t Revision;
  float DistSq;
  bool Border;
  bool Prefetch;
  VoxelLodPlace Place;
  VoxelLodInput Input;
  // Written by the worker: the opaque and translucent vertices, one after the
  // other, and where the opaque target's transition walls are.
  ChunkVertex *Vertices;
  int Count;
  int OpaqueCount;
  int WallStart;
  int WallQuads[RENDER_LOD_WALL_SIDES];
  // No memory for the vertices: the section is queued again.
  bool Failed;
} LodMeshJob;

// A selected section whose mesh is missing or out of date, queued so the
// nearest are meshed first.
typedef struct {
  const LodSection *Section;
  CacheEntry *Entry;
  int32_t Level;
  int32_t X;
  int32_t Y;
  int32_t Z;
  float DistSq;
  // Position in the selection walk, which orders the draw list.
  uint32_t Key;
  bool Border;
  // Wall sides whose neighbour region is drawn at another level (see
  // TransitionWalls).
  uint8_t WallSides;
  // Queued only to be meshed: a child its parent stands in for (see
  // ChildrenMeshed).
  bool Prefetch;
  // Drawn with the mesh it has, current or not, in place of its children.
  bool StandIn;
  // A refined section's kept mesh brought up to date with its content, with
  // whatever meshing time the frame has left, so it can stand in.
  bool Refresh;
} PendingMesh;

// A draw with its position in the selection walk and, for a mesh with
// see-through faces, its squared distance from the camera's chunk centre.
typedef struct {
  uint32_t Key;
  float BlendDistSq;
  bool Blended;
  RenderLodDraw Draw;
} KeyedDraw;

// A draw of the blended pass and its squared distance from the camera.
typedef struct {
  float DistSq;
  int Index;
} BlendDraw;

typedef struct {
  // One bit per chunk drawn 1:1 with terrain, and per chunk the world created
  // that has not resolved yet; see RefreshColumn.
  uint32_t *Coverage;
  uint32_t *Pending;
  uint8_t *ColumnFlags;
  uint16_t *CellCounts;
  uint8_t *ColumnDirty;
  int *DirtyColumns;
  // Per-column stamp written by the latest full selection walk: (Frame << 1)
  // when every section covering the column is skirted Border or strictly past
  // the 1:1 far plane, and (Frame << 1) | 1 when any near Opaque, hidden,
  // unskirted or stand-in section touches it.
  uint32_t *BorderStamp;
  RenderLodMesh *DeferredFrees;
  int DeferredFreeCount;
  CacheEntry *Cache;
  LodMeshJob *Jobs;
  // Main thread: a section decoded while its input is prepared.
  LodVoxel *Decoded;
  RenderLodDraw *Draws;
  KeyedDraw *OpaqueKeyed;
  KeyedDraw *BorderKeyed;
  BlendDraw *BlendDraws;
  // Draws with see-through faces, far to near (see AssembleDraws).
  int *BlendOrder;
  int BlendCount;
  PendingMesh *PendingMeshes;
  int PendingCount;
  int PendingCursor;
  // The selection walk's sections, in walk order, and the packed set of every
  // section it selected or refined (key in bits 2..63, WalkKind in bits 0..1).
  PendingMesh *Walked;
  uint64_t *WalkSlots;
  int WalkCapacity;
  int WalkCount;
  int LastWalkCount;
  int FramesSinceWalk;
  uint64_t OctantMasks[OCTANTS];
  int64_t EvictedForRoom;
  uint64_t JournalRead;
  LodRenderStats Stats;

  int DirtyCount;
  int Capacity;
  int Count;
  int Tombstones;
  // Mesh jobs queued or finished and not yet taken back, and the slot the
  // next search for a free one starts at.
  int JobsInFlight;
  int NextJob;
  // A finished job found the arena full: the finished ones wait for room
  // like the starved sections, without holding back the idle state.
  bool JobsBlocked;
  // The arena generation when sections last starved: they are retried only
  // once it moves (space freed or the arena grown), not every frame.
  uint32_t StarvedGeneration;
  int EvictionRounds;
  // Counts selection passes, not frames: a pass reruns only when its inputs
  // changed (see LodRendererDraw), and mesh ages are measured in passes.
  uint32_t Frame;
  int SelectChunkX;
  int SelectChunkY;
  int SelectChunkZ;
  // Bumped by every selection pass, so the backend re-sends the list only
  // when it changed.
  uint32_t ListRevision;
  int OpaqueCount;
  int BorderCount;

  bool Enabled;
  bool DrawOn;
  // A section is refined while the camera is closer than this many of its
  // own widths, across the ground and above the terrain (see CameraIsNear,
  // lod_quality.h): medium's 8 is about two screen pixels per voxel at
  // 1280x720 and 90 degrees, low's 4 about four, high's 16 about one; a
  // camera raised over lower terrain only makes them smaller.
  int RefineFactor;
  // Out of eviction rounds for this anchor: starved sections wait for it to
  // change instead of retrying on every freed page.
  bool StarvedParked;
  bool HasSelection;
  // The last pass meshed children stood in for: the next pass refines them.
  bool PrefetchOwed;
  // Kept meshes still to refresh; they never hold back the idle state.
  bool RefreshOwed;
  // Updates arrived since the last full selection walk while walks were paced.
  bool WalkDeferred;
} LodRendererState;

typedef struct {
  const LodStore *Store;
  Vec3 Camera;
  // The top face of the highest block the world generates (see CameraIsNear).
  float TerrainTop;
  // Horizontal radii at which the 1:1 hand-off sphere meets the terrain's
  // height range (see NearHandOff); both zero while the LOD is not drawn.
  float HandOffInner;
  float HandOffOuter;
  float RefineFactor;
  int CameraChunkX;
  int CameraChunkZ;
  int CovMinX;
  int CovMaxX;
  int CovMinZ;
  int CovMaxZ;
  bool HasCoverage;
  int Meshed;
  int OpaqueCount;
  int BorderCount;
  // Counts after ResolveWalk (strictly Key-ordered); entries past these came
  // from SubmitQueued and are merged in O(N) instead of sorting the whole list.
  int OpaqueWalkEnd;
  int BorderWalkEnd;
  int Waiting;
  int Starved;
  int Selected;
  int HeldCoarse;
  int PendingCount;
  int NextPending;
  int WalkedCount;
  // Sections selected so far: the walk position the next one takes.
  uint32_t WalkIndex;
  // Nearest starved section's squared distance, or negative when none.
  float NearestStarved;
  // Vertices of the first section the arena could not hold.
  int StarvedVertices;
  // End of the pass's meshing time (MESH_BUDGET_SECONDS).
  double MeshDeadline;
  // Jobs queued this pass, and prefetched children taken in.
  int Submitted;
  int PrefetchMeshed;
  int RefreshWaiting;
  bool ArenaFull;
} SelectContext;

static LodRendererState *GetLodRendererState(void) {
  static LodRendererState State;
  return &State;
}

bool LodRendererEnabled(void) { return GetLodRendererState()->Enabled; }

// Only once no worker can still run a job (after CloseChunkWorker).
static void FreeRendererState(LodRendererState *State) {
  if (State->Jobs != NULL) {
    for (int Slot = 0; Slot < MESH_JOB_SLOTS; Slot++) {
      free(State->Jobs[Slot].Vertices);
    }
  }
  free(State->Coverage);
  free(State->Pending);
  free(State->ColumnFlags);
  free(State->CellCounts);
  free(State->ColumnDirty);
  free(State->DirtyColumns);
  free(State->BorderStamp);
  free(State->DeferredFrees);
  free(State->Cache);
  free(State->Jobs);
  free(State->Decoded);
  free(State->Draws);
  free(State->OpaqueKeyed);
  free(State->BorderKeyed);
  free(State->BlendDraws);
  free(State->BlendOrder);
  free(State->PendingMeshes);
  free(State->Walked);
  free(State->WalkSlots);
  *State = (LodRendererState){0};
}

static uint64_t OctantCells(int Octant) {
  uint64_t Mask = 0;
  int Ox = (Octant & 1) * CELLS_PER_OCTANT_AXIS;
  int Oy = ((Octant >> 1) & 1) * CELLS_PER_OCTANT_AXIS;
  int Oz = ((Octant >> 2) & 1) * CELLS_PER_OCTANT_AXIS;
  for (int Cell = 0; Cell < OCTANTS; Cell++) {
    Mask |= LodCellBit(Ox + (Cell & 1), Oy + ((Cell >> 1) & 1),
                       Oz + ((Cell >> 2) & 1));
  }
  return Mask;
}

void LodRendererInit(void) {
  LodRendererState *State = GetLodRendererState();
  *State = (LodRendererState){0};
  if (!RenderLodActive() || !LodIngestEnabled()) {
    return;
  }
  LodPlantsInit();
  size_t Columns = (size_t)COVERAGE_SPAN * COVERAGE_SPAN;
  State->Coverage = (uint32_t *)calloc(Columns * COVERAGE_WORDS, sizeof(uint32_t));
  State->Pending = (uint32_t *)calloc(Columns * COVERAGE_WORDS, sizeof(uint32_t));
  State->ColumnFlags = (uint8_t *)calloc(Columns, sizeof(uint8_t));
  State->CellCounts = (uint16_t *)calloc((size_t)CELL_SPAN * CELL_SPAN, sizeof(uint16_t));
  State->ColumnDirty = (uint8_t *)calloc(Columns, sizeof(uint8_t));
  State->DirtyColumns = (int *)malloc(Columns * sizeof(int));
  State->BorderStamp = (uint32_t *)calloc(Columns, sizeof(uint32_t));
  State->DeferredFrees =
      (RenderLodMesh *)malloc(sizeof(RenderLodMesh) * DEFERRED_FREE_CAPACITY);
  State->Cache = (CacheEntry *)calloc(CACHE_INITIAL, sizeof(CacheEntry));
  State->Jobs = (LodMeshJob *)calloc(MESH_JOB_SLOTS, sizeof(LodMeshJob));
  State->Decoded = (LodVoxel *)malloc(sizeof(LodVoxel) * LOD_SECTION_VOLUME);
  State->Draws = (RenderLodDraw *)malloc(sizeof(RenderLodDraw) * MAX_DRAWS);
  State->OpaqueKeyed = (KeyedDraw *)malloc(sizeof(KeyedDraw) * MAX_DRAWS);
  State->BorderKeyed = (KeyedDraw *)malloc(sizeof(KeyedDraw) * MAX_DRAWS);
  State->BlendDraws = (BlendDraw *)malloc(sizeof(BlendDraw) * MAX_DRAWS);
  State->BlendOrder = (int *)malloc(sizeof(int) * MAX_DRAWS);
  State->PendingMeshes = (PendingMesh *)malloc(sizeof(PendingMesh) * MAX_DRAWS);
  State->Walked = (PendingMesh *)malloc(sizeof(PendingMesh) * MAX_DRAWS);
  State->WalkSlots = (uint64_t *)calloc(WALK_SET_INITIAL, sizeof(uint64_t));
  State->WalkCapacity = WALK_SET_INITIAL;
  if (State->Coverage == NULL || State->Pending == NULL ||
      State->ColumnFlags == NULL || State->CellCounts == NULL ||
      State->Walked == NULL || State->WalkSlots == NULL ||
      State->ColumnDirty == NULL || State->DirtyColumns == NULL ||
      State->BorderStamp == NULL || State->DeferredFrees == NULL ||
      State->Cache == NULL || State->Jobs == NULL || State->Decoded == NULL ||
      State->Draws == NULL || State->OpaqueKeyed == NULL || State->BorderKeyed == NULL ||
      State->BlendDraws == NULL || State->BlendOrder == NULL ||
      State->PendingMeshes == NULL) {
    FreeRendererState(State);
    LogWarn("LOD: could not allocate the LOD renderer; LOD stays undrawn");
    return;
  }
  for (int Slot = 0; Slot < MESH_JOB_SLOTS; Slot++) {
    atomic_init(&State->Jobs[Slot].Stage, JOB_FREE);
  }
  for (int Octant = 0; Octant < OCTANTS; Octant++) {
    State->OctantMasks[Octant] = OctantCells(Octant);
  }
  State->Capacity = CACHE_INITIAL;
  State->Enabled = true;
  State->RefineFactor = LodQualityRefineFactor(LOD_QUALITY_MEDIUM);
  State->DrawOn = true;
}

static void ResetSelectionState(LodRendererState *State) {
  State->HasSelection = false;
  State->PendingCount = 0;
  State->PendingCursor = 0;
  State->FramesSinceWalk = 0;
  State->WalkDeferred = false;
}

void LodRendererSetDrawOn(bool On) {
  LodRendererState *State = GetLodRendererState();
  if (!State->Enabled || State->DrawOn == On) {
    return;
  }
  State->DrawOn = On;
  ResetSelectionState(State);
  State->Stats = (LodRenderStats){0};
}

void LodRendererSetRefineFactor(int Factor) {
  LodRendererState *State = GetLodRendererState();
  if (!State->Enabled || Factor < 1 || State->RefineFactor == Factor) {
    return;
  }
  State->RefineFactor = Factor;
  // Meshes stay cached; only the walk is redone, at the next draw.
  ResetSelectionState(State);
}

int LodRendererRefineFactor(void) { return GetLodRendererState()->RefineFactor; }

bool LodRendererDrawOn(void) {
  const LodRendererState *State = GetLodRendererState();
  return State->Enabled && State->DrawOn;
}

static void FlushDeferredFrees(LodRendererState *State) {
  for (int Idx = 0; Idx < State->DeferredFreeCount; Idx++) {
    RenderLodFreeMesh(State->DeferredFrees[Idx]);
  }
  State->DeferredFreeCount = 0;
}

void LodRendererShutdown(void) {
  LodRendererState *State = GetLodRendererState();
  if (State->Enabled) {
    FlushDeferredFrees(State);
    for (int Idx = 0; Idx < State->Capacity; Idx++) {
      if (State->Cache[Idx].Level > 0) {
        RenderLodFreeMesh(State->Cache[Idx].Mesh);
      }
    }
  }
  FreeRendererState(State);
}

// --- coverage ------------------------------------------------------------------

static int ColumnIndex(int ChunkX, int ChunkZ) {
  return ((ChunkZ & COVERAGE_MASK) * COVERAGE_SPAN) + (ChunkX & COVERAGE_MASK);
}

static int CellIndex(int ChunkX, int ChunkZ) {
  return (((ChunkZ >> CELL_SHIFT) & CELL_MASK) * CELL_SPAN) +
         ((ChunkX >> CELL_SHIFT) & CELL_MASK);
}

static bool ColumnCovered(const LodRendererState *State, int Column) {
  return (State->ColumnFlags[Column] & COLUMN_READY) != 0U;
}

static uint32_t *ColumnWords(uint32_t *Bits, int Column) {
  return &Bits[(size_t)Column * COVERAGE_WORDS];
}

static bool AnyWord(const uint32_t *Words) {
  return (Words[0] | Words[1] | Words[2] | Words[3]) != 0U;
}

// Whether any bit above Layer is set.
static bool AnyAbove(const uint32_t *Words, int Layer) {
  int Word = Layer / WORD_BITS;
  unsigned Shift = ((unsigned)Layer % WORD_BITS) + 1U;
  uint32_t Higher = (Shift < (unsigned)WORD_BITS) ? (Words[Word] >> Shift) : 0U;
  for (int Next = Word + 1; Next < COVERAGE_WORDS; Next++) {
    Higher |= Words[Next];
  }
  return Higher != 0U;
}

static void SetBit(uint32_t *Words, int Layer, bool On) {
  uint32_t Bit = 1U << ((unsigned)Layer % WORD_BITS);
  if (On) {
    Words[Layer / WORD_BITS] |= Bit;
  } else {
    Words[Layer / WORD_BITS] &= ~Bit;
  }
}

static bool BitSet(const uint32_t *Words, int Layer) {
  return ((Words[Layer / WORD_BITS] >> ((unsigned)Layer % WORD_BITS)) & 1U) != 0U;
}

// A column hands its place over to the 1:1 chunks only once it is whole: it
// holds terrain and every chunk the world created in it has resolved. Cutting
// the LOD at the first resolved chunk (buried rock resolves at once, the
// surface waits for its neighbours and the workers) left the column hollow,
// sky showing through, for as long as the surface took. Once ready it stays
// so while chunks are added (a raised band, the vertical window moving), and
// it gives up only when its terrain empties or its top terrain chunk leaves:
// a column leaving the load volume loses its chunks over several frames, in
// any order, and the LOD has to be back before the surface is gone.
static void RefreshColumn(LodRendererState *State, int Column, int ChunkX,
                          int ChunkZ) {
  uint8_t Flags = State->ColumnFlags[Column];
  uint8_t Updated = Flags;
  if (!AnyWord(ColumnWords(State->Coverage, Column))) {
    Updated = 0U;
  } else if ((Updated & COLUMN_STRIPPED) != 0U) {
    Updated &= (uint8_t)~COLUMN_READY;
  } else if (!AnyWord(ColumnWords(State->Pending, Column))) {
    Updated |= COLUMN_READY;
  }
  State->ColumnFlags[Column] = Updated;
  bool Before = (Flags & COLUMN_READY) != 0U;
  bool After = (Updated & COLUMN_READY) != 0U;
  if (Before == After) {
    return;
  }
  uint16_t *Cell = &State->CellCounts[CellIndex(ChunkX, ChunkZ)];
  *Cell = After ? (uint16_t)(*Cell + 1U) : (uint16_t)(*Cell - 1U);
  if (State->ColumnDirty[Column] == 0U) {
    State->ColumnDirty[Column] = 1U;
    State->DirtyColumns[State->DirtyCount++] = Column;
  }
}

static int CoverageLayer(const LodRendererState *State, int ChunkY) {
  int Layer = ChunkY + COVERAGE_BIAS;
  return (State->Enabled && Layer >= 0 && Layer < COVERAGE_LAYERS) ? Layer : -1;
}

void LodRendererExpectChunk(int ChunkX, int ChunkY, int ChunkZ) {
  LodRendererState *State = GetLodRendererState();
  int Layer = CoverageLayer(State, ChunkY);
  if (Layer < 0) {
    return;
  }
  int Column = ColumnIndex(ChunkX, ChunkZ);
  SetBit(ColumnWords(State->Pending, Column), Layer, true);
  // Coming back into the volume: ready again once the new chunks resolve.
  State->ColumnFlags[Column] &= (uint8_t)~COLUMN_STRIPPED;
  RefreshColumn(State, Column, ChunkX, ChunkZ);
}

void LodRendererSetChunkCovered(int ChunkX, int ChunkY, int ChunkZ, bool Covered) {
  LodRendererState *State = GetLodRendererState();
  int Layer = CoverageLayer(State, ChunkY);
  if (Layer < 0) {
    return;
  }
  int Column = ColumnIndex(ChunkX, ChunkZ);
  SetBit(ColumnWords(State->Pending, Column), Layer, false);
  SetBit(ColumnWords(State->Coverage, Column), Layer, Covered);
  RefreshColumn(State, Column, ChunkX, ChunkZ);
}

void LodRendererForgetChunk(int ChunkX, int ChunkY, int ChunkZ) {
  LodRendererState *State = GetLodRendererState();
  int Layer = CoverageLayer(State, ChunkY);
  if (Layer < 0) {
    return;
  }
  int Column = ColumnIndex(ChunkX, ChunkZ);
  uint32_t *Coverage = ColumnWords(State->Coverage, Column);
  SetBit(ColumnWords(State->Pending, Column), Layer, false);
  if (BitSet(Coverage, Layer)) {
    SetBit(Coverage, Layer, false);
    // Rock under the terrain let go of (the window moving up) leaves the
    // surface above it drawn; the top terrain chunk leaving does not.
    if (!AnyAbove(Coverage, Layer)) {
      State->ColumnFlags[Column] |= COLUMN_STRIPPED;
    }
  }
  RefreshColumn(State, Column, ChunkX, ChunkZ);
}

static bool ColumnBorderSafe(const LodRendererState *State, int Column,
                             uint32_t SafeTag) {
  if (!State->HasSelection || State->BorderStamp[Column] != SafeTag) {
    return false;
  }
  int ColX = Column % COVERAGE_SPAN;
  int ColZ = Column / COVERAGE_SPAN;
  static const int DIRS[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
  for (int Dir = 0; Dir < 4; Dir++) {
    int Nx = (ColX + DIRS[Dir][0]) & COVERAGE_MASK;
    int Nz = (ColZ + DIRS[Dir][1]) & COVERAGE_MASK;
    int Neigh = (Nz * COVERAGE_SPAN) + Nx;
    if (!ColumnCovered(State, Neigh) && State->BorderStamp[Neigh] != SafeTag) {
      return false;
    }
  }
  return true;
}

// True when any column changed. Sets *OutNeedsWalk when a change cannot be
// absorbed safely by the current draw list (a column leaving 1:1 whose LOD
// section may be hidden, or a column entering 1:1 where it or an uncovered
// neighbour is not already covered by a skirted border or far-past section).
static bool FlushCoverage(LodRendererState *State, bool *OutNeedsWalk) {
  static const uint32_t NONE[COVERAGE_WORDS] = {0U, 0U, 0U, 0U};
  bool Changed = State->DirtyCount > 0;
  bool NeedsWalk = false;
  uint32_t SafeTag = State->Frame << 1U;
  for (int Idx = 0; Idx < State->DirtyCount; Idx++) {
    int Column = State->DirtyColumns[Idx];
    State->ColumnDirty[Column] = 0U;
    bool Covered = ColumnCovered(State, Column);
    bool Safe = Covered
                    ? ColumnBorderSafe(State, Column, SafeTag)
                    : (State->HasSelection && State->BorderStamp[Column] == SafeTag);
    if (!Safe) {
      NeedsWalk = true;
    }
    const uint32_t *Words = Covered ? ColumnWords(State->Coverage, Column) : NONE;
    RenderLodSetCoverage(Column % COVERAGE_SPAN, Column / COVERAGE_SPAN, Words);
  }
  State->DirtyCount = 0;
  *OutNeedsWalk = NeedsWalk;
  return Changed;
}

static void InitCoverageBounds(const LodRendererState *State, SelectContext *Ctx) {
  int MinX = Ctx->CameraChunkX - COVERAGE_RANGE;
  int MaxX = Ctx->CameraChunkX + COVERAGE_RANGE;
  int MinZ = Ctx->CameraChunkZ - COVERAGE_RANGE;
  int MaxZ = Ctx->CameraChunkZ + COVERAGE_RANGE;
  int FirstCellX = LodFloorShift(MinX, CELL_SHIFT) * CELL_COLUMNS;
  int FirstCellZ = LodFloorShift(MinZ, CELL_SHIFT) * CELL_COLUMNS;
  bool Any = false;
  int BoundMinX = 0;
  int BoundMaxX = 0;
  int BoundMinZ = 0;
  int BoundMaxZ = 0;
  for (int CellX = FirstCellX; CellX <= MaxX; CellX += CELL_COLUMNS) {
    int Cx0 = (CellX > MinX) ? CellX : MinX;
    int Cx1 = (CellX + CELL_COLUMNS - 1 < MaxX) ? (CellX + CELL_COLUMNS - 1) : MaxX;
    for (int CellZ = FirstCellZ; CellZ <= MaxZ; CellZ += CELL_COLUMNS) {
      if (State->CellCounts[CellIndex(CellX, CellZ)] == 0U) {
        continue;
      }
      int Cz0 = (CellZ > MinZ) ? CellZ : MinZ;
      int Cz1 = (CellZ + CELL_COLUMNS - 1 < MaxZ) ? (CellZ + CELL_COLUMNS - 1) : MaxZ;
      if (!Any) {
        BoundMinX = Cx0;
        BoundMaxX = Cx1;
        BoundMinZ = Cz0;
        BoundMaxZ = Cz1;
        Any = true;
      } else {
        if (Cx0 < BoundMinX) {
          BoundMinX = Cx0;
        }
        if (Cx1 > BoundMaxX) {
          BoundMaxX = Cx1;
        }
        if (Cz0 < BoundMinZ) {
          BoundMinZ = Cz0;
        }
        if (Cz1 > BoundMaxZ) {
          BoundMaxZ = Cz1;
        }
      }
    }
  }
  Ctx->HasCoverage = Any;
  Ctx->CovMinX = BoundMinX;
  Ctx->CovMaxX = BoundMaxX;
  Ctx->CovMinZ = BoundMinZ;
  Ctx->CovMaxZ = BoundMaxZ;
}

// The 1:1 area is a set of chunk columns: a column with any 1:1 chunk belongs
// to it at every height, so the LOD is strictly the far field (see
// lod_border.frag). A section is covered as far as its footprint is.
static SectionCoverage CoverageOf(const LodRendererState *State,
                                  const SelectContext *Ctx, int Level, int X,
                                  int Z) {
  if (!Ctx->HasCoverage) {
    return COVERAGE_NONE;
  }
  int Size = 1 << Level;
  int ChunkX0 = X * Size;
  int ChunkZ0 = Z * Size;
  int ChunkX1 = ChunkX0 + Size - 1;
  int ChunkZ1 = ChunkZ0 + Size - 1;
  if (ChunkX1 < Ctx->CovMinX || ChunkX0 > Ctx->CovMaxX ||
      ChunkZ1 < Ctx->CovMinZ || ChunkZ0 > Ctx->CovMaxZ) {
    return COVERAGE_NONE;
  }
  int FromX = (ChunkX0 > Ctx->CovMinX) ? ChunkX0 : Ctx->CovMinX;
  int ToX = (ChunkX1 < Ctx->CovMaxX) ? ChunkX1 : Ctx->CovMaxX;
  int FromZ = (ChunkZ0 > Ctx->CovMinZ) ? ChunkZ0 : Ctx->CovMinZ;
  int ToZ = (ChunkZ1 < Ctx->CovMaxZ) ? ChunkZ1 : Ctx->CovMaxZ;
  bool Gap = FromX != ChunkX0 || ToX != ChunkX1 || FromZ != ChunkZ0 || ToZ != ChunkZ1;

  // An empty or full cell settles its whole part of the footprint; only mixed
  // cells (the 1:1 area's rim) are read column by column.
  bool Any = false;
  for (int CellX = FromX; CellX <= ToX; CellX = (CellX | (CELL_COLUMNS - 1)) + 1) {
    int EndX = (CellX | (CELL_COLUMNS - 1)) < ToX ? (CellX | (CELL_COLUMNS - 1)) : ToX;
    for (int CellZ = FromZ; CellZ <= ToZ; CellZ = (CellZ | (CELL_COLUMNS - 1)) + 1) {
      int EndZ = (CellZ | (CELL_COLUMNS - 1)) < ToZ ? (CellZ | (CELL_COLUMNS - 1)) : ToZ;
      unsigned Count = State->CellCounts[CellIndex(CellX, CellZ)];
      if (Count == 0U) {
        Gap = true;
      } else if (Count == (unsigned)CELL_FULL) {
        Any = true;
      } else {
        for (int ChunkX = CellX; ChunkX <= EndX; ChunkX++) {
          for (int ChunkZ = CellZ; ChunkZ <= EndZ; ChunkZ++) {
            bool Column = ColumnCovered(State, ColumnIndex(ChunkX, ChunkZ));
            Any = Any || Column;
            Gap = Gap || !Column;
          }
        }
      }
      if (Any && Gap) {
        return COVERAGE_PARTIAL;
      }
    }
  }
  if (!Any) {
    return COVERAGE_NONE;
  }
  return Gap ? COVERAGE_PARTIAL : COVERAGE_FULL;
}

static bool CoveredInRange(const LodRendererState *State, const SelectContext *Ctx,
                           int ChunkX, int ChunkZ) {
  int OffsetX = abs(ChunkX - Ctx->CameraChunkX);
  int OffsetZ = abs(ChunkZ - Ctx->CameraChunkZ);
  if (OffsetX > COVERAGE_RANGE || OffsetZ > COVERAGE_RANGE) {
    return false;
  }
  return ColumnCovered(State, ColumnIndex(ChunkX, ChunkZ));
}

// Whether a section with no 1:1 column of its own lies within its border halo
// of one. Level 1 looks BESIDE_COVERAGE_MARGIN chunks ahead so skirts are
// already meshed before 1:1 coverage steps into the neighbouring column.
static bool BesideCoverage(const LodRendererState *State, const SelectContext *Ctx,
                           int Level, int X, int Z) {
  if (Level > VOXEL_LOD_SKIRT_MAX_LEVEL || !Ctx->HasCoverage) {
    return false;
  }
  int Margin = (Level == 1) ? BESIDE_COVERAGE_MARGIN : 1;
  int Size = 1 << Level;
  int ChunkX0 = X * Size;
  int ChunkZ0 = Z * Size;
  if (ChunkX0 + Size - 1 + Margin < Ctx->CovMinX || ChunkX0 - Margin > Ctx->CovMaxX ||
      ChunkZ0 + Size - 1 + Margin < Ctx->CovMinZ || ChunkZ0 - Margin > Ctx->CovMaxZ) {
    return false;
  }
  for (int Ring = 1; Ring <= Margin; Ring++) {
    for (int Along = 0; Along < Size; Along++) {
      if (CoveredInRange(State, Ctx, ChunkX0 - Ring, ChunkZ0 + Along) ||
          CoveredInRange(State, Ctx, ChunkX0 + Size - 1 + Ring, ChunkZ0 + Along) ||
          CoveredInRange(State, Ctx, ChunkX0 + Along, ChunkZ0 - Ring) ||
          CoveredInRange(State, Ctx, ChunkX0 + Along, ChunkZ0 + Size - 1 + Ring)) {
        return true;
      }
    }
  }
  return false;
}

// Whether a covered section lies within Margin chunks of an uncovered column
// (the inner rim of the 1:1 area). Interior sections whose expanded cell box
// is 100% full reject in a handful of cell-count reads.
static bool BesideUncovered(const LodRendererState *State, const SelectContext *Ctx,
                            int Level, int X, int Z, int Margin) {
  int Size = 1 << Level;
  int ChunkX0 = X * Size;
  int ChunkZ0 = Z * Size;
  int FromX = ChunkX0 - Margin;
  int ToX = ChunkX0 + Size - 1 + Margin;
  int FromZ = ChunkZ0 - Margin;
  int ToZ = ChunkZ0 + Size - 1 + Margin;
  int MinX = Ctx->CameraChunkX - COVERAGE_RANGE;
  int MaxX = Ctx->CameraChunkX + COVERAGE_RANGE;
  int MinZ = Ctx->CameraChunkZ - COVERAGE_RANGE;
  int MaxZ = Ctx->CameraChunkZ + COVERAGE_RANGE;
  if (FromX < MinX || ToX > MaxX || FromZ < MinZ || ToZ > MaxZ) {
    return true;
  }
  bool MixedCell = false;
  for (int CellX = FromX; CellX <= ToX && !MixedCell;
       CellX = (CellX | (CELL_COLUMNS - 1)) + 1) {
    for (int CellZ = FromZ; CellZ <= ToZ; CellZ = (CellZ | (CELL_COLUMNS - 1)) + 1) {
      if (State->CellCounts[CellIndex(CellX, CellZ)] < (unsigned)CELL_FULL) {
        MixedCell = true;
        break;
      }
    }
  }
  if (!MixedCell) {
    return false;
  }
  for (int Ring = 1; Ring <= Margin; Ring++) {
    for (int Along = 0; Along < Size; Along++) {
      if (!CoveredInRange(State, Ctx, ChunkX0 - Ring, ChunkZ0 + Along) ||
          !CoveredInRange(State, Ctx, ChunkX0 + Size - 1 + Ring, ChunkZ0 + Along) ||
          !CoveredInRange(State, Ctx, ChunkX0 + Along, ChunkZ0 - Ring) ||
          !CoveredInRange(State, Ctx, ChunkX0 + Along, ChunkZ0 + Size - 1 + Ring)) {
        return true;
      }
    }
  }
  return !CoveredInRange(State, Ctx, ChunkX0 - 1, ChunkZ0 - 1) ||
         !CoveredInRange(State, Ctx, ChunkX0 + Size, ChunkZ0 - 1) ||
         !CoveredInRange(State, Ctx, ChunkX0 - 1, ChunkZ0 + Size) ||
         !CoveredInRange(State, Ctx, ChunkX0 + Size, ChunkZ0 + Size);
}

// --- mesh cache ------------------------------------------------------------------

static uint64_t CacheHash(int Level, int X, int Y, int Z) {
  uint64_t Hash = ((uint64_t)(uint32_t)X * CACHE_HASH_X) ^
                  ((uint64_t)(uint32_t)Y * CACHE_HASH_Y) ^
                  ((uint64_t)(uint32_t)Z * CACHE_HASH_Z) ^
                  ((uint64_t)(uint32_t)Level * CACHE_HASH_LEVEL);
  return Hash ^ (Hash >> CACHE_HASH_SHIFT);
}

static CacheEntry *CacheFind(LodRendererState *State, int Level, int X, int Y,
                             int Z) {
  unsigned Mask = (unsigned)State->Capacity - 1U;
  unsigned Idx = (unsigned)CacheHash(Level, X, Y, Z) & Mask;
  for (int Probe = 0; Probe < State->Capacity; Probe++) {
    CacheEntry *Entry = &State->Cache[Idx];
    if (Entry->Level == SLOT_EMPTY) {
      return NULL;
    }
    if (Entry->Level == Level && Entry->X == X && Entry->Y == Y && Entry->Z == Z) {
      return Entry;
    }
    Idx = (Idx + 1U) & Mask;
  }
  return NULL;
}

static bool CacheRehash(LodRendererState *State, int Capacity) {
  CacheEntry *Entries = (CacheEntry *)calloc((size_t)Capacity, sizeof(CacheEntry));
  if (Entries == NULL) {
    return false;
  }
  unsigned Mask = (unsigned)Capacity - 1U;
  for (int Idx = 0; Idx < State->Capacity; Idx++) {
    const CacheEntry *Entry = &State->Cache[Idx];
    if (Entry->Level <= 0) {
      continue;
    }
    unsigned Slot =
        (unsigned)CacheHash(Entry->Level, Entry->X, Entry->Y, Entry->Z) & Mask;
    while (Entries[Slot].Level > 0) {
      Slot = (Slot + 1U) & Mask;
    }
    Entries[Slot] = *Entry;
  }
  free(State->Cache);
  State->Cache = Entries;
  State->Capacity = Capacity;
  State->Tombstones = 0;
  return true;
}

static CacheEntry *CacheInsert(LodRendererState *State, int Level, int X, int Y,
                               int Z) {
  int Used = State->Count + State->Tombstones + 1;
  if (Used * LOAD_DENOMINATOR > State->Capacity * LOAD_NUMERATOR) {
    bool Grow = (State->Count + 1) * 2 > State->Capacity;
    if (!CacheRehash(State, Grow ? State->Capacity * 2 : State->Capacity)) {
      return NULL;
    }
  }
  unsigned Mask = (unsigned)State->Capacity - 1U;
  unsigned Idx = (unsigned)CacheHash(Level, X, Y, Z) & Mask;
  while (State->Cache[Idx].Level > 0) {
    Idx = (Idx + 1U) & Mask;
  }
  if (State->Cache[Idx].Level == SLOT_TOMBSTONE) {
    State->Tombstones--;
  }
  State->Cache[Idx] = (CacheEntry){.X = X, .Y = Y, .Z = Z, .Level = Level,
                                   .Mesh = RENDER_LOD_MESH_INVALID, .Job = -1};
  State->Count++;
  return &State->Cache[Idx];
}

static int EvictStale(LodRendererState *State, const LodStore *Store,
                      uint32_t MaxAge, bool DropRetained) {
  int Freed = 0;
  for (int Idx = 0; Idx < State->Capacity; Idx++) {
    CacheEntry *Entry = &State->Cache[Idx];
    if (Entry->Level <= 0) {
      continue;
    }
    bool Gone = LodStoreFind(Store, Entry->Level, Entry->X, Entry->Y, Entry->Z) == NULL;
    if (Gone || State->Frame - Entry->LastFrame > MaxAge ||
        (DropRetained && Entry->Retained)) {
      RenderLodFreeMesh(Entry->Mesh);
      Entry->Level = SLOT_TOMBSTONE;
      State->Count--;
      State->Tombstones++;
      Freed++;
    }
  }
  return Freed;
}

_Static_assert(LOD_MESH_BIOME_MARGIN == VOXEL_LOD_BIOME_MARGIN,
               "the store journals the biome margin the mesher reads");

// A section's mesh reads the 26 same-level sections around it (their faces,
// edges and corners fill its margin), so every change the store journals
// marks for a rebuild the sections whose mesh reads it
// (LodJournalEntry.Around).
// True when the store changed since the last call.
static bool ConsumeJournal(LodRendererState *State, const LodStore *Store) {
  uint64_t Seq = Store->JournalSeq;
  bool Changed = Seq != State->JournalRead;
  if (Seq - State->JournalRead > (uint64_t)LOD_JOURNAL_SIZE) {
    for (int Idx = 0; Idx < State->Capacity; Idx++) {
      State->Cache[Idx].Stale = true;
    }
    State->JournalRead = Seq;
    return Changed;
  }
  for (; State->JournalRead < Seq; State->JournalRead++) {
    const LodJournalEntry *Change =
        &Store->Journal[State->JournalRead & (LOD_JOURNAL_SIZE - 1U)];
    LodStoreKey Key = Change->Key;
    for (int Dx = -1; Dx <= 1; Dx++) {
      for (int Dy = -1; Dy <= 1; Dy++) {
        for (int Dz = -1; Dz <= 1; Dz++) {
          if (((Change->Around >> (unsigned)VoxelLodAround(Dx, Dy, Dz)) & 1U) == 0U) {
            continue;
          }
          CacheEntry *Entry =
              CacheFind(State, Key.Level, Key.X + Dx, Key.Y + Dy, Key.Z + Dz);
          if (Entry != NULL) {
            Entry->Stale = true;
          }
        }
      }
    }
  }
  return Changed;
}

static int QuadGroup(const ChunkVertex *Vertex) {
  int Normal = (int)((Vertex->Word0 >> VERTEX_NORMAL_SHIFT) & VERTEX_NORMAL_MASK);
  return (Normal < RENDER_LOD_AXIS_GROUPS) ? Normal : RENDER_LOD_AXIS_GROUPS;
}

// Splits the quads, in the order the mesher emitted them, into runs of one
// face group (see RenderLodUploadMesh). Past the run limit the rest becomes
// one run of the never-culled group, which only costs culling, not pixels.
static int BuildFaceRuns(const ChunkVertex *Vertices, int Count, RenderLodRun *Runs,
                         int MaxRuns) {
  int RunCount = 0;
  for (int Vertex = 0; Vertex < Count; Vertex += CHUNK_VERTICES_PER_QUAD) {
    int Group = QuadGroup(&Vertices[Vertex]);
    if (RunCount > 0 && (Runs[RunCount - 1].Group == Group || RunCount == MaxRuns)) {
      if (Runs[RunCount - 1].Group != Group) {
        Runs[RunCount - 1].Group = RENDER_LOD_AXIS_GROUPS;
      }
      Runs[RunCount - 1].Quads++;
      continue;
    }
    Runs[RunCount++] = (RenderLodRun){.Group = Group, .Quads = 1};
  }
  return RunCount;
}

// --- mesh jobs ---------------------------------------------------------------------

// Worker: meshes the slot's prepared input and copies the vertices out. One
// mesh: the opaque faces, the transition walls that close the opaque target
// (one run per side, drawn only for the sides a draw names), any cutout
// faces, then the translucent ones, which the LOD draws blended after every
// opaque face.
void LodRendererRunMeshJob(int JobId, int MesherSlot) {
  LodRendererState *State = GetLodRendererState();
  if (State->Jobs == NULL || JobId < 0 || JobId >= MESH_JOB_SLOTS) {
    return;
  }
  PROFILE_BEGIN(JobStart);
  LodMeshJob *Job = &State->Jobs[JobId];
  VoxelMesher *Mesher = RendererWorkerMesher(MesherSlot);
  VoxelMeshLodInput(Mesher, &Job->Input, &Job->Place);
  int Takes[MESH_TARGET_COUNT];
  int Count = 0;
  int OpaqueCount = 0;
  for (int Target = 0; Target < MESH_TARGET_COUNT; Target++) {
    int Take = Mesher->Sets[Target].VCount;
    if (Count + Take > CHUNK_MAX_VERTICES) {
      Take = CHUNK_MAX_VERTICES - Count;
    }
    Takes[Target] = Take;
    Count += Take;
    if (Target < MESH_TARGET_TRANSLUCENT) {
      OpaqueCount = Count;
    }
  }
  Job->Vertices = NULL;
  Job->Failed = false;
  if (Count > 0) {
    Job->Vertices = (ChunkVertex *)malloc(sizeof(ChunkVertex) * (size_t)Count);
    Job->Failed = Job->Vertices == NULL;
  }
  int Offset = 0;
  for (int Target = 0; Target < MESH_TARGET_COUNT && Job->Vertices != NULL; Target++) {
    memcpy(&Job->Vertices[Offset], Mesher->Sets[Target].Vertices,
           sizeof(ChunkVertex) * (size_t)Takes[Target]);
    Offset += Takes[Target];
  }
  Job->Count = Count;
  Job->OpaqueCount = OpaqueCount;
  Job->WallStart = Mesher->LodWallStart;
  for (int Side = 0; Side < RENDER_LOD_WALL_SIDES; Side++) {
    Job->WallQuads[Side] = Mesher->LodWallQuads[Side];
  }
  PROFILE_END(JobStart, PROFILE_LOD_MESH_JOB);
  atomic_store_explicit(&Job->Stage, JOB_READY, memory_order_release);
}

// The job's face runs, uploaded into the arena. Invalid when the arena had no
// room; never called for an empty mesh.
static RenderLodMesh UploadJobMesh(const LodMeshJob *Job) {
  RenderLodRun Runs[RENDER_LOD_MAX_RUNS];
  int WallRuns = 0;
  int WallEnd = Job->WallStart;
  for (int Side = 0; Side < RENDER_LOD_WALL_SIDES; Side++) {
    WallRuns += (Job->WallQuads[Side] > 0) ? 1 : 0;
    WallEnd += Job->WallQuads[Side] * CHUNK_VERTICES_PER_QUAD;
  }
  int Reserve = WallRuns + CUTOUT_RUN_RESERVE +
                ((Job->Count > Job->OpaqueCount) ? TRANSLUCENT_RUN_RESERVE : 0);
  int RunCount = BuildFaceRuns(Job->Vertices, Job->WallStart, Runs,
                               RENDER_LOD_MAX_RUNS - Reserve);
  for (int Side = 0; Side < RENDER_LOD_WALL_SIDES; Side++) {
    if (Job->WallQuads[Side] > 0) {
      Runs[RunCount++] = (RenderLodRun){.Group = RENDER_LOD_WALL_GROUP + Side,
                                        .Quads = Job->WallQuads[Side]};
    }
  }
  if (Job->OpaqueCount > WallEnd) {
    Runs[RunCount++] =
        (RenderLodRun){.Group = RENDER_LOD_AXIS_GROUPS,
                       .Quads = (Job->OpaqueCount - WallEnd) / CHUNK_VERTICES_PER_QUAD};
  }
  int OpaqueRuns = RunCount;
  RunCount += BuildFaceRuns(&Job->Vertices[Job->OpaqueCount], Job->Count - Job->OpaqueCount,
                            &Runs[OpaqueRuns], RENDER_LOD_MAX_RUNS - OpaqueRuns);
  return RenderLodUploadMesh(Job->Vertices, Runs, RunCount, OpaqueRuns);
}

static bool MeshCurrent(const CacheEntry *Entry, const LodSection *Section,
                        bool Skirts) {
  return Entry != NULL && Entry->Built && Entry->Revision == Section->Revision &&
         !Entry->Stale && Entry->Skirted == Skirts &&
         (Entry->Mesh != RENDER_LOD_MESH_INVALID || Entry->VertexCount == 0);
}

// Claims a free slot, prepares the section's input from the store (its
// same-level neighbours fill the margin) and queues it for a worker. False
// when no slot is free or the queue is full.
static bool SubmitMeshJob(LodRendererState *State, SelectContext *Ctx,
                          const PendingMesh *Pending, CacheEntry **InOutEntry) {
  int Slot = -1;
  for (int Probe = 0; Probe < MESH_JOB_SLOTS && Slot < 0; Probe++) {
    int Candidate = (State->NextJob + Probe) % MESH_JOB_SLOTS;
    if (atomic_load_explicit(&State->Jobs[Candidate].Stage, memory_order_relaxed) ==
        JOB_FREE) {
      Slot = Candidate;
    }
  }
  if (Slot < 0) {
    return false;
  }
  CacheEntry *Entry = *InOutEntry;
  if (Entry == NULL) {
    Entry = CacheInsert(State, Pending->Level, Pending->X, Pending->Y, Pending->Z);
    if (Entry == NULL) {
      return false;
    }
    Entry->LastFrame = State->Frame;
    Entry->DistSq = Pending->DistSq;
    *InOutEntry = Entry;
  }
  const LodSection *Around[VOXEL_LOD_AROUND];
  for (int Dx = -1; Dx <= 1; Dx++) {
    for (int Dy = -1; Dy <= 1; Dy++) {
      for (int Dz = -1; Dz <= 1; Dz++) {
        Around[VoxelLodAround(Dx, Dy, Dz)] = LodStoreFind(
            Ctx->Store, Pending->Level, Pending->X + Dx, Pending->Y + Dy, Pending->Z + Dz);
      }
    }
  }
  LodMeshJob *Job = &State->Jobs[Slot];
  Job->Place = (VoxelLodPlace){.Level = Pending->Level, .X = Pending->X,
                               .Y = Pending->Y, .Z = Pending->Z,
                               .Skirts = Pending->Border};
  VoxelPrepareLodSection(&Job->Input, State->Decoded, Pending->Section, &Job->Place,
                         Around);
  Job->Level = Pending->Level;
  Job->X = Pending->X;
  Job->Y = Pending->Y;
  Job->Z = Pending->Z;
  Job->Revision = Pending->Section->Revision;
  Job->DistSq = Pending->DistSq;
  Job->Border = Pending->Border;
  Job->Prefetch = Pending->Prefetch && !Pending->Refresh;
  Job->Vertices = NULL;
  atomic_store_explicit(&Job->Stage, JOB_QUEUED, memory_order_relaxed);
  if (!EnqueueChunkLodMeshJob(Slot)) {
    atomic_store_explicit(&Job->Stage, JOB_FREE, memory_order_relaxed);
    return false;
  }
  // The input holds the neighbours as they are now: a change after this marks
  // the entry stale again.
  Entry->Job = (int16_t)Slot;
  Entry->Stale = false;
  State->JobsInFlight++;
  State->NextJob = (Slot + 1) % MESH_JOB_SLOTS;
  Ctx->Submitted++;
  return true;
}

// Takes finished jobs into their cache entries and the arena, within the
// pass's meshing time. A job whose entry left the cache (or took another job
// since) or whose section left the store is dropped. One whose content changed
// after it was prepared is still taken: the section draws it while its next
// job catches up, as it would any older mesh. A full arena leaves the job
// waiting, finished, for room.
// Discards completed mesh jobs that cannot enter a parked full arena so their
// CPU vertex buffers and job slots do not keep waking selection passes.
static void DropBlockedJobs(LodRendererState *State) {
  for (int Slot = 0; Slot < MESH_JOB_SLOTS; Slot++) {
    LodMeshJob *Job = &State->Jobs[Slot];
    if (atomic_load_explicit(&Job->Stage, memory_order_acquire) != JOB_READY) {
      continue;
    }
    CacheEntry *Entry = CacheFind(State, Job->Level, Job->X, Job->Y, Job->Z);
    if (Entry != NULL && Entry->Job == Slot) {
      Entry->Job = -1;
    }
    free(Job->Vertices);
    Job->Vertices = NULL;
    atomic_store_explicit(&Job->Stage, JOB_FREE, memory_order_relaxed);
    State->JobsInFlight--;
  }
  if (State->JobsInFlight == 0) {
    State->JobsBlocked = false;
  }
}

static void CollectMeshJobs(LodRendererState *State, SelectContext *Ctx,
                            bool DeferFree) {
  PROFILE_BEGIN(CollectStart);
  int Taken = 0;
  State->JobsBlocked = false;
  for (int Slot = 0; Slot < MESH_JOB_SLOTS; Slot++) {
    LodMeshJob *Job = &State->Jobs[Slot];
    if (atomic_load_explicit(&Job->Stage, memory_order_acquire) != JOB_READY) {
      continue;
    }
    if (Taken > 0 && OsGetTimeSeconds() > Ctx->MeshDeadline) {
      break;
    }
    CacheEntry *Entry = CacheFind(State, Job->Level, Job->X, Job->Y, Job->Z);
    bool Owned = Entry != NULL && Entry->Job == Slot;
    bool Resident = LodStoreFind(Ctx->Store, Job->Level, Job->X, Job->Y, Job->Z) != NULL;
    if (Owned && Resident && !Job->Failed) {
      if (DeferFree && Entry->Mesh != RENDER_LOD_MESH_INVALID &&
          State->DeferredFreeCount >= DEFERRED_FREE_CAPACITY) {
        State->FramesSinceWalk = WALK_PACE_FRAMES;
        break;
      }
      RenderLodMesh Mesh = RENDER_LOD_MESH_INVALID;
      if (Job->Count > 0) {
        Mesh = UploadJobMesh(Job);
        if (Mesh == RENDER_LOD_MESH_INVALID) {
          Ctx->ArenaFull = true;
          Ctx->StarvedVertices = Job->Count;
          if (Ctx->NearestStarved < 0.0F || Job->DistSq < Ctx->NearestStarved) {
            Ctx->NearestStarved = Job->DistSq;
          }
          State->JobsBlocked = true;
          break;
        }
      }
      if (DeferFree && Entry->Mesh != RENDER_LOD_MESH_INVALID) {
        State->DeferredFrees[State->DeferredFreeCount++] = Entry->Mesh;
      } else {
        RenderLodFreeMesh(Entry->Mesh);
      }
      Entry->Mesh = Mesh;
      Entry->VertexCount = Job->Count;
      Entry->Revision = Job->Revision;
      Entry->Skirted = Job->Border;
      Entry->Blended = Job->Count > Job->OpaqueCount;
      Entry->Built = true;
      Entry->LastFrame = State->Frame;
      Entry->DistSq = Job->DistSq;
      Ctx->Meshed++;
      if (Job->Prefetch) {
        Ctx->PrefetchMeshed++;
      }
    }
    if (Owned) {
      Entry->Job = -1;
    }
    free(Job->Vertices);
    Job->Vertices = NULL;
    atomic_store_explicit(&Job->Stage, JOB_FREE, memory_order_relaxed);
    State->JobsInFlight--;
    Taken++;
  }
  PROFILE_END(CollectStart, PROFILE_LOD_MESH);
}

// --- walk set ----------------------------------------------------------------------

static uint64_t WalkKey(int Level, int X, int Y, int Z) {
  uint64_t HeightMask = (UINT64_C(1) << WALK_Y_BITS) - UINT64_C(1);
  uint64_t PlaneMask = (UINT64_C(1) << WALK_XZ_BITS) - UINT64_C(1);
  return ((uint64_t)(unsigned)Level << WALK_LEVEL_SHIFT) |
         (((uint64_t)(uint32_t)Y & HeightMask) << WALK_Y_SHIFT) |
         (((uint64_t)(uint32_t)X & PlaneMask) << WALK_X_SHIFT) |
         (((uint64_t)(uint32_t)Z & PlaneMask) << WALK_Z_SHIFT);
}

static unsigned WalkSlot(uint64_t Key, int Capacity) {
  return (unsigned)((Key * CACHE_HASH_X) >> CACHE_HASH_SHIFT) &
         ((unsigned)Capacity - 1U);
}

static void WalkReset(LodRendererState *State) {
  memset(State->WalkSlots, 0, sizeof(uint64_t) * (size_t)State->WalkCapacity);
  State->WalkCount = 0;
}

static WalkKind WalkFind(const LodRendererState *State, int Level, int X, int Y,
                         int Z) {
  uint64_t Key = WalkKey(Level, X, Y, Z);
  unsigned Mask = (unsigned)State->WalkCapacity - 1U;
  for (unsigned Idx = WalkSlot(Key, State->WalkCapacity);; Idx = (Idx + 1U) & Mask) {
    uint64_t Entry = State->WalkSlots[Idx];
    if (Entry == 0U) {
      return WALK_NONE;
    }
    if ((Entry & WALK_KEY_MASK) == Key) {
      return (WalkKind)(Entry & (uint64_t)WALK_KIND_MASK);
    }
  }
}

static void WalkPlace(uint64_t *Slots, int Capacity, uint64_t Entry) {
  unsigned Mask = (unsigned)Capacity - 1U;
  unsigned Idx = WalkSlot(Entry & WALK_KEY_MASK, Capacity);
  while (Slots[Idx] != 0U) {
    Idx = (Idx + 1U) & Mask;
  }
  Slots[Idx] = Entry;
}

// Records a walked section. When the set cannot grow, the section is left
// out: its neighbours then see no transition there, as before transitions.
static void WalkMark(LodRendererState *State, int Level, int X, int Y, int Z,
                     WalkKind Kind) {
  if ((State->WalkCount + 1) * 2 > State->WalkCapacity) {
    int Capacity = State->WalkCapacity * 2;
    uint64_t *Slots = (uint64_t *)calloc((size_t)Capacity, sizeof(uint64_t));
    if (Slots == NULL) {
      return;
    }
    for (int Idx = 0; Idx < State->WalkCapacity; Idx++) {
      if (State->WalkSlots[Idx] != 0U) {
        WalkPlace(Slots, Capacity, State->WalkSlots[Idx]);
      }
    }
    free(State->WalkSlots);
    State->WalkSlots = Slots;
    State->WalkCapacity = Capacity;
  }
  WalkPlace(State->WalkSlots, State->WalkCapacity,
            WalkKey(Level, X, Y, Z) | (uint64_t)(unsigned)Kind);
  State->WalkCount++;
}

// --- selection -------------------------------------------------------------------

// Whether every child under the section's present cells can be drawn in its
// place, following the store's direct octree child links. A child column at
// the edge of the LOD distance may be missing: it is drawn as nothing, since
// waiting for it would keep the part of the section inside the distance coarse
// for good.
static bool ChildrenResident(const LodRendererState *State,
                             const LodStore *Store, const LodSection *Section,
                             int Level, int X, int Z) {
  for (int Octant = 0; Octant < OCTANTS; Octant++) {
    if ((Section->PresentCells & State->OctantMasks[Octant]) == 0U) {
      continue;
    }
    if (Section->Children[Octant] != NULL) {
      continue;
    }
    int ChildX = (X * 2) + (Octant & 1);
    int ChildZ = (Z * 2) + ((Octant >> 2) & 1);
    if (!LodStoreHasGeneratedColumn(Store, Level - 1, ChildX, ChildZ) &&
        !LodFillColumnAtEdge(Level - 1, ChildX, ChildZ)) {
      return false;
    }
  }
  return true;
}

static float AxisGap(float Value, float Min, float Max) {
  if (Value < Min) {
    return Min - Value;
  }
  return (Value > Max) ? Value - Max : 0.0F;
}

// Measured across the ground, plus the camera's height above the highest
// terrain the world generates: the same for every section of a column, so a
// column refines alike at every height. Measured to each section in 3D, the
// sections nearer a raised camera refined while those under them did not, and
// the coarse section's top faces, culled against same-level data the finer
// region above does not hold, left lines of sky along every such step. The
// height term keeps a camera far above all terrain from refining what it only
// sees from that far.
static bool CameraIsNear(const SelectContext *Ctx, int Level, int X, int Z) {
  float Width = (float)(LOD_SECTION_SIZE << Level);
  float MinX = ((float)X * Width) - BLOCK_CENTRE_OFFSET;
  float MinZ = ((float)Z * Width) - BLOCK_CENTRE_OFFSET;
  float Dx = AxisGap(Ctx->Camera.x, MinX, MinX + Width);
  float Dz = AxisGap(Ctx->Camera.z, MinZ, MinZ + Width);
  float Dy = fmaxf(Ctx->Camera.y - Ctx->TerrainTop, 0.0F);
  float Limit = Width * Ctx->RefineFactor;
  return (Dx * Dx) + (Dy * Dy) + (Dz * Dz) < Limit * Limit;
}

// Whether a column is within HAND_OFF_REFINE of its widths of where the 1:1
// hand-off sphere crosses the terrain. Measured across the ground, like
// CameraIsNear, so a column refines alike at every height.
static bool NearHandOff(const SelectContext *Ctx, int Level, int X, int Z) {
  if (Ctx->HandOffOuter <= 0.0F) {
    return false;
  }
  float Width = (float)(LOD_SECTION_SIZE << Level);
  float MinX = ((float)X * Width) - BLOCK_CENTRE_OFFSET;
  float MinZ = ((float)Z * Width) - BLOCK_CENTRE_OFFSET;
  float NearX = AxisGap(Ctx->Camera.x, MinX, MinX + Width);
  float NearZ = AxisGap(Ctx->Camera.z, MinZ, MinZ + Width);
  float FarX = fmaxf(fabsf(Ctx->Camera.x - MinX), fabsf(Ctx->Camera.x - (MinX + Width)));
  float FarZ = fmaxf(fabsf(Ctx->Camera.z - MinZ), fabsf(Ctx->Camera.z - (MinZ + Width)));
  float Band = Width * HAND_OFF_REFINE;
  float Inner = Ctx->HandOffInner - Band;
  float Outer = Ctx->HandOffOuter + Band;
  float NearSq = (NearX * NearX) + (NearZ * NearZ);
  float FarSq = (FarX * FarX) + (FarZ * FarZ);
  return NearSq <= Outer * Outer && (Inner <= 0.0F || FarSq >= Inner * Inner);
}

// Squared distance from the camera's chunk centre to the section's centre.
static float SectionDistSq(const SelectContext *Ctx, int Level, int X, int Y, int Z) {
  float Width = (float)(LOD_SECTION_SIZE << Level);
  float Half = (float)(LOD_SECTION_SIZE << (Level - 1));
  float Dx = ((float)X * Width) + Half - BLOCK_CENTRE_OFFSET - Ctx->Camera.x;
  float Dy = ((float)Y * Width) + Half - BLOCK_CENTRE_OFFSET - Ctx->Camera.y;
  float Dz = ((float)Z * Width) + Half - BLOCK_CENTRE_OFFSET - Ctx->Camera.z;
  return (Dx * Dx) + (Dy * Dy) + (Dz * Dz);
}

// How a section's AABB sits relative to the 1:1 far clip sphere:
//   *OutAllPast: every corner lies past the 1:1 far plane (no 1:1 fragment can
//                overlap it, so it draws opaque at its natural LOD level);
//   *OutReaches: at least one corner reaches the 1:1 far plane, so a covered
//                section must still enter the border pass.
static void SectionNearFarRange(const SelectContext *Ctx, int Level, int X,
                                int Y, int Z, bool *OutAllPast,
                                bool *OutReaches) {
  float Width = (float)(LOD_SECTION_SIZE << Level);
  float MinX = ((float)X * Width) - BLOCK_CENTRE_OFFSET;
  float MinY = ((float)Y * Width) - BLOCK_CENTRE_OFFSET;
  float MinZ = ((float)Z * Width) - BLOCK_CENTRE_OFFSET;
  float NearX = AxisGap(Ctx->Camera.x, MinX, MinX + Width);
  float NearY = AxisGap(Ctx->Camera.y, MinY, MinY + Width);
  float NearZ = AxisGap(Ctx->Camera.z, MinZ, MinZ + Width);
  float FarX = fmaxf(fabsf(Ctx->Camera.x - MinX),
                     fabsf(Ctx->Camera.x - (MinX + Width)));
  float FarY = fmaxf(fabsf(Ctx->Camera.y - MinY),
                     fabsf(Ctx->Camera.y - (MinY + Width)));
  float FarZ = fmaxf(fabsf(Ctx->Camera.z - MinZ),
                     fabsf(Ctx->Camera.z - (MinZ + Width)));
  float FarPlane = RenderGetNearFarPlane();
  float Low = FarPlane - NEAR_FAR_SELECT_MARGIN;
  float High = FarPlane + NEAR_FAR_SELECT_MARGIN;
  float NearDistSq = (NearX * NearX) + (NearY * NearY) + (NearZ * NearZ);
  float FarDistSq = (FarX * FarX) + (FarY * FarY) + (FarZ * FarZ);
  *OutAllPast = NearDistSq >= High * High;
  *OutReaches = FarDistSq >= Low * Low;
}

static void StampColumnBox(LodRendererState *State, const SelectContext *Ctx,
                           int Level, int X, int Z, bool Safe) {
  if (!Ctx->HasCoverage) {
    return;
  }
  int Size = 1 << Level;
  int ChunkX0 = X * Size;
  int ChunkZ0 = Z * Size;
  int ChunkX1 = ChunkX0 + Size - 1;
  int ChunkZ1 = ChunkZ0 + Size - 1;
  int BoundMinX = Ctx->CovMinX - BESIDE_COVERAGE_MARGIN;
  int BoundMaxX = Ctx->CovMaxX + BESIDE_COVERAGE_MARGIN;
  int BoundMinZ = Ctx->CovMinZ - BESIDE_COVERAGE_MARGIN;
  int BoundMaxZ = Ctx->CovMaxZ + BESIDE_COVERAGE_MARGIN;
  if (ChunkX1 < BoundMinX || ChunkX0 > BoundMaxX ||
      ChunkZ1 < BoundMinZ || ChunkZ0 > BoundMaxZ) {
    return;
  }
  int RangeMinX = Ctx->CameraChunkX - COVERAGE_RANGE;
  int RangeMaxX = Ctx->CameraChunkX + COVERAGE_RANGE;
  int RangeMinZ = Ctx->CameraChunkZ - COVERAGE_RANGE;
  int RangeMaxZ = Ctx->CameraChunkZ + COVERAGE_RANGE;
  if (BoundMinX < RangeMinX) {
    BoundMinX = RangeMinX;
  }
  if (BoundMaxX > RangeMaxX) {
    BoundMaxX = RangeMaxX;
  }
  if (BoundMinZ < RangeMinZ) {
    BoundMinZ = RangeMinZ;
  }
  if (BoundMaxZ > RangeMaxZ) {
    BoundMaxZ = RangeMaxZ;
  }
  int FromX = (ChunkX0 > BoundMinX) ? ChunkX0 : BoundMinX;
  int ToX = (ChunkX1 < BoundMaxX) ? ChunkX1 : BoundMaxX;
  int FromZ = (ChunkZ0 > BoundMinZ) ? ChunkZ0 : BoundMinZ;
  int ToZ = (ChunkZ1 < BoundMaxZ) ? ChunkZ1 : BoundMaxZ;
  uint32_t SafeTag = State->Frame << 1U;
  uint32_t UnsafeTag = SafeTag | 1U;
  for (int Cx = FromX; Cx <= ToX; Cx++) {
    for (int Cz = FromZ; Cz <= ToZ; Cz++) {
      int Col = ColumnIndex(Cx, Cz);
      if (Safe) {
        if (State->BorderStamp[Col] != UnsafeTag) {
          State->BorderStamp[Col] = SafeTag;
        }
      } else {
        State->BorderStamp[Col] = UnsafeTag;
      }
    }
  }
}

static void StampBorderColumns(LodRendererState *State, const SelectContext *Ctx,
                               const CacheEntry *Entry, const PendingMesh *Walk) {
  if (!Ctx->HasCoverage) {
    return;
  }
  int Size = 1 << Walk->Level;
  int ChunkX0 = Walk->X * Size;
  int ChunkZ0 = Walk->Z * Size;
  if (ChunkX0 + Size - 1 < Ctx->CovMinX - BESIDE_COVERAGE_MARGIN ||
      ChunkX0 > Ctx->CovMaxX + BESIDE_COVERAGE_MARGIN ||
      ChunkZ0 + Size - 1 < Ctx->CovMinZ - BESIDE_COVERAGE_MARGIN ||
      ChunkZ0 > Ctx->CovMaxZ + BESIDE_COVERAGE_MARGIN) {
    return;
  }
  bool Safe = false;
  if (!Walk->StandIn) {
    if (Walk->Border) {
      Safe = Walk->Level > VOXEL_LOD_SKIRT_MAX_LEVEL || Entry->Skirted;
    } else {
      bool AllPast = false;
      bool Reaches = false;
      SectionNearFarRange(Ctx, Walk->Level, Walk->X, Walk->Y, Walk->Z,
                          &AllPast, &Reaches);
      Safe = AllPast;
    }
  }
  StampColumnBox(State, Ctx, Walk->Level, Walk->X, Walk->Z, Safe);
}

static void AddDraw(LodRendererState *State, SelectContext *Ctx,
                    const CacheEntry *Entry, const PendingMesh *Walk) {
  if (Entry == NULL || Entry->Mesh == RENDER_LOD_MESH_INVALID ||
      Ctx->OpaqueCount + Ctx->BorderCount >= MAX_DRAWS) {
    return;
  }
  StampBorderColumns(State, Ctx, Entry, Walk);
  int Level = Walk->Level;
  int X = Walk->X;
  int Y = Walk->Y;
  int Z = Walk->Z;
  bool Border = Walk->Border;
  int Width = LOD_SECTION_SIZE << Level;
  KeyedDraw Keyed = {.Key = Walk->Key,
                     .Blended = Entry->Blended,
                     .Draw = {.Mesh = Entry->Mesh,
                              .OriginX = X * Width,
                              .OriginY = Y * Width,
                              .OriginZ = Z * Width,
                              .Scale = 1 << Level,
                              .VertexCount = Entry->VertexCount,
                              .WallSides = Walk->WallSides}};
  if (Entry->Blended) {
    Keyed.BlendDistSq = SectionDistSq(Ctx, Level, X, Y, Z);
  }
  if (Border) {
    State->BorderKeyed[Ctx->BorderCount++] = Keyed;
  } else {
    State->OpaqueKeyed[Ctx->OpaqueCount++] = Keyed;
  }
}

static int CompareKeyed(const void *Left, const void *Right) {
  uint32_t A = ((const KeyedDraw *)Left)->Key;
  uint32_t B = ((const KeyedDraw *)Right)->Key;
  return (A > B) - (A < B);
}

// Farthest first; equal distances keep list order, so the order is the same
// on every run.
static int CompareFarToNear(const void *Left, const void *Right) {
  const BlendDraw *A = (const BlendDraw *)Left;
  const BlendDraw *B = (const BlendDraw *)Right;
  if (A->DistSq != B->DistSq) {
    return (A->DistSq < B->DistSq) ? 1 : -1;
  }
  return (A->Index > B->Index) - (A->Index < B->Index);
}

static void AddBlendDraw(LodRendererState *State, const KeyedDraw *Keyed, int Index) {
  if (Keyed->Blended) {
    State->BlendDraws[State->BlendCount++] =
        (BlendDraw){.DistSq = Keyed->BlendDistSq, .Index = Index};
  }
}

// Merges the walk-ordered prefix [0, WalkEnd) with the unsorted tail
// [WalkEnd, Count) directly into State->Draws[OutBase..].
static void EmitOrderedDraws(LodRendererState *State, KeyedDraw *Keyed,
                             int WalkEnd, int Count, int OutBase) {
  if (WalkEnd >= Count) {
    for (int Idx = 0; Idx < Count; Idx++) {
      State->Draws[OutBase + Idx] = Keyed[Idx].Draw;
      AddBlendDraw(State, &Keyed[Idx], OutBase + Idx);
    }
    return;
  }
  int TailCount = Count - WalkEnd;
  if (TailCount > 1) {
    qsort(&Keyed[WalkEnd], (size_t)TailCount, sizeof(KeyedDraw), CompareKeyed);
  }
  int Left = 0;
  int Right = WalkEnd;
  int Out = OutBase;
  while (Left < WalkEnd && Right < Count) {
    const KeyedDraw *Pick =
        (Keyed[Left].Key <= Keyed[Right].Key) ? &Keyed[Left++] : &Keyed[Right++];
    State->Draws[Out] = Pick->Draw;
    AddBlendDraw(State, Pick, Out);
    Out++;
  }
  while (Left < WalkEnd) {
    State->Draws[Out] = Keyed[Left].Draw;
    AddBlendDraw(State, &Keyed[Left], Out);
    Left++;
    Out++;
  }
  while (Right < Count) {
    State->Draws[Out] = Keyed[Right].Draw;
    AddBlendDraw(State, &Keyed[Right], Out);
    Right++;
    Out++;
  }
}

static void AssembleDraws(LodRendererState *State, const SelectContext *Ctx) {
  State->BlendCount = 0;
  EmitOrderedDraws(State, State->OpaqueKeyed, Ctx->OpaqueWalkEnd, Ctx->OpaqueCount, 0);
  EmitOrderedDraws(State, State->BorderKeyed, Ctx->BorderWalkEnd, Ctx->BorderCount,
                   Ctx->OpaqueCount);
  if (State->BlendCount > 1) {
    qsort(State->BlendDraws, (size_t)State->BlendCount, sizeof(BlendDraw),
          CompareFarToNear);
  }
  for (int Rank = 0; Rank < State->BlendCount; Rank++) {
    State->BlendOrder[Rank] = State->BlendDraws[Rank].Index;
  }
}

typedef struct {
  SectionCoverage Coverage;
  // Wholly under 1:1 chunks, short of the 1:1 far plane: not drawn at all.
  bool Hidden;
  // Drawn by the border pass.
  bool Border;
  // Some of its columns are 1:1, whether or not the 1:1 reaches it.
  bool UnderChunks;
} SectionRole;

static SectionRole RoleOf(const LodRendererState *State, const SelectContext *Ctx,
                          int Level, int X, int Y, int Z) {
  SectionCoverage Coverage = CoverageOf(State, Ctx, Level, X, Z);
  bool UnderChunks = Coverage != COVERAGE_NONE;
  bool Beside = Coverage == COVERAGE_NONE && BesideCoverage(State, Ctx, Level, X, Z);
  bool FarStraddles = false;
  if (Coverage != COVERAGE_NONE || Beside) {
    bool AllPast = false;
    bool Reaches = false;
    SectionNearFarRange(Ctx, Level, X, Y, Z, &AllPast, &Reaches);
    if (AllPast) {
      Coverage = COVERAGE_NONE;
      Beside = false;
    } else if (Coverage == COVERAGE_FULL && Reaches) {
      FarStraddles = true;
    }
  }
  return (SectionRole){
      .Coverage = Coverage,
      .Hidden = Coverage == COVERAGE_FULL && !FarStraddles,
      .Border = Coverage == COVERAGE_PARTIAL || FarStraddles || Beside,
      .UnderChunks = UnderChunks};
}

static void WalkAppend(LodRendererState *State, SelectContext *Ctx,
                       PendingMesh Walk) {
  if (Ctx->WalkedCount < MAX_DRAWS) {
    State->Walked[Ctx->WalkedCount++] = Walk;
  }
}

// Whether every child that would be drawn already has a mesh, old or not.
// Those without one are queued (not drawn) so a later pass can refine. When
// KeepRefined is set (already refined or straddling the 1:1 border) and some
// children are already meshed, returns true without queuing prefetches so the
// parent stays refined instead of flashing coarse blocks over finer children.
static bool ChildrenMeshed(LodRendererState *State, SelectContext *Ctx,
                           const LodSection *Section, int Level, int X, int Y,
                           int Z, bool KeepRefined,
                           CacheEntry *OutEntries[OCTANTS]) {
  PendingMesh Missing[OCTANTS];
  int MissingCount = 0;
  bool AnyBuilt = false;
  for (int Octant = 0; Octant < OCTANTS; Octant++) {
    OutEntries[Octant] = NULL;
    if ((Section->PresentCells & State->OctantMasks[Octant]) == 0U) {
      continue;
    }
    const LodSection *Child = Section->Children[Octant];
    if (Child == NULL || Child->PresentCells == 0U) {
      continue;
    }
    int ChildX = (X * 2) + (Octant & 1);
    int ChildY = (Y * 2) + ((Octant >> 1) & 1);
    int ChildZ = (Z * 2) + ((Octant >> 2) & 1);
    CacheEntry *Entry = CacheFind(State, Level - 1, ChildX, ChildY, ChildZ);
    OutEntries[Octant] = Entry;
    if (Entry != NULL && Entry->Built) {
      AnyBuilt = true;
      continue;
    }
    SectionRole Role = RoleOf(State, Ctx, Level - 1, ChildX, ChildY, ChildZ);
    if (Role.Hidden) {
      continue;
    }
    Missing[MissingCount++] = (PendingMesh){
        .Section = Child, .Entry = Entry, .Level = Level - 1,
        .X = ChildX, .Y = ChildY, .Z = ChildZ,
        .DistSq = SectionDistSq(Ctx, Level - 1, ChildX, ChildY, ChildZ),
        .Border = Role.Border, .Prefetch = true};
  }
  if (MissingCount == 0 || (KeepRefined && AnyBuilt)) {
    return true;
  }
  for (int Idx = 0; Idx < MissingCount; Idx++) {
    WalkAppend(State, Ctx, Missing[Idx]);
  }
  return false;
}

// Keeps level-1 border meshes warm just inside the 1:1 rim so columns leaving
// the 1:1 load volume immediately have a skirted level-1 mesh ready without
// falling back to coarse stand-ins or leaving one-frame sky holes.
static void PrefetchInnerRim(LodRendererState *State, SelectContext *Ctx,
                             const LodSection *Section, int Level, int X, int Y,
                             int Z) {
  if (Section == NULL || Section->PresentCells == 0U ||
      !BesideUncovered(State, Ctx, Level, X, Z, INNER_RIM_MARGIN)) {
    return;
  }
  if (Level > 1) {
    for (int Octant = 0; Octant < OCTANTS; Octant++) {
      if ((Section->PresentCells & State->OctantMasks[Octant]) == 0U) {
        continue;
      }
      const LodSection *Child = Section->Children[Octant];
      if (Child == NULL) {
        continue;
      }
      PrefetchInnerRim(State, Ctx, Child, Level - 1, (X * 2) + (Octant & 1),
                       (Y * 2) + ((Octant >> 1) & 1),
                       (Z * 2) + ((Octant >> 2) & 1));
    }
    return;
  }
  CacheEntry *Entry = CacheFind(State, Level, X, Y, Z);
  if (Entry != NULL) {
    Entry->LastFrame = State->Frame;
    Entry->Retained = true;
  }
  if (!MeshCurrent(Entry, Section, true)) {
    WalkAppend(State, Ctx,
               (PendingMesh){.Section = Section, .Entry = Entry, .Level = Level,
                             .X = X, .Y = Y, .Z = Z,
                             .DistSq = SectionDistSq(Ctx, Level, X, Y, Z),
                             .Border = true, .Prefetch = true, .Refresh = true});
  }
}

static void SelectSection(LodRendererState *State, SelectContext *Ctx,
                          const LodSection *Section, int Level, int X, int Y,
                          int Z, CacheEntry *KnownEntry, bool HasKnownEntry) {
  if (Section == NULL) {
    return;
  }
  SectionRole Role = RoleOf(State, Ctx, Level, X, Y, Z);
  if (Role.Hidden) {
    if (Section->PresentCells != 0U && NearHandOff(Ctx, Level, X, Z)) {
      StampColumnBox(State, Ctx, Level, X, Z, false);
    }
    PrefetchInnerRim(State, Ctx, Section, Level, X, Y, Z);
    return;
  }
  bool Refine = Role.Coverage == COVERAGE_PARTIAL || CameraIsNear(Ctx, Level, X, Z) ||
                (Role.UnderChunks && NearHandOff(Ctx, Level, X, Z));
  bool StandIn = false;
  bool HeldCoarse = Level > 1 && Refine &&
                    !ChildrenResident(State, Ctx->Store, Section, Level, X, Z);
  CacheEntry *Own = KnownEntry;
  bool OwnResolved = HasKnownEntry;
  if (Level > 1 && Refine && !HeldCoarse) {
    // A section with a mesh stands in for its children until they have
    // theirs, and keeps that mesh while refined for the next time. Only a
    // mesh of its current content: one kept from before the section filled
    // in would show holes of its own. Unskirted coarse levels never stand in
    // across the 1:1 border, where they would replace finer border meshes.
    if (!OwnResolved) {
      Own = CacheFind(State, Level, X, Y, Z);
      OwnResolved = true;
    }
    bool WasRefined = Own != NULL && Own->Retained;
    if (Own != NULL) {
      Own->LastFrame = State->Frame;
      Own->Retained = true;
    }
    bool OwnCurrent = Own != NULL && Own->Revision == Section->Revision;
    bool OwnSkirtOk =
        !Role.Border || (Level <= VOXEL_LOD_SKIRT_MAX_LEVEL && Own != NULL && Own->Skirted);
    bool KeepRefined = WasRefined || Role.Coverage == COVERAGE_PARTIAL;
    CacheEntry *ChildEntries[OCTANTS] = {0};
    bool ChildrenChecked = false;
    if (OwnSkirtOk && OwnCurrent && Own->Mesh != RENDER_LOD_MESH_INVALID) {
      ChildrenChecked = true;
      StandIn = !ChildrenMeshed(State, Ctx, Section, Level, X, Y, Z,
                                KeepRefined, ChildEntries);
    }
    if (Own != NULL && !OwnCurrent && Section->PresentCells != 0U) {
      WalkAppend(State, Ctx,
                 (PendingMesh){.Section = Section, .Entry = Own, .Level = Level,
                               .X = X, .Y = Y, .Z = Z,
                               .DistSq = SectionDistSq(Ctx, Level, X, Y, Z),
                               .Border = Role.Border, .Refresh = true});
    }
    if (!StandIn) {
      WalkMark(State, Level, X, Y, Z, WALK_REFINED);
      for (int Octant = 0; Octant < OCTANTS; Octant++) {
        const LodSection *Child = Section->Children[Octant];
        if (Child == NULL) {
          continue;
        }
        bool HasChildEntry =
            ChildrenChecked &&
            ((Section->PresentCells & State->OctantMasks[Octant]) != 0U) &&
            Child->PresentCells != 0U;
        SelectSection(State, Ctx, Child, Level - 1, (X * 2) + (Octant & 1),
                      (Y * 2) + ((Octant >> 1) & 1),
                      (Z * 2) + ((Octant >> 2) & 1), ChildEntries[Octant],
                      HasChildEntry);
      }
      return;
    }
  }
  // Nothing worth drawing at this level (buried rock), but it is still walked
  // above: a coarse synthetic section can read as buried where its finer
  // children, sampled more densely, hold a lake or a valley.
  if (Section->PresentCells == 0U) {
    return;
  }
  if (!OwnResolved) {
    Own = CacheFind(State, Level, X, Y, Z);
  }
  Ctx->Selected++;
  Ctx->HeldCoarse += HeldCoarse ? 1 : 0;
  uint32_t Key = Ctx->WalkIndex++;
  WalkMark(State, Level, X, Y, Z, WALK_SELECTED);
  WalkAppend(State, Ctx,
             (PendingMesh){.Section = Section, .Entry = Own, .Level = Level,
                           .X = X, .Y = Y, .Z = Z,
                           .DistSq = SectionDistSq(Ctx, Level, X, Y, Z),
                           .Key = Key, .Border = Role.Border, .StandIn = StandIn});
}

// The wall sides (RenderLodDraw.WallSides) of a selected section whose
// neighbour on its level is not drawn itself while its region is: refined
// into finer sections, or inside a coarser selected one. Any ancestor shared
// with Walk itself was refined to reach Walk, so the upward walk stops at the
// lowest common ancestor.
static unsigned TransitionWalls(const LodRendererState *State, const PendingMesh *Walk) {
  // Wall order: -X, +X, +Z, -Z.
  static const int SIDES[RENDER_LOD_WALL_SIDES][3] = {
      {-1, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
  unsigned Faces = 0;
  for (int Side = 0; Side < RENDER_LOD_WALL_SIDES; Side++) {
    int X = Walk->X + SIDES[Side][0];
    int Y = Walk->Y + SIDES[Side][1];
    int Z = Walk->Z + SIDES[Side][2];
    WalkKind Kind = WalkFind(State, Walk->Level, X, Y, Z);
    bool Transition = Kind == WALK_REFINED;
    for (int Level = Walk->Level + 1; Kind == WALK_NONE && Level <= LOD_MAX_LEVEL;
         Level++) {
      int Shift = Level - Walk->Level;
      int ParentX = LodFloorShift(X, Shift);
      int ParentZ = LodFloorShift(Z, Shift);
      if (ParentX == LodFloorShift(Walk->X, Shift) &&
          ParentZ == LodFloorShift(Walk->Z, Shift)) {
        break;
      }
      Kind = WalkFind(State, Level, ParentX, LodFloorShift(Y, Shift), ParentZ);
      Transition = Kind == WALK_SELECTED;
    }
    if (Transition) {
      Faces |= 1U << (unsigned)Side;
    }
  }
  return Faces;
}

// After the walk: draws the selected sections whose mesh is current, and the
// stand-ins with whatever mesh they hold, and queues the others (prefetched
// children, which have no mesh yet, among them). Each draw names its level
// transitions, now that they are known; they choose its walls, not its mesh.
static void ResolveWalk(LodRendererState *State, SelectContext *Ctx) {
  for (int Idx = 0; Idx < Ctx->WalkedCount; Idx++) {
    PendingMesh Walk = State->Walked[Idx];
    if (!Walk.Prefetch && !Walk.Refresh) {
      Walk.WallSides = (uint8_t)TransitionWalls(State, &Walk);
    }
    CacheEntry *Entry = Walk.Entry;
    if (Entry != NULL && !Walk.Refresh) {
      Entry->LastFrame = State->Frame;
      Entry->DistSq = Walk.DistSq;
      Entry->Retained = false;
    }
    if (Walk.StandIn ||
        (!Walk.Refresh && MeshCurrent(Entry, Walk.Section, Walk.Border))) {
      AddDraw(State, Ctx, Entry, &Walk);
    } else if (Ctx->PendingCount < MAX_DRAWS) {
      State->PendingMeshes[Ctx->PendingCount++] = Walk;
    }
  }
  Ctx->OpaqueWalkEnd = Ctx->OpaqueCount;
  Ctx->BorderWalkEnd = Ctx->BorderCount;
}

// Nearest first; ties resolved by position so the order never depends on the
// store's hash layout.
static int ComparePending(const void *Left, const void *Right) {
  const PendingMesh *A = (const PendingMesh *)Left;
  const PendingMesh *B = (const PendingMesh *)Right;
  if (A->Refresh != B->Refresh) {
    return A->Refresh ? 1 : -1;
  }
  if (A->DistSq != B->DistSq) {
    return (A->DistSq < B->DistSq) ? -1 : 1;
  }
  int Keys[2][4] = {{A->Level, A->X, A->Y, A->Z}, {B->Level, B->X, B->Y, B->Z}};
  for (int Key = 0; Key < 4; Key++) {
    if (Keys[0][Key] != Keys[1][Key]) {
      return (Keys[0][Key] < Keys[1][Key]) ? -1 : 1;
    }
  }
  return 0;
}

// Queues mesh jobs for the waiting sections, nearest first, within what the
// pass's meshing time has left after SpentSeconds and always allowing one, so
// every pass makes progress. A section waiting for a job, queued or not, draws
// whatever older mesh it has meanwhile.
static void SubmitQueued(LodRendererState *State, SelectContext *Ctx, double SpentSeconds) {
  qsort(State->PendingMeshes, (size_t)Ctx->PendingCount, sizeof(PendingMesh),
        ComparePending);
  PROFILE_BEGIN(PrepareStart);
  double Deadline = OsGetTimeSeconds() + MESH_BUDGET_SECONDS - SpentSeconds;
  bool SlotsLeft = true;
  int NextPending = Ctx->PendingCount;
  for (int Idx = 0; Idx < Ctx->PendingCount; Idx++) {
    const PendingMesh *Pending = &State->PendingMeshes[Idx];
    CacheEntry *Entry =
        CacheFind(State, Pending->Level, Pending->X, Pending->Y, Pending->Z);
    bool Queued = Entry != NULL && Entry->Job >= 0;
    bool CanSubmit = SlotsLeft && !Ctx->ArenaFull && !Queued &&
                     (Ctx->Submitted == 0 || OsGetTimeSeconds() <= Deadline);
    if (Pending->Refresh) {
      // Last in the queue: only slots and time no drawn section needed. A
      // full arena ends the refreshing instead of evicting for it.
      if (!Queued && !Ctx->ArenaFull &&
          (!CanSubmit || !SubmitMeshJob(State, Ctx, Pending, &Entry))) {
        Ctx->RefreshWaiting = Ctx->PendingCount - Idx;
        if (NextPending == Ctx->PendingCount) {
          NextPending = Idx;
        }
        break;
      }
      continue;
    }
    if (Ctx->ArenaFull) {
      // A full arena is not waiting: the section only gets a mesh once room
      // is freed, so it must not hold back the settled state. Nothing is
      // queued either, so no farther section takes the room it needs.
      Ctx->Starved++;
      if (Ctx->NearestStarved < 0.0F || Pending->DistSq < Ctx->NearestStarved) {
        Ctx->NearestStarved = Pending->DistSq;
      }
    } else {
      Ctx->Waiting++;
      if (CanSubmit) {
        if (!SubmitMeshJob(State, Ctx, Pending, &Entry)) {
          SlotsLeft = false;
          if (NextPending == Ctx->PendingCount) {
            NextPending = Idx;
          }
        }
      } else if (!Queued && NextPending == Ctx->PendingCount) {
        NextPending = Idx;
      }
    }
    if (!Pending->Prefetch) {
      AddDraw(State, Ctx, Entry, Pending);
    }
  }
  Ctx->NextPending = NextPending;
  PROFILE_END(PrepareStart, PROFILE_LOD_MESH);
}

// Continues feeding workers from the distance-sorted pending list on frames
// between paced full selection walks, re-resolving sections from the store so
// evicted pointers are never dereferenced.
static void SubmitPendingSlice(LodRendererState *State, const LodStore *Store,
                               double CollectSeconds) {
  if (State->PendingCursor >= State->PendingCount) {
    return;
  }
  PROFILE_BEGIN(PrepareStart);
  double Deadline = OsGetTimeSeconds() + MESH_BUDGET_SECONDS - CollectSeconds;
  SelectContext Ctx = {.Store = Store};
  while (State->PendingCursor < State->PendingCount) {
    if (Ctx.Submitted > 0 && OsGetTimeSeconds() > Deadline) {
      break;
    }
    PendingMesh Pending = State->PendingMeshes[State->PendingCursor];
    const LodSection *Section =
        LodStoreFind(Store, Pending.Level, Pending.X, Pending.Y, Pending.Z);
    if (Section == NULL || Section->PresentCells == 0U) {
      State->PendingCursor++;
      continue;
    }
    CacheEntry *Entry =
        CacheFind(State, Pending.Level, Pending.X, Pending.Y, Pending.Z);
    bool UpToDate =
        (!Pending.Refresh || Pending.Prefetch)
            ? MeshCurrent(Entry, Section, Pending.Border)
            : (Entry != NULL && Entry->Revision == Section->Revision);
    if (Entry != NULL && (Entry->Job >= 0 || UpToDate)) {
      State->PendingCursor++;
      continue;
    }
    Pending.Section = Section;
    if (!SubmitMeshJob(State, &Ctx, &Pending, &Entry)) {
      break;
    }
    State->PendingCursor++;
  }
  PROFILE_END(PrepareStart, PROFILE_LOD_MESH);
}

static int CompareFarthest(const void *Left, const void *Right) {
  const CacheEntry *A = *(const CacheEntry *const *)Left;
  const CacheEntry *B = *(const CacheEntry *const *)Right;
  if (A->DistSq != B->DistSq) {
    return (A->DistSq > B->DistSq) ? -1 : 1;
  }
  return 0;
}

// With the arena at its ceiling, frees selected meshes farther than the
// nearest starved section, the farthest first, until Vertices are freed, so
// the room goes to what is nearer the camera. They stay in this frame's list
// (their vertices are released only frames later) and leave it at the next
// selection. Returns how many it freed.
static int EvictFarthestSelected(LodRendererState *State, int64_t Vertices,
                                 float Nearer) {
  if (Vertices <= 0 || Nearer < 0.0F) {
    return 0;
  }
  const CacheEntry **Candidates =
      (const CacheEntry **)malloc(sizeof(CacheEntry *) * (size_t)State->Capacity);
  if (Candidates == NULL) {
    return 0;
  }
  int Found = 0;
  for (int Idx = 0; Idx < State->Capacity; Idx++) {
    const CacheEntry *Entry = &State->Cache[Idx];
    if (Entry->Level > 0 && Entry->LastFrame == State->Frame &&
        Entry->Mesh != RENDER_LOD_MESH_INVALID && Entry->DistSq > Nearer) {
      Candidates[Found++] = Entry;
    }
  }
  qsort((void *)Candidates, (size_t)Found, sizeof(CacheEntry *), CompareFarthest);
  int Freed = 0;
  int64_t FreedVertices = 0;
  for (int Idx = 0; Idx < Found && FreedVertices < Vertices; Idx++) {
    CacheEntry *Entry = &State->Cache[Candidates[Idx] - State->Cache];
    FreedVertices += Entry->VertexCount;
    Freed++;
    RenderLodFreeMesh(Entry->Mesh);
    Entry->Level = SLOT_TOMBSTONE;
    State->Count--;
    State->Tombstones++;
    State->EvictedForRoom++;
  }
  free((void *)Candidates);
  return Freed;
}

// Whether a listed section reaches into what the camera's medium lets it see.
// In air every list does. The list itself never changes with the medium.
static bool ListInSight(const RenderLodList *List, Vec3 Eye) {
  float Reach = RenderGetMedium()->Distance;
  if (Reach <= 0.0F) {
    return true;
  }
  // From the end, where the border sections, the ones beside the chunks, are.
  for (int Idx = List->OpaqueCount + List->BorderCount - 1; Idx >= 0; Idx--) {
    const RenderLodDraw *Draw = &List->Draws[Idx];
    float Size = (float)(Draw->Scale * CHUNK_SIZE);
    float MinX = (float)Draw->OriginX - BLOCK_HALF_SIZE;
    float MinY = (float)Draw->OriginY - BLOCK_HALF_SIZE;
    float MinZ = (float)Draw->OriginZ - BLOCK_HALF_SIZE;
    float Dx = AxisGap(Eye.x, MinX, MinX + Size);
    float Dy = AxisGap(Eye.y, MinY, MinY + Size);
    float Dz = AxisGap(Eye.z, MinZ, MinZ + Size);
    if ((Dx * Dx) + (Dy * Dy) + (Dz * Dz) < Reach * Reach) {
      return true;
    }
  }
  return false;
}

// The selection and its draw list depend only on the store, the coverage, the
// camera's chunk and the meshes still owed, so a frame where none of them
// changed resubmits the previous list. The camera is taken at its chunk's
// centre, which keeps the result independent of the path that led there.
void LodRendererDraw(RenderCamera Camera) {
  LodRendererState *State = GetLodRendererState();
  const LodStore *Store = LodIngestStore();
  if (!State->Enabled || !State->DrawOn || Store == NULL) {
    return;
  }
  PROFILE_BEGIN(DrawStart);
  bool CoverageNeedsWalk = false;
  bool CoverageChanged = FlushCoverage(State, &CoverageNeedsWalk);
  bool StoreChanged = ConsumeJournal(State, Store);
  int ChunkX = (int)floorf(Camera.Position.x / (float)LOD_SECTION_SIZE);
  int ChunkY = (int)floorf(Camera.Position.y / (float)LOD_SECTION_SIZE);
  int ChunkZ = (int)floorf(Camera.Position.z / (float)LOD_SECTION_SIZE);
  int DeltaX = abs(ChunkX - State->SelectChunkX);
  int DeltaY = abs(ChunkY - State->SelectChunkY);
  int DeltaZ = abs(ChunkZ - State->SelectChunkZ);
  bool Moved = DeltaX > 0 || DeltaY > 0 || DeltaZ > 0;
  bool LargeMove = DeltaX > 1 || DeltaY > 1 || DeltaZ > 1;
  // A new anchor (camera chunk, store or coverage) restarts the eviction
  // rounds a full arena allows.
  bool Anchored = !State->HasSelection || CoverageChanged || StoreChanged || Moved;
  if (Anchored) {
    State->EvictionRounds = 0;
    State->StarvedParked = false;
  } else if (State->StarvedParked && State->JobsInFlight > 0) {
    DropBlockedJobs(State);
  }
  // Starved sections and blocked jobs wait for a new anchor once parked so a
  // full arena cannot cycle delayed page releases into endless selection walks.
  bool ArenaMoved = RenderLodArenaGeneration() != State->StarvedGeneration;
  bool JobsOwed = State->JobsInFlight > 0 &&
                  (!State->JobsBlocked || (!State->StarvedParked && ArenaMoved));
  bool Owed = State->Stats.WaitingSections > 0 || State->PrefetchOwed ||
              (!State->StarvedParked && State->RefreshOwed) || JobsOwed ||
              (State->Stats.StarvedSections > 0 && !State->StarvedParked && ArenaMoved);
  if (Anchored || Owed || State->WalkDeferred) {
    bool NeedFullWalk =
        !State->HasSelection || LargeMove || CoverageNeedsWalk ||
        State->LastWalkCount < WALK_PACE_THRESHOLD ||
        State->FramesSinceWalk >= WALK_PACE_FRAMES ||
        (State->Stats.StarvedSections > 0 && !State->StarvedParked && ArenaMoved) ||
        (State->PendingCursor >= State->PendingCount && State->JobsInFlight == 0);
    if (NeedFullWalk) {
      State->Frame++;
      State->ListRevision++;
      State->FramesSinceWalk = 0;
      State->WalkDeferred = false;
      FlushDeferredFrees(State);
      if (State->Frame % EVICT_INTERVAL == 0U) {
        (void)EvictStale(State, Store, (uint32_t)EVICT_AGE, false);
      }
      float Half = (float)HALF_SECTION;
      SelectContext Ctx = {
          .Store = Store,
          .Camera = {((float)ChunkX * (float)LOD_SECTION_SIZE) + Half,
                     ((float)ChunkY * (float)LOD_SECTION_SIZE) + Half,
                     ((float)ChunkZ * (float)LOD_SECTION_SIZE) + Half},
          .TerrainTop = (float)GetGenerationCeiling() - BLOCK_CENTRE_OFFSET,
          .RefineFactor = (float)State->RefineFactor,
          .CameraChunkX = ChunkX,
          .CameraChunkZ = ChunkZ,
          .NearestStarved = -1.0F};
      InitCoverageBounds(State, &Ctx);
      if (State->DrawOn) {
        float Radius = RenderGetNearFarPlane();
        float Above = Ctx.Camera.y - Ctx.TerrainTop;
        float Below = Ctx.Camera.y - HandOffTerrainFloor(Ctx.Camera.y);
        float NearDy = fmaxf(fmaxf(Above, -Below), 0.0F);
        float FarDy = fmaxf(fabsf(Above), fabsf(Below));
        if (NearDy < Radius) {
          Ctx.HandOffOuter = sqrtf((Radius * Radius) - (NearDy * NearDy));
          Ctx.HandOffInner =
              (FarDy < Radius) ? sqrtf((Radius * Radius) - (FarDy * FarDy)) : 0.0F;
        }
      }
      // Before the walk, so the sections finished since the last pass are
      // drawn, and refined into, by this one.
      double CollectStart = OsGetTimeSeconds();
      Ctx.MeshDeadline = CollectStart + MESH_BUDGET_SECONDS;
      CollectMeshJobs(State, &Ctx, false);
      double CollectSeconds = OsGetTimeSeconds() - CollectStart;
      WalkReset(State);
      for (int Idx = 0; Idx < Store->RootCount; Idx++) {
        LodStoreKey Root = Store->Roots[Idx];
        const LodSection *Section = LodStoreFind(Store, Root.Level, Root.X, Root.Y, Root.Z);
        if (Section != NULL) {
          SelectSection(State, &Ctx, Section, Root.Level, Root.X, Root.Y, Root.Z,
                        NULL, false);
        }
      }
      ResolveWalk(State, &Ctx);
      // Taking finished jobs in counts as meshing time. The walk, which can be
      // long, does too once walks are paced: the frames between two of them
      // queue the rest. Before that every pass walks, and only one job per
      // frame would be left.
      double SpentSeconds = (State->WalkCount >= WALK_PACE_THRESHOLD)
                                ? OsGetTimeSeconds() - CollectStart
                                : CollectSeconds;
      SubmitQueued(State, &Ctx, SpentSeconds);
      AssembleDraws(State, &Ctx);
      State->HasSelection = true;
      State->LastWalkCount = State->WalkCount;
      State->PendingCount = Ctx.PendingCount;
      State->PendingCursor = Ctx.NextPending;
      State->PrefetchOwed = Ctx.PrefetchMeshed > 0;
      State->RefreshOwed = Ctx.RefreshWaiting > 0;
      State->SelectChunkX = ChunkX;
      State->SelectChunkY = ChunkY;
      State->SelectChunkZ = ChunkZ;
      State->OpaqueCount = Ctx.OpaqueCount;
      State->BorderCount = Ctx.BorderCount;
      State->Stats = (LodRenderStats){.Selected = Ctx.Selected,
                                      .OpaqueSections = Ctx.OpaqueCount,
                                      .BorderSections = Ctx.BorderCount,
                                      .MeshedSections = Ctx.Meshed,
                                      .WaitingSections = Ctx.Waiting,
                                      .StarvedSections = Ctx.Starved,
                                      .HeldCoarseSections = Ctx.HeldCoarse};
      if (Ctx.ArenaFull) {
        // Every mesh this pass did not select goes, then, if starved sections
        // remain nearer than selected ones, the farthest selected meshes; once
        // eviction rounds run out, park until the anchor changes.
        int Freed = 0;
        if (State->EvictionRounds < MAX_EVICTION_ROUNDS) {
          State->EvictionRounds++;
          Freed = EvictStale(State, Store, 0U, true);
          Freed += EvictFarthestSelected(
              State, (int64_t)Ctx.StarvedVertices * EVICTION_SLACK, Ctx.NearestStarved);
        }
        State->StarvedParked = Freed == 0;
        State->StarvedGeneration = RenderLodArenaGeneration();
        if (State->StarvedParked) {
          State->JobsBlocked = true;
          State->PrefetchOwed = false;
          State->RefreshOwed = false;
          State->PendingCount = 0;
          State->PendingCursor = 0;
          DropBlockedJobs(State);
        }
      }
    } else {
      State->FramesSinceWalk++;
      State->WalkDeferred = true;
      double CollectStart = OsGetTimeSeconds();
      SelectContext FastCtx = {.Store = Store,
                               .MeshDeadline = CollectStart + MESH_BUDGET_SECONDS,
                               .NearestStarved = -1.0F};
      CollectMeshJobs(State, &FastCtx, true);
      double CollectSeconds = OsGetTimeSeconds() - CollectStart;
      if (FastCtx.ArenaFull) {
        State->FramesSinceWalk = WALK_PACE_FRAMES;
      } else {
        SubmitPendingSlice(State, Store, CollectSeconds);
      }
    }
  }
  RenderLodList List = {.Draws = State->Draws,
                        .OpaqueCount = State->OpaqueCount,
                        .BorderCount = State->BorderCount,
                        .BlendOrder = State->BlendOrder,
                        .BlendCount = State->BlendCount,
                        .Revision = State->ListRevision};
  if (ListInSight(&List, Camera.Position)) {
    RenderDrawLod(&List);
  }

  RenderGetLodStats(&State->Stats.Gpu);
  State->Stats.Enabled = true;
  State->Stats.CachedMeshes = State->Count;
  State->Stats.EvictedForRoom = State->EvictedForRoom;
  PROFILE_END(DrawStart, PROFILE_LOD_DRAW);
}

bool LodRendererIdle(void) {
  const LodRendererState *State = GetLodRendererState();
  return !State->Enabled || !State->DrawOn ||
         (!State->WalkDeferred && State->Stats.WaitingSections == 0 &&
          !State->PrefetchOwed &&
          (State->JobsInFlight == 0 || State->JobsBlocked || State->StarvedParked));
}

void LodRendererReadCullStats(bool Force) {
  static double LastRead = -1.0;
  LodRendererState *State = GetLodRendererState();
  double Now = OsGetTimeSeconds();
  if (!State->Enabled || !State->DrawOn ||
      (!Force && LastRead >= 0.0 && Now - LastRead < CULL_STATS_INTERVAL)) {
    return;
  }
  LastRead = Now;
  RenderLodReadCullStats();
  RenderGetLodStats(&State->Stats.Gpu);
}

void LodRendererGetStats(LodRenderStats *Out) {
  const LodRendererState *State = GetLodRendererState();
  *Out = State->Stats;
  Out->Enabled = State->Enabled;
  Out->DrawOn = State->Enabled && State->DrawOn;
}
