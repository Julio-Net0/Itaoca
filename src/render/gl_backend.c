#include "render/backend.h"
#include "render/gl_api.h"
#include "render/gl_caps.h"
#include "render/gl_internal.h"
#include "render/gl_lod.h"
#include "render/gl_math.h"
#include "render/gl_mesh_arena.h"
#include "core/fileio.h"
#include "core/image.h"
#include "core/launch_options.h"
#include "core/log.h"
#include "core/profiler.h"
#include "core/resource_pack.h"
#include "platform/platform.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/world.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// OpenGL 3.3 core render backend. It owns every piece of GL state it draws
// with and sets that state explicitly each frame, so it depends on nothing a
// windowing library or an earlier draw happened to leave bound.
//
// The conventions it reproduces -- projection, clear colour, blend and depth
// state, debug-line geometry, capture orientation -- are those of the raylib
// backend it replaced, because scripted screenshots taken with that backend are
// the reference every frame is compared against.

#define BLOCK_HIGHLIGHT_SCALE (BLOCK_SIZE + 0.01F)

// Three meshes per active chunk at most: solid faces, alpha-cutout flora, and
// translucent blocks.
#define MESH_POOL_CAPACITY (MAX_ACTIVE_CHUNKS * 3)

enum {
  UI_ATTRIB_POSITION = 0,
  UI_ATTRIB_TEXCOORD = 1,
  UI_ATTRIB_COLOR = 2,
  DEBUG_ATTRIB_POSITION = 0,
  DEBUG_ATTRIB_COLOR = 1,
  INFO_LOG_CAPACITY = 2048,
  CAPTURE_ALPHA_OFFSET = 3,
  CAPTURE_OPAQUE_ALPHA = 255
};

// Colours the raylib debug helpers used.
static const Color8 COLOR_HIGHLIGHT = {0, 0, 0, 255};
static const Color8 COLOR_CHUNK_BORDER = {253, 249, 0, 255};
static const Color8 COLOR_DEBUG_WIRE_HIT = {200, 122, 255, 255};
static const Color8 COLOR_DEBUG_WIRE_MISS = {255, 161, 0, 255};
static const Color8 COLOR_DEBUG_SOLID_HIT = {0, 121, 241, 255};
static const Color8 COLOR_DEBUG_SOLID_MISS = {230, 41, 55, 255};
static const Color8 COLOR_CLEAR = {102, 191, 255, 255};

// A mesh's quads split by the way they face, in the order the mesher emits
// them, then a segment that is always drawn (cross shapes, and whatever comes
// out of that order).
enum {
  FACE_SEGMENT_UP,
  FACE_SEGMENT_DOWN,
  FACE_SEGMENT_EAST,
  FACE_SEGMENT_WEST,
  FACE_SEGMENT_SOUTH,
  FACE_SEGMENT_NORTH,
  FACE_SEGMENT_ALWAYS,
  FACE_SEGMENTS
};

enum {
  // Where a chunk vertex keeps its normal (ChunkVertex.Word0).
  CHUNK_NORMAL_SHIFT = 27,
  CHUNK_NORMAL_VALUES = 8,
  CHUNK_HALF_SPAN = CHUNK_SIZE / 2,
  HIGHEST_UNSIGNED_BIT = 31,
  // A hidden stretch between visible quads is drawn along with them when it is
  // shorter than this: the vertices saved would not pay for another draw.
  FACE_MIN_SKIP_QUADS = 64,
  // At most one segment of each opposite pair is hidden, so a hidden stretch
  // reaches FACE_MIN_SKIP_QUADS only if one of its segments holds this many.
  FACE_HIDDEN_AT_MOST = 3,
  FACE_SPLIT_QUADS =
      (FACE_MIN_SKIP_QUADS + FACE_HIDDEN_AT_MOST - 1) / FACE_HIDDEN_AT_MOST
};

enum { MESH_RECORD_BYTES = 32 };

// GPU-only chunk mesh record: where the vertices sit in the mesh arena. No
// copy is kept in system memory, and no GL object belongs to the mesh alone.
// Drawing reads one record per mesh in no particular order, so the pool is
// aligned to the record size and none straddles two cache lines.
typedef struct {
  // The arena run. PageCount is 0 while the slot is free.
  int FirstPage;
  uint16_t Block;
  uint16_t PageCount;
  // The low 16 bits of the chunk coordinates, to tell which faces look away
  // from the camera. Only differences from the camera's chunk are used, which
  // are right while a mesh is less than 32768 chunks from the camera.
  uint16_t Chunk[3];
  // Segment i holds the quads [Edge[i], Edge[i + 1]). Bit i of Present is set
  // when it holds any, bit i of Large when it holds FACE_SPLIT_QUADS or more.
  uint16_t Edge[FACE_SEGMENTS + 1];
  uint8_t Present;
  uint8_t Large;
} ChunkGpuMesh;

_Static_assert(sizeof(ChunkGpuMesh) == MESH_RECORD_BYTES, "half a cache line per mesh");
_Static_assert(ARENA_MAX_BLOCKS <= UINT16_MAX, "Block is 16 bits");
_Static_assert(CHUNK_MAX_VERTICES / ARENA_PAGE_VERTICES < UINT16_MAX,
               "PageCount is 16 bits");
_Static_assert(CHUNK_MAX_QUADS <= UINT16_MAX, "Edge is 16 bits");

typedef struct {
  GLuint Program;
  GLint MvpLoc;
  GLint DrawPageBaseLoc;
  GLint HandOffLoc;
  GLint CameraPosLoc;
  GLint ClipRadiusLoc;
  GLint FogEnabledLoc;
  GLint FogRangeLoc;
  GLint MediumDistanceLoc;
  GLint MediumColorLoc;
  GLint DepthTermsLoc;
  GLint EmptyDepthLoc;
  GLint NearestDepthLoc;
  GLint ChunkDepthTermsLoc;
  GLint WaterLayerLoc;
  GLint FloorEndLoc;
} ChunkProgram;

// How recorded chunk draws reach the GPU. Every tier draws the same meshes with
// the same programs and state, in the same order where order matters; only the
// number of calls differs.
typedef enum {
  RENDER_TIER_SINGLE = 0,
  RENDER_TIER_MULTI_DRAW = 1,
  RENDER_TIER_INDIRECT = 2
} RenderTier;

// GL's indirect draw record, laid out as glMultiDrawElementsIndirect reads it.
typedef struct {
  GLuint Count;
  GLuint InstanceCount;
  GLuint FirstIndex;
  GLint BaseVertex;
  GLuint BaseInstance;
} DrawElementsIndirectCommand;

// One chunk mesh added to the pass in progress.
typedef struct {
  int Block;
  GLint BaseVertex;
  GLsizei IndexCount;
} PassDraw;

enum {
  // Draws a pass may hold beyond one per mesh. Past that, a mesh with a hidden
  // stretch in the middle is drawn along with it.
  PASS_SPLIT_CAPACITY = MAX_ACTIVE_CHUNKS / 8,
  PASS_CAPACITY = MAX_ACTIVE_CHUNKS + PASS_SPLIT_CAPACITY,
  BLOCK_TEXTURE_UNIT = 0,
  PAGE_ORIGIN_TEXTURE_UNIT = 1,
  OPAQUE_DEPTH_TEXTURE_UNIT = 2,
  CHUNK_DEPTH_TEXTURE_UNIT = 3
};

// Immediate-mode debug geometry, batched the way raylib's line batch was: in
// submission order, one draw per run of the same primitive, flushed at the
// points that batch flushed so it lands under the same depth and blend state.
enum {
  DEBUG_BATCH_VERTICES = 32768,
  DEBUG_BATCH_SEGMENTS = 256,
  DEBUG_CUBE_WIRE_VERTICES = 24,
  DEBUG_CUBE_SOLID_VERTICES = 36
};

typedef struct {
  float X;
  float Y;
  float Z;
  Color8 Color;
} DebugVertex;

typedef struct {
  GLenum Mode;
  int First;
  int Count;
} DebugSegment;

#ifdef ITAOCA_PROFILE
enum {
  SOLID_QUERY_COUNT = 2
};
#endif

typedef struct {
  // First, so that it starts where the state is aligned.
  ChunkGpuMesh MeshPool[MESH_POOL_CAPACITY];
  GLuint BlockArrayTex;
  // Chunk passes sample the array through a sampler object, so the texture
  // can carry a mip chain for the LOD without changing what near chunks read:
  // the near sampler never leaves level 0.
  GLuint NearSampler;
  GLuint LodSampler;
  int MipLevels;
  int MipAlphaLayers;
  // Per block texture layer: see-through (RenderBlockLayerSeeThrough).
  bool SeeThrough[MAX_BLOCK_TEXTURES];
  int SeeThroughLayers;
  // Per block texture layer: RenderBlockLayerLook.
  RenderLayerLook Looks[MAX_BLOCK_TEXTURES];
  int MipCheckFailures;
  int MipNaiveDrifts;
  float LodAnisotropy;
  // The frame being built, for the LOD pass.
  RenderCamera FrameCamera;
  int FrameWidth;
  int FrameHeight;
  bool Wireframe;
  GLuint BlockAtlasTex;
  GLuint UiAtlasTex;
  int BlockIconGrid;
  int MissingBlockTextures;

  ChunkProgram ChunkOpaque;
  ChunkProgram ChunkCutout;
  const ChunkProgram *ActiveChunk;

  RenderTier Tier;
  // Whether gl_VertexID includes a draw's base vertex, as the GL spec says it
  // must. When it does not, every draw passes its first page explicitly.
  bool VertexIdIncludesBase;

  // The chunk pass in progress: meshes as they were added, then the arrays a
  // submission hands the driver. Ordered passes (translucent) keep the added
  // order across blocks; the others are grouped by block.
  bool InTranslucentPass;
  // RenderSetLodHandOff's radius for this frame; 0 keeps the 1:1 whole.
  float HandOffRadius;
  // The fog setting (RenderLodSetFog) and what the chunk programs hold now:
  // they fog only while the LOD draws, so the haze continues across the
  // hand-off and never shows on a 1:1-only frame.
  float FogEnd;
  float ChunkFogEnd;
  // RenderSetViewDistance's reach of the 1:1 floor.
  float ViewDistance;
  bool FogEnabled;
  bool ChunkFogActive;
  // RenderSetMedium's last description, which every program holds.
  RenderMedium Medium;
  // Texture layer of water, -1 when its depth cannot be read, and the copy of
  // the frame's depth its shader reads when no LOD was drawn (the LOD pass
  // leaves one of its own).
  float WaterLayer;
  GLuint DepthCopyTex;
  GLuint DepthCopyFbo;
  int DepthCopyWidth;
  int DepthCopyHeight;
  bool ExactChunkOrder;
  bool PassOrdered;
  // Whether this pass leaves out the faces that look away from the camera, the
  // chunk the camera is in, and the draws added beyond one per mesh.
  bool PassCullsFaces;
  int CameraChunk[3];
  int PassSplitCount;
  PassDraw PassDraws[PASS_CAPACITY];
  int PassDrawCount;
  GLsizei SubmitCounts[PASS_CAPACITY];
  GLint SubmitBaseVertices[PASS_CAPACITY];
  int SubmitFirstPages[PASS_CAPACITY];
  // Every draw reads its indices from the start of the shared index buffer.
  const void *SubmitOffsets[PASS_CAPACITY];
  // Tier 2: the same draws as GPU-side records, uploaded once per pass.
  DrawElementsIndirectCommand SubmitCommands[PASS_CAPACITY];
  GLuint IndirectBuffer;
  int BlockDrawCount[ARENA_MAX_BLOCKS];
  int BlockCursor[ARENA_MAX_BLOCKS];
  int BlockOrder[ARENA_MAX_BLOCKS];

  GLuint UiProgram;
  GLint UiMvpLoc;
  GLuint UiVao;
  GLuint UiVbo;
  GLuint UiEbo;
  int UiQuadCapacity;

  GLuint DebugProgram;
  GLint DebugMvpLoc;
  GLuint DebugVao;
  GLuint DebugVbo;
  DebugVertex DebugVertices[DEBUG_BATCH_VERTICES];
  int DebugVertexCount;
  DebugSegment DebugSegments[DEBUG_BATCH_SEGMENTS];
  int DebugSegmentCount;

  GLuint ChunkSharedEbo;
  MeshHandle FreeList[MESH_POOL_CAPACITY];
  int FreeCount;

  // Matrices of the frame being built, column-major.
  float Mvp3D[GL_MAT4_ELEMENTS];
  float Mvp2D[GL_MAT4_ELEMENTS];

  bool CaptureRequested;
  CoreImage Capture;

#ifdef ITAOCA_PROFILE
  // Double-buffered occlusion queries around the solid chunk pass. One slot is
  // written by the current frame while the other, issued at least one frame
  // earlier, is polled with GL_QUERY_RESULT_AVAILABLE so reading it never
  // stalls the pipeline it is measuring.
  GLuint SolidQueries[SOLID_QUERY_COUNT];
  bool SolidQueryPending[SOLID_QUERY_COUNT];
  int SolidQueryCursor;
  bool SolidPassNext;
  bool SolidQueryActive;
  bool HasSolidSamples;
  uint64_t LastSolidSamples;
#endif
} BackendState;

_Static_assert(offsetof(BackendState, MeshPool) % MESH_RECORD_BYTES == 0,
               "the mesh pool is aligned with the state");

static BackendState *GetBackendState(void) {
  static _Alignas(MESH_RECORD_BYTES) BackendState State;
  return &State;
}

// OpenGL takes a buffer offset through a pointer parameter. The union states
// that conversion once instead of casting an integer to a pointer at each call.
static const void *GlBufferOffset(size_t Offset) {
  union {
    uintptr_t Offset;
    const void *Pointer;
  } Converted = {.Offset = (uintptr_t)Offset};
  return Converted.Pointer;
}

// ---------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------

typedef struct {
  GLuint Location;
  const char *Name;
} AttribBinding;

// A program the game cannot draw without. Rendering with a missing or broken
// shader would only show a corrupted frame, so startup stops instead.
static void FailShader(const char *What, const char *Path, const char *InfoLog) {
  LogError("RENDER: %s \"%s\"%s%s", What, Path,
           (InfoLog != NULL) ? ": " : "", (InfoLog != NULL) ? InfoLog : "");
  exit(EXIT_FAILURE);
}

