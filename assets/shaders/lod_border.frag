#version 430 core

// LOD sections that overlap the 1:1 area: each fragment whose voxel lies in a
// chunk column holding any resolved 1:1 chunk is discarded, at every height,
// so the LOD is strictly the far field and never shows through the 1:1 world
// (for instance chunks the vertical window let go of under the terrain).
// Shading is lod_opaque.frag's and must change with it.
//
// uCoverage holds one bit per chunk: texel (cx & 511, cz & 511), chunk layer
// cy + 64 split over the four words (world anchored, chunk layers -64..63);
// a column counts as 1:1 when any bit is set. Only columns within 255 chunks
// of the camera are consulted, which keeps the toroidal texture unambiguous:
// every 1:1 chunk is far closer than that.

in vec2 fragTexCoord;
in vec3 fragTint;
in vec3 fragLight;
in float fragLayer;
in float fragOverlayLayer;
flat in vec3 fragCap;
in vec3 fragCutProbe;
in vec3 fragSkirtProbe;
flat in uint fragSkirt;

uniform sampler2DArray uBlockArray;
uniform usampler2D uCoverage;
uniform ivec3 uCameraBlock;
uniform vec3 uCameraFrac;
// 1 / (nearFar - margin): gl_FragCoord.w is 1 / viewDistance, so fragments at
// or past the 1:1 far plane are never discarded even inside covered columns.
// Radius of the 1:1 hand-off sphere: past it every fragment is the LOD's.
uniform float uHandOffRadius;
in vec3 fragRelative;
flat in uint fragCover;

out vec4 finalColor;

// Aerial perspective plus the edge fade, verbatim from chunk_opaque.frag:
// both measure fragRelative.xz, so the haze is continuous across the hand-off.
uniform bool uFogEnabled;
uniform vec2 uFogRange;
uniform vec3 uFogColor;
// What the camera is inside of: 0 in air, else the distance in blocks, in
// every direction, at which only uMediumColor is left. It replaces the fog.
uniform float uMediumDistance;
uniform vec3 uMediumColor;

vec3 ApplyFog(vec3 rgb) {
    if (uMediumDistance > 0.0) {
        float clear = max(1.0 - (length(fragRelative) / uMediumDistance), 0.0);
        return mix(uMediumColor, rgb, clear * clear);
    }
    if (!uFogEnabled) {
        return rgb;
    }
    float dist = length(fragRelative.xz);
    float t = clamp(dist / max(uFogRange.y, 1.0), 0.0, 1.0);
    float aerial = (1.0 - exp(-2.2 * t * sqrt(t))) * 0.48;
    float edge = smoothstep(uFogRange.x, uFogRange.y, dist);
    float fog = max(aerial, edge);
    vec3 hazeColor = mix(uFogColor, vec3(0.76, 0.87, 0.98), 0.35 * (1.0 - edge));
    return mix(rgb, hazeColor, fog);
}

// Cut-out textures (leaves) are drawn solid at LOD distances: a transparent
// texel's own colour is whatever the file holds (often black), so it takes
// the texture's mean colour instead, the alpha-weighted 1x1 mip. Opaque
// texels are untouched.
vec4 SampleBase(vec2 uv, vec2 uvDx, vec2 uvDy) {
    vec4 base = textureGrad(uBlockArray, vec3(uv, fragLayer), uvDx, uvDy);
    if (base.a < 1.0) {
        vec3 mean = textureLod(uBlockArray, vec3(uv, fragLayer), 16.0).rgb;
        base.rgb = mix(mean, base.rgb, base.a);
    }
    return base;
}

