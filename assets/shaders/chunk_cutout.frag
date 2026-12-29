#version 330

// Shared with the opaque variant: only the alpha test differs. Any change to the
// sampling, tint, overlay composite, lighting or fog has to be made in both, or
// opaque and cutout geometry will stop matching. ApplyFog is also shared,
// verbatim, with the three LOD fragment shaders.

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
    finalColor = vec4(ApplyFog(rgb * fragLight), base.a);
}