// Defines every shader can rely on, inserted after its #version line (which
// GLSL requires to come first).
#define SHADER_DEFINES_STRINGIFY(Value) #Value
#define SHADER_DEFINES_EXPAND(Value) SHADER_DEFINES_STRINGIFY(Value)
static const char SHADER_DEFINES[] =
    "#define PAGE_SHIFT " SHADER_DEFINES_EXPAND(ARENA_PAGE_SHIFT) "\n";

static GLuint CompileSource(GLenum Stage, const char *Source, const char *Label) {
  const char *Body = strchr(Source, '\n');
  Body = (Body != NULL) ? Body + 1 : Source + strlen(Source);
  const GLchar *Parts[3] = {Source, SHADER_DEFINES, Body};
  GLint Lengths[3] = {(GLint)(Body - Source), -1, -1};

  GLuint Shader = glCreateShader(Stage);
  glShaderSource(Shader, 3, Parts, Lengths);
  glCompileShader(Shader);

  GLint Compiled = GL_FALSE;
  glGetShaderiv(Shader, GL_COMPILE_STATUS, &Compiled);
  if (Compiled != GL_TRUE) {
    char Log[INFO_LOG_CAPACITY];
    glGetShaderInfoLog(Shader, (GLsizei)sizeof(Log), NULL, Log);
    glDeleteShader(Shader);
    FailShader("failed to compile", Label, Log);
    return 0;
  }
  return Shader;
}

static GLuint CompileStage(GLenum Stage, const char *Path) {
  char *Source = ReadTextFile(Path);
  if (Source == NULL) {
    FailShader("cannot read shader", Path, NULL);
    return 0;
  }
  GLuint Shader = CompileSource(Stage, Source, Path);
  free(Source);
  return Shader;
}

static GLuint CheckLinked(GLuint Program, const char *Label) {
  GLint Linked = GL_FALSE;
  glGetProgramiv(Program, GL_LINK_STATUS, &Linked);
  if (Linked != GL_TRUE) {
    char Log[INFO_LOG_CAPACITY];
    glGetProgramInfoLog(Program, (GLsizei)sizeof(Log), NULL, Log);
    glDeleteProgram(Program);
    FailShader("failed to link", Label, Log);
    return 0;
  }
  return Program;
}

static GLuint LinkStages(GLuint Vertex, GLuint Fragment, const char *Label,
                         const AttribBinding *Bindings, int BindingCount) {
  GLuint Program = glCreateProgram();
  glAttachShader(Program, Vertex);
  glAttachShader(Program, Fragment);
  for (int Idx = 0; Idx < BindingCount; Idx++) {
    glBindAttribLocation(Program, Bindings[Idx].Location, Bindings[Idx].Name);
  }
  glLinkProgram(Program);
  glDetachShader(Program, Vertex);
  glDetachShader(Program, Fragment);
  glDeleteShader(Vertex);
  glDeleteShader(Fragment);
  return CheckLinked(Program, Label);
}

static GLuint LinkProgram(const char *VertexPath, const char *FragmentPath,
                          const AttribBinding *Bindings, int BindingCount) {
  return LinkStages(CompileStage(GL_VERTEX_SHADER, VertexPath),
                    CompileStage(GL_FRAGMENT_SHADER, FragmentPath),
                    FragmentPath, Bindings, BindingCount);
}

// Uniform values persist on the program, so the sampler unit and the overlay
// table are set once here rather than per chunk pass.
GLuint GlLinkShaderProgram(const char *VertexPath, const char *FragmentPath) {
  return LinkProgram(VertexPath, FragmentPath, NULL, 0);
}

GLuint GlLinkComputeProgram(const char *Path) {
  GLuint Shader = CompileStage(GL_COMPUTE_SHADER, Path);
  GLuint Program = glCreateProgram();
  glAttachShader(Program, Shader);
  glLinkProgram(Program);
  glDetachShader(Program, Shader);
  glDeleteShader(Shader);
  return CheckLinked(Program, Path);
}

static ChunkProgram LoadChunkProgram(const char *FragmentPath) {
  ChunkProgram Result = {0};
  Result.Program = LinkProgram("assets/shaders/chunk.vert", FragmentPath, NULL, 0);
  Result.MvpLoc = glGetUniformLocation(Result.Program, "mvp");
  Result.DrawPageBaseLoc = glGetUniformLocation(Result.Program, "uDrawPageBase");
  Result.HandOffLoc = glGetUniformLocation(Result.Program, "uLodHandOff");
  Result.CameraPosLoc = glGetUniformLocation(Result.Program, "uCameraPos");
  Result.ClipRadiusLoc = glGetUniformLocation(Result.Program, "uClipRadius");
  Result.FogEnabledLoc = glGetUniformLocation(Result.Program, "uFogEnabled");
  Result.FogRangeLoc = glGetUniformLocation(Result.Program, "uFogRange");
  Result.MediumDistanceLoc = glGetUniformLocation(Result.Program, "uMediumDistance");
  Result.MediumColorLoc = glGetUniformLocation(Result.Program, "uMediumColor");
  Result.DepthTermsLoc = glGetUniformLocation(Result.Program, "uDepthTerms");
  Result.EmptyDepthLoc = glGetUniformLocation(Result.Program, "uEmptyDepth");
  Result.NearestDepthLoc = glGetUniformLocation(Result.Program, "uNearestDepth");
  Result.ChunkDepthTermsLoc = glGetUniformLocation(Result.Program, "uChunkDepthTerms");
  Result.WaterLayerLoc = glGetUniformLocation(Result.Program, "uWaterLayer");
  Result.FloorEndLoc = glGetUniformLocation(Result.Program, "uFloorEnd");

  glUseProgram(Result.Program);
  glUniform1i(glGetUniformLocation(Result.Program, "uBlockArray"),
              BLOCK_TEXTURE_UNIT);
  glUniform1i(glGetUniformLocation(Result.Program, "uPageOrigin"),
              PAGE_ORIGIN_TEXTURE_UNIT);
  glUniform1i(glGetUniformLocation(Result.Program, "uOpaqueDepth"),
              OPAQUE_DEPTH_TEXTURE_UNIT);
  glUniform1i(glGetUniformLocation(Result.Program, "uChunkDepth"),
              CHUNK_DEPTH_TEXTURE_UNIT);
  glUniform1f(Result.WaterLayerLoc, -1.0F);
  glUniform1i(Result.DrawPageBaseLoc, 0);
  glUniform1iv(glGetUniformLocation(Result.Program, "uOverlayLayers"),
               OVERLAY_SLOT_COUNT, GetOverlaySlotLayers());
  // Fog starts off; SyncChunkFog turns it on while the LOD draws.
  glUniform1i(Result.FogEnabledLoc, 0);
  glUniform2f(Result.FogRangeLoc, 0.0F, 1.0F);
  glUniform3f(glGetUniformLocation(Result.Program, "uFogColor"),
              (float)COLOR_CLEAR.R / COLOR8_CHANNEL_MAX,
              (float)COLOR_CLEAR.G / COLOR8_CHANNEL_MAX,
              (float)COLOR_CLEAR.B / COLOR8_CHANNEL_MAX);
  glUseProgram(0);
  return Result;
}

// ---------------------------------------------------------------------------
// Texture array and block icon atlas
// ---------------------------------------------------------------------------

enum {
  MIN_ICON_GRID_DIM = 16,
  MIN_TILE_SIZE = 16,
  MAX_TILE_SIZE = 256,
  CHECKER_HALF_SIZE = 8
};

static bool TryDecodeFrom(const char *RelPath, int Source, CoreImage *Out) {
  int Size = 0;
  unsigned char *Bytes =
      ResourceReadFrom(RESOURCE_TEXTURE, RelPath, Source, &Size);
  if (Bytes == NULL) {
    return false;
  }
  bool Ok = CoreImageDecodePng(Bytes, Size, Out);
  free(Bytes);
  return Ok;
}

// A pack whose entry fails to decode is skipped rather than trusted, so the
// next pack or the base directory still gets a chance.
static CoreImage ResolveBlockTextureImage(const char *Name) {
  CoreImage Result = {0};
  if (Name != NULL && Name[0] != '\0') {
    char RelPath[FILEIO_MAX_PATH];
    (void)snprintf(RelPath, sizeof(RelPath), "block/%s.png", Name);

    int PackCount = ResourcePackCount();
    for (int PackIdx = 0; PackIdx < PackCount; PackIdx++) {
      if (TryDecodeFrom(RelPath, PackIdx, &Result)) {
        return Result;
      }
    }
    if (TryDecodeFrom(RelPath, RESOURCE_SOURCE_BASE, &Result)) {
      return Result;
    }
  }

  LogWarn("RENDER: Texture '%s' not found, using checkerboard fallback",
          (Name != NULL) ? Name : "<none>");
  // Only a registered name counts: the single placeholder layer an empty
  // registry gets is expected, not missing.
  if (Name != NULL) {
    GetBackendState()->MissingBlockTextures++;
  }
  const Color8 MAGENTA = {255, 0, 255, 255};
  const Color8 BLACK = {0, 0, 0, 255};
  if (!CoreImageCreateChecked(&Result, MIN_TILE_SIZE, MIN_TILE_SIZE,
                              CHECKER_HALF_SIZE, CHECKER_HALF_SIZE, MAGENTA,
                              BLACK)) {
    LogError("RENDER: out of memory building the fallback texture");
  }
  return Result;
}

static int DeriveTileSize(int MaxObservedSide) {
  int Clamped = MaxObservedSide;
  if (Clamped < MIN_TILE_SIZE) {
    Clamped = MIN_TILE_SIZE;
  }
  if (Clamped > MAX_TILE_SIZE) {
    Clamped = MAX_TILE_SIZE;
  }

  int TileSize = MIN_TILE_SIZE;
  while (TileSize < Clamped && TileSize < MAX_TILE_SIZE) {
    TileSize *= 2;
  }
  return TileSize;
}

static void CopyTileIntoAtlas(CoreImage *Atlas, const CoreImage *Tile,
                              int TileIdx, int TileSize, int GridDim) {
  int TileCol = TileIdx % GridDim;
  int TileRow = TileIdx / GridDim;
  if (TileRow >= GridDim || Atlas->Pixels == NULL || Tile->Pixels == NULL) {
    return;
  }

  size_t RowBytes = (size_t)TileSize * (size_t)CORE_IMAGE_CHANNELS;
  for (int Row = 0; Row < TileSize; Row++) {
    int DestY = (TileRow * TileSize) + Row;
    int DestX = TileCol * TileSize;
    size_t DestOffset =
        (((size_t)DestY * (size_t)Atlas->Width) + (size_t)DestX) *
        (size_t)CORE_IMAGE_CHANNELS;
    memcpy(Atlas->Pixels + DestOffset, Tile->Pixels + ((size_t)Row * RowBytes),
           RowBytes);
  }
}

// Smallest square grid holding every layer, never below the original 16x16 so
// small texture sets keep the atlas layout they always had.
static int DeriveIconGridDim(int LayerCount) {
  int Grid = MIN_ICON_GRID_DIM;
  while (Grid * Grid < LayerCount) {
    Grid++;
  }
  return Grid;
}

// Icons are drawn at GUI sizes far below the tile size, so when the full-size
// atlas would exceed the GPU's texture limit the icon tile is halved instead of
// dropping layers from the atlas.
static int DeriveIconTileSize(int TileSize, int GridDim, int MaxTextureSize) {
  int IconTile = TileSize;
  while (IconTile > 1 && GridDim * IconTile > MaxTextureSize) {
    IconTile /= 2;
  }
  return IconTile;
}

static int ClampLayerCountToDriver(int LayerCount) {
  GLint MaxLayers = 0;
  glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &MaxLayers);
  if (MaxLayers > 0 && LayerCount > MaxLayers) {
    LogWarn("RENDER: %d block textures registered but the driver supports only "
            "%d array layers; textures past the limit will sample wrong layers",
            LayerCount, (int)MaxLayers);
    return (int)MaxLayers;
  }
  return LayerCount;
}

// A single-level RGBA8 texture sampled with nearest filtering and repeat
// wrapping, which is what raylib's texture load plus a point filter produced.
static GLuint CreateNearestTexture2D(const CoreImage *Image) {
  GLuint Texture = 0;
  glGenTextures(1, &Texture);
  glBindTexture(GL_TEXTURE_2D, Texture);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, Image->Width, Image->Height, 0,
               GL_RGBA, GL_UNSIGNED_BYTE, Image->Pixels);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glBindTexture(GL_TEXTURE_2D, 0);
  return Texture;
}

// Square tiles only: a taller image is an animation strip (keep the top
// frame), a wider one keeps its left square.
static void CropToSquare(CoreImage *Tile) {
  if (Tile->Height > Tile->Width) {
    (void)CoreImageCrop(Tile, 0, 0, Tile->Width, Tile->Width);
  } else if (Tile->Width > Tile->Height) {
    (void)CoreImageCrop(Tile, 0, 0, Tile->Height, Tile->Height);
  }
}

enum {
  RGBA_CHANNELS = 4,
  CHANNEL_ALPHA = 3,
  TEXEL_OPAQUE = 255,
  BOX_TEXELS = 4,
  // Rounding through log2(tile) halvings can move a channel a few steps away
  // from the exact mean of the full tile.
  MIP_CHECK_TOLERANCE = 4
};

// GL_TEXTURE_MAX_ANISOTROPY: the same value for the EXT and ARB extensions and
// GL 4.6 core; the vendored loader stops at 4.3.
#define SAMPLER_MAX_ANISOTROPY 0x84FEU
#define LOD_ANISOTROPY_CAP 16.0F

// One 2x box-filter step. Colour is averaged over the texels that show it,
// weighted by alpha, so the transparent (often black) texels of leaves and
// overlay fringes cannot darken the levels below; alpha is the plain mean. A
// fully transparent box keeps the plain colour mean.
static size_t TexelOffset(int X, int Y, int Size) {
  return (((size_t)Y * (size_t)Size) + (size_t)X) * (size_t)RGBA_CHANNELS;
}

