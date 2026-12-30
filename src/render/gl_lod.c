#include "render/gl_lod.h"

#include "core/log.h"
#include "render/gl_caps.h"
#include "render/gl_internal.h"
#include "render/gl_math.h"
#include "world/block_system.h"
#include "world/chunk.h"

#include <stdlib.h>
#include <string.h>

enum {
  // Arena: one vertex buffer in pages of 64 vertices (512 bytes), so every
  // section mesh shares one vertex array and a whole pass is one multi-draw.
  // It starts at ARENA_INITIAL_MB and grows on demand by a quarter (at least
  // ARENA_STEP_MB) up to its ceiling: the driver keeps a system-memory copy
  // of the whole buffer, so allocating close to what is used saves RAM.
  LOD_PAGE_SHIFT = 6,
  LOD_PAGE_VERTICES = 1 << LOD_PAGE_SHIFT,
  ARENA_INITIAL_MB = 16,
  ARENA_STEP_MB = 16,
  ARENA_GROWTH_DIVISOR = 4,
  // Mesh records (and the Hi-Z visibility flags indexed like them) grow the
  // same way.
  MESH_INITIAL_CAPACITY = 4096,
  LIST_INITIAL_CAPACITY = 1024,
  LIST_RING_SLOTS = 3,
  COMMAND_INITIAL_CAPACITY = 16384,
  LOD_MAX_DRAWS = 65536,
  // A freed run stays reserved this many presented frames, so no upload can
  // overwrite vertices a frame still queued on the GPU reads.
  LOD_RELEASE_DELAY_FRAMES = 3,
  LOD_META_COMPONENTS = 4,
  LOD_INDICES_PER_QUAD = 6,
  LOD_VERTICES_PER_QUAD = 4,
  BLOCK_UNIT = 0,
  LOD_COLOR_UNIT = 1,
  DEPTH_UNIT = 2,
  COVERAGE_UNIT = 3,
  ATTRIB_VERTEX = 0,
  ATTRIB_SECTION = 1,
  FULLSCREEN_VERTICES = 3,
  // GL errors seen in the first LOD frames are recorded; later ones are not
  // polled, since asking every frame can stall the pipeline.
  ERROR_CHECK_FRAMES = 8,
  // Free run table: initial room, and how often (presented frames) its pages
  // are checked against the used ones.
  FREE_RUNS_INITIAL = 256,
  FREE_RUN_CHECK_FRAMES = 256,
  PENDING_INITIAL = 64,
  MAT4_FLOATS = 16,
  BYTES_TO_MB_SHIFT = 20,
  // Cull: per section one command slot per face run (the most it can need)
  // and a record of its first vertex, run count, first slot and packed runs
  // (see lod_cull.comp, whose constants must match).
  LOD_RUNS = RENDER_LOD_MAX_RUNS,
  // Cull record header fields (lod_cull.comp reads them by position).
  RECORD_FIRST_VERTEX = 0,
  RECORD_RUN_COUNT = 1,
  RECORD_FIRST_SLOT = 2,
  RECORD_MESH = 3,
  RECORD_OPAQUE_RUNS = 4,
  RECORD_BLENDED_SLOT = 5,
  // The draw's RenderLodDraw.WallSides: which wall runs it keeps.
  RECORD_WALL_SIDES = 6,
  CULL_RECORD_HEADER = 7,
  CULL_RECORD_UINTS = CULL_RECORD_HEADER + LOD_RUNS,
  CULL_RUN_GROUP_SHIFT = 16,
  CULL_WORKGROUP = 64,
  // Counters (see lod_cull.comp, whose indices must match): the opaque and
  // border draw counts of phase 1 (or the single pass) and of phase 2, then
  // statistics.
  COUNTER_OPAQUE = 0,
  COUNTER_BORDER = 1,
  COUNTER_PHASE2_OPAQUE = 2,
  COUNTER_PHASE2_BORDER = 3,
  COUNTER_FRUSTUM_CULLED = 4,
  COUNTER_CANDIDATE_RUNS = 5,
  COUNTER_FACING_CULLED = 6,
  COUNTER_PHASE1_COMMANDS = 7,
  COUNTER_PHASE1_QUADS = 8,
  COUNTER_PHASE2_COMMANDS = 9,
  COUNTER_PHASE2_QUADS = 10,
  COUNTER_HIZ_CULLED = 11,
  COUNTER_TRANSLUCENT_COMMANDS = 13,
  COUNTER_TRANSLUCENT_QUADS = 14,
  COUNTER_UINTS = 16,
  BINDING_META = 0,
  BINDING_CULL = 1,
  BINDING_COMMANDS = 2,
  BINDING_COUNTERS = 3,
  BINDING_VISIBILITY = 4,
  // uPhase in lod_cull.comp.
  PHASE_SINGLE = 0,
  PHASE_FIRST = 1,
  PHASE_SECOND = 2,
  PHASE_TRANSLUCENT = 3,
  // Hi-Z: levels 1..HIZ_MAX_LEVELS-1 in one R32F atlas (see lod_hiz.comp).
  HIZ_MAX_LEVELS = 16,
  HIZ_LEVEL_FIELDS = 4,
  // lod_hiz.comp: a 16x16 workgroup writes five levels from one source level.
  HIZ_WORKGROUP = 16,
  HIZ_LEVELS_PER_DISPATCH = 5,
  HIZ_IMAGE_UNIT = 0
};

// ARB_indirect_parameters / GL 4.6 tokens, absent from the 4.3 loader.
#define LOD_PARAMETER_BUFFER 0x80EEU
#define LOD_PARAMETER_BUFFER_BARRIER_BIT 0x00001000U
// ARB_clip_control / GL 4.5 tokens.
#define LOD_LOWER_LEFT 0x8CA1U
#define LOD_NEGATIVE_ONE_TO_ONE 0x935EU
#define LOD_ZERO_TO_ONE 0x935FU

// The LOD projection: its near plane well inside the 1:1 disc and its far
// plane past the largest view distance (2048 chunks = 32768 blocks). With
// reversed-Z the far plane is at infinity instead.
#define LOD_NEAR_PLANE 8.0
#define LOD_FAR_PLANE 40000.0
// The hand-off sphere sits just inside the 1:1 far plane, so the plane never
// cuts 1:1 geometry the sphere keeps.
#define LOD_NEAR_FAR_CLIP_OFFSET 1.0
#define LOD_HAND_OFF_RADIUS (GL_MATH_CULL_FAR - LOD_NEAR_FAR_CLIP_OFFSET)

typedef struct {
  GLuint Count;
  GLuint InstanceCount;
  GLuint FirstIndex;
  GLint BaseVertex;
  GLuint BaseInstance;
} LodIndirectCommand;

typedef struct {
  int FirstPage;
  int PageCount;
  int VertexCount;
  int RunCount;
  // Runs from this one on are see-through faces, drawn blended.
  int OpaqueRunCount;
  // Group << CULL_RUN_GROUP_SHIFT | quads, per run.
  uint32_t Runs[LOD_RUNS];
  bool Used;
} LodMeshRecord;

typedef struct {
  int FirstPage;
  int PageCount;
  uint64_t Frame;
} LodPendingRun;

typedef struct {
  GLuint Program;
  GLint ViewProj;
  GLint CameraBlock;
  GLint CameraFrac;
  GLint MediumDistance;
  GLint MediumColor;
} LodProgram;

// The uniforms of lod_translucent.frag's water.
typedef struct {
  GLint DepthTerms;
  GLint EmptyDepth;
  GLint Layer;
} WaterUniforms;

// The fog every LOD shader applies (see lod_opaque.frag).
typedef struct {
  bool Enabled;
  float Start;
  float End;
  float Color[3];
} LodFog;

typedef struct {
  GLuint Program;
  GLint ViewProj;
  GLint CameraBlock;
  GLint CameraFrac;
  GLint OpaqueCount;
  GLint OpaqueRuns;
  GLint Total;
  GLint Compact;
  GLint CullEnabled;
  GLint Phase;
  GLint PhaseBase;
  GLint Viewport;
  GLint HizTop;
  GLint HizLevels;
  GLint UseHiz;
  GLint ReversedZ;
} CullProgram;

typedef struct {
  GLuint Program;
  GLint Source;
  GLint Top;
  GLint Levels;
  GLint Reversed;
} HizProgram;

// A run of free arena pages.
typedef struct {
  int First;
  int Count;
} FreeRun;

typedef struct {
  int64_t ListVertices;
  // Free page runs, in no order, each as large as its free neighbours allow
  // (released pages merge with them). RunStartingAt and RunEndingAt map a
  // run's first and last page to its index, -1 on every other page, so the
  // merge costs nothing per page.
  FreeRun *FreeRuns;
  int FreeRunCount;
  int FreeRunCapacity;
  int *RunStartingAt;
  int *RunEndingAt;
  LodMeshRecord *Meshes;
  int *FreeMeshes;
  int64_t LiveVertices;
  LodPendingRun *Pending;
  uint64_t Frame;
  int32_t *Meta;
  uint32_t *CullRecords;
  RenderLodStats Stats;

  GLuint SharedIndexBuffer;
  GLuint Vbo;
  GLuint Vao;
  GLuint InstanceVbo;
  GLuint MetaSsbo[LIST_RING_SLOTS];
  GLuint CullSsbo[LIST_RING_SLOTS];
  int MetaCapacity[LIST_RING_SLOTS];
  int CullCapacity[LIST_RING_SLOTS];
  int ListRing;
  GLuint CommandBuffer;
  size_t CommandCapacity;
  GLuint CounterBuffer;
  GLuint CoverageTex;
  // Per mesh: visible when last tested (see lod_cull.comp).
  GLuint VisibilitySsbo;
  // The Hi-Z atlas; HizLevels holds, per level, its first row, width and
  // height (level 0 is the screen, level k covers 2^k x 2^k pixels).
  GLuint HizTex;
  int HizTop;

  // The section list last sent to the GPU.
  uint32_t ListRevision;
  int ListOpaque;
  int ListBorder;
  // Command slots: one per face run, opaque sections' first; and one per
  // see-through run for the blended pass.
  int ListOpaqueRuns;
  int ListRuns;
  int ListBlendedRuns;

  int ArenaPages;
  int ArenaMaxPages;
  // Pages held by meshes or waiting out their release delay.
  int UsedPages;
  // The free runs disagreed with the used pages once (see CheckFreeRuns).
  bool FreeRunsReported;
  // Bumped when pages come free or the arena grows (RenderLodArenaGeneration).
  uint32_t ArenaGeneration;
  int FreeMeshCount;
  int MeshCapacity;
  int LiveMeshes;
  int PendingCount;
  int PendingCapacity;

  // Copy of the default framebuffer's depth, the remap's input. Water of the
  // chunks reads it too (see GlFrameDepth).
  GLuint DepthCopyTex;
  GLuint FboCopy;
  // The LOD pass's own colour (zero alpha where it drew nothing) and depth,
  // a texture so the Hi-Z pyramid and water can read it.
  GLuint LodColorTex;
  GLuint DepthLodTex;
  // What water reads of it on a driver without a texture barrier, else 0.
  GLuint DepthReadTex;
  GLuint FboLod;
  int Width;
  int Height;

  GLuint CompositeProgram;
  GLuint RemapProgram;
  GLuint RemapVao;
  GLint RemapNear;
  GLint RemapLod;
  GLint RemapReversed;
  // Sections Meta and CullRecords have room for; grown on demand.
  int ListCapacity;
  int CheckedFrames;

  LodProgram Opaque;
  LodProgram Border;
  LodProgram Translucent;
  HizProgram Hiz;
  CullProgram Cull;
  GLint HizLevels[HIZ_MAX_LEVELS][HIZ_LEVEL_FIELDS];

  bool Active;
  bool UseIndirectCount;
  bool CullEnabled;
  bool HizEnabled;
  bool ReversedZ;
  bool HasList;
  // Set by GlLodDraw until the frame ends.
  bool FrameDepthReady;
  GlFrameDepth FrameDepth;
  WaterUniforms Water;
} GlLodState;

