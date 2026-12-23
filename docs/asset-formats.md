# Asset Formats

Assets are plain JSON, loaded at startup and compiled into packed in-memory structures. Nothing here is compiled into the binary — editing these files and restarting is enough to change the world.

> Only the biome format and the block properties it depends on are documented so far. The full block and prefab schemas are not yet written up.

## Biomes

A biome is a region of a **climate space**, not a region of the map. Generation samples the climate at a position, finds which biome's declared ranges contain that point, and uses that biome's palette.

### Climate axes

| Axis | Source | Range |
|---|---|---|
| `temperature` | Climate v2 temperature field (below), minus the altitude lapse | `[0, 1]` |
| `humidity` | Climate v2 humidity field, dried inland and in the rain shadow | `[0, 1]` |
| `variant` | Slow sub-biome field that picks between siblings (forest or birch, desert or badlands) | `[0, 1]` |
| `elevation` | Terrain height before landform modifiers and rivers, in blocks | blocks |
| `coast` | Signed coast distance, positive inland | blocks |
| `mountain` | The relief's ruggedness times mountainness | `[0, 1]` |
| `water` | `0` dry, `1` river, `2` lake: the river network's water at the cell | class |
| `depth` | **Derived**: `TerrainHeight - Y` | blocks |

The terrain axes (`elevation`, `coast`, `mountain`, `water`) come from the four 4-block lattice columns around the biome cell, blended bilinearly (`water` by majority of the corners), so a biome reads the same terrain the generator builds. Temperature, humidity and variant are CDF-mapped to uniform values, so a band covers the share of the world its width says (`[0.8, 1]` is a fifth of the climate before the lapse).

`depth` is what makes biomes three-dimensional. It costs no noise sample � it is simply how far below that column's surface a position sits. Negative above the terrain, `0` at the surface, positive below. Two positions sharing X and Z can therefore resolve to different biomes purely by height, which is how a cave biome coexists under a forest.

Tune against `/biome`, which prints every axis at the player, and the atlas's `climate` layer.

### `assets/biomes/*.json`

One file per biome. Unknown fields are ignored; a malformed file is reported and skipped rather than aborting the load.

```json
{
  "id": 1,
  "name": "Forest",
  "family": "lowland",
  "depth": [-1000.0, 11.0],
  "temperature": [0.4, 0.62],
  "humidity": [0.4, 0.75],
  "variant": [0, 0.6],
  "elevation": [3, 160],
  "water": [0, 0],
  "surfaceBlock": "Grass",
  "subsurfaceBlock": "Dirt",
  "underwaterBlock": "Sand",
  "subsurfaceDepth": 3,
  "grassTint": [59, 129, 39],
  "foliageTint": [42, 110, 28],
  "floraDensity": 0.16,
  "flora": [
    { "block": "TallGrass", "weight": 12 },
    { "block": "Flower", "weight": 1 }
  ],
  "structureDensity": 0.5,
  "structures": [
    { "prefab": "oak_small", "weight": 1 }
  ]
}
```

| Field | Required | Meaning |
|---|---|---|
| `id` | yes | Registry slot, `0`–`63`. Must be unique. **Id `0` is the fallback** used when a climate point matches no biome, so it should have wide ranges. |
| `name` | no | Shown by `/biome`. |
| `family` | no | Grouping for tools and checks: `ocean`, `coast`, `lowland`, `highland`, `peak`, `water` (rivers and lakes) or `underground`. |
| `temperature`, `humidity`, `variant`, `elevation`, `coast`, `mountain`, `water` | no | `[min, max]` on that climate axis, inclusive. Omitted means unconstrained. |
| `depth` | no | `[min, max]` in blocks below the surface. Omitted means unconstrained. |
| `frozenWater` | no | `true` freezes this biome's sea-level water and river and lake surfaces. |
| `steepBlock` | no | The biome's rock: replaces the surface blocks where the terrain is steeper than `steepSlope`, and where the surface rules strip the soil. Without it the stone filler shows (see `assets/worldgen/surface.json`). |
| `waterTint`, `previewColor` | no | `[R, G, B]` water colour, and the colour on preview and atlas biome maps. |
| `surfaceBlock` | **yes** | Block **name**, resolved to an id at load. Placed at the terrain surface. |
| `subsurfaceBlock` | **yes** | Placed for `subsurfaceDepth` blocks below the surface. |
| `underwaterBlock` | **yes** | Replaces `surfaceBlock` where the surface is at or below sea level. |
| `subsurfaceDepth` | no | How many blocks of `subsurfaceBlock` sit under the surface. Default `3`. |
| `grassTint` | no | `[R, G, B]` for blocks declaring `"tint": "grass"`. Default white (no tint). |
| `foliageTint` | no | `[R, G, B]` for blocks declaring `"tint": "foliage"`. Default white. |
| `floraDensity` | no | Fraction `[0, 1]` of eligible surface columns that grow flora. Default `0` (bare). |
| `flora` | no | Weighted set of flora block **names** scattered on the surface (see below). Omitted or empty means no flora. |
| `structureDensity` | no | Fraction `[0, 1]` of candidate columns that receive a prefab structure, shared among the entries by weight. With `forestShare` it sets the biome's structures other than trees only. Default `0` (bare). |
| `structures` | no | Weighted set of prefab **names** stamped on the surface (see below). Omitted or empty means no structures. |
| `forestShare` | no | Turns the forest keys on: the share `[0, 1]` of the biome's area inside forest patches, drawn by the foliage field (see `assets/worldgen/surface.json`). The biome's trees (the `structures` entries whose prefab has leaves) are then rolled by `forestDensity` and `clearingDensity` instead of `structureDensity`. A biome too small for patches (Mangrove Swamp) leaves the forest keys out and grows its trees evenly at `structureDensity`. |
| `forestDensity` | no | Chance `[0, 1]` that a candidate column inside a forest patch grows a tree. Default `1`. |
| `clearingDensity` | no | The same chance outside the forest patches: the clearings and the open land of a biome with woodlots. Default `0`. |
| `treeMaxSlope` | no | Steepest lattice slope (horizontal over vertical) a tree stands on; trees thin out towards it. Default `1.2`. |
| `floraZones` | no | Flora densities per ground cover zone, `{ "clearing": <d>, "edge": <d>, "forest": <d> }`, each in `[0, 1]`, for a biome with `forestShare`: the zones follow the foliage field (see `foliage` in `assets/worldgen/surface.json`), and a zone left out keeps `floraDensity`. |
| `snowMountain` | no | Floor in `[0, 1]` of the snow rule's mountain context `M` on this biome's ground (see `assets/worldgen/surface.json`). `1` gives the biome the mountain snow line, gullies and hollows wherever it lies, so a cold highland biome keeps its snow off the massifs; the soil rule is not affected. Default `0`. |
| `surfacePatches` | no | Up to 3 `{ "block": <name>, "coverage": <share> }` entries: patches of `block` replace `surfaceBlock` on an area share `coverage` in `(0, 1)` of the biome's dry surface (see `assets/worldgen/surface.json`). An entry with `"blocks": [{ "block": <name>, "weight": <int> }, ...]` (up to 12) instead of `block` is a mixed patch: its share and its blocks, drawn by weight, come from the finer `mixNoise`, in kinds a few blocks across. |
| `underwaterPatches` | no | `true` lays the patches on the top block of the floor under water (outside river and lake beds) instead of the dry surface, which keeps the biome's own rules. Default `false`. |
| `underwaterFlora` | no | Up to 12 `{ "block": <name>, "weight": <int> }` entries of `submerged` blocks (see below; other blocks are warned and skipped), grown under water. |
| `underwaterFloraDensity` | no | Share in `[0, 1]` of the eligible floor columns that grow underwater flora. Default `0`. |
| `underwaterFloraMinDepth` | no | Least water, in blocks over the floor, under which underwater flora grows. Default `1`. |