static void DownsampleTileLevel(const unsigned char *Src, int SrcSize,
                                unsigned char *Dst) {
  int DstSize = SrcSize / 2;
  for (int Y = 0; Y < DstSize; Y++) {
    for (int X = 0; X < DstSize; X++) {
      const unsigned char *Box[BOX_TEXELS] = {
          &Src[TexelOffset(X * 2, Y * 2, SrcSize)],
          &Src[TexelOffset((X * 2) + 1, Y * 2, SrcSize)],
          &Src[TexelOffset(X * 2, (Y * 2) + 1, SrcSize)],
          &Src[TexelOffset((X * 2) + 1, (Y * 2) + 1, SrcSize)]};
      unsigned SumAlpha = 0;
      for (int Texel = 0; Texel < BOX_TEXELS; Texel++) {
        SumAlpha += Box[Texel][CHANNEL_ALPHA];
      }
      unsigned char *Out = &Dst[TexelOffset(X, Y, DstSize)];
      for (int Channel = 0; Channel < CHANNEL_ALPHA; Channel++) {
        unsigned Weighted = 0;
        unsigned Plain = 0;
        for (int Texel = 0; Texel < BOX_TEXELS; Texel++) {
          Weighted += (unsigned)Box[Texel][Channel] * Box[Texel][CHANNEL_ALPHA];
          Plain += Box[Texel][Channel];
        }
        Out[Channel] = (unsigned char)((SumAlpha > 0U)
                                           ? (Weighted + (SumAlpha / 2U)) / SumAlpha
                                           : (Plain + (BOX_TEXELS / 2)) / BOX_TEXELS);
      }
      Out[CHANNEL_ALPHA] =
          (unsigned char)((SumAlpha + (BOX_TEXELS / 2)) / BOX_TEXELS);
    }
  }
}

// The smallest level must equal the alpha-weighted mean of the whole tile, to
// within rounding; a layer that drifts means its mips darkened or bled.
// *OutNaiveDrifts reports whether a plain (unweighted) mean would have missed
// the same target: the layers where alpha weighting is what keeps the mips
// from darkening.
static bool MipMatchesTile(const unsigned char *Tile, int TileSize,
                           const unsigned char *Smallest, bool *OutHasAlpha,
                           bool *OutNaiveDrifts) {
  double SumAlpha = 0.0;
  double Weighted[CHANNEL_ALPHA] = {0.0, 0.0, 0.0};
  double Plain[CHANNEL_ALPHA] = {0.0, 0.0, 0.0};
  int Texels = TileSize * TileSize;
  *OutHasAlpha = false;
  *OutNaiveDrifts = false;
  for (int Idx = 0; Idx < Texels; Idx++) {
    const unsigned char *Texel = &Tile[(size_t)Idx * (size_t)RGBA_CHANNELS];
    double Alpha = (double)Texel[CHANNEL_ALPHA];
    *OutHasAlpha = *OutHasAlpha || Texel[CHANNEL_ALPHA] != TEXEL_OPAQUE;
    SumAlpha += Alpha;
    for (int Channel = 0; Channel < CHANNEL_ALPHA; Channel++) {
      Weighted[Channel] += (double)Texel[Channel] * Alpha;
      Plain[Channel] += (double)Texel[Channel];
    }
  }
  for (int Channel = 0; Channel < CHANNEL_ALPHA; Channel++) {
    double Expected = (SumAlpha > 0.0) ? Weighted[Channel] / SumAlpha
                                       : Plain[Channel] / (double)Texels;
    double Naive = (Plain[Channel] / (double)Texels) - Expected;
    if (Naive > (double)MIP_CHECK_TOLERANCE ||
        Naive < -(double)MIP_CHECK_TOLERANCE) {
      *OutNaiveDrifts = true;
    }
    double Drift = (double)Smallest[Channel] - Expected;
    if (Drift > (double)MIP_CHECK_TOLERANCE ||
        Drift < -(double)MIP_CHECK_TOLERANCE) {
      return false;
    }
  }
  return true;
}

// Uploads every level below 0 for one layer and checks the smallest.
static void UploadTileMips(BackendState *State, const CoreImage *Tile,
                           int Layer, int TileSize, unsigned char *ScratchA,
                           unsigned char *ScratchB) {
  const unsigned char *Source = Tile->Pixels;
  unsigned char *Target = ScratchA;
  int Size = TileSize;
  for (int Level = 1; Level < State->MipLevels; Level++) {
    DownsampleTileLevel(Source, Size, Target);
    Size /= 2;
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, Level, 0, 0, Layer, Size, Size, 1,
                    GL_RGBA, GL_UNSIGNED_BYTE, Target);
    Source = Target;
    Target = (Target == ScratchA) ? ScratchB : ScratchA;
  }
  bool HasAlpha = false;
  bool NaiveDrifts = false;
  if (!MipMatchesTile(Tile->Pixels, TileSize, Source, &HasAlpha, &NaiveDrifts)) {
    State->MipCheckFailures++;
  }
  if (NaiveDrifts) {
    State->MipNaiveDrifts++;
  }
  if (HasAlpha) {
    State->MipAlphaLayers++;
  }
}

static int MipLevelsFor(int TileSize) {
  int Levels = 1;
  for (int Size = TileSize; Size > 1; Size /= 2) {
    Levels++;
  }
  return Levels;
}

static void CreateChunkSamplers(BackendState *State, bool WithLod) {
  glGenSamplers(1, &State->NearSampler);
  glSamplerParameteri(State->NearSampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glSamplerParameteri(State->NearSampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glSamplerParameteri(State->NearSampler, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glSamplerParameteri(State->NearSampler, GL_TEXTURE_WRAP_T, GL_REPEAT);
  State->LodAnisotropy = 0.0F;
  if (!WithLod) {
    return;
  }
  glGenSamplers(1, &State->LodSampler);
  glSamplerParameteri(State->LodSampler, GL_TEXTURE_MIN_FILTER,
                      GL_NEAREST_MIPMAP_LINEAR);
  glSamplerParameteri(State->LodSampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glSamplerParameteri(State->LodSampler, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glSamplerParameteri(State->LodSampler, GL_TEXTURE_WRAP_T, GL_REPEAT);
  float Anisotropy = RenderGetCapabilities()->MaxAnisotropy;
  if (Anisotropy > 1.0F) {
    if (Anisotropy > LOD_ANISOTROPY_CAP) {
      Anisotropy = LOD_ANISOTROPY_CAP;
    }
    glSamplerParameterf(State->LodSampler, SAMPLER_MAX_ANISOTROPY, Anisotropy);
    State->LodAnisotropy = Anisotropy;
  }
}

// See-through: a texel only partly opaque, or more transparent texels than
// opaque ones. Leaves are cut out (all-or-nothing alpha) and mostly opaque.
static bool TileIsSeeThrough(const CoreImage *Tile) {
  enum { CHANNEL_A = 3, ALPHA_MAX = 255 };
  int Pixels = Tile->Width * Tile->Height;
  int Transparent = 0;
  for (int Idx = 0; Idx < Pixels; Idx++) {
    unsigned char Alpha = Tile->Pixels[((size_t)Idx * RGBA_CHANNELS) + CHANNEL_A];
    if (Alpha != 0U && Alpha != ALPHA_MAX) {
      return true;
    }
    Transparent += (Alpha == 0U) ? 1 : 0;
  }
  return Transparent * 2 > Pixels;
}

// Averages the texels the 1:1 cutout pass keeps (alpha 0.1, chunk_cutout.frag).
static RenderLayerLook TileLook(const CoreImage *Tile) {
  enum { ALPHA_CUT = 26, CHANNEL_MAX = 255 };
  int Pixels = Tile->Width * Tile->Height;
  int64_t Sum[CHANNEL_ALPHA] = {0};
  int64_t Squares[CHANNEL_ALPHA] = {0};
  int64_t Products[CHANNEL_ALPHA] = {0};
  int Kept = 0;
  for (int Idx = 0; Idx < Pixels; Idx++) {
    const unsigned char *Texel = &Tile->Pixels[(size_t)Idx * RGBA_CHANNELS];
    if (Texel[CHANNEL_ALPHA] < ALPHA_CUT) {
      continue;
    }
    Kept++;
    for (int Channel = 0; Channel < CHANNEL_ALPHA; Channel++) {
      Sum[Channel] += Texel[Channel];
      Squares[Channel] += (int64_t)Texel[Channel] * Texel[Channel];
      Products[Channel] +=
          (int64_t)Texel[Channel] * Texel[(Channel + 1) % CHANNEL_ALPHA];
    }
  }
  RenderLayerLook Look = {0};
  if (Kept > 0) {
    for (int Channel = 0; Channel < CHANNEL_ALPHA; Channel++) {
      Look.Color[Channel] = (float)Sum[Channel] / (float)(Kept * CHANNEL_MAX);
      Look.ColorSquares[Channel] =
          (float)Squares[Channel] / ((float)Kept * CHANNEL_MAX * CHANNEL_MAX);
      Look.ColorProducts[Channel] =
          (float)Products[Channel] / ((float)Kept * CHANNEL_MAX * CHANNEL_MAX);
    }
    Look.Share = (float)Kept / (float)Pixels;
  }
  return Look;
}

bool RenderBlockLayerLook(int Layer, RenderLayerLook *Out) {
  const BackendState *State = GetBackendState();
  if (Layer < 0 || Layer >= MAX_BLOCK_TEXTURES || State->Looks[Layer].Share <= 0.0F) {
    return false;
  }
  *Out = State->Looks[Layer];
  return true;
}

bool RenderBlockLayerSeeThrough(int Layer) {
  const BackendState *State = GetBackendState();
  return Layer >= 0 && Layer < MAX_BLOCK_TEXTURES && State->SeeThrough[Layer];
}

static void LoadBlockTextureArray(void) {
  BackendState *State = GetBackendState();

  int RegisteredCount = GetBlockTextureCount();
  int LayerCount = (RegisteredCount > 0) ? RegisteredCount : 1;
  if (LayerCount > MAX_BLOCK_TEXTURES) {
    LayerCount = MAX_BLOCK_TEXTURES;
  }
  LayerCount = ClampLayerCountToDriver(LayerCount);

  static CoreImage Tiles[MAX_BLOCK_TEXTURES];
  int MaxSide = MIN_TILE_SIZE;

  for (int Idx = 0; Idx < LayerCount; Idx++) {
    const char *Name =
        (RegisteredCount > 0) ? GetBlockTextureName(Idx) : NULL;
    Tiles[Idx] = ResolveBlockTextureImage(Name);
    CropToSquare(&Tiles[Idx]);
    if (Tiles[Idx].Width > MaxSide) {
      MaxSide = Tiles[Idx].Width;
    }
  }

  int TileSize = DeriveTileSize(MaxSide);
  GLint MaxTextureSize = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &MaxTextureSize);
  int GridDim = DeriveIconGridDim(LayerCount);
  int IconTile = DeriveIconTileSize(TileSize, GridDim, (int)MaxTextureSize);
  State->BlockIconGrid = GridDim;
  int AtlasDim = GridDim * IconTile;
  CoreImage Atlas = {0};
  if (!CoreImageCreateFilled(&Atlas, AtlasDim, AtlasDim, (Color8){0, 0, 0, 0})) {
    LogError("RENDER: out of memory building the block icon atlas");
  }

  // The mip chain exists only for the LOD, so a device that cannot draw LOD
  // keeps the single level it always had.
  bool WithLod = RenderGetCapabilities()->LodSupported;
  State->MipLevels = WithLod ? MipLevelsFor(TileSize) : 1;
  State->MipAlphaLayers = 0;
  memset(State->SeeThrough, 0, sizeof(State->SeeThrough));
  State->SeeThroughLayers = 0;
  memset(State->Looks, 0, sizeof(State->Looks));
  State->MipCheckFailures = 0;
  State->MipNaiveDrifts = 0;
  unsigned char *MipScratch = NULL;
  if (State->MipLevels > 1) {
    size_t Half = (size_t)(TileSize / 2) * (size_t)(TileSize / 2) * RGBA_CHANNELS;
    MipScratch = (unsigned char *)malloc(Half * 2U);
    if (MipScratch == NULL) {
      LogWarn("RENDER: out of memory for block texture mipmaps; one level only");
      State->MipLevels = 1;
    }
  }

  glGenTextures(1, &State->BlockArrayTex);
  glBindTexture(GL_TEXTURE_2D_ARRAY, State->BlockArrayTex);
  for (int Level = 0; Level < State->MipLevels; Level++) {
    int Size = TileSize >> Level;
    glTexImage3D(GL_TEXTURE_2D_ARRAY, Level, GL_RGBA8, Size, Size, LayerCount,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  }

  for (int Idx = 0; Idx < LayerCount; Idx++) {
    CoreImage *Tile = &Tiles[Idx];
    if (Tile->Width != TileSize || Tile->Height != TileSize) {
      (void)CoreImageResizeNearest(Tile, TileSize, TileSize);
    }
    if (Tile->Pixels != NULL) {
      State->Looks[Idx] = TileLook(Tile);
      if (TileIsSeeThrough(Tile)) {
        State->SeeThrough[Idx] = true;
        State->SeeThroughLayers++;
      }
      glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, Idx, TileSize, TileSize, 1,
                      GL_RGBA, GL_UNSIGNED_BYTE, Tile->Pixels);
      if (MipScratch != NULL) {
        size_t Half =
            (size_t)(TileSize / 2) * (size_t)(TileSize / 2) * RGBA_CHANNELS;
        UploadTileMips(State, Tile, Idx, TileSize, MipScratch, MipScratch + Half);
      }
    }
    if (IconTile != TileSize) {
      (void)CoreImageResizeNearest(Tile, IconTile, IconTile);
    }
    CopyTileIntoAtlas(&Atlas, Tile, Idx, IconTile, GridDim);
    CoreImageFree(Tile);
  }

  free(MipScratch);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BASE_LEVEL, 0);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL,
                  State->MipLevels - 1);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
  CreateChunkSamplers(State, WithLod);
  LogInfo("RENDER: block textures: %d layers of %dx%d, %d mip level%s "
          "(%d with alpha, %d see-through, %d failed the mip "
          "check, %d would drift with a plain mean), LOD sampler anisotropy %.0f",
          LayerCount, TileSize, TileSize, State->MipLevels,
          (State->MipLevels == 1) ? "" : "s", State->MipAlphaLayers,
          State->SeeThroughLayers,
          State->MipCheckFailures, State->MipNaiveDrifts,
          (double)State->LodAnisotropy);

  if (Atlas.Pixels != NULL) {
    State->BlockAtlasTex = CreateNearestTexture2D(&Atlas);
  }
  CoreImageFree(&Atlas);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

// Every quad in a chunk mesh uses the standard (0, 1, 2, 0, 2, 3) index split
// (AO-flipped quads rotate their four vertices at emit time), so one static
// 16-bit index buffer serves every chunk VAO in the engine.
static void InitSharedChunkIndexBuffer(BackendState *State) {
  unsigned short *Indices = (unsigned short *)malloc(
      (size_t)CHUNK_MAX_INDICES * sizeof(unsigned short));
  if (Indices == NULL) {
    LogError("RENDER: out of memory allocating shared chunk index buffer");
    return;
  }

  static const unsigned short QUAD_PATTERN[CHUNK_INDICES_PER_QUAD] = {
      0, 1, 2, 0, 2, 3};
  for (int Quad = 0; Quad < CHUNK_MAX_QUADS; Quad++) {
    unsigned short Base = (unsigned short)(Quad * CHUNK_VERTICES_PER_QUAD);
    unsigned short *Out = &Indices[(size_t)Quad * CHUNK_INDICES_PER_QUAD];
    for (int Corner = 0; Corner < CHUNK_INDICES_PER_QUAD; Corner++) {
      Out[Corner] = (unsigned short)(Base + QUAD_PATTERN[Corner]);
    }
  }

  glGenBuffers(1, &State->ChunkSharedEbo);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, State->ChunkSharedEbo);
  glBufferData(GL_ELEMENT_ARRAY_BUFFER,
               (GLsizeiptr)((size_t)CHUNK_MAX_INDICES * sizeof(unsigned short)),
               Indices, GL_STATIC_DRAW);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  free(Indices);
}

static void InitDebugBatch(BackendState *State) {
  static const AttribBinding BINDINGS[] = {
      {DEBUG_ATTRIB_POSITION, "vertexPosition"},
      {DEBUG_ATTRIB_COLOR, "vertexColor"}};
  State->DebugProgram = LinkProgram("assets/shaders/debug.vert",
                                    "assets/shaders/debug.frag", BINDINGS,
                                    (int)(sizeof(BINDINGS) / sizeof(BINDINGS[0])));
  State->DebugMvpLoc = glGetUniformLocation(State->DebugProgram, "mvp");

  glGenVertexArrays(1, &State->DebugVao);
  glGenBuffers(1, &State->DebugVbo);
  glBindVertexArray(State->DebugVao);
  glBindBuffer(GL_ARRAY_BUFFER, State->DebugVbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(State->DebugVertices), NULL,
               GL_STREAM_DRAW);
  glEnableVertexAttribArray(DEBUG_ATTRIB_POSITION);
  glVertexAttribPointer(DEBUG_ATTRIB_POSITION, 3, GL_FLOAT, GL_FALSE,
                        (GLsizei)sizeof(DebugVertex),
                        GlBufferOffset(offsetof(DebugVertex, X)));
  glEnableVertexAttribArray(DEBUG_ATTRIB_COLOR);
  glVertexAttribPointer(DEBUG_ATTRIB_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE,
                        (GLsizei)sizeof(DebugVertex),
                        GlBufferOffset(offsetof(DebugVertex, Color)));
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// ---------------------------------------------------------------------------
// Render tier
// ---------------------------------------------------------------------------

static const char PROBE_VERTEX_SOURCE[] =
    "#version 330\n"
    "flat out int vPage;\n"
    "void main() {\n"
    "    vPage = gl_VertexID >> PAGE_SHIFT;\n"
    "    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "}\n";

static const char PROBE_FRAGMENT_SOURCE[] =
    "#version 330\n"
    "flat in int vPage;\n"
    "out int outPage;\n"
    "void main() {\n"
    "    outPage = vPage;\n"
    "}\n";

enum {
  PROBE_PAGE = 3,
  PROBE_UNSET = -1
};

// Draws one point whose base vertex is PROBE_PAGE pages into the arena, and
// reads back the page the vertex shader derived from gl_VertexID. The GL spec
// includes the base vertex in gl_VertexID; a driver that does not would make
// every multi-draw read the wrong chunk origin, so it is checked, not assumed.
static bool ProbeVertexIdIncludesBase(GLuint SharedIndexBuffer) {
  GLuint Program =
      LinkStages(CompileSource(GL_VERTEX_SHADER, PROBE_VERTEX_SOURCE, "probe.vert"),
                 CompileSource(GL_FRAGMENT_SHADER, PROBE_FRAGMENT_SOURCE, "probe.frag"),
                 "probe", NULL, 0);
  GLuint Renderbuffer = 0;
  GLuint Framebuffer = 0;
  GLuint VertexArray = 0;
  glGenRenderbuffers(1, &Renderbuffer);
  glBindRenderbuffer(GL_RENDERBUFFER, Renderbuffer);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_R32I, 1, 1);
  glGenFramebuffers(1, &Framebuffer);
  glBindFramebuffer(GL_FRAMEBUFFER, Framebuffer);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_RENDERBUFFER, Renderbuffer);

  GLint Page = PROBE_UNSET;
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
    GLint Clear[4] = {PROBE_UNSET, 0, 0, 0};
    glViewport(0, 0, 1, 1);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glClearBufferiv(GL_COLOR, 0, Clear);
    glGenVertexArrays(1, &VertexArray);
    glBindVertexArray(VertexArray);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, SharedIndexBuffer);
    glUseProgram(Program);
    glDrawElementsBaseVertex(GL_POINTS, 1, GL_UNSIGNED_SHORT, GlBufferOffset(0),
                             PROBE_PAGE * ARENA_PAGE_VERTICES);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, 1, 1, GL_RED_INTEGER, GL_INT, &Page);
    glBindVertexArray(0);
    glDeleteVertexArrays(1, &VertexArray);
  }

  glUseProgram(0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glBindRenderbuffer(GL_RENDERBUFFER, 0);
  glDeleteFramebuffers(1, &Framebuffer);
  glDeleteRenderbuffers(1, &Renderbuffer);
  glDeleteProgram(Program);

  if (Page != PROBE_PAGE) {
    LogWarn("RENDER: gl_VertexID probe read page %d, expected %d; drawing "
            "chunks one call at a time",
            (int)Page, PROBE_PAGE);
  }
  return Page == PROBE_PAGE;
}