static GlLodState *GetLodState(void) {
  static GlLodState State;
  return &State;
}

bool GlLodActive(void) { return GetLodState()->Active; }

float GlLodHandOffRadius(void) { return (float)LOD_HAND_OFF_RADIUS; }

static const void *BufferOffset(size_t Offset) {
  union {
    uintptr_t Offset;
    const void *Pointer;
  } Converted = {.Offset = (uintptr_t)Offset};
  return Converted.Pointer;
}

// lod.vert's uLeafLayers: one bit per block texture layer, set for leaves,
// which the LOD shaders give a grain.
enum {
  LAYERS_PER_WORD = 32,
  LEAF_WORDS = MAX_BLOCK_TEXTURES / LAYERS_PER_WORD,
  LEAF_VECTORS = 32
};
_Static_assert(LEAF_WORDS == LEAF_VECTORS * 4, "uLeafLayers holds every layer");

static void UploadLeafLayers(GLuint Program) {
  GLuint Words[LEAF_WORDS] = {0};
  int Layers = GetBlockTextureCount();
  for (int Layer = 0; Layer < Layers && Layer < MAX_BLOCK_TEXTURES; Layer++) {
    if (strstr(GetBlockTextureName(Layer), "leaves") != NULL) {
      Words[Layer / LAYERS_PER_WORD] |= 1U << (unsigned)(Layer % LAYERS_PER_WORD);
    }
  }
  glUniform4uiv(glGetUniformLocation(Program, "uLeafLayers"),
                LEAF_VECTORS, Words);
}

static LodProgram LoadLodProgram(const char *FragmentPath, const LodFog *Fog,
                                  bool DrawSkirts) {
  LodProgram Result = {0};
  Result.Program = GlLinkShaderProgram("assets/shaders/lod.vert", FragmentPath);
  Result.ViewProj = glGetUniformLocation(Result.Program, "uViewProj");
  Result.CameraBlock = glGetUniformLocation(Result.Program, "uCameraBlock");
  Result.CameraFrac = glGetUniformLocation(Result.Program, "uCameraFrac");
  Result.MediumDistance = glGetUniformLocation(Result.Program, "uMediumDistance");
  Result.MediumColor = glGetUniformLocation(Result.Program, "uMediumColor");
  glUseProgram(Result.Program);
  glUniform1i(glGetUniformLocation(Result.Program, "uBlockArray"), BLOCK_UNIT);
  glUniform1i(glGetUniformLocation(Result.Program, "uCoverage"), COVERAGE_UNIT);
  glUniform1iv(glGetUniformLocation(Result.Program, "uOverlayLayers"),
               OVERLAY_SLOT_COUNT, GetOverlaySlotLayers());
  // No slot holds plants until GlLodSetPlants.
  glUniform1i(glGetUniformLocation(Result.Program, "uPlantFirst"), RENDER_LOD_SLOTS);
  glUniform3iv(glGetUniformLocation(Result.Program, "uSideCapTriples"),
               SIDE_CAP_MAX, GetSideCapTriples());
  glUniform1i(glGetUniformLocation(Result.Program, "uSideCapCount"),
              GetSideCapCount());
  UploadLeafLayers(Result.Program);
  glUniform1i(glGetUniformLocation(Result.Program, "uFogEnabled"), Fog->Enabled ? 1 : 0);
  glUniform2f(glGetUniformLocation(Result.Program, "uFogRange"), Fog->Start, Fog->End);
  glUniform1f(glGetUniformLocation(Result.Program, "uFloorEnd"), Fog->End);
  glUniform3fv(glGetUniformLocation(Result.Program, "uFogColor"), 1, Fog->Color);
  glUniform1f(glGetUniformLocation(Result.Program, "uHandOffRadius"),
              (float)LOD_HAND_OFF_RADIUS);
  glUniform1i(glGetUniformLocation(Result.Program, "uDrawSkirts"), DrawSkirts ? 1 : 0);
  // lod.vert snaps water tops onto this one level. Water above the sea
  // (worldgen v2 step B3 rivers and lakes) needs the column's own level.
  glUniform1i(glGetUniformLocation(Result.Program, "uSeaLevel"), SEA_LEVEL);
  glUseProgram(0);
  return Result;
}

static CullProgram LoadCullProgram(void) {
  CullProgram Result = {0};
  Result.Program = GlLinkComputeProgram("assets/shaders/lod_cull.comp");
  Result.ViewProj = glGetUniformLocation(Result.Program, "uViewProj");
  Result.CameraBlock = glGetUniformLocation(Result.Program, "uCameraBlock");
  Result.CameraFrac = glGetUniformLocation(Result.Program, "uCameraFrac");
  Result.OpaqueCount = glGetUniformLocation(Result.Program, "uOpaqueCount");
  Result.OpaqueRuns = glGetUniformLocation(Result.Program, "uOpaqueRuns");
  Result.Total = glGetUniformLocation(Result.Program, "uTotal");
  Result.Compact = glGetUniformLocation(Result.Program, "uCompact");
  Result.CullEnabled = glGetUniformLocation(Result.Program, "uCullEnabled");
  Result.Phase = glGetUniformLocation(Result.Program, "uPhase");
  Result.PhaseBase = glGetUniformLocation(Result.Program, "uPhaseBase");
  Result.Viewport = glGetUniformLocation(Result.Program, "uViewport");
  Result.HizTop = glGetUniformLocation(Result.Program, "uHizTop");
  Result.HizLevels = glGetUniformLocation(Result.Program, "uHizLevels");
  Result.UseHiz = glGetUniformLocation(Result.Program, "uUseHiz");
  Result.ReversedZ = glGetUniformLocation(Result.Program, "uReversedZ");
  return Result;
}

static HizProgram LoadHizProgram(void) {
  HizProgram Result = {0};
  Result.Program = GlLinkComputeProgram("assets/shaders/lod_hiz.comp");
  Result.Source = glGetUniformLocation(Result.Program, "uSource");
  Result.Top = glGetUniformLocation(Result.Program, "uTop");
  Result.Levels = glGetUniformLocation(Result.Program, "uHizLevels");
  Result.Reversed = glGetUniformLocation(Result.Program, "uReversed");
  glUseProgram(Result.Program);
  glUniform1i(glGetUniformLocation(Result.Program, "uDepth"), DEPTH_UNIT);
  glUseProgram(0);
  return Result;
}

static void DeleteTargets(GlLodState *State) {
  GLuint Framebuffers[2] = {State->FboCopy, State->FboLod};
  for (int Idx = 0; Idx < 2; Idx++) {
    if (Framebuffers[Idx] != 0) {
      glDeleteFramebuffers(1, &Framebuffers[Idx]);
    }
  }
  GLuint Textures[] = {State->DepthCopyTex, State->LodColorTex,
                       State->DepthLodTex, State->DepthReadTex, State->HizTex};
  for (size_t Idx = 0; Idx < sizeof(Textures) / sizeof(Textures[0]); Idx++) {
    if (Textures[Idx] != 0) {
      glDeleteTextures(1, &Textures[Idx]);
    }
  }
  State->FboCopy = 0;
  State->FboLod = 0;
  State->DepthLodTex = 0;
  State->DepthReadTex = 0;
  State->HizTex = 0;
  State->HizTop = 0;
  State->DepthCopyTex = 0;
  State->LodColorTex = 0;
  State->Width = 0;
  State->Height = 0;
}

