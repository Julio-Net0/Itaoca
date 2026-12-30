#ifndef RENDER_GL_LOD_H
#define RENDER_GL_LOD_H

#include "render/backend.h"
#include "render/gl_api.h"
#include <stdbool.h>
#include <stdint.h>

// The GL 4.3 side of the LOD renderer, private to the backend. Exists only
// when the device can draw LOD; otherwise nothing here is created and the
// backend draws straight into the default framebuffer.
//
// The 1:1 passes keep drawing straight into the default framebuffer: on the
// development driver, rendering them into an offscreen target and copying it
// back is not bit-identical to drawing them in place, even with identical
// formats, so the 1:1 image never leaves the default framebuffer. Between the
// 1:1 opaque passes and the translucent pass, when there is LOD to draw:
//   1. the default depth (24/8) is copied into a texture of the same format;
//   2. a fullscreen triangle rewrites it into the LOD projection's depth;
//   3. the LOD is drawn into its own colour target against that depth;
//   4. a fullscreen triangle copies only the LOD's pixels onto the frame.
// The depths of steps 1 and 2 stay readable for the 1:1 translucent pass, whose
// water measures itself by them (GlLodFrameDepth).
// A frame with no LOD to draw touches nothing, and one with LOD changes only
// the pixels the LOD covers.

// The frame's camera and the 1:1 projection's depth terms, from the backend.
typedef struct {
  RenderCamera Camera;
  int Width;
  int Height;
  // m10 and m14 of the 1:1 projection (see depth_remap.frag).
  float NearM10;
  float NearM14;
  GLuint BlockArrayTex;
  GLuint LodSampler;
  // Wireframe debug view: the LOD pass still fills (see GlLodDraw).
  bool Wireframe;
  // Texture layer of water, below 0 to draw it as its texture is.
  float WaterLayer;
} GlLodFrame;

enum {
  GL_DEPTH_TERMS = 3
};

// Depth of everything opaque in the frame, for water to measure itself by.
// Each field is the uniform of the same name in chunk_cutout.frag.
typedef struct {
  GLuint OpaqueDepth;
  float DepthTerms[GL_DEPTH_TERMS];
  float EmptyDepth;
  // Below 0 when OpaqueDepth holds every distance; ChunkDepth is unused then.
  float NearestDepth;
  GLuint ChunkDepth;
  float ChunkDepthTerms[GL_DEPTH_TERMS];
} GlFrameDepth;

typedef struct {
  // The compacted command list drawn through ARB_indirect_parameters; without
  // it the cull writes a fixed list with culled commands zeroed.
  bool UseIndirectCount;
  // False keeps every command (--lod-cull off, a test aid); also turns HiZ off.
  bool Cull;
  // Two-phase Hi-Z occlusion (--lod-hiz).
  bool HiZ;
  // Atmospheric haze growing over the whole of FogEnd, the horizontal
  // distance in blocks, plus a fade to FogColor (the sky) over its last
  // quarter (--lod-fog, --lod-fog-end). The 1:1 chunks share it while the LOD
  // draws (see ApplyFog in chunk_opaque.frag).
  bool Fog;
  float FogEnd;
  float FogColor[3];
  // Reversed-Z (glClipControl) in the LOD passes.
  bool ReversedZ;
  // Ceiling of the vertex arena, which starts small and grows on demand.
  int64_t ArenaLimitBytes;
} GlLodOptions;

// Creates every LOD resource. False (and LOD stays off) when any of them
// cannot be created; nothing is left allocated then.
bool GlLodInit(GLuint SharedIndexBuffer, const GlLodOptions *Options);
void GlLodShutdown(void);
bool GlLodActive(void);

// Fraction of the fog end where the edge fade toward the sky starts.
#define LOD_FOG_START_FRACTION 0.75F

// Once per presented frame: recycles arena pages freed three frames ago.
void GlLodEndFrame(void);

// Distance from the camera past which the LOD owns every pixel: the 1:1
// passes clip (opaque) or discard (translucent) beyond it while LOD draws.
float GlLodHandOffRadius(void);

RenderLodMesh GlLodUploadMesh(const ChunkVertex *Vertices,
                              const RenderLodRun *Runs, int RunCount,
                              int OpaqueRunCount);
void GlLodFreeMesh(RenderLodMesh Mesh);
uint32_t GlLodArenaGeneration(void);
void GlLodSetCoverage(int ColumnX, int ColumnZ,
                      const uint32_t Words[RENDER_LOD_COVERAGE_WORDS]);

// Depth copy and remap, the GPU cull (lod_cull.comp) and the opaque and border
// multi-draws (twice with HiZ: last frame's visible sections, then the Hi-Z
// pyramid and whatever it shows was missing), the blended pass of see-through
// faces, and the composite. Leaves the
// default framebuffer bound with the frame's usual state.
void GlLodDraw(const GlLodFrame *Frame, const RenderLodList *List);

// Reads the last cull's counters into the stats; stalls (see backend.h).
void GlLodReadCullStats(void);
// The fog of every LOD program at runtime (see GlLodOptions.Fog / FogEnd).
void GlLodSetFog(bool Enabled, float End);
void GlLodSetPlants(const RenderLodPlants *Plants);
// The medium of every LOD program (see RenderSetMedium).
void GlLodSetMedium(const RenderMedium *Medium);
void GlLodGetStats(RenderLodStats *Out);
// The depth of the frame being drawn, 1:1 and LOD; false when no LOD was drawn.
bool GlLodFrameDepth(GlFrameDepth *Out);

#endif