static RenderTier TierFromCap(int Cap) {
  switch (Cap) {
  case 0:
    return RENDER_TIER_SINGLE;
  case 1:
    return RENDER_TIER_MULTI_DRAW;
  default:
    return RENDER_TIER_INDIRECT;
  }
}

// The highest tier the driver supports, lowered to --gl-tier when given.
// Multi-draw indirect support comes from capability detection, which already
// honours --gl-max: a 3.3 cap ignores the indirect extensions a newer driver
// offers, so the cap limits the supported tier before --gl-tier lowers it.
static void SelectRenderTier(BackendState *State) {
  State->VertexIdIncludesBase = ProbeVertexIdIncludesBase(State->ChunkSharedEbo);
  RenderTier Supported = RENDER_TIER_SINGLE;
  if (State->VertexIdIncludesBase) {
    Supported = RenderGetCapabilities()->MultiDrawIndirect
                    ? RENDER_TIER_INDIRECT
                    : RENDER_TIER_MULTI_DRAW;
  }
  RenderTier Tier = Supported;
  int Cap = GetLaunchOptions()->GlTierCap;
  if (Cap != GL_TIER_CAP_NONE && Cap < (int)Supported) {
    Tier = TierFromCap(Cap);
  } else if (Cap != GL_TIER_CAP_NONE && Cap > (int)Supported) {
    LogWarn("RENDER: --gl-tier %d requested; this driver (after any --gl-max "
            "cap) supports tier %d",
            Cap, (int)Supported);
  }
  State->Tier = Tier;
  if (Tier == RENDER_TIER_INDIRECT) {
    glGenBuffers(1, &State->IndirectBuffer);
  }
  LogInfo("RENDER: OpenGL %s on %s, render tier %d", RenderGetApiVersion(),
          RenderGetDeviceName(), (int)Tier);
}

void RenderBackendInit(void) {
  BackendState *State = GetBackendState();

  GlCapsDetect(GetLaunchOptions()->GlVersionCap,
               !GetLaunchOptions()->LodDisabled);
  LoadBlockTextureArray();

  State->ChunkOpaque = LoadChunkProgram("assets/shaders/chunk_opaque.frag");
  State->ChunkCutout = LoadChunkProgram("assets/shaders/chunk_cutout.frag");
  State->ActiveChunk = NULL;
  const BlockType *Water = GetBlockDef(GetBlockIdByName("Water"));
  State->WaterLayer = (Water != NULL) ? (float)Water->TexTop : -1.0F;
  State->FogEnabled = !GetLaunchOptions()->LodNoFog;
  State->FogEnd = (float)LaunchLodFogEnd();
  State->ChunkFogActive = false;

  static const AttribBinding UI_BINDINGS[] = {
      {UI_ATTRIB_POSITION, "vertexPosition"},
      {UI_ATTRIB_TEXCOORD, "vertexTexCoord"},
      {UI_ATTRIB_COLOR, "vertexColor"}};
  State->UiProgram = LinkProgram(
      "assets/shaders/ui.vert", "assets/shaders/ui.frag", UI_BINDINGS,
      (int)(sizeof(UI_BINDINGS) / sizeof(UI_BINDINGS[0])));
  State->UiMvpLoc = glGetUniformLocation(State->UiProgram, "mvp");
  glUseProgram(State->UiProgram);
  glUniform1i(glGetUniformLocation(State->UiProgram, "texture0"), 0);
  glUseProgram(0);

  InitDebugBatch(State);
  InitSharedChunkIndexBuffer(State);
  if (!ArenaInit(State->ChunkSharedEbo)) {
    LogError("RENDER: the driver cannot hold chunk meshes in texture buffers");
    exit(EXIT_FAILURE);
  }
  SelectRenderTier(State);
  // The LOD pipeline exists only where LOD can be drawn; elsewhere frames go
  // straight to the default framebuffer as they always did.
  if (RenderGetCapabilities()->LodSupported) {
    const LaunchOptions *Options = GetLaunchOptions();
    GlLodOptions Lod = {
        .UseIndirectCount =
            RenderGetCapabilities()->IndirectCount && !Options->LodNoIndirectCount,
        .Cull = !Options->LodNoCull,
        .HiZ = !Options->LodNoCull && !Options->LodNoHiz,
        .Fog = !Options->LodNoFog,
        .FogEnd = (float)LaunchLodFogEnd(),
        .FogColor = {(float)COLOR_CLEAR.R / COLOR8_CHANNEL_MAX,
                     (float)COLOR_CLEAR.G / COLOR8_CHANNEL_MAX,
                     (float)COLOR_CLEAR.B / COLOR8_CHANNEL_MAX},
        .ReversedZ = RenderGetCapabilities()->ClipControl && !Options->LodNoReversedZ,
        .ArenaLimitBytes =
            (int64_t)((Options->LodArenaMb > 0) ? Options->LodArenaMb : LOD_ARENA_MB_DEFAULT)
            * LOD_BYTES_PER_MB};
    (void)GlLodInit(State->ChunkSharedEbo, &Lod);
  }

  State->FreeCount = MESH_POOL_CAPACITY;
  for (int IdxI = 0; IdxI < MESH_POOL_CAPACITY; IdxI++) {
    State->MeshPool[IdxI] = (ChunkGpuMesh){0};
    // Fill the free list in reverse so handles are handed out low-first.
    State->FreeList[IdxI] = (MeshHandle)(MESH_POOL_CAPACITY - 1 - IdxI);
  }

#ifdef ITAOCA_PROFILE
  glGenQueries(SOLID_QUERY_COUNT, State->SolidQueries);
  for (int Idx = 0; Idx < SOLID_QUERY_COUNT; Idx++) {
    State->SolidQueryPending[Idx] = false;
  }
  State->SolidQueryCursor = 0;
  State->SolidPassNext = false;
  State->SolidQueryActive = false;
  State->HasSolidSamples = false;
  State->LastSolidSamples = 0;
#endif
}

static void DeleteTexture(GLuint *Texture) {
  if (*Texture != 0) {
    glDeleteTextures(1, Texture);
    *Texture = 0;
  }
}

static void DeleteProgram(GLuint *Program) {
  if (*Program != 0) {
    glDeleteProgram(*Program);
    *Program = 0;
  }
}