static GLuint CreateTargetTexture(GLenum Internal, GLenum Format, GLenum Type,
                                  int Width, int Height) {
  GLuint Texture = 0;
  glGenTextures(1, &Texture);
  glBindTexture(GL_TEXTURE_2D, Texture);
  glTexImage2D(GL_TEXTURE_2D, 0, (GLint)Internal, Width, Height, 0, Format,
               Type, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
  glBindTexture(GL_TEXTURE_2D, 0);
  return Texture;
}

// Lays out levels 1.. of the Hi-Z pyramid for a Width x Height frame, one
// under the other in the atlas: level k is ceil(Width / 2^k) x
// ceil(Height / 2^k), down to the level where both are 1. Creates the atlas.
static void CreateHizAtlas(GlLodState *State, int Width, int Height) {
  memset(State->HizLevels, 0, sizeof(State->HizLevels));
  State->HizLevels[0][1] = Width;
  State->HizLevels[0][2] = Height;
  int Rows = 0;
  int Level = 1;
  for (; Level < HIZ_MAX_LEVELS; Level++) {
    int Size = 1 << Level;
    int LevelWidth = (Width + Size - 1) >> Level;
    int LevelHeight = (Height + Size - 1) >> Level;
    State->HizLevels[Level][0] = Rows;
    State->HizLevels[Level][1] = LevelWidth;
    State->HizLevels[Level][2] = LevelHeight;
    State->HizLevels[Level][3] = 0;
    Rows += LevelHeight;
    if (LevelWidth == 1 && LevelHeight == 1) {
      break;
    }
  }
  State->HizTop = (Level < HIZ_MAX_LEVELS) ? Level : HIZ_MAX_LEVELS - 1;
  State->HizTex = CreateTargetTexture(GL_R32F, GL_RED, GL_FLOAT,
                                      State->HizLevels[1][1], Rows);
}

// The depth copy matches the default framebuffer's 24/8 depth-stencil, which
// a depth blit requires; the LOD depth is 32-bit float, read by Hi-Z and by
// water.
static bool CreateTargets(GlLodState *State, int Width, int Height) {
  DeleteTargets(State);
  State->DepthCopyTex = CreateTargetTexture(
      GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, Width, Height);
  State->LodColorTex =
      CreateTargetTexture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, Width, Height);
  State->DepthLodTex = CreateTargetTexture(GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT,
                                           GL_FLOAT, Width, Height);
  if (GlCapsProcs()->TextureBarrier == NULL) {
    State->DepthReadTex = CreateTargetTexture(
        GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, Width, Height);
  }
  if (State->HizEnabled) {
    CreateHizAtlas(State, Width, Height);
  }

  glGenFramebuffers(1, &State->FboCopy);
  glBindFramebuffer(GL_FRAMEBUFFER, State->FboCopy);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                         GL_TEXTURE_2D, State->DepthCopyTex, 0);
  glDrawBuffer(GL_NONE);
  glReadBuffer(GL_NONE);
  bool CopyComplete =
      glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

  glGenFramebuffers(1, &State->FboLod);
  glBindFramebuffer(GL_FRAMEBUFFER, State->FboLod);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         State->LodColorTex, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D,
                         State->DepthLodTex, 0);
  bool LodComplete =
      glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  if (!CopyComplete || !LodComplete) {
    LogWarn("RENDER: LOD framebuffers incomplete at %dx%d", Width, Height);
    DeleteTargets(State);
    return false;
  }
  State->Width = Width;
  State->Height = Height;
  return true;
}

static size_t PageBytes(int Pages) {
  return (size_t)Pages * LOD_PAGE_VERTICES * sizeof(ChunkVertex);
}

static bool CreateArena(GlLodState *State) {
  glGenBuffers(1, &State->Vbo);
  glBindBuffer(GL_ARRAY_BUFFER, State->Vbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)PageBytes(State->ArenaPages), NULL,
               GL_DYNAMIC_DRAW);

  // Identity: draw i reads section record i through its baseInstance.
  uint32_t *Ids = (uint32_t *)malloc(sizeof(uint32_t) * LOD_MAX_DRAWS);
  if (Ids == NULL) {
    return false;
  }
  for (int Idx = 0; Idx < LOD_MAX_DRAWS; Idx++) {
    Ids[Idx] = (uint32_t)Idx;
  }
  glGenBuffers(1, &State->InstanceVbo);
  glBindBuffer(GL_ARRAY_BUFFER, State->InstanceVbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(uint32_t) * LOD_MAX_DRAWS),
               Ids, GL_STATIC_DRAW);
  free(Ids);

  glGenVertexArrays(1, &State->Vao);
  glBindVertexArray(State->Vao);
  glBindBuffer(GL_ARRAY_BUFFER, State->Vbo);
  glEnableVertexAttribArray(ATTRIB_VERTEX);
  glVertexAttribIPointer(ATTRIB_VERTEX, 2, GL_UNSIGNED_INT,
                         (GLsizei)sizeof(ChunkVertex), BufferOffset(0));
  glBindBuffer(GL_ARRAY_BUFFER, State->InstanceVbo);
  glEnableVertexAttribArray(ATTRIB_SECTION);
  glVertexAttribIPointer(ATTRIB_SECTION, 1, GL_UNSIGNED_INT,
                         (GLsizei)sizeof(uint32_t), BufferOffset(0));
  glVertexAttribDivisor(ATTRIB_SECTION, 1);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, State->SharedIndexBuffer);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  glGenBuffers(LIST_RING_SLOTS, State->MetaSsbo);
  glGenBuffers(LIST_RING_SLOTS, State->CullSsbo);
  glGenBuffers(1, &State->CommandBuffer);
  glGenBuffers(1, &State->CounterBuffer);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, State->CounterBuffer);
  glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(sizeof(uint32_t) * COUNTER_UINTS),
               NULL, GL_DYNAMIC_DRAW);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  glGenVertexArrays(1, &State->RemapVao);
  if (State->HizEnabled) {
    // Every mesh starts visible, so a section is never hidden before a test.
    uint32_t Visible = 1U;
    glGenBuffers(1, &State->VisibilitySsbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, State->VisibilitySsbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 (GLsizeiptr)(sizeof(uint32_t) * (size_t)State->MeshCapacity), NULL,
                 GL_DYNAMIC_DRAW);
    glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER,
                      GL_UNSIGNED_INT, &Visible);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  }
  return true;
}

// Copies a buffer's first CopyBytes into a new one of NewBytes and deletes the
// old one; a frame still queued on the GPU keeps reading the old one, which
// GL deletes only once no command uses it.
static GLuint GrowBuffer(GLuint Old, size_t CopyBytes, size_t NewBytes) {
  GLuint Grown = 0;
  glGenBuffers(1, &Grown);
  glBindBuffer(GL_COPY_WRITE_BUFFER, Grown);
  glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)NewBytes, NULL, GL_DYNAMIC_DRAW);
  glBindBuffer(GL_COPY_READ_BUFFER, Old);
  glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
                      (GLsizeiptr)CopyBytes);
  glBindBuffer(GL_COPY_READ_BUFFER, 0);
  glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  glDeleteBuffers(1, &Old);
  return Grown;
}

// --- free runs -----------------------------------------------------------------
//
// Pages are handed out best fit: the smallest free run that holds the mesh,
// the lowest of equal ones. Taking from wherever a cursor stood instead cut
// the free space into thousands of runs a few pages long, so the arena kept
// growing with a quarter of it free; replaying recorded flights, best fit
// stops the growth near the pages actually used.

static void LinkRun(GlLodState *State, int Index) {
  const FreeRun *Run = &State->FreeRuns[Index];
  State->RunStartingAt[Run->First] = Index;
  State->RunEndingAt[Run->First + Run->Count - 1] = Index;
}

static void UnlinkRun(GlLodState *State, int Index) {
  const FreeRun *Run = &State->FreeRuns[Index];
  State->RunStartingAt[Run->First] = -1;
  State->RunEndingAt[Run->First + Run->Count - 1] = -1;
}

// The last run takes the removed one's index.
static void RemoveRun(GlLodState *State, int Index) {
  UnlinkRun(State, Index);
  int Last = --State->FreeRunCount;
  if (Index != Last) {
    State->FreeRuns[Index] = State->FreeRuns[Last];
    LinkRun(State, Index);
  }
}

// Returns Count pages from First to the free runs, merged with the free runs
// either side. False when the table cannot grow for a new run: the pages are
// then lost to the arena, which only costs room.
static bool ReleasePages(GlLodState *State, int First, int Count) {
  if (State->FreeRunCount == State->FreeRunCapacity) {
    int Capacity = State->FreeRunCapacity * 2;
    FreeRun *Grown = (FreeRun *)realloc(State->FreeRuns, sizeof(FreeRun) * (size_t)Capacity);
    if (Grown == NULL) {
      return false;
    }
    State->FreeRuns = Grown;
    State->FreeRunCapacity = Capacity;
  }
  int Start = First;
  int Length = Count;
  int Left = (Start > 0) ? State->RunEndingAt[Start - 1] : -1;
  if (Left >= 0) {
    Start = State->FreeRuns[Left].First;
    Length += State->FreeRuns[Left].Count;
    RemoveRun(State, Left);
  }
  int End = First + Count;
  int Right = (End < State->ArenaPages) ? State->RunStartingAt[End] : -1;
  if (Right >= 0) {
    Length += State->FreeRuns[Right].Count;
    RemoveRun(State, Right);
  }
  int Index = State->FreeRunCount++;
  State->FreeRuns[Index] = (FreeRun){.First = Start, .Count = Length};
  LinkRun(State, Index);
  return true;
}

// The first page of Pages taken from the best fitting free run, or -1.
static int TakePages(GlLodState *State, int Pages) {
  int Best = -1;
  for (int Index = 0; Index < State->FreeRunCount; Index++) {
    const FreeRun *Run = &State->FreeRuns[Index];
    if (Run->Count < Pages) {
      continue;
    }
    if (Best < 0 || Run->Count < State->FreeRuns[Best].Count ||
        (Run->Count == State->FreeRuns[Best].Count &&
         Run->First < State->FreeRuns[Best].First)) {
      Best = Index;
    }
  }
  if (Best < 0) {
    return -1;
  }
  FreeRun *Run = &State->FreeRuns[Best];
  int First = Run->First;
  if (Run->Count == Pages) {
    RemoveRun(State, Best);
  } else {
    UnlinkRun(State, Best);
    Run->First += Pages;
    Run->Count -= Pages;
    LinkRun(State, Best);
  }
  State->UsedPages += Pages;
  return First;
}

// Every page is either in a free run, whose tags point back at it, or used;
// logs once if not.
static void CheckFreeRuns(GlLodState *State) {
  int64_t FreePages = 0;
  bool Linked = true;
  for (int Index = 0; Index < State->FreeRunCount; Index++) {
    const FreeRun *Run = &State->FreeRuns[Index];
    FreePages += Run->Count;
    Linked = Linked && State->RunStartingAt[Run->First] == Index &&
             State->RunEndingAt[Run->First + Run->Count - 1] == Index;
  }
  if ((!Linked || FreePages + State->UsedPages != State->ArenaPages) &&
      !State->FreeRunsReported) {
    State->FreeRunsReported = true;
    LogWarn("RENDER: LOD arena runs inconsistent: %lld free + %d used pages of %d%s",
            (long long)FreePages, State->UsedPages, State->ArenaPages,
            Linked ? "" : ", tags off");
  }
}

