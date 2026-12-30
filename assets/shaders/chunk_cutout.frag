#version 330

// Shared with the opaque variant: only the alpha test and the water, which is
// never opaque, differ. Any change to the sampling, tint, overlay composite,
// lighting or fog has to be made in both, or opaque and cutout geometry will
// stop matching. ApplyFog is also shared, verbatim, with the three LOD fragment
// shaders.

// CUTOUT variant: keeps the alpha test.
//
// Used by alpha-cutout geometry (flora billboards) and by the translucent pass.
// These genuinely need texels discarded, and give up early depth rejection to
// get it -- which is why they are meshed apart from the solid faces rather than
// dragging them into the same draw.

in vec2 fragTexCoord;
in vec3 fragTint;
in vec3 fragLight;
in float fragLayer;
in float fragOverlayLayer;
in vec3 fragRelative;

uniform sampler2DArray uBlockArray;

// Distance from the camera past which the LOD drew this pixel's water, or 0
// outside the translucent pass. Discarding past it gives every pixel one
// translucent owner across the hand-off instead of blending water twice.
uniform float uLodHandOff;

out vec4 finalColor;

// Aerial perspective plus the edge fade: see chunk_opaque.frag.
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
// Horizontal distance, in blocks, past which no floor is drawn.
uniform float uFloorEnd;

// Light lost per block of water, before the tint's share.
const float WATER_ABSORPTION = 0.28;
// How much the way through the water counts next to its depth.
const float WATER_SLANT = 0.05;
// Brightness of the deep, and of the surface over it, times the tint.
const float WATER_DEEP = 0.32;
const float WATER_SURFACE = 0.80;
// The same two over a floor far below, and the depths of water, straight down,
// between which the first pair turns into the second.
const float WATER_ABYSS_DEEP = 0.10;
const float WATER_ABYSS_SURFACE = 0.45;
const float WATER_SINK_START = 40.0;
const float WATER_SINK_END = 180.0;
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

// How far the tone has sunk toward the abyss's. It takes the depth alone, not
// the slanted way to the floor, or the whole horizon would turn black. With
// nothing behind, the depth is unknown and the tone stays that of a usual sea;
// it returns to that tone before the drawn floor ends, so the end does not show.
float WaterSink(float behind) {
    if (behind == NOTHING_BEHIND) {
        return 0.0;
    }
    float ratio = behind * gl_FragCoord.w;
    float depth = max(ratio - 1.0, 0.0) * abs(fragRelative.y);
    float floorAway = ratio * length(fragRelative.xz);
    float known = 1.0 - smoothstep(0.6 * uFloorEnd, 0.95 * uFloorEnd, floorAway);
    return smoothstep(WATER_SINK_START, WATER_SINK_END, depth) * known;
}

vec3 ShadeWater(vec3 rgb, float baseAlpha, float behind, out float alpha) {
    float clear = WaterClearness(behind);
    float sink = WaterSink(behind);
    float surfaceTone = mix(WATER_SURFACE, WATER_ABYSS_SURFACE, sink);
    float deepTone = mix(WATER_DEEP, WATER_ABYSS_DEEP, sink);
    vec3 surface = rgb * mix(surfaceTone, 1.0, clear) * baseAlpha;
    vec3 deep = fragTint * (deepTone * (1.0 - clear) * (1.0 - baseAlpha));
    alpha = 1.0 - ((1.0 - baseAlpha) * clear);
    return (surface + deep) / alpha;
}

// The LOD's depth starts at its near plane, blocks away from the camera, and
// holds everything nearer as uNearestDepth. Only the chunks draw there, so
// their own depth, uChunkDepth, tells those distances apart.
uniform float uNearestDepth;
uniform sampler2D uChunkDepth;
uniform vec3 uChunkDepthTerms;

// Distance along the view axis of what is behind the water.
float BehindWater() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(uOpaqueDepth, pixel, 0).r;
    if (depth == uEmptyDepth) {
        return NOTHING_BEHIND;
    }
    if (depth == uNearestDepth) {
        return ViewDistance(texelFetch(uChunkDepth, pixel, 0).r, uChunkDepthTerms);
    }
    return ViewDistance(depth, uDepthTerms);
}

// Tint, overlay and light: see chunk_opaque.frag.
void main() {
    if (uLodHandOff > 0.0 && length(fragRelative) > uLodHandOff) {
        discard;
    }
    vec4 base = texture(uBlockArray, vec3(fragTexCoord, fragLayer));
    vec3 rgb;

    if (fragOverlayLayer >= 0.0) {
        vec4 overlay = texture(uBlockArray, vec3(fragTexCoord, fragOverlayLayer));
        rgb = mix(base.rgb, overlay.rgb * fragTint, overlay.a);
    } else {
        rgb = base.rgb * fragTint;
    }

    // Alpha comes from the base texture alone: light must not reach the blend,
    // or shaded faces would fade out.
    if (base.a < 0.1) {
        discard;
    }
    rgb *= fragLight;
    float alpha = base.a;
    if (uMediumDistance <= 0.0 && abs(fragLayer - uWaterLayer) < 0.5) {
        rgb = ShadeWater(rgb, base.a, BehindWater(), alpha);
    }
    finalColor = vec4(ApplyFog(rgb), alpha);
}