void RenderBackendShutdown(void) {
  BackendState *State = GetBackendState();
  CoreImageFree(&State->Capture);
  State->CaptureRequested = false;
  for (int IdxI = 0; IdxI < MESH_POOL_CAPACITY; IdxI++) {
    State->MeshPool[IdxI] = (ChunkGpuMesh){0};
  }
  GlLodShutdown();
  ArenaShutdown();
  if (State->IndirectBuffer != 0) {
    glDeleteBuffers(1, &State->IndirectBuffer);
    State->IndirectBuffer = 0;
  }
  if (State->ChunkSharedEbo != 0) {
    glDeleteBuffers(1, &State->ChunkSharedEbo);
    State->ChunkSharedEbo = 0;
  }
  DeleteProgram(&State->ChunkOpaque.Program);
  DeleteProgram(&State->ChunkCutout.Program);
  DeleteProgram(&State->UiProgram);
  DeleteProgram(&State->DebugProgram);
  if (State->UiVao != 0) {
    glDeleteVertexArrays(1, &State->UiVao);
    glDeleteBuffers(1, &State->UiVbo);
    glDeleteBuffers(1, &State->UiEbo);
    State->UiVao = 0;
    State->UiQuadCapacity = 0;
  }
  if (State->DebugVao != 0) {
    glDeleteVertexArrays(1, &State->DebugVao);
    glDeleteBuffers(1, &State->DebugVbo);
    State->DebugVao = 0;
  }
#ifdef ITAOCA_PROFILE
  if (State->SolidQueries[0] != 0) {
    glDeleteQueries(SOLID_QUERY_COUNT, State->SolidQueries);
    for (int Idx = 0; Idx < SOLID_QUERY_COUNT; Idx++) {
      State->SolidQueries[Idx] = 0;
      State->SolidQueryPending[Idx] = false;
    }
  }
  State->HasSolidSamples = false;
#endif
  DeleteTexture(&State->BlockAtlasTex);
  DeleteTexture(&State->UiAtlasTex);
  DeleteTexture(&State->BlockArrayTex);
  DeleteTexture(&State->DepthCopyTex);
  if (State->DepthCopyFbo != 0) {
    glDeleteFramebuffers(1, &State->DepthCopyFbo);
    State->DepthCopyFbo = 0;
    State->DepthCopyWidth = 0;
  }
  if (State->NearSampler != 0) {
    glDeleteSamplers(1, &State->NearSampler);
    State->NearSampler = 0;
  }
  if (State->LodSampler != 0) {
    glDeleteSamplers(1, &State->LodSampler);
    State->LodSampler = 0;
  }
}

// ---------------------------------------------------------------------------
// Mesh pool
// ---------------------------------------------------------------------------

static void MeasureFaceSegments(ChunkGpuMesh *Mesh, const ChunkVertex *Vertices,
                                int Quads) {
  // Indexed by the normal a vertex carries; the last two are cross shapes.
  static const uint8_t SEGMENT_OF_NORMAL[CHUNK_NORMAL_VALUES] = {
      FACE_SEGMENT_UP,     FACE_SEGMENT_DOWN,  FACE_SEGMENT_WEST,
      FACE_SEGMENT_EAST,   FACE_SEGMENT_SOUTH, FACE_SEGMENT_NORTH,
      FACE_SEGMENT_ALWAYS, FACE_SEGMENT_ALWAYS};
  int Segment = 0;
  int Quad = 0;
  for (; Quad < Quads; Quad++) {
    uint32_t Word = Vertices[(size_t)Quad * CHUNK_VERTICES_PER_QUAD].Word0;
    int Next = SEGMENT_OF_NORMAL[(Word >> CHUNK_NORMAL_SHIFT) &
                                 (CHUNK_NORMAL_VALUES - 1U)];
    if (Next < Segment) {
      break;
    }
    while (Segment < Next) {
      Mesh->Edge[++Segment] = (uint16_t)Quad;
    }
  }
  while (Segment < FACE_SEGMENT_ALWAYS) {
    Mesh->Edge[++Segment] = (uint16_t)Quad;
  }
  Mesh->Edge[FACE_SEGMENTS] = (uint16_t)Quads;
  for (unsigned Idx = 0; Idx < FACE_SEGMENTS; Idx++) {
    int Count = Mesh->Edge[Idx + 1U] - Mesh->Edge[Idx];
    if (Count > 0) {
      Mesh->Present |= (uint8_t)(1U << Idx);
    }
    if (Count >= FACE_SPLIT_QUADS) {
      Mesh->Large |= (uint8_t)(1U << Idx);
    }
  }
}

// The chunk, on one axis, that holds a world coordinate: the inverse of a mesh
// origin, which is its chunk times CHUNK_SIZE less half a block.
static int ChunkOfCoordinate(float Coordinate) {
  return (int)floorf((Coordinate + BLOCK_HALF_SIZE) / (float)CHUNK_SIZE);
}

MeshHandle RenderUploadMesh(const MeshData *Data) {
  BackendState *State = GetBackendState();
  if (Data == NULL || Data->Vertices == NULL || Data->VertexCount <= 0) {
    return MESH_HANDLE_INVALID;
  }
  if (State->FreeCount == 0) {
    LogWarn("RENDER: mesh pool exhausted");
    return MESH_HANDLE_INVALID;
  }

  // Covers the driver handoff so this scope and the mesh-build scope together
  // account for the whole cost of turning a dirty chunk into a drawable one
  // while staying separable.
  PROFILE_BEGIN(UploadStart);

  ArenaRun Run;
  if (!ArenaUpload(Data->Vertices, Data->VertexCount, Data->Origin, &Run)) {
    PROFILE_END(UploadStart, PROFILE_MESH_UPLOAD);
    return MESH_HANDLE_INVALID;
  }

  MeshHandle Handle = State->FreeList[--State->FreeCount];
  int QuadCount = Data->VertexCount / CHUNK_VERTICES_PER_QUAD;
  State->MeshPool[Handle] = (ChunkGpuMesh){
      .FirstPage = Run.FirstPage,
      .Block = (uint16_t)Run.Block,
      .PageCount = (uint16_t)Run.PageCount,
      // Half a chunk in from the origin, so rounding cannot move it.
      .Chunk = {(uint16_t)ChunkOfCoordinate(Data->Origin.x +
                                            (float)CHUNK_HALF_SPAN),
                (uint16_t)ChunkOfCoordinate(Data->Origin.y +
                                            (float)CHUNK_HALF_SPAN),
                (uint16_t)ChunkOfCoordinate(Data->Origin.z +
                                            (float)CHUNK_HALF_SPAN)}};
  MeasureFaceSegments(&State->MeshPool[Handle],
                      (const ChunkVertex *)Data->Vertices, QuadCount);

  PROFILE_END(UploadStart, PROFILE_MESH_UPLOAD);
  return Handle;
}

void RenderFreeMesh(MeshHandle Handle) {
  BackendState *State = GetBackendState();
  if (Handle == MESH_HANDLE_INVALID || Handle >= (MeshHandle)MESH_POOL_CAPACITY) {
    return;
  }
  const ChunkGpuMesh *Mesh = &State->MeshPool[Handle];
  if (Mesh->PageCount == 0U) {
    return;
  }
  ArenaRelease((ArenaRun){.Block = Mesh->Block,
                          .FirstPage = Mesh->FirstPage,
                          .PageCount = Mesh->PageCount},
               Mesh->Edge[FACE_SEGMENTS] * CHUNK_VERTICES_PER_QUAD);
  State->MeshPool[Handle] = (ChunkGpuMesh){0};
  State->FreeList[State->FreeCount++] = Handle;
}

// ---------------------------------------------------------------------------
// Debug batch
// ---------------------------------------------------------------------------

static void FlushDebugBatch(void) {
  BackendState *State = GetBackendState();
  if (State->DebugVertexCount == 0 || State->DebugProgram == 0) {
    State->DebugVertexCount = 0;
    State->DebugSegmentCount = 0;
    return;
  }

  glUseProgram(State->DebugProgram);
  glUniformMatrix4fv(State->DebugMvpLoc, 1, GL_FALSE, State->Mvp3D);
  glBindVertexArray(State->DebugVao);
  glBindBuffer(GL_ARRAY_BUFFER, State->DebugVbo);
  // Orphaned so the upload never waits on the previous flush still drawing.
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(State->DebugVertices), NULL,
               GL_STREAM_DRAW);
  glBufferSubData(GL_ARRAY_BUFFER, 0,
                  (GLsizeiptr)((size_t)State->DebugVertexCount * sizeof(DebugVertex)),
                  State->DebugVertices);
  for (int Seg = 0; Seg < State->DebugSegmentCount; Seg++) {
    const DebugSegment *Segment = &State->DebugSegments[Seg];
    glDrawArrays(Segment->Mode, Segment->First, Segment->Count);
  }
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glUseProgram(0);

  State->DebugVertexCount = 0;
  State->DebugSegmentCount = 0;
}

// Opens room for Count vertices of Mode, continuing the current run when the
// primitive matches. Primitives are never split across a flush. NULL only if
// Count alone exceeds the batch.
static DebugVertex *ReserveDebugVertices(GLenum Mode, int Count) {
  BackendState *State = GetBackendState();
  if (Count > DEBUG_BATCH_VERTICES) {
    return NULL;
  }
  if (State->DebugVertexCount + Count > DEBUG_BATCH_VERTICES) {
    FlushDebugBatch();
  }
  int SegmentCount = State->DebugSegmentCount;
  if (SegmentCount == 0 || State->DebugSegments[SegmentCount - 1].Mode != Mode) {
    if (SegmentCount >= DEBUG_BATCH_SEGMENTS) {
      FlushDebugBatch();
      SegmentCount = 0;
    }
    State->DebugSegments[SegmentCount] =
        (DebugSegment){.Mode = Mode, .First = State->DebugVertexCount, .Count = 0};
    SegmentCount++;
    State->DebugSegmentCount = SegmentCount;
  }
  DebugVertex *Out = &State->DebugVertices[State->DebugVertexCount];
  State->DebugVertexCount += Count;
  State->DebugSegments[SegmentCount - 1].Count += Count;
  return Out;
}

// A local cube corner placed at Pos the way raylib's rlTranslatef transform
// placed it: the full matrix-vector product, including its zero terms.
static DebugVertex PlaceCorner(Vec3 Pos, const float Local[3], Color8 Color) {
  DebugVertex Vertex;
  Vertex.X = (1.0F * Local[0]) + (0.0F * Local[1]) + (0.0F * Local[2]) + Pos.x;
  Vertex.Y = (0.0F * Local[0]) + (1.0F * Local[1]) + (0.0F * Local[2]) + Pos.y;
  Vertex.Z = (0.0F * Local[0]) + (0.0F * Local[1]) + (1.0F * Local[2]) + Pos.z;
  Vertex.Color = Color;
  return Vertex;
}

// The two coordinates a cube of the given size spans on one axis, centred on
// zero, computed as raylib wrote them (x - width/2, x + width/2 with x = 0).
typedef struct {
  float Low;
  float High;
} AxisSpan;

static AxisSpan CentredSpan(float Size) {
  return (AxisSpan){.Low = 0.0F - (Size / 2), .High = 0.0F + (Size / 2)};
}

// raylib's DrawCubeWires, edge for edge and endpoint for endpoint: the order
// of a line's endpoints decides which pixels the rasterizer lights.
static void AppendCubeWires(Vec3 Pos, float Width, float Height, float Length,
                            Color8 Color) {
  AxisSpan X = CentredSpan(Width);
  AxisSpan Y = CentredSpan(Height);
  AxisSpan Z = CentredSpan(Length);
  float Corners[DEBUG_CUBE_WIRE_VERTICES][3] = {
      {X.Low, Y.Low, Z.High},   {X.High, Y.Low, Z.High},
      {X.High, Y.Low, Z.High},  {X.High, Y.High, Z.High},
      {X.High, Y.High, Z.High}, {X.Low, Y.High, Z.High},
      {X.Low, Y.High, Z.High},  {X.Low, Y.Low, Z.High},
      {X.Low, Y.Low, Z.Low},    {X.High, Y.Low, Z.Low},
      {X.High, Y.Low, Z.Low},   {X.High, Y.High, Z.Low},
      {X.High, Y.High, Z.Low},  {X.Low, Y.High, Z.Low},
      {X.Low, Y.High, Z.Low},   {X.Low, Y.Low, Z.Low},
      {X.Low, Y.High, Z.High},  {X.Low, Y.High, Z.Low},
      {X.High, Y.High, Z.High}, {X.High, Y.High, Z.Low},
      {X.Low, Y.Low, Z.High},   {X.Low, Y.Low, Z.Low},
      {X.High, Y.Low, Z.High},  {X.High, Y.Low, Z.Low}};
  DebugVertex *Out = ReserveDebugVertices(GL_LINES, DEBUG_CUBE_WIRE_VERTICES);
  if (Out == NULL) {
    return;
  }
  for (int Idx = 0; Idx < DEBUG_CUBE_WIRE_VERTICES; Idx++) {
    Out[Idx] = PlaceCorner(Pos, Corners[Idx], Color);
  }
}

// raylib's DrawCube triangle list, in its winding.
static void AppendCubeSolid(Vec3 Pos, float Width, float Height, float Length,
                            Color8 Color) {
  AxisSpan X = CentredSpan(Width);
  AxisSpan Y = CentredSpan(Height);
  AxisSpan Z = CentredSpan(Length);
  float Corners[DEBUG_CUBE_SOLID_VERTICES][3] = {
      // Front
      {X.Low, Y.Low, Z.High}, {X.High, Y.Low, Z.High}, {X.Low, Y.High, Z.High},
      {X.High, Y.High, Z.High}, {X.Low, Y.High, Z.High}, {X.High, Y.Low, Z.High},
      // Back
      {X.Low, Y.Low, Z.Low}, {X.Low, Y.High, Z.Low}, {X.High, Y.Low, Z.Low},
      {X.High, Y.High, Z.Low}, {X.High, Y.Low, Z.Low}, {X.Low, Y.High, Z.Low},
      // Top
      {X.Low, Y.High, Z.Low}, {X.Low, Y.High, Z.High}, {X.High, Y.High, Z.High},
      {X.High, Y.High, Z.Low}, {X.Low, Y.High, Z.Low}, {X.High, Y.High, Z.High},
      // Bottom
      {X.Low, Y.Low, Z.Low}, {X.High, Y.Low, Z.High}, {X.Low, Y.Low, Z.High},
      {X.High, Y.Low, Z.Low}, {X.High, Y.Low, Z.High}, {X.Low, Y.Low, Z.Low},
      // Right
      {X.High, Y.Low, Z.Low}, {X.High, Y.High, Z.Low}, {X.High, Y.High, Z.High},
      {X.High, Y.Low, Z.High}, {X.High, Y.Low, Z.Low}, {X.High, Y.High, Z.High},
      // Left
      {X.Low, Y.Low, Z.Low}, {X.Low, Y.High, Z.High}, {X.Low, Y.High, Z.Low},
      {X.Low, Y.Low, Z.High}, {X.Low, Y.High, Z.High}, {X.Low, Y.Low, Z.Low}};
  DebugVertex *Out = ReserveDebugVertices(GL_TRIANGLES, DEBUG_CUBE_SOLID_VERTICES);
  if (Out == NULL) {
    return;
  }
  for (int Idx = 0; Idx < DEBUG_CUBE_SOLID_VERTICES; Idx++) {
    Out[Idx] = PlaceCorner(Pos, Corners[Idx], Color);
  }
}