// Grows the page tags from FromPages to ToPages, the new ones -1. False when
// memory runs out; a tag array already grown only holds unused room then.
static bool GrowRunTags(GlLodState *State, int FromPages, int ToPages) {
  int *Starting = (int *)realloc(State->RunStartingAt, sizeof(int) * (size_t)ToPages);
  if (Starting == NULL) {
    return false;
  }
  State->RunStartingAt = Starting;
  int *Ending = (int *)realloc(State->RunEndingAt, sizeof(int) * (size_t)ToPages);
  if (Ending == NULL) {
    return false;
  }
  State->RunEndingAt = Ending;
  for (int Page = FromPages; Page < ToPages; Page++) {
    State->RunStartingAt[Page] = -1;
    State->RunEndingAt[Page] = -1;
  }
  return true;
}

// Grows the arena by a quarter, at least ARENA_STEP_MB and NeededPages, up
// to its ceiling. False when it is already there or memory runs out.
static bool GrowArena(GlLodState *State, int NeededPages) {
  int Pages = State->ArenaPages;
  if (Pages >= State->ArenaMaxPages) {
    return false;
  }
  int Step = Pages / ARENA_GROWTH_DIVISOR;
  int MinStep = (int)(((int64_t)ARENA_STEP_MB << BYTES_TO_MB_SHIFT) / (int64_t)PageBytes(1));
  if (Step < MinStep) {
    Step = MinStep;
  }
  if (Step < NeededPages) {
    Step = NeededPages;
  }
  int Target = Pages + Step;
  if (Target > State->ArenaMaxPages) {
    Target = State->ArenaMaxPages;
  }
  if (!GrowRunTags(State, Pages, Target)) {
    return false;
  }
  State->Vbo = GrowBuffer(State->Vbo, PageBytes(Pages), PageBytes(Target));
  glBindVertexArray(State->Vao);
  glBindBuffer(GL_ARRAY_BUFFER, State->Vbo);
  glVertexAttribIPointer(ATTRIB_VERTEX, 2, GL_UNSIGNED_INT,
                         (GLsizei)sizeof(ChunkVertex), BufferOffset(0));
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  State->ArenaPages = Target;
  // The new pages join the free run that ends where the arena did, if any.
  (void)ReleasePages(State, Pages, Target - Pages);
  State->ArenaGeneration++;
  State->Stats.ArenaCapacityBytes = (int64_t)PageBytes(Target);
  LogInfo("RENDER: LOD arena grown to %lld MB (ceiling %lld MB)",
          (long long)(PageBytes(Target) >> BYTES_TO_MB_SHIFT),
          (long long)(PageBytes(State->ArenaMaxPages) >> BYTES_TO_MB_SHIFT));
  return true;
}

// Doubles the mesh records and their Hi-Z visibility flags (new ones start
// visible). False when memory runs out.
static bool GrowMeshes(GlLodState *State) {
  int Old = State->MeshCapacity;
  int Target = Old * 2;
  LodMeshRecord *Meshes =
      (LodMeshRecord *)realloc(State->Meshes, sizeof(LodMeshRecord) * (size_t)Target);
  if (Meshes == NULL) {
    return false;
  }
  State->Meshes = Meshes;
  memset(Meshes + Old, 0, sizeof(LodMeshRecord) * (size_t)(Target - Old));
  int *Free = (int *)realloc(State->FreeMeshes, sizeof(int) * (size_t)Target);
  if (Free == NULL) {
    return false;
  }
  State->FreeMeshes = Free;
  for (int Idx = Target - 1; Idx >= Old; Idx--) {
    State->FreeMeshes[State->FreeMeshCount++] = Idx;
  }
  State->MeshCapacity = Target;
  if (State->HizEnabled) {
    uint32_t Visible = 1U;
    State->VisibilitySsbo = GrowBuffer(State->VisibilitySsbo, sizeof(uint32_t) * (size_t)Old,
                                       sizeof(uint32_t) * (size_t)Target);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, State->VisibilitySsbo);
    glClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI,
                         (GLintptr)(sizeof(uint32_t) * (size_t)Old),
                         (GLsizeiptr)(sizeof(uint32_t) * (size_t)(Target - Old)),
                         GL_RED_INTEGER, GL_UNSIGNED_INT, &Visible);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  }
  return true;
}

static bool CreateCoverage(GlLodState *State) {
  size_t Words = (size_t)RENDER_LOD_COVERAGE_SPAN * RENDER_LOD_COVERAGE_SPAN *
                 RENDER_LOD_COVERAGE_WORDS;
  uint32_t *Zero = (uint32_t *)calloc(Words, sizeof(uint32_t));
  if (Zero == NULL) {
    return false;
  }
  glGenTextures(1, &State->CoverageTex);
  glBindTexture(GL_TEXTURE_2D, State->CoverageTex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, RENDER_LOD_COVERAGE_SPAN,
               RENDER_LOD_COVERAGE_SPAN, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, Zero);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
  glBindTexture(GL_TEXTURE_2D, 0);
  free(Zero);
  return true;
}

// Grows the section record buffers to hold Count sections; false (and the
// buffers unchanged) when memory runs out.
static bool EnsureListCapacity(GlLodState *State, int Count) {
  if (Count <= State->ListCapacity) {
    return true;
  }
  int Capacity = (State->ListCapacity > 0) ? State->ListCapacity : LIST_INITIAL_CAPACITY;
  while (Capacity < Count) {
    Capacity *= 2;
  }
  int32_t *Meta = (int32_t *)realloc(
      State->Meta, sizeof(int32_t) * LOD_META_COMPONENTS * (size_t)Capacity);
  if (Meta == NULL) {
    return false;
  }
  State->Meta = Meta;
  uint32_t *Records = (uint32_t *)realloc(
      State->CullRecords, sizeof(uint32_t) * CULL_RECORD_UINTS * (size_t)Capacity);
  if (Records == NULL) {
    return false;
  }
  State->CullRecords = Records;
  State->ListCapacity = Capacity;
  return true;
}

bool GlLodInit(GLuint SharedIndexBuffer, const GlLodOptions *Options) {
  GlLodState *State = GetLodState();
  *State = (GlLodState){0};
  State->SharedIndexBuffer = SharedIndexBuffer;
  State->UseIndirectCount = Options->UseIndirectCount;
  State->CullEnabled = Options->Cull;
  State->HizEnabled = Options->Cull && Options->HiZ;
  State->ReversedZ = Options->ReversedZ;
  State->ArenaMaxPages =
      (int)(Options->ArenaLimitBytes / (int64_t)PageBytes(1));
  State->ArenaPages = (int)(((int64_t)ARENA_INITIAL_MB << BYTES_TO_MB_SHIFT) /
                            (int64_t)PageBytes(1));
  if (State->ArenaPages > State->ArenaMaxPages) {
    State->ArenaPages = State->ArenaMaxPages;
  }
  State->MeshCapacity = MESH_INITIAL_CAPACITY;
  State->FreeRuns = (FreeRun *)malloc(sizeof(FreeRun) * FREE_RUNS_INITIAL);
  State->FreeRunCapacity = FREE_RUNS_INITIAL;
  State->Meshes = (LodMeshRecord *)calloc((size_t)State->MeshCapacity, sizeof(LodMeshRecord));
  State->FreeMeshes = (int *)malloc(sizeof(int) * (size_t)State->MeshCapacity);
  // The whole arena starts as one free run.
  bool RunsReady = State->FreeRuns != NULL && GrowRunTags(State, 0, State->ArenaPages) &&
                   ReleasePages(State, 0, State->ArenaPages);
  if (!RunsReady || State->Meshes == NULL ||
      State->FreeMeshes == NULL || !EnsureListCapacity(State, LIST_INITIAL_CAPACITY) ||
      !CreateArena(State) || !CreateCoverage(State)) {
    GlLodShutdown();
    LogWarn("RENDER: could not create the LOD resources; LOD stays off");
    return false;
  }
  for (int Idx = 0; Idx < State->MeshCapacity; Idx++) {
    State->FreeMeshes[Idx] = State->MeshCapacity - 1 - Idx;
  }
  State->FreeMeshCount = State->MeshCapacity;

  State->CompositeProgram = GlLinkShaderProgram(
      "assets/shaders/depth_remap.vert", "assets/shaders/lod_composite.frag");
  glUseProgram(State->CompositeProgram);
  glUniform1i(glGetUniformLocation(State->CompositeProgram, "uLodColor"),
              LOD_COLOR_UNIT);
  glUseProgram(0);
  State->RemapProgram = GlLinkShaderProgram("assets/shaders/depth_remap.vert",
                                            "assets/shaders/depth_remap.frag");
  State->RemapNear = glGetUniformLocation(State->RemapProgram, "uNear");
  State->RemapLod = glGetUniformLocation(State->RemapProgram, "uLod");
  State->RemapReversed = glGetUniformLocation(State->RemapProgram, "uReversed");
  glUseProgram(State->RemapProgram);
  glUniform1i(glGetUniformLocation(State->RemapProgram, "uDepthNear"),
              DEPTH_UNIT);
  glUseProgram(0);
  // The fog reaches the sky colour at FogEnd and starts a quarter before it.
  LodFog Fog = {.Enabled = Options->Fog,
                .Start = Options->FogEnd * LOD_FOG_START_FRACTION,
                .End = Options->FogEnd,
                .Color = {Options->FogColor[0], Options->FogColor[1],
                          Options->FogColor[2]}};
  State->Opaque = LoadLodProgram("assets/shaders/lod_opaque.frag", &Fog, false);
  State->Border = LoadLodProgram("assets/shaders/lod_border.frag", &Fog, true);
  State->Translucent = LoadLodProgram("assets/shaders/lod_translucent.frag", &Fog, false);
  State->Water.DepthTerms =
      glGetUniformLocation(State->Translucent.Program, "uDepthTerms");
  State->Water.EmptyDepth =
      glGetUniformLocation(State->Translucent.Program, "uEmptyDepth");
  State->Water.Layer = glGetUniformLocation(State->Translucent.Program, "uWaterLayer");
  glUseProgram(State->Translucent.Program);
  glUniform1i(glGetUniformLocation(State->Translucent.Program, "uOpaqueDepth"),
              DEPTH_UNIT);
  glUseProgram(0);
  State->Cull = LoadCullProgram();
  if (State->HizEnabled) {
    State->Hiz = LoadHizProgram();
  }

  State->Stats.ArenaCapacityBytes = (int64_t)PageBytes(State->ArenaPages);
  State->Stats.ArenaLimitBytes = (int64_t)PageBytes(State->ArenaMaxPages);
  State->Stats.ReversedZ = State->ReversedZ;
  State->Active = true;
  LogInfo("RENDER: LOD pipeline on: arena %lld MB growing to %lld MB in %d-vertex "
          "pages, projection %.0f..%s, %s (32-bit float LOD depth), 1:1 left in the "
          "default framebuffer, GPU cull%s into a %s command list, Hi-Z occlusion %s, "
          "fog %s (%.0f..%.0f blocks)",
          (long long)(State->Stats.ArenaCapacityBytes >> BYTES_TO_MB_SHIFT),
          (long long)(State->Stats.ArenaLimitBytes >> BYTES_TO_MB_SHIFT), LOD_PAGE_VERTICES,
          LOD_NEAR_PLANE, State->ReversedZ ? "infinity" : "40000",
          State->ReversedZ ? "reversed-Z" : "standard depth",
          Options->Cull ? "" : " (off: --lod-cull off)",
          Options->UseIndirectCount ? "compacted (indirect count)" : "fixed (zeroed)",
          State->HizEnabled ? "on (two phases)" : "off", Options->Fog ? "on" : "off",
          (double)Fog.Start, (double)Fog.End);
  State->Stats.IndirectCount = Options->UseIndirectCount;
  State->Stats.HiZ = State->HizEnabled;
  return true;
}

