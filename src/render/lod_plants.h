#ifndef RENDER_LOD_PLANTS_H
#define RENDER_LOD_PLANTS_H

#include "world/block_id.h"

// The LOD holds no plants, so its ground is drawn with their look instead:
// faces of ground that grows plants carry a slot of RenderLodPlants, which says
// how much of the ground its plants hide and in which colour. It takes the
// place of the overlay slot, and stands for the ground's own overlay too. The
// slots come from the flora of the biome definitions and the plants' own
// textures; kinds of ground that look alike share one, since a vertex has room
// for only 15.

// Builds the slots and hands them to the backend. After the biomes and the
// block textures are loaded, before any LOD section is meshed.
void LodPlantsInit(void);

// The slot of the plants that grow on Ground in a biome, 0 for none.
int LodPlantSlot(BlockID Ground, int BiomeId);

#endif
