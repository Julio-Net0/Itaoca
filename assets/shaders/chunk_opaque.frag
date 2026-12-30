#version 330

// Shared with the cutout variant: only the alpha test and the water, which is
// never opaque, differ. Any change to the sampling, tint, overlay composite,
// lighting or fog has to be made in both, or opaque and cutout geometry will
// stop matching. ApplyFog is also shared, verbatim, with the three LOD fragment
// shaders.

// OPAQUE variant: no `discard`.
//
// A fragment shader containing `discard` prevents the hardware from treating a
// fragment's depth as final before shading it, so early depth rejection is
// disabled for the whole draw. Solid block faces never need the alpha test, and
// on the low-end target -- where waiting on the GPU is 60% of the frame -- paying
// for it across all solid geometry is the single most expensive thing this
// shader could do.

in vec2 fragTexCoord;
in vec3 fragTint;
in vec3 fragLight;
in float fragLayer;
in float fragOverlayLayer;
in vec3 fragRelative;

uniform sampler2DArray uBlockArray;

out vec4 finalColor;

// Aerial perspective plus the edge fade. Distances are horizontal and
// camera-relative (fragRelative.xz) in every chunk and LOD shader alike, so
// the haze is continuous across the 1:1-to-LOD hand-off. A light haze builds
// over the whole range (aerial), then the far edge fades into uFogColor, the
// sky's clear colour, between uFogRange.x and uFogRange.y; until the edge
// takes over the haze is a little bluer than the sky.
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

// Tint applies per texel while light applies per vertex, so the two travel
// separately rather than pre-multiplied: fragTint carries the biome tint (white
// when the block declares none) and fragLight the face's directional light
// times its ambient occlusion.
//
// Which texels are tintable is decided by the artist, not guessed from colour.
// A face may name an overlay layer whose alpha marks the tintable region: the
// overlay takes the tint and composites over an untinted base. That is how a
// grass block tints its grass fringe while the dirt behind it — debris specks
// and all — keeps its own colour. No overlay means the whole texel is tintable,
// which is what the grass top and leaves want; untinted blocks carry a white
// tint, making that a no-op for everything else. The light falls on the
// composite, so base and overlay are lit alike.
void main() {
    vec4 base = texture(uBlockArray, vec3(fragTexCoord, fragLayer));
    vec3 rgb;

    if (fragOverlayLayer >= 0.0) {
        vec4 overlay = texture(uBlockArray, vec3(fragTexCoord, fragOverlayLayer));
        rgb = mix(base.rgb, overlay.rgb * fragTint, overlay.a);
    } else {
        rgb = base.rgb * fragTint;
    }

    // Alpha comes from the base texture alone: light must not reach the blend.
    finalColor = vec4(ApplyFog(rgb * fragLight), base.a);
}