static void DeleteBuffer(GLuint *Buffer) {
  if (*Buffer != 0) {
    glDeleteBuffers(1, Buffer);
    *Buffer = 0;
  }
}

void GlLodShutdown(void) {
  GlLodState *State = GetLodState();
  DeleteTargets(State);
  DeleteBuffer(&State->Vbo);
  DeleteBuffer(&State->InstanceVbo);
  for (int Slot = 0; Slot < LIST_RING_SLOTS; Slot++) {
    DeleteBuffer(&State->MetaSsbo[Slot]);
    DeleteBuffer(&State->CullSsbo[Slot]);
  }
  DeleteBuffer(&State->CommandBuffer);
  DeleteBuffer(&State->CounterBuffer);
  DeleteBuffer(&State->VisibilitySsbo);
  if (State->Vao != 0) {
    glDeleteVertexArrays(1, &State->Vao);
  }
  if (State->RemapVao != 0) {
    glDeleteVertexArrays(1, &State->RemapVao);
  }
  if (State->CoverageTex != 0) {
    glDeleteTextures(1, &State->CoverageTex);
  }
  GLuint Programs[] = {State->RemapProgram, State->CompositeProgram,
                       State->Opaque.Program, State->Border.Program,
                       State->Cull.Program, State->Hiz.Program,
                       State->Translucent.Program};
  for (size_t Idx = 0; Idx < sizeof(Programs) / sizeof(Programs[0]); Idx++) {
    if (Programs[Idx] != 0) {
      glDeleteProgram(Programs[Idx]);
    }
  }
  free(State->FreeRuns);
  free(State->RunStartingAt);
  free(State->RunEndingAt);
  free(State->Meshes);
  free(State->FreeMeshes);
  free(State->Pending);
  free(State->Meta);
  free(State->CullRecords);
  *State = (GlLodState){0};
}

// --- arena -------------------------------------------------------------------

RenderLodMesh GlLodUploadMesh(const ChunkVertex *Vertices,
                              const RenderLodRun *Runs, int RunCount,
                              int OpaqueRunCount) {
  GlLodState *State = GetLodState();
  int VertexCount = 0;
  for (int Run = 0; Run < RunCount; Run++) {
    VertexCount += Runs[Run].Quads * LOD_VERTICES_PER_QUAD;
  }
  if (!State->Active || VertexCount <= 0 || RunCount > LOD_RUNS ||
      (State->FreeMeshCount == 0 && !GrowMeshes(State))) {
    return RENDER_LOD_MESH_INVALID;
  }
  if (State->FreeMeshCount <= 0) {
    return RENDER_LOD_MESH_INVALID;
  }
  int Pages = (VertexCount + LOD_PAGE_VERTICES - 1) >> LOD_PAGE_SHIFT;
  int First = TakePages(State, Pages);
  while (First < 0 && GrowArena(State, Pages)) {
    First = TakePages(State, Pages);
  }
  if (First < 0) {
    return RENDER_LOD_MESH_INVALID;
  }
  glBindBuffer(GL_ARRAY_BUFFER, State->Vbo);
  glBufferSubData(GL_ARRAY_BUFFER,
                  (GLintptr)((size_t)First * LOD_PAGE_VERTICES * sizeof(ChunkVertex)),
                  (GLsizeiptr)((size_t)VertexCount * sizeof(ChunkVertex)), Vertices);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  int Mesh = State->FreeMeshes[--State->FreeMeshCount];
  State->Meshes[Mesh] = (LodMeshRecord){
      .FirstPage = First, .PageCount = Pages, .VertexCount = VertexCount, .Used = true};
  LodMeshRecord *Record = &State->Meshes[Mesh];
  Record->RunCount = RunCount;
  Record->OpaqueRunCount = OpaqueRunCount;
  for (int Run = 0; Run < RunCount; Run++) {
    Record->Runs[Run] = ((uint32_t)Runs[Run].Group << CULL_RUN_GROUP_SHIFT) |
                        (uint32_t)Runs[Run].Quads;
  }
  State->LiveMeshes++;
  State->LiveVertices += VertexCount;
  if (State->HizEnabled) {
    uint32_t Visible = 1U;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, State->VisibilitySsbo);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)((size_t)Mesh * sizeof(uint32_t)),
                    (GLsizeiptr)sizeof(Visible), &Visible);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  }
  return Mesh;
}

void GlLodFreeMesh(RenderLodMesh Mesh) {
  GlLodState *State = GetLodState();
  if (Mesh < 0 || Mesh >= State->MeshCapacity || !State->Meshes[Mesh].Used) {
    return;
  }
  LodMeshRecord *Record = &State->Meshes[Mesh];
  State->LiveVertices -= Record->VertexCount;
  if (State->PendingCount == State->PendingCapacity) {
    int Capacity = (State->PendingCapacity > 0) ? State->PendingCapacity * 2 : PENDING_INITIAL;
    LodPendingRun *Grown = (LodPendingRun *)realloc(
        State->Pending, (size_t)Capacity * sizeof(LodPendingRun));
    if (Grown == NULL) {
      // Better a leaked run than vertices overwritten mid-frame.
      Record->Used = false;
      State->FreeMeshes[State->FreeMeshCount++] = Mesh;
      State->LiveMeshes--;
      return;
    }
    State->Pending = Grown;
    State->PendingCapacity = Capacity;
  }
  State->Pending[State->PendingCount++] = (LodPendingRun){
      .FirstPage = Record->FirstPage, .PageCount = Record->PageCount,
      .Frame = State->Frame};
  Record->Used = false;
  State->FreeMeshes[State->FreeMeshCount++] = Mesh;
  State->LiveMeshes--;
}

void GlLodEndFrame(void) {
  GlLodState *State = GetLodState();
  if (!State->Active) {
    return;
  }
  State->Frame++;
  State->FrameDepthReady = false;
  int Kept = 0;
  for (int Idx = 0; Idx < State->PendingCount; Idx++) {
    LodPendingRun Run = State->Pending[Idx];
    if (State->Frame - Run.Frame >= LOD_RELEASE_DELAY_FRAMES) {
      // Pages the table had no room for stay out of use (counted as used).
      if (ReleasePages(State, Run.FirstPage, Run.PageCount)) {
        State->UsedPages -= Run.PageCount;
      }
      State->ArenaGeneration++;
    } else {
      State->Pending[Kept++] = Run;
    }
  }
  State->PendingCount = Kept;
  if (State->Frame % FREE_RUN_CHECK_FRAMES == 0U) {
    CheckFreeRuns(State);
  }
}

uint32_t GlLodArenaGeneration(void) { return GetLodState()->ArenaGeneration; }

void GlLodSetCoverage(int ColumnX, int ColumnZ,
                      const uint32_t Words[RENDER_LOD_COVERAGE_WORDS]) {
  GlLodState *State = GetLodState();
  if (!State->Active) {
    return;
  }
  int TexelX = ColumnX & (RENDER_LOD_COVERAGE_SPAN - 1);
  int TexelZ = ColumnZ & (RENDER_LOD_COVERAGE_SPAN - 1);
  glBindTexture(GL_TEXTURE_2D, State->CoverageTex);
  glTexSubImage2D(GL_TEXTURE_2D, 0, TexelX, TexelZ, 1, 1, GL_RGBA_INTEGER,
                  GL_UNSIGNED_INT, Words);
  glBindTexture(GL_TEXTURE_2D, 0);
}

// --- drawing -------------------------------------------------------------------

static void UseLodProgram(const LodProgram *Program, const float ViewProj[MAT4_FLOATS],
                          const int CameraBlock[3], const float CameraFrac[3]) {
  glUseProgram(Program->Program);
  glUniformMatrix4fv(Program->ViewProj, 1, GL_FALSE, ViewProj);
  glUniform3i(Program->CameraBlock, CameraBlock[0], CameraBlock[1], CameraBlock[2]);
  glUniform3f(Program->CameraFrac, CameraFrac[0], CameraFrac[1], CameraFrac[2]);
}