// Unlit, unfogged colour. A side-capped face (grass, podzol) is drawn in three
// bands from its top edge: the block's top texture, tinted like a top face,
// for fragCap.z blocks; one block of the side texture moved down by that much,
// fringe included; then the bottom texture, untinted, since the biome tint
// belongs to the grass and never to the soil. Gradients come from the
// continuous coordinate before any branch, and the bands only offset it by a
// constant, so every band picks the same mip and no seam shows between them.
vec3 Shade() {
    vec2 uvDx = dFdx(fragTexCoord);
    vec2 uvDy = dFdy(fragTexCoord);
    vec3 tint = fragTint;
    vec2 uv = fragTexCoord;
    if (fragCap.y >= 0.0) {
        if (uv.y < fragCap.z) {
            return textureGrad(uBlockArray, vec3(uv, fragCap.x), uvDx, uvDy).rgb * tint;
        }
        if (uv.y >= fragCap.z + 1.0) {
            return textureGrad(uBlockArray, vec3(uv, fragCap.y), uvDx, uvDy).rgb;
        }
        uv.y -= fragCap.z;
    }
    vec4 base = SampleBase(uv, uvDx, uvDy);
    if (fragOverlayLayer >= 0.0) {
        vec4 overlay = textureGrad(uBlockArray, vec3(uv, fragOverlayLayer), uvDx, uvDy);
        return mix(base.rgb, overlay.rgb * tint, overlay.a);
    }
    return base.rgb * tint;
}

bool CoveredByChunks(vec3 probe) {
    // One block of overlap: the 1:1 clip follows its vertices' distances,
    // which cut a few hundredths of a block short along long quads.
    if (length(fragRelative) >= uHandOffRadius - 1.0) {
        return false;
    }
    ivec3 block = ivec3(floor(probe + uCameraFrac + vec3(0.5))) + uCameraBlock;
    ivec2 column = ivec2(floor(vec2(block.xz) / 16.0));
    ivec2 cameraColumn = ivec2(floor(vec2(uCameraBlock.xz) / 16.0));
    ivec2 offset = abs(column - cameraColumn);
    if (max(offset.x, offset.y) > 255) {
        return false;
    }
    uvec4 words = texelFetch(uCoverage, ivec2(column.x & 511, column.y & 511), 0);
    return any(notEqual(words, uvec4(0u)));
}

// Leaf grain: the pixel noise the chunks get from their nearest-sampled leaf
// textures, which the LOD's mipmaps average away. A hash of world-locked
// cells, a quarter block or a power of two of it, picked by the pixel's size
// in blocks so that a cell stays about two pixels or more; two sizes are
// blended, so no ring shows where one takes over. It scales the colour around
// 1, which keeps a surface's mean, and fades out with distance. Other blocks
// get none: blotches did not look like their fine texture.
const float GRAIN_STRENGTH = 0.85;
// Cell size over pixel size in octaves, then the octave of the pixel footprint
// plus that at which the grain is gone, and how many octaves it fades over.
const float GRAIN_PIXELS = 2.8;
const float GRAIN_END = 6.0;
const float GRAIN_FADE = 4.0;

float GrainHash(ivec3 cell) {
    uvec3 q = uvec3(cell) * uvec3(1597334673u, 3812015801u, 2798796415u);
    return float(((q.x ^ q.y ^ q.z) * 1597334673u) >> 8) * (1.0 / 16777215.0);
}

// The grain's two noises at this fragment, the finer first, how far it lies
// between them and its octave. footprint is the pixel's size in blocks, squared.
vec4 GrainNoise(float footprint) {
    float level = max((0.5 * log2(footprint)) + GRAIN_PIXELS, 0.0);
    int finer = int(level);
    // Integers for the camera's block: exact at any distance from the origin.
    // The probe lies inside the face's voxel, off the cell boundaries.
    ivec3 cell = ivec3(floor((fragCutProbe + uCameraFrac + vec3(0.5)) * 4.0)) +
                 (uCameraBlock * 4);
    cell >>= finer;
    return vec4(GrainHash(cell), GrainHash(cell >> 1), level - float(finer), level);
}

