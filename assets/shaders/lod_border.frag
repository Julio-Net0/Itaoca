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

void main() {
    if (CoveredByChunks(fragCutProbe)) {
        discard;
    }
    // A skirt stands where its neighbour's column is cut away; between two
    // LOD columns it would only hide inside the neighbour's voxel.
    if (fragSkirt != 0u && !CoveredByChunks(fragSkirtProbe)) {
        discard;
    }
    finalColor = vec4(ApplyFog(Shade() * fragLight), 1.0);
}