// The default framebuffer's depth, copied and rewritten into the LOD
// projection in the LOD depth buffer; the LOD colour is cleared to zero alpha.
static void RemapDepth(const GlLodState *State, float LodM10, float LodM14,
                       const GlLodFrame *Frame) {
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, State->FboCopy);
  glBlitFramebuffer(0, 0, Frame->Width, Frame->Height, 0, 0, Frame->Width,
                    Frame->Height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, State->FboLod);
  glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
  glClear(GL_COLOR_BUFFER_BIT);
  glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
  glDepthFunc(GL_ALWAYS);
  glDepthMask(GL_TRUE);
  glDisable(GL_CULL_FACE);
  glUseProgram(State->RemapProgram);
  glUniform2f(State->RemapNear, Frame->NearM10, Frame->NearM14);
  glUniform2f(State->RemapLod, LodM10, LodM14);
  glUniform1i(State->RemapReversed, State->ReversedZ ? 1 : 0);
  glActiveTexture(GL_TEXTURE0 + DEPTH_UNIT);
  glBindTexture(GL_TEXTURE_2D, State->DepthCopyTex);
  glBindVertexArray(State->RemapVao);
  glDrawArrays(GL_TRIANGLES, 0, FULLSCREEN_VERTICES);
  glBindTexture(GL_TEXTURE_2D, 0);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDepthFunc(GL_LEQUAL);
  glEnable(GL_CULL_FACE);
}

// Reversed-Z is context state, not framebuffer state: it is switched on only
// around the LOD passes and off again before anything else draws, so every
// 1:1, debug and UI pass keeps the [-1, 1] clip range and LEQUAL test.
static void BeginLodDepth(const GlLodState *State) {
  if (State->ReversedZ) {
    GlCapsProcs()->ClipControl(LOD_LOWER_LEFT, LOD_ZERO_TO_ONE);
    glDepthFunc(GL_GEQUAL);
  }
}

static void EndLodDepth(const GlLodState *State) {
  if (State->ReversedZ) {
    GlCapsProcs()->ClipControl(LOD_LOWER_LEFT, LOD_NEGATIVE_ONE_TO_ONE);
    glDepthFunc(GL_LEQUAL);
  }
}

// Lays the LOD's pixels over the default framebuffer and restores the frame's
// state for the passes after it. The LOD target holds colour premultiplied by
// its coverage alpha: opaque pixels (alpha 1) replace the frame exactly, empty
// ones (alpha 0) leave it untouched, and blended ice or glass over nothing
// mixes with whatever the frame holds there.
static void CompositeOntoFrame(const GlLodState *State, const GlLodFrame *Frame) {
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_DEPTH_TEST);
  glDepthMask(GL_FALSE);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glDisable(GL_CULL_FACE);
  glUseProgram(State->CompositeProgram);
  glActiveTexture(GL_TEXTURE0 + LOD_COLOR_UNIT);
  glBindTexture(GL_TEXTURE_2D, State->LodColorTex);
  glBindVertexArray(State->RemapVao);
  glDrawArrays(GL_TRIANGLES, 0, FULLSCREEN_VERTICES);
  glBindVertexArray(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
  glUseProgram(0);
  glEnable(GL_DEPTH_TEST);
  glDepthMask(GL_TRUE);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glEnable(GL_CULL_FACE);
}

// A record's blended slot before AssignBlendedSlots gives it one.
static const uint32_t UNASSIGNED_SLOT = UINT32_MAX;

// Gives a section the next slots of the blended pass, once.
static void AssignBlendedSlots(GlLodState *State, int Idx, int Count, int *InOutSlots) {
  if (Idx < 0 || Idx >= Count) {
    return;
  }
  uint32_t *Cull = &State->CullRecords[(size_t)Idx * CULL_RECORD_UINTS];
  if (Cull[RECORD_BLENDED_SLOT] != UNASSIGNED_SLOT) {
    return;
  }
  Cull[RECORD_BLENDED_SLOT] = (uint32_t)*InOutSlots;
  *InOutSlots += (int)(Cull[RECORD_RUN_COUNT] - Cull[RECORD_OPAQUE_RUNS]);
}

// Fills the section records the vertex shader and the cull read; returns the
// vertices of every section, before culling. The blended pass draws its
// sections in List->BlendOrder (far to near), since blending depends on order.
static int64_t BuildSectionRecords(GlLodState *State, const RenderLodList *List,
                                   int Count) {
  const RenderLodDraw *Draws = List->Draws;
  int64_t Vertices = 0;
  int Slots = 0;
  int BlendedSections = 0;
  for (int Idx = 0; Idx < Count; Idx++) {
    if (Idx == State->ListOpaque) {
      State->ListOpaqueRuns = Slots;
    }
    const RenderLodDraw *Draw = &Draws[Idx];
    const LodMeshRecord *Record = &State->Meshes[Draw->Mesh];
    int32_t *Meta = &State->Meta[(size_t)Idx * LOD_META_COMPONENTS];
    Meta[0] = Draw->OriginX;
    Meta[1] = Draw->OriginY;
    Meta[2] = Draw->OriginZ;
    Meta[3] = Draw->Scale;
    uint32_t *Cull = &State->CullRecords[(size_t)Idx * CULL_RECORD_UINTS];
    Cull[RECORD_FIRST_VERTEX] = (uint32_t)(Record->FirstPage * LOD_PAGE_VERTICES);
    Cull[RECORD_RUN_COUNT] = (uint32_t)Record->RunCount;
    Cull[RECORD_FIRST_SLOT] = (uint32_t)Slots;
    Cull[RECORD_MESH] = (uint32_t)Draw->Mesh;
    Cull[RECORD_OPAQUE_RUNS] = (uint32_t)Record->OpaqueRunCount;
    bool HasBlended = Record->RunCount > Record->OpaqueRunCount;
    Cull[RECORD_BLENDED_SLOT] = HasBlended ? UNASSIGNED_SLOT : 0U;
    if (HasBlended) {
      BlendedSections++;
    }
    Cull[RECORD_WALL_SIDES] = (uint32_t)Draw->WallSides;
    memcpy(&Cull[CULL_RECORD_HEADER], Record->Runs,
           sizeof(uint32_t) * (size_t)Record->RunCount);
    Slots += Record->RunCount;
    Vertices += Record->VertexCount;
  }
  if (Count == State->ListOpaque) {
    State->ListOpaqueRuns = Slots;
  }
  State->ListRuns = Slots;
  int BlendedSlots = 0;
  for (int Rank = 0; Rank < List->BlendCount; Rank++) {
    AssignBlendedSlots(State, List->BlendOrder[Rank], Count, &BlendedSlots);
  }
  if (List->BlendCount < BlendedSections) {
    for (int Idx = 0; Idx < Count; Idx++) {
      AssignBlendedSlots(State, Idx, Count, &BlendedSlots);
    }
  }
  State->ListBlendedRuns = BlendedSlots;
  return Vertices;
}

static int UploadRingSsbo(GLuint Buffer, int Capacity, int Total,
                          size_t ElemBytes, const void *Data) {
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, Buffer);
  if (Total > Capacity) {
    int Grown = (Capacity > 0) ? Capacity : LIST_INITIAL_CAPACITY;
    while (Grown < Total) {
      Grown *= 2;
    }
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 (GLsizeiptr)((size_t)Grown * ElemBytes), NULL, GL_DYNAMIC_DRAW);
    Capacity = Grown;
  }
  glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                  (GLsizeiptr)((size_t)Total * ElemBytes), Data);
  return Capacity;
}

static void UploadSectionList(GlLodState *State, const RenderLodList *List) {
  int Total = List->OpaqueCount + List->BorderCount;
  if (!EnsureListCapacity(State, Total)) {
    State->HasList = false;
    return;
  }
  State->ListOpaque = List->OpaqueCount;
  State->ListBorder = List->BorderCount;
  State->ListVertices = BuildSectionRecords(State, List, Total);
  int Ring = (State->ListRing + 1) % LIST_RING_SLOTS;
  State->ListRing = Ring;
  State->MetaCapacity[Ring] =
      UploadRingSsbo(State->MetaSsbo[Ring], State->MetaCapacity[Ring], Total,
                     sizeof(int32_t) * LOD_META_COMPONENTS, State->Meta);
  State->CullCapacity[Ring] =
      UploadRingSsbo(State->CullSsbo[Ring], State->CullCapacity[Ring], Total,
                     sizeof(uint32_t) * CULL_RECORD_UINTS, State->CullRecords);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

  size_t NeededCommands =
      ((size_t)State->ListRuns * (State->HizEnabled ? 2U : 1U)) +
      (size_t)State->ListBlendedRuns;
  if (NeededCommands > State->CommandCapacity) {
    size_t Capacity =
        (State->CommandCapacity > 0U) ? State->CommandCapacity : COMMAND_INITIAL_CAPACITY;
    while (Capacity < NeededCommands) {
      Capacity *= 2U;
    }
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, State->CommandBuffer);
    glBufferData(GL_DRAW_INDIRECT_BUFFER,
                 (GLsizeiptr)(sizeof(LodIndirectCommand) * Capacity), NULL,
                 GL_DYNAMIC_DRAW);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    State->CommandCapacity = Capacity;
  }
  State->HasList = true;
  State->ListRevision = List->Revision;
}

static void SetProgramFog(GLuint Program, bool Enabled, float End) {
  glUseProgram(Program);
  glUniform1i(glGetUniformLocation(Program, "uFogEnabled"), Enabled ? 1 : 0);
  glUniform2f(glGetUniformLocation(Program, "uFogRange"), End * LOD_FOG_START_FRACTION,
              End);
  glUniform1f(glGetUniformLocation(Program, "uFloorEnd"), End);
}

void GlLodSetFog(bool Enabled, float End) {
  GlLodState *State = GetLodState();
  if (!State->Active) {
    return;
  }
  SetProgramFog(State->Opaque.Program, Enabled, End);
  SetProgramFog(State->Border.Program, Enabled, End);
  SetProgramFog(State->Translucent.Program, Enabled, End);
  glUseProgram(0);
}

static void SetProgramPlants(GLuint Program, const RenderLodPlants *Plants) {
  glUseProgram(Program);
  glUniform4fv(glGetUniformLocation(Program, "uPlantTinted"), RENDER_LOD_SLOTS,
               &Plants->Tinted[0][0]);
  glUniform4fv(glGetUniformLocation(Program, "uPlantOwn"), RENDER_LOD_SLOTS,
               &Plants->Own[0][0]);
  glUniform4fv(glGetUniformLocation(Program, "uPlantSpread"), RENDER_LOD_SLOTS,
               &Plants->Spread[0][0]);
  glUniform1iv(glGetUniformLocation(Program, "uOverlayLayers"), RENDER_LOD_SLOTS,
               Plants->OverlayLayers);
  glUniform1i(glGetUniformLocation(Program, "uPlantFirst"), Plants->First);
}