#### Flora

`flora` is an array of `{ "block": <name>, "weight": <int> }` entries, up to 12. Each names a block (resolved to an id at load; an unresolved name is warned and skipped) and a relative selection weight. The feature pass runs on freshly generated chunks only and, for each eligible column, rolls the density of the column's zone (`floraZones`, else `floraDensity`) for existence and then draws one entry among those that grow in that zone in proportion to its weight, placing that block one voxel above the surface.

An entry takes three optional keys:

| Field | Meaning |
| --- | --- |
| `where` | The zone the entry grows in: `"clearing"`, `"edge"`, `"forest"` or `"any"` (default). A biome without `forestShare` has one zone, `"any"`. |
| `top` | The upper block of a two-block plant, placed above `block`. |
| `fallback` | The one-block plant placed instead when the top does not fit (the cell above is not air or lies past the chunk). Without it the plant is skipped there. |

Underwater flora (`underwaterFlora`) grows in the water cell above the floor: the highest block under a column's water whose block is the biome's `surfaceBlock`, `underwaterBlock` or a patch block, with at least `underwaterFloraMinDepth` blocks of water over it and the plant cell inside the same chunk. The plant replaces that water cell, so it never opens air.

A column is eligible only when its surface is **above sea level** and its surface block is the biome's own `surfaceBlock` or one of its `surfacePatches` blocks — flora never grows on exposed stone, snow, sand margins, or underwater. Placement is a pure function of `(worldX, worldZ, seed)`: like trees it is **procedural and not saved**, so a never-edited region regrows identical flora, while flora the player removes in a saved chunk stays removed. Flora blocks are normally `render: "cross"` (see below).

#### Structures