// ---------------------------------------------------------------------------
// Chunk passes
// ---------------------------------------------------------------------------

#ifdef ITAOCA_PROFILE
static void BeginSolidOcclusionQuery(BackendState *State) {
  if (!State->SolidPassNext) {
    return;
  }
  State->SolidPassNext = false;

  int Slot = State->SolidQueryCursor;
  if (State->SolidQueries[Slot] == 0) {
    return;
  }

  // Harvest the earlier frame's result from this slot before reusing it. If
  // the GPU has not finished that frame yet, skip issuing a new query rather
  // than blocking on GL_QUERY_RESULT and stalling the pipeline we are trying
  // to measure.
  if (State->SolidQueryPending[Slot]) {
    GLint Available = 0;
    glGetQueryObjectiv(State->SolidQueries[Slot], GL_QUERY_RESULT_AVAILABLE,
                       &Available);
    if (Available == 0) {
      return;
    }
    GLuint Passed = 0;
    glGetQueryObjectuiv(State->SolidQueries[Slot], GL_QUERY_RESULT, &Passed);
    State->LastSolidSamples = (uint64_t)Passed;
    State->HasSolidSamples = true;
    State->SolidQueryPending[Slot] = false;
  }

  glBeginQuery(GL_SAMPLES_PASSED, State->SolidQueries[Slot]);
  State->SolidQueryActive = true;
}

static void EndSolidOcclusionQuery(BackendState *State) {
  if (!State->SolidQueryActive) {
    return;
  }
  glEndQuery(GL_SAMPLES_PASSED);
  State->SolidQueryActive = false;

  int Slot = State->SolidQueryCursor;
  State->SolidQueryPending[Slot] = true;
  State->SolidQueryCursor = (Slot + 1) % SOLID_QUERY_COUNT;
}
#endif

// Draws the meshes [First, First + Count) of the submit arrays, all from Block.
static void SubmitBlockGroup(const BackendState *State, int Block, int First,
                             int Count) {
  glBindVertexArray(ArenaBlockVertexArray(Block));
  glActiveTexture(GL_TEXTURE0 + PAGE_ORIGIN_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_BUFFER, ArenaBlockOriginTexture(Block));
  glActiveTexture(GL_TEXTURE0 + BLOCK_TEXTURE_UNIT);

  if (State->Tier == RENDER_TIER_INDIRECT) {
    glMultiDrawElementsIndirect(
        GL_TRIANGLES, GL_UNSIGNED_SHORT,
        GlBufferOffset((size_t)First * sizeof(DrawElementsIndirectCommand)),
        Count, 0);
    return;
  }
  if (State->Tier == RENDER_TIER_MULTI_DRAW) {
    glMultiDrawElementsBaseVertex(GL_TRIANGLES, &State->SubmitCounts[First],
                                  GL_UNSIGNED_SHORT, &State->SubmitOffsets[First],
                                  Count, &State->SubmitBaseVertices[First]);
    return;
  }
  for (int Idx = First; Idx < First + Count; Idx++) {
    if (!State->VertexIdIncludesBase) {
      glUniform1i(State->ActiveChunk->DrawPageBaseLoc, State->SubmitFirstPages[Idx]);
    }
    glDrawElementsBaseVertex(GL_TRIANGLES, State->SubmitCounts[Idx],
                             GL_UNSIGNED_SHORT, GlBufferOffset(0),
                             State->SubmitBaseVertices[Idx]);
  }
}

static void StageSubmit(BackendState *State, int Slot, const PassDraw *Draw) {
  if (State->Tier == RENDER_TIER_INDIRECT) {
    State->SubmitCommands[Slot] =
        (DrawElementsIndirectCommand){.Count = (GLuint)Draw->IndexCount,
                                      .InstanceCount = 1,
                                      .FirstIndex = 0,
                                      .BaseVertex = Draw->BaseVertex,
                                      .BaseInstance = 0};
    return;
  }
  State->SubmitCounts[Slot] = Draw->IndexCount;
  State->SubmitBaseVertices[Slot] = Draw->BaseVertex;
  // Read only where faces are not culled, so a draw starts on a page.
  State->SubmitFirstPages[Slot] = Draw->BaseVertex >> ARENA_PAGE_SHIFT;
}

// Tier 2 reads the pass's draws from GPU memory: all of them are uploaded in
// one call, sized to the pass, before any group is drawn. Respecifying the
// store each pass hands the driver fresh memory instead of making it wait for
// a previous pass still reading the old contents.
static void UploadIndirectCommands(const BackendState *State, int Count) {
  if (State->Tier != RENDER_TIER_INDIRECT) {
    return;
  }
  glBindBuffer(GL_DRAW_INDIRECT_BUFFER, State->IndirectBuffer);
  glBufferData(GL_DRAW_INDIRECT_BUFFER,
               (GLsizeiptr)((size_t)Count * sizeof(DrawElementsIndirectCommand)),
               State->SubmitCommands, GL_STREAM_DRAW);
}

// Translucent meshes blend, so their back-to-front order is kept exactly: runs
// of consecutive meshes from the same block become one draw each.
static void SubmitOrderedPass(BackendState *State) {
  int Count = State->PassDrawCount;
  for (int Idx = 0; Idx < Count; Idx++) {
    StageSubmit(State, Idx, &State->PassDraws[Idx]);
  }
  UploadIndirectCommands(State, Count);
  int RunStart = 0;
  for (int Idx = 1; Idx <= Count; Idx++) {
    if (Idx == Count ||
        State->PassDraws[Idx].Block != State->PassDraws[RunStart].Block) {
      SubmitBlockGroup(State, State->PassDraws[RunStart].Block, RunStart,
                       Idx - RunStart);
      RunStart = Idx;
    }
  }
}

// Opaque and cutout meshes are depth-tested without blending, and no two
// chunks emit coplanar overlapping faces, so their order changes no pixel; it
// only feeds early depth rejection. They are grouped by block, keeping their
// order within each block and visiting blocks in order of first appearance.
static void SubmitGroupedPass(BackendState *State) {
  int Count = State->PassDrawCount;
  int BlockCount = ArenaBlockCount();
  int OrderCount = 0;
  memset(State->BlockDrawCount, 0, sizeof(int) * (size_t)BlockCount);
  for (int Idx = 0; Idx < Count; Idx++) {
    int Block = State->PassDraws[Idx].Block;
    if (State->BlockDrawCount[Block]++ == 0) {
      State->BlockOrder[OrderCount++] = Block;
    }
  }
  int Running = 0;
  for (int Ord = 0; Ord < OrderCount; Ord++) {
    int Block = State->BlockOrder[Ord];
    State->BlockCursor[Block] = Running;
    Running += State->BlockDrawCount[Block];
  }
  for (int Idx = 0; Idx < Count; Idx++) {
    const PassDraw *Draw = &State->PassDraws[Idx];
    StageSubmit(State, State->BlockCursor[Draw->Block]++, Draw);
  }
  UploadIndirectCommands(State, Count);
  int First = 0;
  for (int Ord = 0; Ord < OrderCount; Ord++) {
    int Block = State->BlockOrder[Ord];
    SubmitBlockGroup(State, Block, First, State->BlockDrawCount[Block]);
    First += State->BlockDrawCount[Block];
  }
}

// Everything shared by the chunks in a pass, bound once. Meshes added to the
// pass are drawn when it ends.
void RenderBeginChunkPass(ChunkPassKind Kind) {
  BackendState *State = GetBackendState();
  // Debug geometry queued so far was drawn before this pass under the old
  // backend; drawing it later would change what it is depth-tested against.
  FlushDebugBatch();

  State->ActiveChunk =
      (Kind == CHUNK_PASS_CUTOUT) ? &State->ChunkCutout : &State->ChunkOpaque;
  State->PassDrawCount = 0;
  State->PassSplitCount = 0;
  State->PassOrdered = State->InTranslucentPass || State->ExactChunkOrder;
  // From inside the water back faces are drawn. Without the base vertex in
  // gl_VertexID a draw is left to start on its mesh's first page.
  State->PassCullsFaces =
      !(State->InTranslucentPass && State->Medium.Distance > 0.0F) &&
      (State->Tier != RENDER_TIER_SINGLE || State->VertexIdIncludesBase);

  glUseProgram(State->ActiveChunk->Program);
  glUniformMatrix4fv(State->ActiveChunk->MvpLoc, 1, GL_FALSE, State->Mvp3D);
  glUniform1i(State->ActiveChunk->DrawPageBaseLoc, 0);
  bool HandOff = State->HandOffRadius > 0.0F;
  glUniform3f(State->ActiveChunk->CameraPosLoc, State->FrameCamera.Position.x,
              State->FrameCamera.Position.y, State->FrameCamera.Position.z);
  glUniform1f(State->ActiveChunk->ClipRadiusLoc, State->HandOffRadius);
  glUniform1f(State->ActiveChunk->HandOffLoc,
              (HandOff && State->InTranslucentPass) ? State->HandOffRadius : 0.0F);
  if (HandOff && !State->InTranslucentPass) {
    glEnable(GL_CLIP_DISTANCE0);
  }
  glActiveTexture(GL_TEXTURE0 + BLOCK_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, State->BlockArrayTex);
  glBindSampler(BLOCK_TEXTURE_UNIT, State->NearSampler);

#ifdef ITAOCA_PROFILE
  BeginSolidOcclusionQuery(State);
#endif
}

// (Re)creates the depth copy at the frame's size. Its format has to be that of
// the default framebuffer's depth, which a depth blit requires.
static bool CreateDepthCopy(BackendState *State) {
  if (State->DepthCopyTex == 0U) {
    glGenTextures(1, &State->DepthCopyTex);
    glGenFramebuffers(1, &State->DepthCopyFbo);
  }
  glBindTexture(GL_TEXTURE_2D, State->DepthCopyTex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, State->FrameWidth,
               State->FrameHeight, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, State->DepthCopyFbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                         State->DepthCopyTex, 0);
  // Without colour both have to be off, or GL before 4.1 calls it incomplete.
  glDrawBuffer(GL_NONE);
  glReadBuffer(GL_NONE);
  bool Complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  State->DepthCopyWidth = State->FrameWidth;
  State->DepthCopyHeight = State->FrameHeight;
  return Complete;
}

// Copies the default framebuffer's depth into a texture. GL errors are asked
// for only at a new size, since asking every frame can stall the pipeline.
static bool CopyFrameDepth(BackendState *State, GlFrameDepth *Out) {
  bool NewSize = State->DepthCopyWidth != State->FrameWidth ||
                 State->DepthCopyHeight != State->FrameHeight;
  if (NewSize) {
    // An older error is not this copy's.
    (void)glGetError();
    if (!CreateDepthCopy(State)) {
      return false;
    }
  }
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, State->DepthCopyFbo);
  glBlitFramebuffer(0, 0, State->FrameWidth, State->FrameHeight, 0, 0,
                    State->FrameWidth, State->FrameHeight, GL_DEPTH_BUFFER_BIT,
                    GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (NewSize && glGetError() != GL_NO_ERROR) {
    return false;
  }
  double Top = GL_MATH_CULL_NEAR;
  GlMat4 Near = GlMat4Frustum(-Top, Top, -Top, Top, GL_MATH_CULL_NEAR,
                              GL_MATH_CULL_FAR);
  *Out = (GlFrameDepth){.OpaqueDepth = State->DepthCopyTex,
                        .DepthTerms = {GL_MATH_CLIP_SPAN, Near.m10 - 1.0F, Near.m14},
                        .EmptyDepth = 1.0F,
                        .NearestDepth = -1.0F};
  return true;
}

// The layer water is told apart by, or -1 to draw it as its texture is: from
// inside the water, and when the depth cannot be read.
static float ActiveWaterLayer(const BackendState *State) {
  return (State->Medium.Distance > 0.0F) ? -1.0F : State->WaterLayer;
}

// Hands the translucent pass what its water measures itself by. In the
// wireframe view the chunks' water stays as its texture is.
static void BeginWaterDepth(BackendState *State) {
  if (ActiveWaterLayer(State) < 0.0F || State->Wireframe) {
    return;
  }
  GlFrameDepth Depth;
  if (!GlLodFrameDepth(&Depth) && !CopyFrameDepth(State, &Depth)) {
    LogWarn("RENDER: could not copy the frame's depth at %dx%d; water does not "
            "darken with its depth",
            State->FrameWidth, State->FrameHeight);
    State->WaterLayer = -1.0F;
    return;
  }
  const ChunkProgram *Program = State->ActiveChunk;
  glActiveTexture(GL_TEXTURE0 + OPAQUE_DEPTH_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D, Depth.OpaqueDepth);
  glActiveTexture(GL_TEXTURE0 + CHUNK_DEPTH_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D, Depth.ChunkDepth);
  glActiveTexture(GL_TEXTURE0 + BLOCK_TEXTURE_UNIT);
  glUniform3fv(Program->DepthTermsLoc, 1, Depth.DepthTerms);
  glUniform1f(Program->EmptyDepthLoc, Depth.EmptyDepth);
  glUniform1f(Program->NearestDepthLoc, Depth.NearestDepth);
  glUniform3fv(Program->ChunkDepthTermsLoc, 1, Depth.ChunkDepthTerms);
  glUniform1f(Program->WaterLayerLoc, State->WaterLayer);
  glUniform1f(Program->FloorEndLoc,
              (State->HandOffRadius > 0.0F) ? State->FogEnd : State->ViewDistance);
}

static void EndWaterDepth(const BackendState *State) {
  glUniform1f(State->ActiveChunk->WaterLayerLoc, -1.0F);
  glActiveTexture(GL_TEXTURE0 + CHUNK_DEPTH_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + OPAQUE_DEPTH_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_TEXTURE_UNIT);
}

void RenderSetExactChunkOrder(bool Exact) {
  GetBackendState()->ExactChunkOrder = Exact;
}