void GlLodSetPlants(const RenderLodPlants *Plants) {
  const GlLodState *State = GetLodState();
  if (!State->Active) {
    return;
  }
  SetProgramPlants(State->Opaque.Program, Plants);
  SetProgramPlants(State->Border.Program, Plants);
  glUseProgram(0);
}

static void SetProgramMedium(const LodProgram *Program, const RenderMedium *Medium) {
  glUseProgram(Program->Program);
  glUniform1f(Program->MediumDistance, Medium->Distance);
  glUniform3fv(Program->MediumColor, 1, Medium->Color);
}

void GlLodSetMedium(const RenderMedium *Medium) {
  const GlLodState *State = GetLodState();
  if (!State->Active) {
    return;
  }
  SetProgramMedium(&State->Opaque, Medium);
  SetProgramMedium(&State->Border, Medium);
  SetProgramMedium(&State->Translucent, Medium);
  glUseProgram(0);
}

void GlLodReadCullStats(void) {
  GlLodState *State = GetLodState();
  if (!State->Active || !State->HasList) {
    return;
  }
  uint32_t Counters[COUNTER_UINTS];
  glBindBuffer(GL_COPY_READ_BUFFER, State->CounterBuffer);
  glGetBufferSubData(GL_COPY_READ_BUFFER, 0, (GLsizeiptr)sizeof(Counters), Counters);
  glBindBuffer(GL_COPY_READ_BUFFER, 0);
  RenderLodStats *Stats = &State->Stats;
  Stats->CullValid = true;
  Stats->FrustumCulledSections = (int)Counters[COUNTER_FRUSTUM_CULLED];
  Stats->CandidateRuns = (int)Counters[COUNTER_CANDIDATE_RUNS];
  Stats->FacingCulledRuns = (int)Counters[COUNTER_FACING_CULLED];
  Stats->HizCulledSections = (int)Counters[COUNTER_HIZ_CULLED];
  Stats->Phase1Commands = (int)Counters[COUNTER_PHASE1_COMMANDS];
  Stats->Phase2Commands = (int)Counters[COUNTER_PHASE2_COMMANDS];
  Stats->Phase1Vertices = (int64_t)Counters[COUNTER_PHASE1_QUADS] * LOD_VERTICES_PER_QUAD;
  Stats->Phase2Vertices = (int64_t)Counters[COUNTER_PHASE2_QUADS] * LOD_VERTICES_PER_QUAD;
  Stats->TranslucentCommands = (int)Counters[COUNTER_TRANSLUCENT_COMMANDS];
  Stats->TranslucentVertices =
      (int64_t)Counters[COUNTER_TRANSLUCENT_QUADS] * LOD_VERTICES_PER_QUAD;
  Stats->DrawnCommands =
      Stats->Phase1Commands + Stats->Phase2Commands + Stats->TranslucentCommands;
  Stats->DrawnVertices =
      Stats->Phase1Vertices + Stats->Phase2Vertices + Stats->TranslucentVertices;
}

// First command slot of a phase's region: the single pass or phase 1, then
// phase 2 (with HiZ), ListRuns slots each, then the blended pass's
// ListBlendedRuns.
static int PhaseBase(const GlLodState *State, int Phase) {
  if (Phase == PHASE_SECOND) {
    return State->ListRuns;
  }
  if (Phase == PHASE_TRANSLUCENT) {
    return State->ListRuns * (State->HizEnabled ? 2 : 1);
  }
  return 0;
}

static void ClearCounters(const GlLodState *State) {
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, State->CounterBuffer);
  glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER,
                    GL_UNSIGNED_INT, NULL);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// The frame's view for the cull and the draws.
typedef struct {
  float ViewProj[MAT4_FLOATS];
  int CameraBlock[3];
  float CameraFrac[3];
} LodView;

// Runs one phase of lod_cull.comp over every section, writing that phase's
// indirect commands and the counters, and makes them visible to the draws and
// the phase that follow.
static void CullSections(GlLodState *State, const LodView *View, int Phase,
                         const GlLodFrame *Frame) {
  int Total = State->ListOpaque + State->ListBorder;
  const float *ViewProj = View->ViewProj;
  const int *CameraBlock = View->CameraBlock;
  const float *CameraFrac = View->CameraFrac;
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_META,
                   State->MetaSsbo[State->ListRing]);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_CULL,
                   State->CullSsbo[State->ListRing]);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_COMMANDS, State->CommandBuffer);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_COUNTERS, State->CounterBuffer);
  const CullProgram *Cull = &State->Cull;
  glUseProgram(Cull->Program);
  glUniformMatrix4fv(Cull->ViewProj, 1, GL_FALSE, ViewProj);
  glUniform3i(Cull->CameraBlock, CameraBlock[0], CameraBlock[1], CameraBlock[2]);
  glUniform3f(Cull->CameraFrac, CameraFrac[0], CameraFrac[1], CameraFrac[2]);
  glUniform1ui(Cull->OpaqueCount, (GLuint)State->ListOpaque);
  glUniform1ui(Cull->OpaqueRuns, (GLuint)State->ListOpaqueRuns);
  glUniform1ui(Cull->Total, (GLuint)Total);
  glUniform1i(Cull->Compact, State->UseIndirectCount ? 1 : 0);
  glUniform1i(Cull->CullEnabled, State->CullEnabled ? 1 : 0);
  glUniform1i(Cull->Phase, Phase);
  glUniform1ui(Cull->PhaseBase, (GLuint)PhaseBase(State, Phase));
  glUniform1i(Cull->UseHiz, State->HizEnabled ? 1 : 0);
  glUniform1i(Cull->ReversedZ, State->ReversedZ ? 1 : 0);
  if (State->HizEnabled) {
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_VISIBILITY, State->VisibilitySsbo);
    glUniform2f(Cull->Viewport, (float)Frame->Width, (float)Frame->Height);
    glUniform1i(Cull->HizTop, State->HizTop);
    glUniform4iv(Cull->HizLevels, HIZ_MAX_LEVELS, &State->HizLevels[0][0]);
    glBindImageTexture(HIZ_IMAGE_UNIT, State->HizTex, 0, GL_FALSE, 0, GL_READ_ONLY,
                       GL_R32F);
  }
  glDispatchCompute((GLuint)((Total + CULL_WORKGROUP - 1) / CULL_WORKGROUP), 1, 1);
  GLbitfield Barriers = GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT |
                        GL_BUFFER_UPDATE_BARRIER_BIT;
  if (State->UseIndirectCount) {
    Barriers |= LOD_PARAMETER_BUFFER_BARRIER_BIT;
  }
  glMemoryBarrier(Barriers);
  for (int Binding = BINDING_CULL; Binding <= BINDING_VISIBILITY; Binding++) {
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, (GLuint)Binding, 0);
  }
  if (State->HizEnabled) {
    glBindImageTexture(HIZ_IMAGE_UNIT, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32F);
  }
}

// Max-reduces the LOD depth into the Hi-Z atlas, five levels per dispatch.
// The LOD framebuffer is unbound first, so its depth is only read, never at
// once a render target.
static void BuildHizPyramid(const GlLodState *State) {
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glUseProgram(State->Hiz.Program);
  glUniform1i(State->Hiz.Top, State->HizTop);
  glUniform4iv(State->Hiz.Levels, HIZ_MAX_LEVELS, &State->HizLevels[0][0]);
  glUniform1i(State->Hiz.Reversed, State->ReversedZ ? 1 : 0);
  glActiveTexture(GL_TEXTURE0 + DEPTH_UNIT);
  glBindTexture(GL_TEXTURE_2D, State->DepthLodTex);
  glBindImageTexture(HIZ_IMAGE_UNIT, State->HizTex, 0, GL_FALSE, 0, GL_READ_WRITE,
                     GL_R32F);
  for (int Source = 0; Source < State->HizTop; Source += HIZ_LEVELS_PER_DISPATCH) {
    const GLint *First = State->HizLevels[Source + 1];
    glUniform1i(State->Hiz.Source, Source);
    glDispatchCompute((GLuint)((First[1] + HIZ_WORKGROUP - 1) / HIZ_WORKGROUP),
                      (GLuint)((First[2] + HIZ_WORKGROUP - 1) / HIZ_WORKGROUP), 1);
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
  }
  glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
  glBindImageTexture(HIZ_IMAGE_UNIT, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
}

// One pass's commands: Count slots from slot First on.
static void DrawPass(const GlLodState *State, int First, int Count,
                     int CounterIndex) {
  size_t Offset = (size_t)First * sizeof(LodIndirectCommand);
  GLsizei MaxDraws = (GLsizei)Count;
  if (State->UseIndirectCount) {
    GlCapsProcs()->MultiDrawElementsIndirectCount(
        GL_TRIANGLES, GL_UNSIGNED_SHORT, BufferOffset(Offset),
        (GLintptr)((size_t)CounterIndex * sizeof(uint32_t)), MaxDraws,
        (GLsizei)sizeof(LodIndirectCommand));
  } else {
    glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_SHORT,
                                BufferOffset(Offset), MaxDraws,
                                (GLsizei)sizeof(LodIndirectCommand));
  }
}

// One phase's opaque and border multi-draws into the LOD target: its commands
// start at slot PhaseBase and its draw counts at counter CounterBase.
static void DrawPhase(const GlLodState *State, const GlLodFrame *Frame,
                      const LodView *View, int PhaseBase, int CounterBase) {
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_META,
                   State->MetaSsbo[State->ListRing]);
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, State->CommandBuffer);
  if (State->UseIndirectCount) {
    glBindBuffer(LOD_PARAMETER_BUFFER, State->CounterBuffer);
  }
  glBindVertexArray(State->Vao);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, Frame->BlockArrayTex);
  glBindSampler(BLOCK_UNIT, Frame->LodSampler);
  glActiveTexture(GL_TEXTURE0 + COVERAGE_UNIT);
  glBindTexture(GL_TEXTURE_2D, State->CoverageTex);

  if (State->ListOpaque > 0) {
    UseLodProgram(&State->Opaque, View->ViewProj, View->CameraBlock, View->CameraFrac);
    DrawPass(State, PhaseBase, State->ListOpaqueRuns, CounterBase);
  }
  if (State->ListBorder > 0) {
    UseLodProgram(&State->Border, View->ViewProj, View->CameraBlock, View->CameraFrac);
    DrawPass(State, PhaseBase + State->ListOpaqueRuns,
             State->ListRuns - State->ListOpaqueRuns, CounterBase + 1);
  }
  if (State->UseIndirectCount) {
    glBindBuffer(LOD_PARAMETER_BUFFER, 0);
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
  glBindSampler(BLOCK_UNIT, 0);
  glBindVertexArray(0);
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_META, 0);
}