vec3 GrainLeaves(vec3 rgb, vec4 grain) {
    float noise = mix(grain.x, grain.y, grain.z) - 0.5;
    // Blending two hashes loses contrast halfway: the last factor gives it back.
    float gain = clamp((GRAIN_END - grain.w) * (1.0 / GRAIN_FADE), 0.0, 1.0) *
                 (1.0 + (1.6 * grain.z * (1.0 - grain.z)));
    return rgb * (1.0 + (noise * gain * GRAIN_STRENGTH));
}

// The plants the LOD has no geometry for, by slot (RenderLodPlants in
// backend.h). They are crossed quads, so the ground they hide grows with the
// slant of the view: none from straight above, nearly all of it far across a
// plain. A side face stands for steps, each behind the plants of the step
// below it, which reach half its height on average and end with that step.
uniform vec4 uPlantTinted[16];
uniform vec4 uPlantOwn[16];
uniform vec4 uPlantSpread[16];
// The light of cross billboards in chunk.vert.
const float PLANT_LIGHT = 0.94;
const float PLANT_STEP = 3.0;
// How much of the plants' mean gives way to single specks of them, and over
// how many octaves the specks fade.
const float PLANT_SPECKS = 0.8;
const float PLANT_FADE = 2.0;

// One speck of the ground: a flower, a tinted plant or bare ground, each as
// likely as the share it stands for, which keeps the mean.
vec3 PlantSpeck(float hash, float cover, uint kind, vec3 ground, vec3 tinted) {
    vec4 own = uPlantOwn[kind];
    float chance = cover * own.w;
    if (hash < chance) {
        // Colours spread like the flowers' own: a part all channels share,
        // which is brightness, and one of each channel, which is hue.
        vec4 spread = uPlantSpread[kind];
        vec4 parts = fract((hash / chance) * vec4(7.0, 13.0, 29.0, 53.0)) - 0.5;
        parts *= sqrt(12.0 * vec4(vec3(1.0 - spread.w), spread.w));
        return own.rgb + (spread.rgb * (parts.rgb + parts.a));
    }
    return (hash < cover) ? tinted : ground;
}

vec3 GrowPlants(vec3 ground, vec4 grain) {
    uint kind = fragCover & 15u;
    float slant = length(fragRelative.xz) / max(abs(fragRelative.y), 0.01);
    if (fragCover >= 48u) {
        slant = min(slant * 0.5, PLANT_STEP);
    }
    float cover = 1.0 - exp(-uPlantTinted[kind].w * slant);
    ground *= 1.0 / PLANT_LIGHT;
    vec3 tinted = uPlantTinted[kind].rgb * fragTint;
    vec3 mean = mix(ground, mix(tinted, uPlantOwn[kind].rgb, uPlantOwn[kind].w), cover);
    vec3 finer = PlantSpeck(grain.x, cover, kind, ground, tinted);
    vec3 coarser = PlantSpeck(grain.y, cover, kind, ground, tinted);
    float gain = clamp((GRAIN_END - grain.w) * (1.0 / PLANT_FADE), 0.0, 1.0);
    return mix(mean, mix(finer, coarser, grain.z), gain * PLANT_SPECKS) * PLANT_LIGHT;
}

void main() {
    if (CoveredByChunks(fragCutProbe)) {
        discard;
    }
    // A skirt stands where its neighbour's column is cut away; between two
    // LOD columns it would only hide inside the neighbour's voxel.
    if (fragSkirt != 0u && !CoveredByChunks(fragSkirtProbe)) {
        discard;
    }
    vec3 dx = dFdx(fragRelative);
    vec3 dy = dFdy(fragRelative);
    float wide = dot(dx, dx);
    float tall = dot(dy, dy);
    vec3 rgb = Shade() * fragLight;
    if (fragCover == 1u) {
        rgb = GrainLeaves(rgb, GrainNoise(max(wide, tall)));
    } else if (fragCover != 0u) {
        // The mean of both sides: flat ground is seen at a slant, and cells
        // as large as the pixel is long there would be wide stripes.
        rgb = GrowPlants(rgb, GrainNoise(sqrt(wide * tall)));
    }
    finalColor = vec4(ApplyFog(rgb), 1.0);
}
