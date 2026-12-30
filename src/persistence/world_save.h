#ifndef WORLD_SAVE_H
#define WORLD_SAVE_H

#include <stdint.h>
#include <stdbool.h>

#define SCRIPT_DEFAULT_WORLD_SEED 16412814131703521744ULL

// The save's directory for the LOD disk cache (world/lod/lod_cache.h).
#define WORLD_SAVE_LOD_DIR "world/lod"

typedef struct Chunk Chunk;

void InitWorldSave(void);
void CloseWorldSave(void);
uint64_t GetWorldSeed(void);
void WorldSaveSetSeedOverride(uint64_t Seed);

// Read-only mode: every disk read and write path becomes a no-op, so a run that
// is only meant to observe the world (an automated script) neither alters what
// is on disk nor is contaminated by a local save. Must be set before
// InitWorldSave, which also turns it on when a world exists but cannot be
// opened for saving.
void WorldSaveSetReadOnly(bool ReadOnly);
bool WorldSaveIsReadOnly(void);

// False when the chunk did not reach the disk; the caller still has the only
// copy of its edits then.
bool SaveChunkToDisk(Chunk *ChunkVal);
// False when the chunk has to be generated. ChunkVal->SaveUnreadable then tells
// a chunk that was never saved from one whose saved copy could not be read.
bool LoadChunkFromDisk(Chunk *ChunkVal);

// Calls Visitor for every chunk position the save holds, read from the region
// headers alone. Does nothing in read-only mode. Meant for start-up, before the
// chunk workers read regions.
typedef void (*SavedChunkVisitor)(void *UserData, int ChunkX, int ChunkY,
                                  int ChunkZ);
void WorldSaveForEachSavedChunk(SavedChunkVisitor Visitor, void *UserData);

#endif // WORLD_SAVE_H