void RenderEndChunkPass(void) {
  BackendState *State = GetBackendState();
  if (State->ActiveChunk != NULL && State->PassDrawCount > 0) {
    if (State->InTranslucentPass) {
      BeginWaterDepth(State);
    }
    if (State->PassOrdered) {
      SubmitOrderedPass(State);
    } else {
      SubmitGroupedPass(State);
    }
    if (State->InTranslucentPass) {
      EndWaterDepth(State);
    }
  }
  State->PassDrawCount = 0;
  glDisable(GL_CLIP_DISTANCE0);
#ifdef ITAOCA_PROFILE
  EndSolidOcclusionQuery(State);
#endif
  State->ActiveChunk = NULL;
  // Released once per pass, so no buffer bound outside a pass (a mesh upload,
  // the debug batch) is recorded into a block's vertex array.
  glBindVertexArray(0);
  if (State->Tier == RENDER_TIER_INDIRECT) {
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
  }
  glActiveTexture(GL_TEXTURE0 + PAGE_ORIGIN_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_BUFFER, 0);
  glActiveTexture(GL_TEXTURE0 + BLOCK_TEXTURE_UNIT);
  glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
  // The UI and atlas draws share this unit and rely on their own texture
  // parameters, so no sampler may stay bound past the pass.
  glBindSampler(BLOCK_TEXTURE_UNIT, 0);
  glUseProgram(0);
}

bool RenderQuerySolidSamples(uint64_t *OutSamples, float *OutOverdraw) {
  if (OutSamples != (uint64_t *)0) {
    *OutSamples = 0;
  }
  if (OutOverdraw != (float *)0) {
    *OutOverdraw = 0.0F;
  }
#ifdef ITAOCA_PROFILE
  const BackendState *State = GetBackendState();
  if (!State->HasSolidSamples) {
    return false;
  }
  int Width = 0;
  int Height = 0;
  PlatformGetFramebufferSize(&Width, &Height);
  if (Width <= 0 || Height <= 0) {
    return false;
  }
  uint64_t Pixels = (uint64_t)Width * (uint64_t)Height;
  if (OutSamples != (uint64_t *)0) {
    *OutSamples = State->LastSolidSamples;
  }
  if (OutOverdraw != (float *)0) {
    *OutOverdraw = (float)((double)State->LastSolidSamples / (double)Pixels);
  }
  return true;
#else
  return false;
#endif
}

void RenderGetViewProjection(float OutMatrix[RENDER_MATRIX_ELEMENTS]) {
  memcpy(OutMatrix, GetBackendState()->Mvp3D,
         sizeof(float) * RENDER_MATRIX_ELEMENTS);
}

static void AddPassDraw(BackendState *State, const ChunkGpuMesh *Mesh,
                        int FirstQuad, int EndQuad) {
  State->PassDraws[State->PassDrawCount++] = (PassDraw){
      .Block = Mesh->Block,
      .BaseVertex = ((GLint)Mesh->FirstPage * ARENA_PAGE_VERTICES) +
                    (FirstQuad * CHUNK_VERTICES_PER_QUAD),
      .IndexCount = (GLsizei)((EndQuad - FirstQuad) * CHUNK_INDICES_PER_QUAD)};
}

// The segments whose quads all look away from a camera in the chunk Camera. A
// quad lies within its chunk's box, so a camera in a chunk further along an
// axis sees from behind every quad that faces the other way on that axis.
static unsigned HiddenSegments(const uint16_t Mesh[3], const int Camera[3]) {
  int East = (int16_t)(Camera[0] - Mesh[0]);
  int Up = (int16_t)(Camera[1] - Mesh[1]);
  int South = (int16_t)(Camera[2] - Mesh[2]);
  return ((unsigned)(Up < 0) << (unsigned)FACE_SEGMENT_UP) |
         ((unsigned)(Up > 0) << (unsigned)FACE_SEGMENT_DOWN) |
         ((unsigned)(East < 0) << (unsigned)FACE_SEGMENT_EAST) |
         ((unsigned)(East > 0) << (unsigned)FACE_SEGMENT_WEST) |
         ((unsigned)(South < 0) << (unsigned)FACE_SEGMENT_SOUTH) |
         ((unsigned)(South > 0) << (unsigned)FACE_SEGMENT_NORTH);
}

// Adds a mesh without its hidden segments, in mesh order, which the blended
// pass relies on. Hidden quads at either end are trimmed off the draw; those
// between visible ones split it only when there are enough of them.
static void AddVisibleDraws(BackendState *State, const ChunkGpuMesh *Mesh) {
  unsigned Visible =
      Mesh->Present & ~HiddenSegments(Mesh->Chunk, State->CameraChunk);
  if (Visible == 0U) {
    return;
  }
  int First = __builtin_ctz(Visible);
  int Last = HIGHEST_UNSIGNED_BIT - __builtin_clz(Visible);
  int Start = Mesh->Edge[First];
  unsigned Holes = Mesh->Present & ~Visible & ((1U << (unsigned)Last) - 1U) &
                   (~0U << (unsigned)First);
  // Without a large segment among them, no stretch is long enough to skip.
  if ((Holes & Mesh->Large) != 0U) {
    do {
      int Hole = __builtin_ctz(Holes);
      int Resume = __builtin_ctz(Visible & (~0U << (unsigned)Hole));
      if (Mesh->Edge[Resume] - Mesh->Edge[Hole] >= FACE_MIN_SKIP_QUADS &&
          State->PassSplitCount < PASS_SPLIT_CAPACITY) {
        AddPassDraw(State, Mesh, Start, Mesh->Edge[Hole]);
        Start = Mesh->Edge[Resume];
        State->PassSplitCount++;
      }
      Holes &= ~0U << (unsigned)Resume;
    } while (Holes != 0U);
  }
  AddPassDraw(State, Mesh, Start, Mesh->Edge[Last + 1]);
}

void RenderDrawMesh(MeshHandle Handle) {
  BackendState *State = GetBackendState();
  if (Handle == MESH_HANDLE_INVALID || Handle >= (MeshHandle)MESH_POOL_CAPACITY) {
    return;
  }
  if (State->ActiveChunk == NULL || State->PassDrawCount >= PASS_CAPACITY) {
    return;
  }
  const ChunkGpuMesh *MeshVal = &State->MeshPool[Handle];
  // A free slot and a mesh without quads have no segment.
  if (MeshVal->Present == 0U) {
    return;
  }
  if (State->PassCullsFaces) {
    AddVisibleDraws(State, MeshVal);
  } else {
    AddPassDraw(State, MeshVal, 0, MeshVal->Edge[FACE_SEGMENTS]);
  }
}

// ---------------------------------------------------------------------------
// Frame lifecycle
// ---------------------------------------------------------------------------

void RenderBeginFrame(RenderCamera Camera) {
  PROFILE_BEGIN(SetupStart);
  BackendState *State = GetBackendState();
#ifdef ITAOCA_PROFILE
  State->SolidPassNext = true;
#endif
  int Width = 0;
  int Height = 0;
  PlatformGetFramebufferSize(&Width, &Height);
  if (Width <= 0 || Height <= 0) {
    Width = 1;
    Height = 1;
  }

  GlMat4ToColumnMajor(GlMat4PerspectiveViewProjection(Camera.Position,
                                                      Camera.Target, Camera.Up,
                                                      Camera.FovY, Width, Height),
                      State->Mvp3D);
  int ScreenWidth = PlatformGetScreenWidth();
  int ScreenHeight = PlatformGetScreenHeight();
  if (ScreenWidth <= 0 || ScreenHeight <= 0) {
    ScreenWidth = 1;
    ScreenHeight = 1;
  }
  GlMat4ToColumnMajor(GlMat4ScreenProjection(ScreenWidth, ScreenHeight),
                      State->Mvp2D);
  State->FrameCamera = Camera;
  State->CameraChunk[0] = ChunkOfCoordinate(Camera.Position.x);
  State->CameraChunk[1] = ChunkOfCoordinate(Camera.Position.y);
  State->CameraChunk[2] = ChunkOfCoordinate(Camera.Position.z);
  State->FrameWidth = Width;
  State->FrameHeight = Height;

  // Every piece of fixed-function state the frame relies on, set here rather
  // than assumed: nothing that ran before this frame is trusted to have left
  // it as the frame needs it.
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, Width, Height);
  glDisable(GL_SCISSOR_TEST);
  glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
  State->Wireframe = false;
  glDepthMask(GL_TRUE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  if (State->Medium.Distance > 0.0F) {
    glClearColor(State->Medium.Color[0], State->Medium.Color[1],
                 State->Medium.Color[2], 1.0F);
  } else {
    glClearColor((float)COLOR_CLEAR.R / COLOR8_CHANNEL_MAX,
                 (float)COLOR_CLEAR.G / COLOR8_CHANNEL_MAX,
                 (float)COLOR_CLEAR.B / COLOR8_CHANNEL_MAX,
                 (float)COLOR_CLEAR.A / COLOR8_CHANNEL_MAX);
  }
  glClearDepth(1.0);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

  glDepthFunc(GL_LEQUAL);
  glEnable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glCullFace(GL_BACK);
  glFrontFace(GL_CCW);
  glEnable(GL_CULL_FACE);
  glActiveTexture(GL_TEXTURE0);
  PROFILE_END(SetupStart, PROFILE_FRAME_SETUP);
}

void RenderEnd3D(void) {
  FlushDebugBatch();
  glDisable(GL_DEPTH_TEST);
}

void RenderRequestCapture(void) {
  GetBackendState()->CaptureRequested = true;
}

bool RenderTakeCapture(CoreImage *Out) {
  BackendState *State = GetBackendState();
  if (Out == (CoreImage *)0 || State->Capture.Pixels == (unsigned char *)0) {
    return false;
  }
  *Out = State->Capture;
  State->Capture = (CoreImage){0};
  return true;
}

// Reads the frame back before it is swapped away. Left outside the present
// scope below on purpose: the read is a full GPU sync, and folding it into the
// present timing would make the one frame that captures look like a stall in
// the profiler's numbers for every frame.
static void CaptureFrameIfRequested(void) {
  BackendState *State = GetBackendState();
  if (!State->CaptureRequested) {
    return;
  }
  State->CaptureRequested = false;

  int Width = 0;
  int Height = 0;
  PlatformGetFramebufferSize(&Width, &Height);
  if (Width <= 0 || Height <= 0) {
    return;
  }

  size_t RowBytes = (size_t)Width * CORE_IMAGE_CHANNELS;
  size_t Bytes = RowBytes * (size_t)Height;
  unsigned char *Raw = (unsigned char *)malloc(Bytes);
  unsigned char *Owned = (unsigned char *)malloc(Bytes);
  if (Raw == (unsigned char *)0 || Owned == (unsigned char *)0) {
    LogError("RENDER: out of memory capturing a %dx%d frame", Width, Height);
    free(Raw);
    free(Owned);
    return;
  }

  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadBuffer(GL_BACK);
  glReadPixels(0, 0, Width, Height, GL_RGBA, GL_UNSIGNED_BYTE, Raw);

  // GL returns rows bottom-up; a CoreImage is top row first. Alpha is forced
  // opaque: blending has already applied it to the colour.
  for (int Row = 0; Row < Height; Row++) {
    unsigned char *Dst = Owned + ((size_t)Row * RowBytes);
    memcpy(Dst, Raw + ((size_t)(Height - 1 - Row) * RowBytes), RowBytes);
    for (size_t Px = CAPTURE_ALPHA_OFFSET; Px < RowBytes;
         Px += CORE_IMAGE_CHANNELS) {
      Dst[Px] = CAPTURE_OPAQUE_ALPHA;
    }
  }
  free(Raw);

  // A capture nobody took yet is replaced, not leaked: the newer frame is the
  // one that was asked for.
  CoreImageFree(&State->Capture);
  State->Capture.Width = Width;
  State->Capture.Height = Height;
  State->Capture.Pixels = Owned;
}

// The present is the buffer swap plus the platform's input-event pump, so this
// scope covers everything the driver and the OS can make the frame wait on.
// With no vsync and the GPU queue kept full it is the likeliest home of a stall
// that no other scope accounts for.
void RenderEndFrame(void) {
  FlushDebugBatch();
  CaptureFrameIfRequested();

  PROFILE_BEGIN(PresentStart);
  PlatformPresent();
  PROFILE_END(PresentStart, PROFILE_PRESENT);

  ArenaEndFrame();
  GlLodEndFrame();
}

bool RenderLodActive(void) { return GlLodActive(); }

RenderLodMesh RenderLodUploadMesh(const ChunkVertex *Vertices,
                                  const RenderLodRun *Runs, int RunCount,
                                  int OpaqueRunCount) {
  return GlLodUploadMesh(Vertices, Runs, RunCount, OpaqueRunCount);
}

void RenderLodFreeMesh(RenderLodMesh Mesh) { GlLodFreeMesh(Mesh); }

uint32_t RenderLodArenaGeneration(void) { return GlLodArenaGeneration(); }

void RenderLodSetCoverage(int ColumnX, int ColumnZ,
                          const uint32_t Words[RENDER_LOD_COVERAGE_WORDS]) {
  GlLodSetCoverage(ColumnX, ColumnZ, Words);
}

void RenderDrawLod(const RenderLodList *List) {
  BackendState *State = GetBackendState();
  if (!GlLodActive()) {
    return;
  }
  // Debug geometry queued so far belongs to the 1:1 target before the LOD.
  FlushDebugBatch();
  double Top = GL_MATH_CULL_NEAR;
  GlMat4 Near = GlMat4Frustum(-Top, Top, -Top, Top, GL_MATH_CULL_NEAR,
                              GL_MATH_CULL_FAR);
  GlLodFrame Frame = {.Camera = State->FrameCamera,
                      .Width = State->FrameWidth,
                      .Height = State->FrameHeight,
                      .NearM10 = Near.m10,
                      .NearM14 = Near.m14,
                      .BlockArrayTex = State->BlockArrayTex,
                      .LodSampler = State->LodSampler,
                      .Wireframe = State->Wireframe,
                      .WaterLayer = ActiveWaterLayer(State)};
  GlLodDraw(&Frame, List);
}

void RenderGetLodStats(RenderLodStats *Out) { GlLodGetStats(Out); }

void RenderLodReadCullStats(void) { GlLodReadCullStats(); }

