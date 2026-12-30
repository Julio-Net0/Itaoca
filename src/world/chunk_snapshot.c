#include "world/chunk_snapshot.h"

#include "world/sky_light.h"
#include "world/world.h"

#ifdef ITAOCA_SNAPSHOT_VERIFY
#include "core/log.h"
#endif

#include <stddef.h>
#include <string.h>

// CHUNK_SIZE is a power of two, so masking gives the chunk-local coordinate for
// the margin values too: -1 masks to CHUNK_SIZE-1 (the neighbour's last row) and
// CHUNK_SIZE masks to 0 (its first).
#define CHUNK_INDEX_MASK (CHUNK_SIZE - 1)
#define BIOME_INDEX_MASK (BIOME_CELLS_PER_CHUNK - 1)

// -1 selects the low neighbour, 0..CHUNK_SIZE-1 the chunk itself, CHUNK_SIZE the
// high one.
static int NeighbourSlot(int Local) {
  if (Local < 0) {
    return 0;
  }
  if (Local >= CHUNK_SIZE) {
    return 2;
  }
  return 1;
}

static BlockID SampleCell(const Chunk *Source, int Ix, int Iy, int Iz) {
  // Absent neighbour stores air, which is what GetBlockIDFromWorld returns for
  // an unloaded chunk.
  return (Source != NULL) ? ChunkGetLocal(Source, Ix, Iy, Iz) : 0;
}

// One Z row of a chunk: a single copy from a dense buffer, a palette decode of
// CHUNK_SIZE / 2 sequential bytes from a packed one, a broadcast of the id for
// a uniform chunk.
static void CopyRow(BlockID *Out, const Chunk *Source, int Ix, int Iy) {
  if (Source != NULL && Source->Blocks != NULL) {
    memcpy(Out, &(*Source->Blocks)[Ix][Iy][0], CHUNK_SIZE * sizeof(BlockID));
    return;
  }
  if (Source != NULL && Source->Packed != NULL) {
    const uint8_t *Row = Source->Packed->Indices[Ix][Iy];
    const BlockID *Palette = Source->Packed->Palette;
    for (size_t Byte = 0; Byte < (size_t)CHUNK_SIZE / PACKED_CELLS_PER_BYTE;
         Byte++) {
      unsigned Value = Row[Byte];
      Out[Byte * 2] = Palette[Value & PACKED_INDEX_MASK];
      Out[(Byte * 2) + 1] = Palette[Value >> PACKED_INDEX_BITS];
    }
    return;
  }
  BlockID Id = (Source != NULL) ? Source->UniformBlockId : 0;
  for (int Iz = 0; Iz < CHUNK_SIZE; Iz++) {
    Out[Iz] = Id;
  }
}

// Stands in for an absent neighbour the load left out as rock: below the
// terrain band, the column is stone (caves aside), and reading it as air would
// put faces on every band's floor and on every step between columns' bands.
// Uniform storage only; the snapshot never reads its flags.
static const Chunk *UnloadedRockChunk(void) {
  static Chunk Rock;
  Rock.IsUniform = true;
  Rock.UniformBlockId = TerrainStoneBlockId();
  return &Rock;
}

// Stands in for a neighbour whose light is unknown: present but not lit yet,
// or absent outside a column's rock. Read as open sky, as GetSkyLightFromWorld
// reads it.
static const Chunk *UnlitLightChunk(void) {
  static Chunk Unlit;
  Unlit.UniformSkyLight = SKY_LIGHT_FULL;
  return &Unlit;
}

static unsigned SampleLight(const Chunk *Source, int Ix, int Iy, int Iz) {
  return ChunkGetSkyLight(Source, Ix, Iy, Iz);
}

