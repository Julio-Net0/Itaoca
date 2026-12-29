#version 430 core

// LOD sections wholly outside the 1:1 chunks: no `discard`, so the pass keeps
// early depth rejection. Shading matches chunk_opaque.frag (tint, overlay,
// face light, fog) and must change with it, plus lod_border.frag and
// lod_translucent.frag.
//
// See-through faces (water, ice, glass) are drawn by lod_translucent.frag;
// every face here is opaque, leaves included, so alpha is forced to 1.

in vec2 fragTexCoord;
in vec3 fragTint;
in vec3 fragLight;
in float fragLayer;
in float fragOverlayLayer;
flat in vec3 fragCap;
in vec3 fragRelative;

uniform sampler2DArray uBlockArray;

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

void main() {
    finalColor = vec4(ApplyFog(Shade() * fragLight), 1.0);
}
