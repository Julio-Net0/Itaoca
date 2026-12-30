#version 430 core

// LOD section vertex: the same 8-byte packed vertex as a chunk (see
// chunk.vert), in section-local voxel units, scaled by the section's 2^L.
//
// Positions are made camera-relative in integers before anything becomes a
// float: the section origin and the camera's block are both exact ints, so
// only their (small, near the camera) difference is converted, and sections
// thousands of chunks away keep full float precision. uViewProj is built with
// the camera at the origin; the camera's fractional block offset is the only
// translation left.
layout(location = 0) in uvec2 aPackedVertex;
// Draw index, delivered through the indirect command's baseInstance (divisor
// 1 on an identity buffer), so no shader draw parameters are needed.
layout(location = 1) in uint aSectionIndex;

// xyz: section origin in blocks; w: blocks per voxel (2^L).
layout(std430, binding = 0) readonly buffer SectionMeta {
    ivec4 Sections[];
};

uniform mat4 uViewProj;
uniform ivec3 uCameraBlock;
uniform vec3 uCameraFrac;
uniform int uOverlayLayers[16];
// Skirt faces (word 0 bit 30) close the cut the border pass makes at the 1:1
// columns; every other pass collapses them.
uniform bool uDrawSkirts;
// Sea faces (word 0 bit 31): water and sea ice. A level's sea ends on the top
// of the voxel holding the sea block row, 2^L - 1 blocks above the 1:1 sea's
// top; that line moves onto it, so the LOD sea meets the 1:1 sea (and every
// level meets every other) at one height.
uniform int uSeaLevel;
// (side, top, bottom) layers of side-capped blocks such as grass: see
// GetSideCapTriples. Uploaded once with the program.
uniform ivec3 uSideCapTriples[16];
uniform int uSideCapCount;
// One bit per texture layer, set for leaves (see UploadLeafLayers).
uniform uvec4 uLeafLayers[32];

// In blocks, not voxels, so textures keep the 1:1 world's scale at every
// level (the sampler repeats).
out vec2 fragTexCoord;
// Biome tint and face light (directional light times ambient occlusion),
// apart as in chunk.vert.
out vec3 fragTint;
out vec3 fragLight;
out float fragLayer;
out float fragOverlayLayer;
// Side-capped faces only, else all -1: x the top layer, y the bottom layer,
// z the height in blocks of the top band. A voxel 2^L blocks tall keeps the
// side texture's own proportion: the cap (top band plus the side texture's
// quarter-block fringe) is a quarter of the voxel, 0.25 * 2^L blocks.
flat out vec3 fragCap;
// The camera-relative point half a block inside the face's voxel (a face on a
// chunk boundary belongs to the chunk its voxel is in), moved PROBE_INSET
// into the quad along its two edges' axes, for the 1:1 cut: a quad edge on a chunk column plane puts its probes on the
// plane, where interpolation can carry a fragment's probe a hair into the
// next column, so the cut would take or keep a row of pixels by rounding.
// Inset, every fragment is judged by its own quad's side.
out vec3 fragCutProbe;
// A skirt's neighbour, half a block across the face (inset the same way): the
// skirt is kept only where that voxel's column is 1:1.
out vec3 fragSkirtProbe;
flat out uint fragSkirt;
// Camera-relative position of the fragment itself, for the hand-off sphere.
out vec3 fragRelative;
// Slots from here on are ground with plants (RenderLodPlants in backend.h).
uniform int uPlantFirst;
// What the fragment shader adds to the texture: 0 nothing, 1 the grain of
// leaves, else plants: their slot plus 16, and 32 more on a side face.
flat out uint fragCover;

const float PROBE_INSET = 1.0 / 64.0;

const vec3 FACE_NORMALS[6] = vec3[6](
    vec3(0.0, 1.0, 0.0), vec3(0.0, -1.0, 0.0), vec3(-1.0, 0.0, 0.0),
    vec3(1.0, 0.0, 0.0), vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0));

// Fixed sun and sky: must match chunk.vert, or the 1:1-to-LOD hand-off shows
// a brightness step. LOD faces are always cubes (no cross billboards).
const vec3 SUN_DIR = normalize(vec3(0.55, 0.78, 0.30));
const vec3 SKY_AMBIENT = vec3(0.71, 0.73, 0.78);
const vec3 GND_AMBIENT = vec3(0.58, 0.61, 0.68);
const vec3 SUN_COLOR = vec3(0.37, 0.35, 0.28);

// Hemisphere ambient plus a warm sun term: see chunk.vert.
vec3 FaceLight(uint normal) {
    vec3 n = FACE_NORMALS[normal];
    float ndl = dot(n, SUN_DIR);
    vec3 hemi = mix(GND_AMBIENT, SKY_AMBIENT, n.y * 0.5 + 0.5);
    float shadowShade = 1.0 + 0.12 * min(ndl, 0.0);
    return hemi * shadowShade + max(ndl, 0.0) * SUN_COLOR;
}