// One Z row of a chunk's light: a broadcast for a uniform chunk, a decode of
// CHUNK_SIZE / 2 sequential bytes otherwise.
static void CopyLightRow(uint8_t *Out, const Chunk *Source, int Ix, int Iy) {
  const uint8_t *Light = Source->SkyLight;
  if (Light == (const uint8_t *)0) {
    memset(Out, Source->UniformSkyLight, CHUNK_SIZE);
    return;
  }
  const uint8_t *Row = Light + (ChunkCellIndex(Ix, Iy, 0) >> 1U);
  for (size_t Byte = 0; Byte < (size_t)CHUNK_SIZE / 2; Byte++) {
    unsigned Pair = Row[Byte];
    Out[Byte * 2] = (uint8_t)(Pair & CHUNK_SKY_LIGHT_MASK);
    Out[(Byte * 2) + 1] = (uint8_t)(Pair >> CHUNK_SKY_LIGHT_BITS);
  }
}

static int BiomeNeighbourSlot(int Local) {
  if (Local < 0) {
    return 0;
  }
  if (Local >= BIOME_CELLS_PER_CHUNK) {
    return 2;
  }
  return 1;
}

void CaptureChunkSnapshot(World *WorldVal, const Chunk *ChunkVal,
                          ChunkSnapshot *Out) {
  if (WorldVal == NULL || ChunkVal == NULL || Out == NULL) {
    return;
  }

  Out->ChunkX = ChunkVal->ChunkX;
  Out->ChunkY = ChunkVal->ChunkY;
  Out->ChunkZ = ChunkVal->ChunkZ;
  Out->SolidBlockCount = ChunkVal->SolidBlockCount;
  Out->RockFaces = WorldUnloadedRockFaces(WorldVal, ChunkVal->ChunkX,
                                          ChunkVal->ChunkY, ChunkVal->ChunkZ);

  // An all-air chunk produces no geometry of its own, so unless unloaded rock
  // borders it nothing around it is gathered.
  if (ChunkVal->IsUniform && ChunkVal->UniformBlockId == BLOCK_ID_AIR &&
      Out->RockFaces == 0) {
    memset(Out->Blocks, 0, sizeof(Out->Blocks));
    memset(Out->BiomeCells, 0, sizeof(Out->BiomeCells));
    memset(Out->BiomeCellPresent, 0, sizeof(Out->BiomeCellPresent));
    memset(Out->BlendTint, 0, sizeof(Out->BlendTint));
    memset(Out->SkyLight, SKY_LIGHT_FULL, sizeof(Out->SkyLight));
    return;
  }

  // Resolve the 3x3x3 chunk neighbourhood once. The ambient-occlusion offsets
  // reach diagonally past edges and corners, so the diagonal chunks are needed
  // and not just the six sharing a face. Twenty-seven map lookups here replace
  // one per sampled cell.
  const Chunk *Neighbourhood[3][3][3];
  // A neighbour still generating is read as unloaded, as GetBlockIDFromWorld
  // reads it: its worker may still swap the block storage underneath.
  const Chunk *BlockSources[3][3][3];
  // Light comes only from lit chunks; the rest read as GetSkyLightFromWorld
  // reads them.
  const Chunk *LightSources[3][3][3];
  for (int Dx = -1; Dx <= 1; Dx++) {
    for (int Dy = -1; Dy <= 1; Dy++) {
      for (int Dz = -1; Dz <= 1; Dz++) {
        int X = ChunkVal->ChunkX + Dx;
        int Y = ChunkVal->ChunkY + Dy;
        int Z = ChunkVal->ChunkZ + Dz;
        const Chunk *Neighbour = GetChunkFromWorld(WorldVal, X, Y, Z);
        Neighbourhood[Dx + 1][Dy + 1][Dz + 1] = Neighbour;
        const Chunk *Source =
            (Neighbour != NULL && Neighbour->IsGenerated) ? Neighbour : NULL;
        const Chunk *LightSource = UnlitLightChunk();
        if (Neighbour != NULL && Neighbour->SkyLightReady) {
          LightSource = Neighbour;
        }
        if (Neighbour == NULL && WorldIsUnloadedRock(WorldVal, X, Y, Z)) {
          Source = UnloadedRockChunk();
          LightSource = Source;
        }
        BlockSources[Dx + 1][Dy + 1][Dz + 1] = Source;
        LightSources[Dx + 1][Dy + 1][Dz + 1] = LightSource;
      }
    }
  }

  // Each (X, Y) row spans three chunks along Z: one margin cell from each Z
  // neighbour and the CHUNK_SIZE cells between them from the middle chunk.
  for (int LocalX = -1; LocalX <= CHUNK_SIZE; LocalX++) {
    int Sx = NeighbourSlot(LocalX);
    int Ix = LocalX & CHUNK_INDEX_MASK;
    for (int LocalY = -1; LocalY <= CHUNK_SIZE; LocalY++) {
      int Sy = NeighbourSlot(LocalY);
      int Iy = LocalY & CHUNK_INDEX_MASK;
      BlockID *Row = Out->Blocks[LocalX + 1][LocalY + 1];
      Row[0] = SampleCell(BlockSources[Sx][Sy][0], Ix, Iy, CHUNK_SIZE - 1);
      CopyRow(&Row[1], BlockSources[Sx][Sy][1], Ix, Iy);
      Row[CHUNK_SIZE + 1] = SampleCell(BlockSources[Sx][Sy][2], Ix, Iy, 0);

      uint8_t *LightRow = Out->SkyLight[LocalX + 1][LocalY + 1];
      LightRow[0] = (uint8_t)SampleLight(LightSources[Sx][Sy][0], Ix, Iy,
                                         CHUNK_SIZE - 1);
      CopyLightRow(&LightRow[1], LightSources[Sx][Sy][1], Ix, Iy);
      LightRow[CHUNK_SIZE + 1] =
          (uint8_t)SampleLight(LightSources[Sx][Sy][2], Ix, Iy, 0);
    }
  }

  int BaseCellX =
      (ChunkVal->ChunkX * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN;
  int BaseCellY = ChunkVal->ChunkY * BIOME_CELLS_PER_CHUNK;
  int BaseCellZ =
      (ChunkVal->ChunkZ * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN;

  for (int Ox = 0; Ox < SNAPSHOT_BIOME_SPAN_XZ; Ox++) {
    int LocalCellX = (BaseCellX + Ox) - (ChunkVal->ChunkX * BIOME_CELLS_PER_CHUNK);
    int Sx = BiomeNeighbourSlot(LocalCellX);
    int Ix = LocalCellX & BIOME_INDEX_MASK;
    for (int Oy = 0; Oy < SNAPSHOT_BIOME_SPAN_Y; Oy++) {
      int LocalCellY = (BaseCellY + Oy) - (ChunkVal->ChunkY * BIOME_CELLS_PER_CHUNK);
      int Sy = BiomeNeighbourSlot(LocalCellY);
      int Iy = LocalCellY & BIOME_INDEX_MASK;
      for (int Oz = 0; Oz < SNAPSHOT_BIOME_SPAN_XZ; Oz++) {
        int LocalCellZ =
            (BaseCellZ + Oz) - (ChunkVal->ChunkZ * BIOME_CELLS_PER_CHUNK);
        int Sz = BiomeNeighbourSlot(LocalCellZ);
        const Chunk *Source = Neighbourhood[Sx][Sy][Sz];

        if (Source != NULL) {
          Out->BiomeCells[Ox][Oy][Oz] =
              Source->BiomeMap[Ix][Iy][LocalCellZ & BIOME_INDEX_MASK];
          Out->BiomeCellPresent[Ox][Oy][Oz] = 1;
        } else {
          Out->BiomeCells[Ox][Oy][Oz] = 0;
          Out->BiomeCellPresent[Ox][Oy][Oz] = 0;
        }
      }
    }
  }
}

// The nearest snapshot index of the chunk's own cells.
static int ClampOwnCell(int Index) {
  const int LOW = SNAPSHOT_BIOME_MARGIN;
  const int HIGH = SNAPSHOT_BIOME_MARGIN + BIOME_CELLS_PER_CHUNK - 1;
  if (Index < LOW) {
    return LOW;
  }
  return (Index > HIGH) ? HIGH : Index;
}

// The biome a blend reads at snapshot cell (Ox, Oy, Oz): its own, or, where
// its chunk was not loaded, the nearest of the chunk's own cells.
static unsigned char BlendCellBiome(const ChunkSnapshot *Snap, int Ox, int Oy,
                                    int Oz) {
  if (Snap->BiomeCellPresent[Ox][Oy][Oz] != 0) {
    return Snap->BiomeCells[Ox][Oy][Oz];
  }
  return Snap->BiomeCells[ClampOwnCell(Ox)][Oy][ClampOwnCell(Oz)];
}

void SnapshotBlendTints(ChunkSnapshot *Snap) {
  unsigned char Ids[SNAPSHOT_BIOME_SPAN_XZ * SNAPSHOT_BIOME_SPAN_XZ];
  Color8 Blended[SNAPSHOT_TINT_SPAN_XZ * SNAPSHOT_TINT_SPAN_XZ];
  for (int Oy = 0; Oy < SNAPSHOT_BIOME_SPAN_Y; Oy++) {
    for (int Ox = 0; Ox < SNAPSHOT_BIOME_SPAN_XZ; Ox++) {
      for (int Oz = 0; Oz < SNAPSHOT_BIOME_SPAN_XZ; Oz++) {
        Ids[(Ox * SNAPSHOT_BIOME_SPAN_XZ) + Oz] =
            BlendCellBiome(Snap, Ox, Oy, Oz);
      }
    }
    for (int Source = 0; Source < SNAPSHOT_TINT_SOURCES; Source++) {
      BlendBiomeTints(Ids, SNAPSHOT_BIOME_SPAN_XZ, SNAPSHOT_BIOME_SPAN_XZ,
                      (TintSource)(TINT_GRASS + Source), Blended);
      for (int Tx = 0; Tx < SNAPSHOT_TINT_SPAN_XZ; Tx++) {
        for (int Tz = 0; Tz < SNAPSHOT_TINT_SPAN_XZ; Tz++) {
          Snap->BlendTint[Source][Tx][Oy][Tz] =
              Blended[(Tx * SNAPSHOT_TINT_SPAN_XZ) + Tz];
        }
      }
    }
  }
}

BlockID SnapshotBlockAt(const ChunkSnapshot *Snap, int LocalX, int LocalY,
                        int LocalZ) {
  if (LocalX < -1 || LocalX > CHUNK_SIZE || LocalY < -1 || LocalY > CHUNK_SIZE ||
      LocalZ < -1 || LocalZ > CHUNK_SIZE) {
    return 0;
  }
  return Snap->Blocks[LocalX + 1][LocalY + 1][LocalZ + 1];
}

unsigned SnapshotSkyLightAt(const ChunkSnapshot *Snap, int LocalX, int LocalY,
                            int LocalZ) {
  if (LocalX < -1 || LocalX > CHUNK_SIZE || LocalY < -1 || LocalY > CHUNK_SIZE ||
      LocalZ < -1 || LocalZ > CHUNK_SIZE) {
    return SKY_LIGHT_FULL;
  }
  return Snap->SkyLight[LocalX + 1][LocalY + 1][LocalZ + 1];
}

// Mirrors GetChunkBiomeAtLocal, including its clamp: the caller passes block
// coordinates that the AO and tint paths may push one past the chunk.
unsigned char SnapshotLocalBiome(const ChunkSnapshot *Snap, int LocalX,
                                 int LocalY, int LocalZ) {
  int CellX = LocalX / BIOME_CELL_SIZE;
  int CellY = LocalY / BIOME_CELL_SIZE;
  int CellZ = LocalZ / BIOME_CELL_SIZE;

  if (CellX < 0) { CellX = 0; }
  if (CellX >= BIOME_CELLS_PER_CHUNK) { CellX = BIOME_CELLS_PER_CHUNK - 1; }
  if (CellY < 0) { CellY = 0; }
  if (CellY >= BIOME_CELLS_PER_CHUNK) { CellY = BIOME_CELLS_PER_CHUNK - 1; }
  if (CellZ < 0) { CellZ = 0; }
  if (CellZ >= BIOME_CELLS_PER_CHUNK) { CellZ = BIOME_CELLS_PER_CHUNK - 1; }

  // The chunk's own cells sit SNAPSHOT_BIOME_MARGIN in from the snapshot
  // origin on X and Z.
  return Snap->BiomeCells[CellX + SNAPSHOT_BIOME_MARGIN][CellY]
                         [CellZ + SNAPSHOT_BIOME_MARGIN];
}

#ifdef ITAOCA_SNAPSHOT_VERIFY

// Biome id of an absolute cell, returning Fallback where the owning chunk was
// not loaded — matching GetBiomeCellFromWorld.
static unsigned char SnapshotBiomeCell(const ChunkSnapshot *Snap, int CellX,
                                       int CellY, int CellZ,
                                       unsigned char Fallback) {
  int Ox = CellX -
           ((Snap->ChunkX * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN);
  int Oy = CellY - (Snap->ChunkY * BIOME_CELLS_PER_CHUNK);
  int Oz = CellZ -
           ((Snap->ChunkZ * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN);

  if (Ox < 0 || Ox >= SNAPSHOT_BIOME_SPAN_XZ || Oy < 0 ||
      Oy >= SNAPSHOT_BIOME_SPAN_Y || Oz < 0 || Oz >= SNAPSHOT_BIOME_SPAN_XZ) {
    return Fallback;
  }
  if (Snap->BiomeCellPresent[Ox][Oy][Oz] == 0) {
    return Fallback;
  }
  return Snap->BiomeCells[Ox][Oy][Oz];
}

enum {
  VERIFY_MAX_REPORTED = 8
};

int VerifyChunkSnapshot(World *WorldVal, const Chunk *ChunkVal,
                        const ChunkSnapshot *Snap) {
  int Mismatches = 0;

  // Every block the snapshot holds, against what the mesher's old reader would
  // have resolved for the same chunk-local coordinate.
  for (int LocalX = -1; LocalX <= CHUNK_SIZE; LocalX++) {
    for (int LocalY = -1; LocalY <= CHUNK_SIZE; LocalY++) {
      for (int LocalZ = -1; LocalZ <= CHUNK_SIZE; LocalZ++) {
        BlockID FromSnapshot = SnapshotBlockAt(Snap, LocalX, LocalY, LocalZ);

        BlockID FromWorld;
        if (LocalX >= 0 && LocalX < CHUNK_SIZE && LocalY >= 0 &&
            LocalY < CHUNK_SIZE && LocalZ >= 0 && LocalZ < CHUNK_SIZE) {
          FromWorld = ChunkGetLocal(ChunkVal, LocalX, LocalY, LocalZ);
        } else {
          int Gx = (ChunkVal->ChunkX * CHUNK_SIZE) + LocalX;
          int Gy = (ChunkVal->ChunkY * CHUNK_SIZE) + LocalY;
          int Gz = (ChunkVal->ChunkZ * CHUNK_SIZE) + LocalZ;
          FromWorld = (BlockID)GetBlockIDFromWorld(
              WorldVal, (Vec3){(float)Gx, (float)Gy, (float)Gz});
        }

        if (FromSnapshot != FromWorld) {
          if (Mismatches < VERIFY_MAX_REPORTED) {
            LogError("SNAPSHOT: block (%d,%d,%d) local (%d,%d,%d): snapshot %u, world %u",
                     ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ,
                     LocalX, LocalY, LocalZ, (unsigned)FromSnapshot,
                     (unsigned)FromWorld);
          }
          Mismatches++;
        }
      }
    }
  }

  // Sky light of every cell, against the live reading.
  for (int LocalX = -1; LocalX <= CHUNK_SIZE; LocalX++) {
    for (int LocalY = -1; LocalY <= CHUNK_SIZE; LocalY++) {
      for (int LocalZ = -1; LocalZ <= CHUNK_SIZE; LocalZ++) {
        unsigned FromSnapshot = SnapshotSkyLightAt(Snap, LocalX, LocalY, LocalZ);
        unsigned FromWorld = GetSkyLightFromWorld(
            WorldVal, (ChunkVal->ChunkX * CHUNK_SIZE) + LocalX,
            (ChunkVal->ChunkY * CHUNK_SIZE) + LocalY,
            (ChunkVal->ChunkZ * CHUNK_SIZE) + LocalZ);
        if (FromSnapshot != FromWorld) {
          if (Mismatches < VERIFY_MAX_REPORTED) {
            LogError("SNAPSHOT: sky light (%d,%d,%d) local (%d,%d,%d): snapshot %u, world %u",
                     ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ,
                     LocalX, LocalY, LocalZ, FromSnapshot, FromWorld);
          }
          Mismatches++;
        }
      }
    }
  }

  // Biome cells over the span tint interpolation samples. The fallback is
  // exercised with a value no palette uses, so a cell that should have fallen
  // back but did not is caught rather than coincidentally matching.
  const unsigned char PROBE_FALLBACK = 0xFEU;
  int BaseCellX =
      (ChunkVal->ChunkX * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN;
  int BaseCellY = ChunkVal->ChunkY * BIOME_CELLS_PER_CHUNK;
  int BaseCellZ =
      (ChunkVal->ChunkZ * BIOME_CELLS_PER_CHUNK) - SNAPSHOT_BIOME_MARGIN;

  for (int Ox = 0; Ox < SNAPSHOT_BIOME_SPAN_XZ; Ox++) {
    for (int Oy = 0; Oy < SNAPSHOT_BIOME_SPAN_Y; Oy++) {
      for (int Oz = 0; Oz < SNAPSHOT_BIOME_SPAN_XZ; Oz++) {
        int CellX = BaseCellX + Ox;
        int CellY = BaseCellY + Oy;
        int CellZ = BaseCellZ + Oz;

        unsigned char FromSnapshot =
            SnapshotBiomeCell(Snap, CellX, CellY, CellZ, PROBE_FALLBACK);
        unsigned char FromWorld =
            GetBiomeCellFromWorld(WorldVal, CellX, CellY, CellZ, PROBE_FALLBACK);

        if (FromSnapshot != FromWorld) {
          if (Mismatches < VERIFY_MAX_REPORTED) {
            LogError("SNAPSHOT: biome cell (%d,%d,%d): snapshot %u, world %u",
                     CellX, CellY, CellZ, (unsigned)FromSnapshot,
                     (unsigned)FromWorld);
          }
          Mismatches++;
        }
      }
    }
  }

  // The per-block local lookup the tint path uses for its fallback.
  for (int LocalX = 0; LocalX < CHUNK_SIZE; LocalX++) {
    for (int LocalY = 0; LocalY < CHUNK_SIZE; LocalY++) {
      for (int LocalZ = 0; LocalZ < CHUNK_SIZE; LocalZ++) {
        unsigned char FromSnapshot =
            SnapshotLocalBiome(Snap, LocalX, LocalY, LocalZ);
        unsigned char FromWorld =
            GetChunkBiomeAtLocal(ChunkVal, LocalX, LocalY, LocalZ);
        if (FromSnapshot != FromWorld) {
          if (Mismatches < VERIFY_MAX_REPORTED) {
            LogError("SNAPSHOT: local biome (%d,%d,%d): snapshot %u, chunk %u",
                     LocalX, LocalY, LocalZ, (unsigned)FromSnapshot,
                     (unsigned)FromWorld);
          }
          Mismatches++;
        }
      }
    }
  }

  return Mismatches;
}

#endif