static void SetChunkProgramFog(const ChunkProgram *Program, bool Active, float End) {
  glUseProgram(Program->Program);
  glUniform1i(Program->FogEnabledLoc, Active ? 1 : 0);
  glUniform2f(Program->FogRangeLoc, End * LOD_FOG_START_FRACTION, End);
}

// The chunk programs fog exactly when the LOD does and is drawn, so the haze
// is continuous across the hand-off; uniforms change only with that state.
static void SyncChunkFog(BackendState *State) {
  bool Active = State->FogEnabled && (State->HandOffRadius > 0.0F);
  float End = Active ? State->FogEnd : State->ChunkFogEnd;
  if (Active == State->ChunkFogActive && End == State->ChunkFogEnd) {
    return;
  }
  SetChunkProgramFog(&State->ChunkOpaque, Active, End);
  SetChunkProgramFog(&State->ChunkCutout, Active, End);
  glUseProgram(0);
  State->ChunkFogActive = Active;
  State->ChunkFogEnd = End;
}

void RenderLodSetFog(bool Enabled, float End) {
  BackendState *State = GetBackendState();
  State->FogEnabled = Enabled;
  State->FogEnd = End;
  GlLodSetFog(Enabled, End);
  SyncChunkFog(State);
}

void RenderLodSetPlants(const RenderLodPlants *Plants) { GlLodSetPlants(Plants); }

static void SetChunkProgramMedium(const ChunkProgram *Program, const RenderMedium *Medium) {
  glUseProgram(Program->Program);
  glUniform1f(Program->MediumDistanceLoc, Medium->Distance);
  glUniform3fv(Program->MediumColorLoc, 1, Medium->Color);
}

// Uniforms change only with the medium, so a camera in air costs nothing here.
void RenderSetMedium(const RenderMedium *Medium) {
  BackendState *State = GetBackendState();
  const RenderMedium *Held = &State->Medium;
  if (Medium->Distance == Held->Distance && Medium->Color[0] == Held->Color[0] &&
      Medium->Color[1] == Held->Color[1] && Medium->Color[2] == Held->Color[2]) {
    return;
  }
  State->Medium = *Medium;
  SetChunkProgramMedium(&State->ChunkOpaque, Medium);
  SetChunkProgramMedium(&State->ChunkCutout, Medium);
  glUseProgram(0);
  GlLodSetMedium(Medium);
}

const RenderMedium *RenderGetMedium(void) { return &GetBackendState()->Medium; }

float RenderGetNearFarPlane(void) { return (float)GL_MATH_CULL_FAR; }

void RenderSetViewDistance(float Blocks) { GetBackendState()->ViewDistance = Blocks; }

void RenderSetLodHandOff(bool LodDrawn) {
  BackendState *State = GetBackendState();
  State->HandOffRadius = (LodDrawn && GlLodActive()) ? GlLodHandOffRadius() : 0.0F;
  SyncChunkFog(State);
}

void RenderBeginTranslucentPass(void) {
  FlushDebugBatch();
  GetBackendState()->InTranslucentPass = true;
  glDepthMask(GL_FALSE);
  glEnable(GL_BLEND);
  // From inside the water its surface is seen from behind.
  if (GetBackendState()->Medium.Distance > 0.0F) {
    glDisable(GL_CULL_FACE);
  }
}

void RenderEndTranslucentPass(void) {
  FlushDebugBatch();
  GetBackendState()->InTranslucentPass = false;
  if (GetBackendState()->Medium.Distance > 0.0F) {
    glEnable(GL_CULL_FACE);
  }
  glDepthMask(GL_TRUE);
}

void RenderSetWireframe(bool Enabled) {
  GetBackendState()->Wireframe = Enabled;
  glPolygonMode(GL_FRONT_AND_BACK, Enabled ? GL_LINE : GL_FILL);
}

// ---------------------------------------------------------------------------
// 3D immediate-mode helpers
// ---------------------------------------------------------------------------

void RenderDrawBlockHighlight(Vec3 Pos) {
  AppendCubeWires(Pos, BLOCK_HIGHLIGHT_SCALE, BLOCK_HIGHLIGHT_SCALE,
                  BLOCK_HIGHLIGHT_SCALE, COLOR_HIGHLIGHT);
}

void RenderDrawChunkBorder(Vec3 Center, float Size) {
  AppendCubeWires(Center, Size, Size, Size, COLOR_CHUNK_BORDER);
}

void RenderDrawDebugCube(Vec3 Pos, float Size, bool Wire, bool Solid) {
  if (Wire) {
    AppendCubeWires(Pos, Size, Size, Size,
                    Solid ? COLOR_DEBUG_WIRE_HIT : COLOR_DEBUG_WIRE_MISS);
  } else {
    AppendCubeSolid(Pos, Size, Size, Size,
                    Solid ? COLOR_DEBUG_SOLID_HIT : COLOR_DEBUG_SOLID_MISS);
  }
}

void RenderDrawWireBox(Vec3 Center, Vec3 Size, Color8 Color, bool XRay) {
  if (XRay) {
    // Drawn on its own with depth testing off so the box shows through solid
    // blocks; everything queued before it keeps the depth test it had.
    FlushDebugBatch();
    glDisable(GL_DEPTH_TEST);
    AppendCubeWires(Center, Size.x, Size.y, Size.z, Color);
    FlushDebugBatch();
    glEnable(GL_DEPTH_TEST);
  } else {
    AppendCubeWires(Center, Size.x, Size.y, Size.z, Color);
  }
}

// ---------------------------------------------------------------------------
// UI layer
// ---------------------------------------------------------------------------

void RenderGetStats(RenderStats *Out) {
  if (Out == NULL) {
    return;
  }
  ArenaStats Arena;
  ArenaGetStats(&Arena);
  const BackendState *State = GetBackendState();
  *Out = (RenderStats){.Tier = (int)State->Tier,
                       .ArenaBlocks = Arena.Blocks,
                       .UsedPages = Arena.UsedPages,
                       .FreePages = Arena.FreePages,
                       .PendingPages = Arena.PendingPages,
                       .UsedBytes = Arena.UsedBytes,
                       .SlackBytes = Arena.SlackBytes,
                       .MipLevels = State->MipLevels,
                       .MipAlphaLayers = State->MipAlphaLayers,
                       .MipCheckFailures = State->MipCheckFailures,
                       .LodSamplerAnisotropy = State->LodAnisotropy};
}

int RenderGetMissingBlockTextureCount(void) {
  return GetBackendState()->MissingBlockTextures;
}

// glGetString returns NULL without a current context or on error; callers get
// an empty string instead so they can print it unconditionally.
static const char *GlStringOrEmpty(GLenum Name) {
  const GLubyte *Value = glGetString(Name);
  return (Value != (const GLubyte *)0) ? (const char *)Value : "";
}

const char *RenderGetDeviceName(void) { return GlStringOrEmpty(GL_RENDERER); }

const char *RenderGetApiVersion(void) { return GlStringOrEmpty(GL_VERSION); }

int RenderGetBlockIconGrid(void) {
  int Grid = GetBackendState()->BlockIconGrid;
  return (Grid > 0) ? Grid : MIN_ICON_GRID_DIM;
}

void RenderUploadUiAtlas(const CoreImage *Atlas) {
  BackendState *State = GetBackendState();
  DeleteTexture(&State->UiAtlasTex);
  if (Atlas != NULL && Atlas->Pixels != NULL) {
    State->UiAtlasTex = CreateNearestTexture2D(Atlas);
  }
}

static GLuint UiTextureHandle(UiTextureId Texture) {
  const BackendState *State = GetBackendState();
  return (Texture == UI_TEXTURE_BLOCK_ATLAS) ? State->BlockAtlasTex
                                             : State->UiAtlasTex;
}

enum {
  UI_INITIAL_QUAD_CAPACITY = 4096,
  UI_INDICES_PER_QUAD = 6
};

static void CreateUiVertexArray(BackendState *State) {
  glGenVertexArrays(1, &State->UiVao);
  glGenBuffers(1, &State->UiVbo);
  glGenBuffers(1, &State->UiEbo);

  glBindVertexArray(State->UiVao);
  glBindBuffer(GL_ARRAY_BUFFER, State->UiVbo);
  glEnableVertexAttribArray(UI_ATTRIB_POSITION);
  glVertexAttribPointer(UI_ATTRIB_POSITION, 2, GL_FLOAT, GL_FALSE,
                        (GLsizei)sizeof(UiVertex),
                        GlBufferOffset(offsetof(UiVertex, X)));
  glEnableVertexAttribArray(UI_ATTRIB_TEXCOORD);
  glVertexAttribPointer(UI_ATTRIB_TEXCOORD, 2, GL_FLOAT, GL_FALSE,
                        (GLsizei)sizeof(UiVertex),
                        GlBufferOffset(offsetof(UiVertex, U)));
  glEnableVertexAttribArray(UI_ATTRIB_COLOR);
  glVertexAttribPointer(UI_ATTRIB_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE,
                        (GLsizei)sizeof(UiVertex),
                        GlBufferOffset(offsetof(UiVertex, Color)));
  // The element buffer binding is part of the VAO state.
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, State->UiEbo);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// Grows the vertex buffer to hold QuadCount quads. The index buffer only ever
// holds the fixed two-triangle pattern per quad, so it is rebuilt on growth
// and never touched per frame.
static bool EnsureUiCapacity(BackendState *State, int QuadCount) {
  if (State->UiVao == 0) {
    CreateUiVertexArray(State);
  }
  if (QuadCount <= State->UiQuadCapacity) {
    return true;
  }

  int Capacity = (State->UiQuadCapacity > 0) ? State->UiQuadCapacity
                                             : UI_INITIAL_QUAD_CAPACITY;
  while (Capacity < QuadCount) {
    Capacity *= 2;
  }

  size_t IndexCount = (size_t)Capacity * UI_INDICES_PER_QUAD;
  unsigned int *Indices = (unsigned int *)malloc(IndexCount * sizeof(unsigned int));
  if (Indices == NULL) {
    LogWarn("RENDER: out of memory growing the UI index buffer");
    return false;
  }
  static const unsigned int QUAD_PATTERN[UI_INDICES_PER_QUAD] = {0, 1, 2,
                                                                 0, 2, 3};
  for (unsigned int Quad = 0; Quad < (unsigned int)Capacity; Quad++) {
    unsigned int Base = Quad * UI_QUAD_CORNERS;
    unsigned int *Out = &Indices[(size_t)Quad * UI_INDICES_PER_QUAD];
    for (int Corner = 0; Corner < UI_INDICES_PER_QUAD; Corner++) {
      Out[Corner] = Base + QUAD_PATTERN[Corner];
    }
  }

  glBindVertexArray(State->UiVao);
  glBindBuffer(GL_ARRAY_BUFFER, State->UiVbo);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)Capacity * sizeof(UiQuad)),
               NULL, GL_STREAM_DRAW);
  glBufferData(GL_ELEMENT_ARRAY_BUFFER,
               (GLsizeiptr)(IndexCount * sizeof(unsigned int)), Indices,
               GL_STATIC_DRAW);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  free(Indices);

  State->UiQuadCapacity = Capacity;
  return true;
}

// Converts a top-left scissor rectangle in screen pixels to the framebuffer's
// bottom-left convention, scaling when the framebuffer is not the screen size
// (high DPI).
static void ApplyUiScissor(UiScissor Scissor) {
  int ScreenW = PlatformGetScreenWidth();
  int ScreenH = PlatformGetScreenHeight();
  int RenderW = 0;
  int RenderH = 0;
  PlatformGetFramebufferSize(&RenderW, &RenderH);
  float ScaleX = (ScreenW > 0) ? (float)RenderW / (float)ScreenW : 1.0F;
  float ScaleY = (ScreenH > 0) ? (float)RenderH / (float)ScreenH : 1.0F;
  int X = (int)((float)Scissor.X * ScaleX);
  int W = (int)((float)Scissor.W * ScaleX);
  int H = (int)((float)Scissor.H * ScaleY);
  int Y = RenderH - (int)((float)(Scissor.Y + Scissor.H) * ScaleY);
  glEnable(GL_SCISSOR_TEST);
  glScissor(X, Y, W, H);
}

void RenderSubmitUI(const UiDrawList *List) {
  BackendState *State = GetBackendState();
  FlushDebugBatch();
  if (List->QuadCount <= 0 || State->UiProgram == 0) {
    return;
  }
  if (!EnsureUiCapacity(State, List->QuadCount)) {
    return;
  }

  glUseProgram(State->UiProgram);
  glUniformMatrix4fv(State->UiMvpLoc, 1, GL_FALSE, State->Mvp2D);
  glActiveTexture(GL_TEXTURE0);

  glBindVertexArray(State->UiVao);
  glBindBuffer(GL_ARRAY_BUFFER, State->UiVbo);
  // Orphan the previous frame's storage so the upload never waits on a draw
  // the GPU is still reading from.
  glBufferData(GL_ARRAY_BUFFER,
               (GLsizeiptr)((size_t)State->UiQuadCapacity * sizeof(UiQuad)), NULL,
               GL_STREAM_DRAW);
  glBufferSubData(GL_ARRAY_BUFFER, 0,
                  (GLsizeiptr)((size_t)List->QuadCount * sizeof(UiQuad)),
                  List->Quads);

  for (int CmdIdx = 0; CmdIdx < List->CommandCount; CmdIdx++) {
    const UiCommand *Cmd = &List->Commands[CmdIdx];
    bool Scissored = Cmd->Scissor.W > 0;
    if (Scissored) {
      ApplyUiScissor(Cmd->Scissor);
    }

    glBindTexture(GL_TEXTURE_2D, UiTextureHandle(Cmd->Texture));
    // Every quad has the same index pattern, so each command reads the indices
    // from the start and shifts them to its first quad with the base vertex.
    glDrawElementsBaseVertex(GL_TRIANGLES, Cmd->QuadCount * UI_INDICES_PER_QUAD,
                             GL_UNSIGNED_INT, GlBufferOffset(0),
                             Cmd->FirstQuad * UI_QUAD_CORNERS);

    if (Scissored) {
      glDisable(GL_SCISSOR_TEST);
    }
  }

  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glUseProgram(0);
}
