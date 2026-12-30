#version 430 core

// See-through LOD faces (water, ice, glass), drawn after every opaque LOD face
// with depth testing but no depth writes, blended like the 1:1 translucent
// pass: chunk_cutout.frag's shading, water and alpha test, the sky fog of
// lod_opaque.frag, and lod_border.frag's coverage test, since the same pass
// draws sections inside and beside the 1:1 area (a face in a 1:1 column is
// left to the chunks). Must change with those three.

in vec2 fragTexCoord;
in vec3 fragTint;
in vec3 fragLight;
in float fragLayer;
in float fragOverlayLayer;
in vec3 fragCutProbe;

uniform sampler2DArray uBlockArray;
uniform usampler2D uCoverage;
uniform ivec3 uCameraBlock;
uniform vec3 uCameraFrac;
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

// Water hides what lies behind it the more of it there is, down to a dark tone
// of its own tint. uOpaqueDepth is the depth of what is already drawn, equal to
// uEmptyDepth where nothing is, and uDepthTerms turns it into a distance along
// the view axis. A uWaterLayer below 0 switches it off. Verbatim in
// chunk_cutout.frag and lod_translucent.frag, up to BehindWater.
uniform sampler2D uOpaqueDepth;
uniform vec3 uDepthTerms;
uniform float uEmptyDepth;
uniform float uWaterLayer;

// Light lost per block of water, before the tint's share.
const float WATER_ABSORPTION = 0.28;
// How much the way through the water counts next to its depth.
const float WATER_SLANT = 0.05;
// Brightness of the deep, and of the surface over it, times the tint.
const float WATER_DEEP = 0.32;
const float WATER_SURFACE = 0.80;
// BehindWater's answer where nothing is.
const float NOTHING_BEHIND = -1.0;

float ViewDistance(float depth, vec3 terms) {
    return terms.z / ((terms.x * depth) + terms.y);
}

// Part of what is behind the water that still shows. Greener water, which is
// that of warm seas, is the clearer one. All of the way to what is behind
// counts as water, and with nothing there it has no end: right for a sea or a
// lake, too dark where the view leaves the water again, as through a thin
// sheet of it or from below against the sky.
float WaterClearness(float behind) {
    if (behind == NOTHING_BEHIND) {
        return 0.0;
    }
    float along = max((behind * gl_FragCoord.w) - 1.0, 0.0);
    float blocks = along * (abs(fragRelative.y) + (WATER_SLANT * length(fragRelative)));
    float murk = 1.0 - fragTint.g;
    return exp(-blocks * WATER_ABSORPTION * murk * sqrt(murk));
}

vec3 ShadeWater(vec3 rgb, float baseAlpha, float clear, out float alpha) {
    vec3 surface = rgb * mix(WATER_SURFACE, 1.0, clear) * baseAlpha;
    vec3 deep = fragTint * (WATER_DEEP * (1.0 - clear) * (1.0 - baseAlpha));
    alpha = 1.0 - ((1.0 - baseAlpha) * clear);
    return (surface + deep) / alpha;
}

// Distance along the view axis of what is behind the water.
float BehindWater() {
    float depth = texelFetch(uOpaqueDepth, ivec2(gl_FragCoord.xy), 0).r;
    return (depth == uEmptyDepth) ? NOTHING_BEHIND : ViewDistance(depth, uDepthTerms);
}

bool CoveredByChunks() {
    if (length(fragRelative) > uHandOffRadius) {
        return false;
    }
    ivec3 block = ivec3(floor(fragCutProbe + uCameraFrac + vec3(0.5))) + uCameraBlock;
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
    if (CoveredByChunks()) {
        discard;
    }
    vec4 base = texture(uBlockArray, vec3(fragTexCoord, fragLayer));
    vec3 tint = fragTint;
    vec3 rgb;
    if (fragOverlayLayer >= 0.0) {
        vec4 overlay = texture(uBlockArray, vec3(fragTexCoord, fragOverlayLayer));
        rgb = mix(base.rgb, overlay.rgb * tint, overlay.a);
    } else {
        rgb = base.rgb * tint;
    }
    if (base.a < 0.1) {
        discard;
    }
    rgb *= fragLight;
    float alpha = base.a;
    if (uMediumDistance <= 0.0 && abs(fragLayer - uWaterLayer) < 0.5) {
        rgb = ShadeWater(rgb, base.a, WaterClearness(BehindWater()), alpha);
    }
    finalColor = vec4(ApplyFog(rgb), alpha);
}