// Binds the opaque depth for water to read. The depth test uses it at the same
// time, which is defined as long as nothing writes it: the caller has the mask
// off, and the barrier ends the writes before. A driver without the barrier
// reads a copy.
static void BindOpaqueDepth(const GlLodState *State) {
  GLuint DepthRead = State->DepthLodTex;
  if (GlCapsProcs()->TextureBarrier != NULL) {
    GlCapsProcs()->TextureBarrier();
  } else {
    glCopyImageSubData(State->DepthLodTex, GL_TEXTURE_2D, 0, 0, 0, 0,
                       State->DepthReadTex, GL_TEXTURE_2D, 0, 0, 0, 0,
                       State->Width, State->Height, 1);
    DepthRead = State->DepthReadTex;
  }
  glActiveTexture(GL_TEXTURE0 + DEPTH_UNIT);
  glBindTexture(GL_TEXTURE_2D, DepthRead);
}

// The blended pass of see-through faces over the opaque LOD: depth tested
// against it, never written. Colour blends like the 1:1 translucent pass;
// alpha accumulates coverage, so the composite lays ice or glass over an empty
// pixel exactly as it would over the sky. Blending depends on draw order, so this
// pass always draws its fixed list (sections far to near, culled commands
// zeroed), never a compacted one whose order would vary between frames.
static void DrawTranslucent(const GlLodState *State, const GlLodFrame *Frame,
                            const LodView *View) {
  if (State->ListBlendedRuns <= 0) {
    return;
  }
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_META,
                   State->MetaSsbo[State->ListRing]);
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, State->CommandBuffer);
  glBindVertexArray(State->Vao);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, Frame->BlockArrayTex);
  glBindSampler(BLOCK_UNIT, Frame->LodSampler);
  glActiveTexture(GL_TEXTURE0 + COVERAGE_UNIT);
  glBindTexture(GL_TEXTURE_2D, State->CoverageTex);
  glDepthMask(GL_FALSE);
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                      GL_ONE_MINUS_SRC_ALPHA);
  if (Frame->WaterLayer >= 0.0F) {
    BindOpaqueDepth(State);
  }
  UseLodProgram(&State->Translucent, View->ViewProj, View->CameraBlock,
                View->CameraFrac);
  glUniform3fv(State->Water.DepthTerms, 1, State->FrameDepth.DepthTerms);
  glUniform1f(State->Water.EmptyDepth, State->FrameDepth.EmptyDepth);
  glUniform1f(State->Water.Layer, Frame->WaterLayer);
  glMultiDrawElementsIndirect(
      GL_TRIANGLES, GL_UNSIGNED_SHORT,
      BufferOffset((size_t)PhaseBase(State, PHASE_TRANSLUCENT) * sizeof(LodIndirectCommand)),
      State->ListBlendedRuns, (GLsizei)sizeof(LodIndirectCommand));
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glDepthMask(GL_TRUE);
  glActiveTexture(GL_TEXTURE0 + DEPTH_UNIT);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + COVERAGE_UNIT);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
  glBindSampler(BLOCK_UNIT, 0);
  glBindVertexArray(0);
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, BINDING_META, 0);
}

// The inverse of each projection's depth: distance = z / (x * depth + y). The
// remap clamps to the ends of the LOD's range (see depth_remap.frag).
static GlFrameDepth DescribeFrameDepth(const GlLodState *State, const GlLodFrame *Frame,
                                       float LodM10, float LodM14) {
  GlFrameDepth Depth = {
      .OpaqueDepth = State->DepthLodTex,
      .DepthTerms = {GL_MATH_CLIP_SPAN, LodM10 - 1.0F, LodM14},
      .EmptyDepth = 1.0F,
      .NearestDepth = 0.0F,
      .ChunkDepth = State->DepthCopyTex,
      .ChunkDepthTerms = {GL_MATH_CLIP_SPAN, Frame->NearM10 - 1.0F, Frame->NearM14}};
  if (State->ReversedZ) {
    Depth.DepthTerms[0] = 1.0F;
    Depth.DepthTerms[1] = 0.0F;
    Depth.EmptyDepth = 0.0F;
    Depth.NearestDepth = 1.0F;
  }
  return Depth;
}

void GlLodDraw(const GlLodFrame *Frame, const RenderLodList *List) {
  GlLodState *State = GetLodState();
  State->Stats.OpaqueDraws = 0;
  State->Stats.BorderDraws = 0;
  State->Stats.CandidateVertices = 0;
  int OpaqueCount = List->OpaqueCount;
  int BorderCount = List->BorderCount;
  int Total = OpaqueCount + BorderCount;
  if (!State->Active) {
    return;
  }
  if (Total <= 0) {
    State->Stats.DrawnVertices = 0;
    State->Stats.DrawnCommands = 0;
    return;
  }
  if ((State->Width != Frame->Width || State->Height != Frame->Height) &&
      !CreateTargets(State, Frame->Width, Frame->Height)) {
    return;
  }
  // The section index reaches the shader through the identity instance
  // buffer, which holds LOD_MAX_DRAWS entries (lod_renderer never selects more).
  if (Total > LOD_MAX_DRAWS) {
    return;
  }

  // Camera at the origin; the camera's block goes to the shader as an int.
  Vec3 Position = Frame->Camera.Position;
  float FloorX = floorf(Position.x);
  float FloorY = floorf(Position.y);
  float FloorZ = floorf(Position.z);
  int CameraBlock[3] = {(int)FloorX, (int)FloorY, (int)FloorZ};
  float CameraFrac[3] = {Position.x - FloorX, Position.y - FloorY,
                         Position.z - FloorZ};
  Vec3 Forward = {Frame->Camera.Target.x - Position.x,
                  Frame->Camera.Target.y - Position.y,
                  Frame->Camera.Target.z - Position.z};
  float Aspect = (float)Frame->Width / (float)Frame->Height;
  double Top = LOD_NEAR_PLANE *
               tan(Frame->Camera.FovY * GL_MATH_HALF_ANGLE * GL_MATH_DEG2RAD_F);
  double Right = Top * Aspect;
  GlMat4 Projection =
      GlMat4Frustum(-Right, Right, -Top, Top, LOD_NEAR_PLANE, LOD_FAR_PLANE);
  if (State->ReversedZ) {
    // Infinite far plane, reversed: clip z = near, clip w = distance, so the
    // [0, 1] depth is near / distance.
    Projection.m10 = 0.0F;
    Projection.m14 = (float)LOD_NEAR_PLANE;
  }
  GlMat4 LookAt = GlMat4LookAt((Vec3){0.0F, 0.0F, 0.0F}, Forward, Frame->Camera.Up);
  LodView View;
  GlMat4ToColumnMajor(GlMat4Multiply(LookAt, Projection), View.ViewProj);
  memcpy(View.CameraBlock, CameraBlock, sizeof(CameraBlock));
  memcpy(View.CameraFrac, CameraFrac, sizeof(CameraFrac));

  // The LOD is always drawn filled. Under the wireframe debug view its edges
  // would land exactly on chunk-column borders, where the border shader's
  // coverage lookup cannot tell which column a line belongs to.
  if (!State->HasList || State->ListRevision != List->Revision ||
      State->ListOpaque != OpaqueCount || State->ListBorder != BorderCount) {
    UploadSectionList(State, List);
    if (!State->HasList) {
      return;
    }
  }
  if (Frame->Wireframe) {
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
  }
  State->FrameDepth = DescribeFrameDepth(State, Frame, Projection.m10, Projection.m14);
  RemapDepth(State, Projection.m10, Projection.m14, Frame);
  BeginLodDepth(State);
  State->Stats.CandidateVertices = State->ListVertices;
  ClearCounters(State);
  CullSections(State, &View, State->HizEnabled ? PHASE_FIRST : PHASE_SINGLE, Frame);
  DrawPhase(State, Frame, &View, 0, COUNTER_OPAQUE);
  if (State->HizEnabled) {
    BuildHizPyramid(State);
    CullSections(State, &View, PHASE_SECOND, Frame);
    glBindFramebuffer(GL_FRAMEBUFFER, State->FboLod);
    DrawPhase(State, Frame, &View, State->ListRuns, COUNTER_PHASE2_OPAQUE);
  }
  CullSections(State, &View, PHASE_TRANSLUCENT, Frame);
  glBindFramebuffer(GL_FRAMEBUFFER, State->FboLod);
  DrawTranslucent(State, Frame, &View);
  EndLodDepth(State);
  CompositeOntoFrame(State, Frame);
  if (Frame->Wireframe) {
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
  }

  State->FrameDepthReady = true;
  State->Stats.OpaqueDraws = OpaqueCount;
  State->Stats.BorderDraws = BorderCount;
  if (State->CheckedFrames < ERROR_CHECK_FRAMES) {
    State->CheckedFrames++;
    GLenum Error = glGetError();
    if (Error != GL_NO_ERROR && State->Stats.GlError == 0U) {
      State->Stats.GlError = (unsigned)Error;
      LogWarn("RENDER: GL error 0x%04X after the LOD pass", (unsigned)Error);
    }
  }
}

bool GlLodFrameDepth(GlFrameDepth *Out) {
  const GlLodState *State = GetLodState();
  if (!State->Active || !State->FrameDepthReady) {
    return false;
  }
  *Out = State->FrameDepth;
  return true;
}

void GlLodGetStats(RenderLodStats *Out) {
  const GlLodState *State = GetLodState();
  *Out = State->Stats;
  Out->Meshes = State->LiveMeshes;
  Out->ArenaUsedBytes = (int64_t)PageBytes(State->UsedPages);
  Out->ArenaLiveBytes = State->LiveVertices * (int64_t)sizeof(ChunkVertex);
}
