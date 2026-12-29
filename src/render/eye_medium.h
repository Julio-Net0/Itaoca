#ifndef RENDER_EYE_MEDIUM_H
#define RENDER_EYE_MEDIUM_H

#include "core/vecmath.h"
#include "render/backend.h"
#include "world/world.h"

// What an eye at Eye is inside of: water, or a plant block that holds water,
// gives the colour of the water around it; anything else, an unloaded block
// included, is air. The colour is the biomes' water tint blended as on the
// water's faces, and also between the biome cells above and below, so it never
// jumps while the eye moves through one body of water.
RenderMedium GetEyeMedium(World *WorldVal, Vec3 Eye);

#endif