void main() {
    ivec4 meta = Sections[aSectionIndex];
    uint w0 = aPackedVertex.x;
    uint w1 = aPackedVertex.y;
    fragSkirt = (w0 >> 30u) & 1u;
    if (fragSkirt != 0u && !uDrawSkirts) {
        // All of a quad's vertices land on one point: nothing is rasterised.
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    vec3 localPos = vec3(
        float( w0         & 31u),
        float((w0 >>  5u) & 31u),
        float((w0 >> 10u) & 31u)
    );
    float scale = float(meta.w);
    // V is 0 on the top edge of a side face (see AddGreedyFaceToMeshBuilder),
    // so after scaling fragTexCoord.y counts blocks down from the top.
    fragTexCoord = vec2(
        float((w0 >> 15u) & 31u),
        float((w0 >> 20u) & 31u)
    ) * scale;

    uint aoLevel = (w0 >> 25u) & 3u;
    float ao = float(255u - (aoLevel * 45u)) * (1.0 / 255.0);
    // Level 1 keeps the chunks' ambient occlusion, so the 1:1 seam shows no
    // brightness step. Coarser voxels are 4 to 128 blocks wide, where full
    // corner shading turns into dark blotches: it fades by a fifth per level,
    // keeping at least 30% for relief.
    if (meta.w > 2) {
        float strength = clamp(1.0 - 0.2 * (log2(float(meta.w)) - 1.0), 0.3, 1.0);
        ao = 1.0 - (1.0 - ao) * strength;
    }
    fragTint = vec3(
        float((w1 >> 27u) & 31u) * (1.0 / 31.0),
        float((w1 >> 21u) & 63u) * (1.0 / 63.0),
        float((w1 >> 16u) & 31u) * (1.0 / 31.0)
    );
    fragLayer = float(w1 & 4095u);
    uint layerIndex = w1 & 4095u;
    uint leafWord = uLeafLayers[layerIndex >> 7u][(layerIndex >> 5u) & 3u];
    fragCover = (leafWord >> (layerIndex & 31u)) & 1u;
    uint overlaySlot = (w1 >> 12u) & 15u;
    bool waterFace = ((w0 >> 31u) & 1u) != 0u;
    uint normal = min((w0 >> 27u) & 7u, 5u);
    // Water faces carry their surface drop in the overlay slot instead.
    if (!waterFace && int(overlaySlot) >= uPlantFirst) {
        fragCover = overlaySlot + (normal == 0u ? 16u : 48u);
    }
    fragOverlayLayer = (overlaySlot == 0u || waterFace || normal == 0u)
                           ? -1.0
                           : float(uOverlayLayers[overlaySlot]);

    fragLight = FaceLight(normal) * ao;
    fragCap = vec3(-1.0);
    if (normal >= 2u) {
        int layer = int(w1 & 4095u);
        for (int i = 0; i < uSideCapCount; i++) {
            if (uSideCapTriples[i].x == layer) {
                fragCap = vec3(float(uSideCapTriples[i].y), float(uSideCapTriples[i].z),
                               0.25 * (scale - 1.0));
                break;
            }
        }
    }

    // Blocks are centred on integers, so a voxel corner sits at -0.5.
    vec3 relative = vec3(meta.xyz - uCameraBlock) + (localPos * scale) -
                    vec3(0.5) - uCameraFrac;
    if (waterFace) {
        if (overlaySlot != 0u) {
            // A river or lake surface: lower the face's top edge (the whole
            // top face, the upper vertices of a side face) by the drop.
            bool topEdge = normal == 0u || (normal >= 2u && ((w0 >> 20u) & 31u) == 0u);
            if (topEdge) {
                relative.y -= float(overlaySlot) * float(meta.w) / 16.0;
            }
        } else {
            // Block row whose bottom this vertex's voxel line is.
            int lineY = meta.y + (int(localPos.y) * meta.w);
            int seaVoxelTop = (uSeaLevel >> findLSB(meta.w) << findLSB(meta.w)) + meta.w;
            if (lineY == seaVoxelTop) {
                relative.y -= float(seaVoxelTop - (uSeaLevel + 1));
            }
        }
    }
    vec3 probe = relative - (FACE_NORMALS[normal] * 0.5);
    // Towards the quad's inside along x and z, from which end of the face's
    // tile axes this vertex sits on (see AddGreedyFaceToMeshBuilder).
    float alongU = (((w0 >> 15u) & 31u) == 0u) ? 1.0 : -1.0;
    float alongV = (((w0 >> 20u) & 31u) == 0u) ? 1.0 : -1.0;
    vec3 inward = vec3(0.0);
    switch (normal) {
        case 0u: inward = vec3(alongU, 0.0, alongV); break;
        case 1u: inward = vec3(alongU, 0.0, -alongV); break;
        case 2u: inward = vec3(0.0, 0.0, alongU); break;
        case 3u: inward = vec3(0.0, 0.0, -alongU); break;
        case 4u: inward = vec3(alongU, 0.0, 0.0); break;
        default: inward = vec3(-alongU, 0.0, 0.0); break;
    }
    fragCutProbe = probe + (inward * PROBE_INSET);
    fragSkirtProbe = relative + (FACE_NORMALS[normal] * 0.5) + (inward * PROBE_INSET);
    fragRelative = relative;
    gl_Position = uViewProj * vec4(relative, 1.0);
}