`structures` is an array of `{ "prefab": <name>, "weight": <int> }` entries, up to 8. Each names a prefab (resolved to a registry index at load; an unresolved name is warned and skipped) and a relative selection weight. The same feature pass that stamps trees tiles world space into a grid, takes at most one candidate column per cell, and — for a candidate whose surface biome declares a set — makes one density roll: a tree below the tree density of the place (the trees' weight share of `structureDensity`, or the forest keys), one of the other structures on the next stretch (their weight share of `structureDensity`), nothing beyond; the prefab is then drawn among the trees or among the others in proportion to its weight and stamped one voxel above the surface. A tree also needs ground that takes it: no steeper than `treeMaxSlope`, not a steep block, not bare rock and, on the mountains, not snow (the `foliage` and `treeline` rows of `assets/worldgen/surface.json`). A biome that omits the set places nothing, replacing the old hardcoded `oak_small` behaviour.

Candidates below sea level are skipped, unless the prefab declares `maxWaterDepth` (below). The prefab is chosen from the biome resolved at the candidate's **own** surface column through the pure biome sampler, so a structure overhanging into a neighbouring chunk resolves to the same prefab no matter which chunk stamps it. Like trees and flora, structures are **procedural and not saved**. The overlap scan widens each chunk's column range by the largest loaded prefab's footprint, so an oversized structure rooted just outside a chunk still stamps its overhang.

#### Prefab orientation

Each stamped structure is also given a deterministic **orientation** — one of four 90° rotations about the vertical axis, optionally combined with a single horizontal mirror. The orientation is drawn from a salted hash of the structure's own anchor column, independent of the existence and prefab-kind rolls, so a structure overhanging into a neighbour resolves to the same orientation no matter which chunk stamps it. Rotation is horizontal only: every cell keeps its height, and the prefab's anchor column stays fixed so the trunk lands on the chosen column.

A prefab can opt out of this variety with two optional boolean fields, both defaulting to `true`:

| Field | Required | Meaning |
| --- | --- | --- |
| `allowRotation` | no | When `false`, the prefab is locked to its authored rotation and is never turned. Default `true`. |
| `allowMirror` | no | When `false`, the prefab is never horizontally mirrored (use for directional or asymmetric prefabs that would read wrong flipped). Default `true`. |

A present but non-boolean value is warned about and falls back to `true`.

#### Prefab water and roots

| Field | Required | Meaning |
| --- | --- | --- |
| `maxWaterDepth` | no | Deepest water (blocks of water over the bed) the anchor may stand under, up to 64; the prefab then stamps over water too. Default `0`: the anchor must stand above sea level. |
| `minWaterDepth` | no | Least water over the bed the anchor needs, up to `maxWaterDepth`; only with `maxWaterDepth`. Default `0`. |
| `underwater` | no | Map `{ <block>: <block> }`: a cell of the first block that lands in water is stamped as the second (an opaque block, so the cell needs no waterlogged state). |
| `rootBlocks` | no | Block names whose lowest cell in each column is a root leg. |
| `rootDepth` | no | How far, up to 15 blocks, a root leg extends down through air or water to the ground under it. The ground is the pure terrain top, so a leg ends at the same block whichever chunk stamps it. Default `0`. |

Block fields take **names**, not numeric ids, and are resolved against the block registry when the biome loads. A name that matches no loaded block is an error and the biome is skipped — a biome with a wrong palette is a bug, not something to paper over.

Air, water, and stone are **not** part of any palette: they are the biome-independent base that generation places above the terrain, up to sea level, and below the subsurface layer.

### Selection

Every depth-eligible biome scores the weighted sum of squared gaps between the cell's climate and its ranges (`0` inside every range); the nearest biome wins, and a tie keeps the lower id. A point inside no range therefore still gets its closest biome instead of a fallback, and overlapping ranges resolve by the next axis that separates them. `axisWeights` in `biome_params.json` sets each axis's weight: the block axes (`elevation`, `coast`) weigh `1e-4` per block squared, so a 100-block gap weighs like a whole unit of temperature, and `water` weighs `100`, so a river cell never trades its class for climate.

### `assets/biome_params.json`

The climate fields and selection weights. A missing or malformed file leaves the built-in defaults in place.

| Key | Meaning |
|---|---|
| `temperatureNoise`, `humidityNoise`, `variantNoise` | `gradient` noise fields (format below) for the three climate axes; about 10k, 9k and 4k block wavelengths. |
| `seaTemperatureNoise` | Slow `gradient` field (about 40k) for the sea surface temperature. |
| `edgeNoise` | `gradient` field whose two decorrelated samples warp where the three climate fields are read, so biome borders wander instead of tracing the smooth contours. |
| `climate.temperatureCdf`, `humidityCdf`, `variantCdf`, `seaTemperatureCdf` | CDF tables mapping each field to a uniform `[0, 1]`. Rebuild with `MineGameServer --noise-cdf "assets/biome_params.json#temperatureNoise" ...` after changing a field; a missing or stale table falls back to a linear map. |
| `climate.edgeAmplitude` | Edge warp displacement in blocks. |
| `climate.dither` | Amplitude of a per-column hash dither added to the three axes, which breaks the last smooth contour at block scale. |
| `climate.lapse`, `lapseStart` | Temperature drops by `lapse` per block of elevation above `lapseStart`. Sea cells sit below it, so the ocean bands follow the sea surface temperature alone. |
| `climate.sea` | Offshore, temperature blends from the land field to the sea surface field by `smoothstep(near, far, d)`, where `d` is the distance from the continent's own coast (coast features left out, so island shores do not pull land climate into the open sea). The ocean's temperature bands are then broad and ordered. |
| `climate.continentality` | Humidity is multiplied by `1 - dry * smoothstep(near, far, coast)`: inland is drier. |
| `climate.rainShadow` | `enabled`, `wind` `[x, z]` (the direction the wind blows towards), up to 8 upwind `distances`, `low`, `high`, `strength`, `gridStep`. On land, humidity is multiplied by `1 - strength * smoothstep(low, high, rise)`, where `rise` is the highest pre-river terrain upwind above the column's own; evaluated on a `gridStep` grid and blended bilinearly. |
| `axisWeights` | Weight per climate axis in the selection distance. |
| `steepSlope` | Slope above which dry and submerged palette blocks of every surface biome are rock (its `steepBlock`, or the stone filler). |

### Resolution

Biomes are stored **one id per 4×4×4 block cell**, sampled at the cell's centre block — 64 bytes per chunk instead of 4096. Climate is a low-frequency field, so a cell's blocks share a biome anyway. The visible consequence is that a surface palette changes in 4-block steps at a border; because borders follow irregular noise contours, this does not read as a grid.

The biome map is **derived, never saved**. It is recomputed from the seed whenever a chunk is generated or read back from disk, so changing any file here changes the world without touching the save format. Existing terrain in saved chunks keeps its blocks and will not match a retuned palette until those chunks are regenerated.

## Noise fields

Every noise field object in `assets/worldgen/*.json` (`noise.json`, `caves.json`, `shape_modifiers.json`) and the climate objects in `assets/biome_params.json` share one format. Keys left out keep the field's built-in default.

```json
{
  "kind": "gradient",
  "fractal": "fbm",
  "octaves": 5,
  "wavelength": 28000,
  "lacunarity": 2.0,
  "gain": 0.5,
  "warp": { "amplitude": 7000, "wavelength": 56000, "octaves": 3 }
}
```

| Field | Meaning |
|---|---|
| `kind` | `opensimplex2`, `opensimplex2s`, `perlin`, `value`, `cellular` (FastNoiseLite, float precision) or `gradient` (the engine's own 2D simplex, see below). |
| `fractal` | `none`, `fbm`, `ridged` or `pingpong`. `gradient` supports `fbm` and `ridged` (each octave `1 - 2|n|`); `none` means one octave, and `pingpong` reads as `fbm`. |
| `octaves` | Octave count (at most 16 for `gradient`). |
| `frequency` | Cycles per block of the first octave. |
| `wavelength` | Blocks per cycle of the first octave, a whole number. The same scale as `frequency` written the other way round. **Give one of the two.** If both are present, the loader logs an error and uses `wavelength`. A `gradient` field rounds every octave's wavelength to whole blocks (`1 / frequency` is rounded too). |
| `lacunarity` | Frequency multiplier per octave. |
| `gain` | Amplitude multiplier per octave. |
| `improveXZ` | Rotates 3D sampling so horizontal slices show no lattice alignment. |
| `warp` | Domain warp, optional; see below. |

### `warp`

Displaces the sampling position before the field is read. Off unless `amplitude` is non-zero.

| Field | Meaning |
|---|---|
| `amplitude` | Largest displacement, in blocks. |
| `frequency` / `wavelength` | Scale of the displacement noise; the same one-of-two rule as the field. |
| `octaves`, `lacunarity`, `gain` | Fractal settings of the displacement noise. |

FastNoiseLite kinds warp with FastNoiseLite's OpenSimplex2 gradient warp (progressive fractal above one octave). `gradient` fields warp with two independent fBm layers of their own and add the displacement to the in-cell fraction, never to the absolute coordinate.

### `gradient` kind

A 2D simplex noise written for the worldgen v2 macro fields (`src/core/noise_grad.h`):

- **Exact at any distance.** A position is an int64 block plus a double offset; every octave has an integer wavelength and a Pythagorean-triple rotation, and the simplex skew is rational, so the lattice cell is found by exact integer arithmetic. Values do not degrade at ±3e7 blocks, unlike the float FastNoiseLite kinds, which lose precision past about 1e6.
- **Analytic gradient.** `NoiseSampleGrad2D` returns the value and its derivative per block (through the warp as well), so coast distance, slope and river distance need no finite differences.
- **Bit-identical on every platform.** Basic IEEE double operations only: no libm transcendental functions and no floating-point contraction. The `--test-noise` self-test pins known answers bit for bit.
- 3D sampling reads the (X, Z) plane.

### Noise CDF tables

A CDF table maps a field's value to `u` in `[0, 1]` with a uniform distribution, so a threshold on `u` sets an exact area share (for example the ocean share) whatever the field's octaves, gain or warp. Build one offline from a file holding a single noise field object, or from one object of a file with `file.json#key`:

```powershell
build/MineGameServer.exe --noise-cdf path/to/field.json path/to/field_cdf.json
```

```powershell
cd build; ./MineGameServer.exe --noise-cdf "assets/worldgen/noise.json#continent" ../assets/worldgen/continent_cdf.json
```

The builder samples 64 seeds × 65536 positions within ±4e6 blocks. The output JSON holds:

| Field | Meaning |
|---|---|
| `format`, `version` | `"minegame-noise-cdf"`, `1`. |
| `sourceHash` | 16 hex digits identifying the field description (kind, fractal, octaves, wavelength or frequency, lacunarity, gain, `improveXZ`, warp; not the salt). |
| `source` | A readable copy of the field description. |
| `seeds`, `samplesPerSeed`, `bins` | The sampling, with `bins` = 256. |
| `quantiles` | 257 readable values: the value below which `i / 256` of all samples lie. |
| `quantileBits` | The same 257 values as IEEE-754 bit patterns (16 hex digits each). **Only these are loaded**, so a table is bit-identical on every platform. |

Loading a table for a field whose description hashes differently logs an error and fails. Rebuild the table after any change to the field.

## Continents

Land and sea come from two `gradient` fields in `noise.json` and the `continent` object of `assets/worldgen/terrain_shape.json`:

```json
"continent": {
  "oceanShare": 0.68,
  "cdf": "assets/worldgen/continent_cdf.json",
  "minGradient": 0.0001,
  "maxGradient": 0.00015,
  "coastClamp": 8000,
  "sizeCdf": "assets/worldgen/continent_size_cdf.json",
  "sizeAmplitude": 0.85,
  "channelCdf": "assets/worldgen/continent_channel_cdf.json",
  "channelDepth": 1.0,
  "channelWidth": 0.7
}
```

- The continent value is `v = n - channelDepth * bump(m / channelWidth) + sizeAmplitude * M`, where `n` is the `continent` field, `m` the `continentChannel` field, `M` the very slow `continentSize` field and `bump(x) = (1 - x^2)^2` for `|x| < 1`. The channels cut ocean along the zero lines of `m`, which keeps continents apart where `n` alone would join them; `M` makes some regions land-rich (supercontinent clusters) and others open ocean.
- The threshold `t` is solved at load from the three CDF tables so that `oceanShare` of the world lies below it. Rebuild a table after any change to its field. Regions drift from the world share on purpose, so the ocean share is judged on the atlas's 2M-block pass.
- The continent's signed coast distance in blocks is `(v - t) / clamp(|grad v|, minGradient, maxGradient)`, clamped to `±coastClamp`, positive on land. The ceiling keeps the estimate from collapsing where the warp folds the field (false shallow bands far offshore). It is evaluated exactly on a 32-block grid and blended bilinearly between grid nodes.
- The coast features of `coast.json` (below) then shape S per column. Every caller (shape, biomes, spawn, LOD, atlas) reads the result through `SampleCoastDistance`.

The spline coordinates are `coast` (S), the relief scalars `relief` (relief height in blocks, gullies included), `ruggedness` and `mountain` (both in `[0, 1]`), `ridge` (the eroder's ridge/gully sign in `[-1, 1]`, see `relief.json` below) and `weirdness`. `baseHeight` is the coast profile on `coast` (abyss, continental slope, shelf, shoreface, inland plains); the relief height is added to it, and the sum passes the relief's soft cap. `variation` (how far 3D noise moves the surface) stays at 2-6 blocks.

### `assets/worldgen/relief.json`

Land relief on top of the coast profile, with its noise fields (`reliefMacro`, `reliefBelt`, `reliefSegment`, `reliefMassif`, `reliefHills`, all `gradient` kind) in `noise.json`. A missing or rejected file leaves flat land.

- **Ruggedness G** in `[0, 1]`: mountain belts, the fold lines `1 - |reliefBelt|` of a slow warped field through `smoothstep(beltLow, beltHigh)` raised to the integer `beltPower` (a narrow core on wide foothill shoulders), cut into segments by `smoothstep(segmentLow, segmentHigh, reliefSegment)`; or a massif, `massifWeight * smoothstep(massifLow, massifHigh, reliefMassif)`, whichever is higher. Evaluated on a 64-block grid and blended bilinearly. Coastal ranges add `coastalBias` where S lies in `[coastalNear, coastalFar]`.
- **Relief macro r** = `x / sqrt(1 + x^2)` with `x = macroScale * reliefMacro`; its zero lines are the valley floors, and `mountainness = (r^2 + r^4) / 2` rises between them.
- Everything fades in with `smoothstep(0, landRamp, S)`, so open ocean gets no relief.

| Key | Meaning |
|---|---|
| `landRamp`, `macroScale` | See above. |
| `ruggedness` | `beltLow`, `beltHigh`, `beltPower`, `segmentLow`, `segmentHigh`, `massifLow`, `massifHigh`, `massifWeight`, `coastalBias`, `coastalNear`, `coastalFar`. |
| `heights` | Relief height = `G * (uplift + mountain * mountainness) + hills * (1 - mountainness)`, with the `reliefHills` amplitude running from `hillsLow` (G = 0) to `hillsHigh` (G = 1). Final land heights above `capStart` are compressed towards `capStart + capRange`. |
| `islands` | Hotspot-chain islands get a cone of `lift` times their own S, at most `maxLift` blocks. |
| `eroder` | Optional gully erosion with the slope-aligned eroder (`src/core/noise_eroder.h`): `maxPeriod` down to `minPeriod` (at least 16, the shape lattice limit), `amplitude` of the coarsest octave, `gain`, `flatK`, `cosDamping`, `feedback`, `jitter`. Its delta is multiplied by G * mountainness and skipped where that is at or below `minMask`; its host slope is the relief's analytic gradient. Biome axes use the relief before erosion. |

Landform modifiers in `assets/worldgen/shape_modifiers.json` may declare `ruggedness` and `ridge` ranges (`[min, max]` or `[min, max, fade]`) next to the biome climate axes (`temperature`, `humidity`, `variant`, `elevation`, `coast`, `mountain`, `water`), read from the same coordinates as the splines: spires stand only on eroder ridges (`ridge`), dunes only on plains (`ruggedness`).

### `assets/worldgen/rivers.json`

Rivers on a drainage network of coarse cells (`src/world/rivers.c`), with their meander fields (`riverMeanderX`, the swing along each link, and `riverMeanderZ`, the bank roughening and the bed pattern, both `gradient` kind) in `noise.json`. A missing or rejected file leaves the world without rivers.

- **Nodes**: one per `cellSize` cell, at whichever of `candidates` jittered lattice columns (inside the central `jitter` share of the cell) lies on the lowest pre-river terrain among the `baseCandidates` nearest a relief valley line (lowest \|relief macro\|). The node keeps that terrain height and its coast distance S.
- **Flow**: a land node drains to the 8-neighbour with the lowest potential `height + lambda * S` below its own. A node with none is a sink: a minimax flood over the cells within `sinkReach` of it finds the lowest pass to a lower node (or the sea), and the nodes on that path flow along it (the lowest sink wins where paths cross). A sink with no lower node in reach is endorheic.
- **Order**: the number of nodes draining through a node, capped at `accumulationCap`; a node starts a river at `sourceAccumulation`. Width runs from `width.source` to `width.mouth` and depth from `depth.source` to `depth.mouth` with log2 of the accumulation over log2 of the cap; widths grow by up to `estuaryGain` within `estuaryReach` blocks of the coast.
- **Level**: W(node) = max(W(downstream), floor(floor - `drop`)), the sea level at the sea. The floor is the node's terrain, or on a sink's path its terrain cut towards the sink's height by up to `gorgeDepth` blocks. Along a link the level falls in evenly spaced whole-block steps, one per block of fall where the curve is long enough, never closer than `stepSpacing` blocks (steeper links take taller steps); on a link into the sea the fall ends at the coast, found every `shoreSample` blocks.
- **Route**: the straight link is halved `route.levels` times; every new point is the lowest pre-river terrain among `route.candidates` points across the middle of its span, up to `route.spread` of the span aside (sea points only on links into the sea). `route.smoothing` Chaikin passes turn the points into the curve the channel follows. The route depends only on the two nodes and the seed.
- **Meanders**: the centreline swings aside of the curve by up to `meander.base + meander.perWidth * width` blocks (none at the link's ends), with a wavelength of `meander.wavelengthPerAmplitude` times that amplitude, so larger rivers swing wider and slower at the same slope; `meander.bankWarp` roughens the banks.

| Key | Meaning |
|---|---|
| `banks` | Valley sides rise from 1 block above the water with `slope` blocks per block, steepening where the cut would reach farther than `reach` blocks (the canyon cap). Lattice columns within 2 lattice steps of a higher channel level stand above it: dry banks by `margin` blocks, channel columns (a cascade's sill) by `sillMargin`. The 3D noise variation fades in from `variationNear` to `variationFar` blocks beyond the channel edge; a column within `nearReach` blocks of an edge checks for higher levels nearby. |
| `lakes` | Sink lakes: a resolved sink's basin (the nodes its flood reaches below the pour point) fills to the pour point node's terrain minus 1, or to 1 below the lowest pre-river terrain on the edge between the basin's columns and the other nodes' (sampled every `pourSample` blocks along each bisector) plus a natural dam of at most `pourDam` blocks when that is lower, unless the basin holds more than `maxNodes` nodes or would be deeper than `maxDepth` (then its path cuts a gorge as before); no lake shallower than `minDepth` or less than `minAboveSea` over the sea. A node takes the highest lake holding it as a lower bound of its level, so inflows end at the surface and the outflow starts at the pour point. A column belongs to the lake of its nearest node among the 3x3 cells around it where its ground (landforms included, before rivers) lies below the level; around the shore its distance to the edge (which fades the terrain variation and drives the bank rule) is its height above or below the level over the terrain's slope, at most `shoreRun` blocks per block of height. The outflow leaves through the lowest point of the edge between the path's last basin node and the next node: that point is the middle route point of their link. |
| `ponds` | Placed ponds, apart from the river network: one chance in `chance` per `cell` grid cell, radius `radiusMin`..`radiusMax` at the lowest of `candidates` points, level one block under the lowest of 16 rim points; skipped where the rim varies more than `maxRimRange`, the level lies less than `minAboveSea` over the sea, or a river or sink lake lies within the radius plus `clearance`. The bowl is carved `depth` blocks deep and banked like a channel. |
| `bed` | Channel and lake bed surface (only under the water): sand within `sandReach` blocks of the coast or where the bed pattern is below `sandBelow`, clay above `clayAbove`, gravel elsewhere. |

The shape carves the channel and its valley after the landform modifiers, takes the channel's level as the column's water level, and opens no caves within a valley above its level minus 128 blocks. Far LOD water voxels carry the surface drop of a river (see `src/world/lod/lod_voxel.h`), so their surfaces sit between voxel lines like the sea's.

### `assets/worldgen/coast.json`

Coast features, all in blocks of S, with their noise fields (`coastDetail`, `coastFjord`, `coastFjordMask`, `islandDeep`, `islandArchipelago`, all `gradient` kind) in `noise.json`. A missing or rejected file leaves plain coasts and no islands.

| Key | Meaning |
|---|---|
| `detail` | `amplitude`: largest shift of S by `coastDetail`; `band`: half-width of the band around S = 0 it applies in (bays, peninsulas). |
| `fjords` | `depth`: how far inland an inlet cuts along the ridged `coastFjord` lines (raised to the integer `sharpness`); `band` on land and `seaBand` at sea; only where `coastFjordMask` exceeds `maskThreshold` (fully `maskFade` above it). |
| `deepIslands`, `archipelago` | Islands from a noise field: S = (n - `threshold`) / \|grad n\| inside the shore, times `flank` outside it. Active where the continent's S lies below `gateNone` (fully below `gateFull`) and, with `outerNone`/`outerFull`, above an outer band. |
| `hotspots` | One chance (`chance`) per `cell` grid cell of a chain of `minCount`..`maxCount` islands `spacing` apart, shore radius shrinking from `maxRadius` to `minRadius`, profile `peakFraction * r * ((1 - d)^2 - 0.25) / 0.75` with `d` = distance / 2r, shores moved by up to `wobble` of the radius, `flank` outside the shore, gated like the noise islands. A chain must fit within one cell. |

S becomes the highest of the continent's (with detail and fjords) and the islands' values, so islands get beaches, flanks and land biomes like any coast.

### `assets/worldgen/surface.json`

Surface rules for the palette blocks of every biome outside the `underground` family, from the lattice (slope of the bilinear Base, eroder ridge sign, mountainness), the biome cell's climate and the block's own slope and height. The chunks, the far LOD and the tools apply the same rules. A missing or rejected file keeps the per-biome palette. In order, for a palette block `depth` blocks under a surface at height `y`:

1. Steeper than `steepSlope`: rock, unless snow holds there as in a couloir (below).
2. Surface at or below the water level + 1: the biome's underwater block or river bed, as before.
3. Soil depth `D = floor(subsurfaceDepth + 1 - jitter * u - mountain * m - slope * s^2 * max(0, 1 + ridge * r))`, clamped to `[0, subsurfaceDepth]`, with `u` a column dither, `m` the mountainness, `s` the steeper of the lattice and block slopes and `r` the ridge sign. Where the biome has a subsurface, `D` stays at least 1 while `s` is below the soil floor slope `floorLowland + (floorSlope - floorLowland) * M`, with `M` the mountain context (below). Blocks at `depth >= D` are rock.
4. At the surface: snow, then the shore, then bare rock where `D = 0`, then a patch block, then `surfaceBlock`.

| Key | Meaning |
|---|---|
| `snowBlock`, `shoreSlopeBlock`, `bankBlock` | The snow block, the shore block on slopes, and the bank block of rivers and lakes without a bed. |
| `soil` | `jitter`, `mountain`, `slope`, `ridge`: the soil depth terms above. `floorSlope`, `floorLowland`: the slope below which the ground keeps one block of soil, on the mountains and off them, so lowland hills stay covered up to `floorLowland` and only alpine ground shows bare rock from `floorSlope`. |
| `mountain` | The mountain context `M = smoothstep(start, full, m)` of the mountainness `m`: 0 off the mountains, 1 on them. In the snow rule a biome's `snowMountain` is its floor: `M = max(M, snowMountain)`. |
| `snow` | Snow where `margin + M * relief - fade * warmth > 0` and `s < maxSlope`, with `margin = line + mountainLine * M - T`, `relief = hollow * h + gully * max(0, -r) + dither * (2u - 1)`, `warmth = ridge * max(0, r) + slope * max(0, s - slopeStart)` and `fade = 1 - (1 - coreKeep) * smoothstep(0, core, margin)`. Off the mountains the snow follows the temperature alone; on them the line rises by `mountainLine`, gullies, hollows and the dither move it, and ridges and slopes bare the ground in full at the line and by `coreKeep` of that from `core` inside it. `T` is the biome cell's temperature moved by the lapse from the cell's elevation to `y`, `h` the depth of the surface below the lattice Base (clamped to `hollowMax`). On steep ground snow holds below slope `couloirSlope` in hollows at least `steepHollow` deep. |
| `shore` | Sea shores: within `coast` blocks of the coast and `low`..`high` (dithered) blocks above the sea, the biome's underwater block, or `shoreSlopeBlock` from slope `slope`. River and lake banks: up to `bankLow`..`bankHigh` above their water, gentler than `slope`, the river bed or `bankBlock`. |
| `patchNoise` | Noise field of the patches, any kind (two decorrelated samples, A and B; `opensimplex2` costs half of `gradient` per lattice corner). A biome's first patch takes the high tail of A, the second the low tail of A, the third the high tail of B; each threshold comes from the field's measured distribution, so `coverage` is the area share. |
| `patchDither` | Per-column dither of the patch edges, in noise units. |
| `mixNoise` | Noise field of the mixed patches, any kind (two decorrelated samples sampled at every column, not on the lattice), remapped through its measured value distribution to uniform values: a column lies in a mixed patch where the first exceeds `1 - coverage`, and the second picks its block by cumulative weight. |
| `foliage` | Forest patches. `noise` is the foliage field, remapped through its measured value distribution to a uniform `F` in `[0, 1]`, so a biome's `forestShare` is an area share. A candidate column is forest where `F - mountain * m` (`m` the mountainness) lies above `1 - forestShare`, blended over `ramp`: its tree density runs from the biome's `clearingDensity` to its `forestDensity` across that edge. Trees thin out from `slopeFade` times the biome's `treeMaxSlope` to none at that slope, on the steeper of the lattice and the block slope. `edge` is the half width, in units of `F`, of the edge zone between the clearing and forest zones of the biomes' `floraZones`. |
| `treeline` | The treeline's own mountain context, `smoothstep(start, full, m)`: there no tree stands on snow, and below the mountain snow line the trees thin out over `margin` of temperature. Off the mountains a snowy forest keeps its trees. |

## Block ids and texture limits

A block's `"id"` is its registry slot, `0`–`4095`, and is stored as a 16-bit value in chunks, saves and network packets. Ids must be unique: a file whose id is already taken is rejected with an error naming the block that holds it, and the first block keeps the slot. Saves store raw ids, so changing a block's id changes what existing worlds contain.

Up to **4096 distinct texture names** can be registered across all blocks (12 bits in the packed vertex). The renderer also checks the driver's `GL_MAX_ARRAY_TEXTURE_LAYERS` at startup and logs a warning when more textures are registered than the GPU can hold. A texture that resolves from no source is drawn as a magenta checkerboard and counted; scripted runs report the count as `render.missingBlockTextures`, and the regression suite requires it to be `0`.

The bundled catalog uses fixed id ranges per family, so related blocks sit together in the inventory and new blocks have room to grow:

| Ids | Family |
|---|---|
| `0`–`11` | the original blocks (air, grass, dirt, stone, sand, water, glass, oak leaves, oak log, dandelion, poppy, short grass) |
| `100`–`199` | stone, bricks and stone-like blocks |
| `200`–`299` | ores, minerals, metal and raw blocks |
| `300`–`399` | woods: logs, wood, stripped variants, planks, bamboo, nether stems |
| `400`–`499` | colored: wool, concrete, concrete powder, terracotta, stained glass |
| `500`–`599` | natural and miscellaneous cubes, leaves |
| `600`–`699` | cross plants |

`"name"` is the block's reference key: biome palettes, flora sets and prefab palettes resolve blocks by it, so it should not change once used. The optional `"displayName"` (up to 47 characters) is the label shown in the inventory tooltip, falling back to `"name"`:

```json
{
  "id": 8,
  "name": "Oak",
  "displayName": "Oak Log",
  "category": "building",
  "texTop": "oak_log_top",
  "texBottom": "oak_log_top",
  "texSide": "oak_log"
}
```

## Creative inventory category

The optional `"category"` property picks the creative inventory tab a block is listed under:

| Value | Tab |
|---|---|
| `"building"`, absent, or unrecognized | Building Blocks |
| `"colored"` | Colored Blocks |
| `"natural"` | Natural Blocks |
| `"none"` | no tab (air, water) |

Within a tab, blocks are listed in ascending id order, so grouping related blocks in id ranges also groups them on screen. `"none"` only hides a block from the tabs: a hidden block that is already in the hotbar (the default water slot) stays there when the hotbar is edited.

## Block tint

Blocks opt into biome colouring with an optional `"tint"` property in `assets/blocks/*.json`:

```json
{
  "id": 1,
  "name": "Grass",
  "texTop": 0,
  "texBottom": 2,
  "texSide": 3,
  "tint": "grass",
  "isTransparent": false
}
```

| Value | Palette used | Faces affected |
|---|---|---|
| `"grass"` | the biome's `grassTint` | top and sides (not the bottom) |
| `"foliage"` | the biome's `foliageTint` | all six faces |
| `"#RRGGBB"` | that fixed colour, the same in every biome (spruce leaves use `#619961`, birch `#80A755`) | all six faces |
| `"none"`, absent, unrecognized, or a malformed colour | none | none — the texture keeps its own colours |

A tinted block's texture should be authored **grayscale** where it is meant to take colour, since the tint is a multiply: grey × green reads as green, but brown × green reads as mud.

Tint travels in the RGB of the per-vertex colour channel, with ambient occlusion in that channel's alpha. The two are kept separate rather than pre-multiplied, because the tint applies per texel and AO per face. No extra vertex attribute is involved.

## Side overlay

A block may declare `"texSideOverlay"`, naming a second atlas tile composited over its **side** faces:

```json
{
  "id": 1,
  "name": "Grass",
  "texTop": 0,
  "texBottom": 2,
  "texSide": 3,
  "texSideOverlay": 180,
  "tint": "grass",
  "isTransparent": false
}
```

Where a face names an overlay, the shader composites it over the base by the overlay's alpha and tints **only the overlay** — the base texture is never tinted. Where a face names none, the tint applies to the whole texel.

That distinction is the point. The grass side tile mixes a grass fringe with dirt, and the dirt carries small grey debris specks. No colour test can separate the fringe from the debris; both are grey. The overlay's alpha says which pixels are grass, so the fringe takes the biome colour and the debris stays as drawn.

Blocks whose whole texture is tintable — grass top, leaves — declare no overlay. Untinted blocks declare none either, and their white tint makes the multiply a no-op however grey their texture is (stone included).

Overlays are addressed through a slot table rather than a full layer index per vertex: each distinct `texSideOverlay` texture takes one of **15 slots**, the packed vertex carries the 4-bit slot, and the shader maps it to the texture layer through a uniform array. Blocks sharing an overlay texture share its slot. A 16th distinct overlay is dropped with a warning and the block loads without it. The cost is no extra vertex data — only one extra texture fetch on the faces that have an overlay.

Inside a biome, a tinted block renders the palette's declared colour exactly. Across a border the tint is interpolated over about four blocks. Only the transition band splits merged faces; measured cost is about **+0.7% vertices**.

## Cross-billboard blocks

A block may declare `"render": "cross"` to be meshed as two intersecting diagonal quads (an X seen from above) instead of a cube. This is the shape flora and other thin decorations use:

```json
{
  "id": 11,
  "name": "TallGrass",
  "texTop": 95,
  "texBottom": 95,
  "texSide": 95,
  "isTransparent": true,
  "render": "cross"
}
```

| Value | Geometry |
|---|---|
| `"cube"`, absent, or unrecognized | Normal six-faced box. |
| `"cross"` | Two intersecting diagonal quads, drawn double-sided. |

A cross block's sprite comes from its `texTop` tile; `texBottom`/`texSide` are ignored by the cross geometry but should still be set. Its texture is an **alpha cutout** — the fragment shader discards texels below ~10% alpha, so the background must be transparent, and the block should declare `"isTransparent": true`.

A `render: "cross"` block is forced **non-solid** and **non-occluding**: it never culls the faces of neighboring blocks, is skipped by greedy meshing, and casts no ambient occlusion, so grass never punches a hole in the ground under or beside it. It is drawn in the opaque pass (with depth writes) rather than the translucent one, which is what keeps distant flora from drawing over nearer geometry. A cross block may still declare a `"tint"` and takes the biome colour like any other tinted block.

### Submerged blocks

`"submerged": true` makes the block's cell also hold water (the `Water` block; without one loaded the key is dropped with an error). The mesher, the sky light and the far LOD treat the cell as that water, so water faces against it cull as against water and the plant's cross is drawn inside it; breaking the block leaves the water, and the block can only be placed into water. Corals and coral fans use it.

### Blocks without ambient occlusion

`"ambientOcclusion": false` (default `true`) draws the block's own faces with no ambient occlusion and no corner flip, so neighbouring faces of the block merge into larger quads instead of breaking up wherever their corner shading differs. The block still darkens the faces of blocks next to it. Every leaves block sets it: a crown exposes most of its leaf faces to air, and without it nine in ten of them stay single-block quads. It applies to chunk meshes and far LOD sections alike.

## Debugging

`/biome` reports the resolved biome at the player's position along with every climate axis that produced it (`T H V Elev Coast M Water D`). It is the intended way to tune ranges: read the real values at a spot, then set ranges that actually contain them.
