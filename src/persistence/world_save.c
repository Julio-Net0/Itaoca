#include "persistence/world_save.h"
#include "core/log.h"
#include "platform/os_time.h"
#include "world/chunk.h"
#include "persistence/chunk_serial.h"
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <stdint.h>
#include <pthread.h>

#define BYTE_MASK 0xFF
#define BYTE_SHIFT 8

#define MICROS_PER_SECOND 1000000ULL

#ifdef _WIN32
#include <direct.h>
#include <intrin.h>
#define make_dir(path) _mkdir(path)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#define make_dir(path) mkdir(path, 0777)
#endif

// Every format version starts with this prefix, so a file of any version can be
// identified before the rest of it is read. Reading a newer, longer layout in
// one go would fail on an older file and fall through to "create a new world"
// inside the old world's directory, next to its region files.
typedef struct {
  char Magic[4];
  uint32_t Version;
  uint64_t Seed;
} LevelHeader;

// Version 3 appends the generator that produced the world, so worlds from
// another generator are moved aside rather than regenerating seams next to
// their saved chunks.
typedef struct {
  uint32_t GeneratorVersion;
  uint32_t Reserved;
} LevelGeneratorInfo;

// Region file locks are striped, not keyed: a fixed set of mutexes, all
// initialised at startup, chosen by hashing the region coordinate. Two regions
// may share a stripe, which only means their file operations serialise against
// each other — the work under the lock is disk I/O either way.
//
// This count is not a capacity. It trades memory against collision probability
// and nothing else; five threads contend (four workers plus the main thread
// saving during eviction), so 64 makes an incidental collision rare. Raising or
// lowering it cannot break correctness.
#define REGION_MUTEX_STRIPES 64

#define REGION_AXIS_SIZE       8
#define REGION_LOCAL_SLICE     (REGION_AXIS_SIZE * REGION_AXIS_SIZE)
#define REGION_TOTAL_CHUNKS    (REGION_AXIS_SIZE * REGION_AXIS_SIZE * REGION_AXIS_SIZE)
#define REGION_HEADER_ENTRY_BYTES 3
// Long-typed so the header offsets it feeds are computed in the width fseek
// takes, rather than multiplied as int and widened afterwards.
#define REGION_HEADER_SIZE     ((long)REGION_TOTAL_CHUNKS * REGION_HEADER_ENTRY_BYTES)
#define REGION_SLOT_SIZE       CHUNK_SERIAL_MAX_BYTES
#define LEVEL_FORMAT_VERSION   3U
#define LEVEL_MAGIC            "MGWL"
#define MAX_BACKUP_SUFFIX      100
#define REGION_PATH_BUF_SIZE   256
#define REGION_NAME_BASE       10
#define REGION_COORD_SHIFT_MID 20
#define REGION_COORD_SHIFT_TOP 40
#define REGION_LCG_MULTIPLIER  6364136223846793005ULL
#define REGION_OPEN_RETRIES    5
#define REGION_WAIT_ON_BUSY_MS 1

// SplitMix64 finalizer constants, the same construction world/feature.c uses for
// its cell hashing.
#define REGION_MIX_A 0xBF58476D1CE4E5B9ULL
#define REGION_MIX_B 0x94D049BB133111EBULL
#define REGION_MIX_SHIFT_A 30U
#define REGION_MIX_SHIFT_B 27U
#define REGION_MIX_SHIFT_C 31U

typedef struct {
  pthread_mutex_t RegionMutexes[REGION_MUTEX_STRIPES];
  uint64_t WorldSeed;
  uint64_t SeedOverride;
  bool HasSeedOverride;
  // Set once before any thread exists and never written again, so the worker
  // threads that call SaveChunkToDisk and LoadChunkFromDisk read it without
  // synchronisation.
  bool ReadOnly;
} WorldSaveState;

static WorldSaveState *GetWorldSaveState(void) {
  static WorldSaveState State = { .WorldSeed = 0 };
  return &State;
}

void WorldSaveSetSeedOverride(uint64_t Seed) {
  WorldSaveState *State = GetWorldSaveState();
  State->SeedOverride = Seed;
  State->HasSeedOverride = true;
}

void WorldSaveSetReadOnly(bool ReadOnly) {
  GetWorldSaveState()->ReadOnly = ReadOnly;
}

bool WorldSaveIsReadOnly(void) { return GetWorldSaveState()->ReadOnly; }

// All three axes are mixed, not truncated. The previous derivation packed the
// coordinate as Rx<<40 | Ry<<20 | Rz and took it modulo the bucket count, which
// kept only the low bits — those come entirely from Rz, so Rx and Ry never
// affected the slot and sixteen regions differing only in those two axes landed
// on one bucket.
static int RegionStripeIndex(int Rx, int Ry, int Rz) {
  uint64_t Hash = ((uint64_t)(uint32_t)Rx << REGION_COORD_SHIFT_TOP) ^
                  ((uint64_t)(uint32_t)Ry << REGION_COORD_SHIFT_MID) ^
                  (uint64_t)(uint32_t)Rz;

  Hash = (Hash ^ (Hash >> REGION_MIX_SHIFT_A)) * REGION_MIX_A;
  Hash = (Hash ^ (Hash >> REGION_MIX_SHIFT_B)) * REGION_MIX_B;
  Hash = Hash ^ (Hash >> REGION_MIX_SHIFT_C);

  // Unsigned throughout, so a negative region coordinate cannot produce a
  // negative index.
  return (int)(Hash % (uint64_t)REGION_MUTEX_STRIPES);
}

// Always returns a usable lock. Every mutex is initialised before any worker
// thread exists, so this reads no shared mutable state and can neither fail nor
// need a lock of its own.
static pthread_mutex_t *GetRegionMutex(int Rx, int Ry, int Rz) {
  WorldSaveState *State = GetWorldSaveState();
  return &State->RegionMutexes[RegionStripeIndex(Rx, Ry, Rz)];
}

static uint64_t GenerateRandomSeed(void) {
#ifdef _WIN32
  uint64_t Hires = (uint64_t)__rdtsc();
#else
  struct timeval Tv;
  gettimeofday(&Tv, NULL);
  uint64_t Hires = ((uint64_t)Tv.tv_sec * MICROS_PER_SECOND) + (uint64_t)Tv.tv_usec;
#endif
  return Hires ^ ((uint64_t)time((time_t *)0) * REGION_LCG_MULTIPLIER);
}

// Region files of another format version cannot be read with this slot layout,
// and chunks of another generator would sit next to regenerated terrain with
// seams, so the whole directory is kept intact under a backup name instead of
// being loaded or overwritten. Kind is "v" (format) or "gen" (generator).
static bool MoveWorldAside(const char *Kind, uint32_t OldVersion,
                           uint32_t CurrentVersion) {
  char BackupPath[REGION_PATH_BUF_SIZE];
  for (int Suffix = 0; Suffix < MAX_BACKUP_SUFFIX; Suffix++) {
    if (Suffix == 0) {
      snprintf(BackupPath, sizeof(BackupPath), "world_%s%u_backup", Kind,
               (unsigned)OldVersion);
    } else {
      snprintf(BackupPath, sizeof(BackupPath), "world_%s%u_backup_%d", Kind,
               (unsigned)OldVersion, Suffix);
    }
    if (rename("world", BackupPath) == 0) {
      LogError("WORLD_SAVE: world %s%u is not supported (current %s%u); moved "
               "it to %s and creating a new world",
               Kind, (unsigned)OldVersion, Kind, (unsigned)CurrentVersion,
               BackupPath);
      return true;
    }
  }
  LogError("WORLD_SAVE: world %s%u is not supported and the world directory "
           "could not be moved aside; running without saving",
           Kind, (unsigned)OldVersion);
  return false;
}

typedef enum {
  LEVEL_MISSING,
  LEVEL_LOADED,
  LEVEL_OUTDATED_FORMAT,
  LEVEL_OTHER_GENERATOR
} LevelStatus;

// Reads level.bin and says what to do with the world directory. On
// LEVEL_OUTDATED_FORMAT / LEVEL_OTHER_GENERATOR, *OldVersion holds the version
// that did not match.
static LevelStatus ReadLevelFile(uint64_t *Seed, uint32_t *OldVersion) {
  FILE *FileVal = fopen("world/level.bin", "rb");
  if (FileVal == (FILE *)0) {
    return LEVEL_MISSING;
  }

  LevelStatus Status = LEVEL_MISSING;
  LevelHeader Header;
  LevelGeneratorInfo Generator;
  if (fread(&Header, sizeof(Header), 1, FileVal) != 1) {
    LogWarn("WORLD_SAVE: Failed to read level.bin");
  } else if (memcmp(Header.Magic, LEVEL_MAGIC, sizeof(Header.Magic)) != 0) {
    LogWarn("WORLD_SAVE: Invalid magic in level.bin");
  } else if (Header.Version != LEVEL_FORMAT_VERSION) {
    *OldVersion = Header.Version;
    Status = LEVEL_OUTDATED_FORMAT;
  } else if (fread(&Generator, sizeof(Generator), 1, FileVal) != 1) {
    LogWarn("WORLD_SAVE: level.bin is truncated before its generator version");
  } else if (Generator.GeneratorVersion != (uint32_t)WORLDGEN_VERSION) {
    *OldVersion = Generator.GeneratorVersion;
    Status = LEVEL_OTHER_GENERATOR;
  } else {
    *Seed = Header.Seed;
    Status = LEVEL_LOADED;
  }

  fclose(FileVal);
  return Status;
}

static void WriteLevelFile(uint64_t Seed) {
  FILE *FileVal = fopen("world/level.bin", "wb");
  if (FileVal == (FILE *)0) {
    LogWarn("WORLD_SAVE: Failed to create level.bin");
    return;
  }

  LevelHeader Header = {.Version = LEVEL_FORMAT_VERSION, .Seed = Seed};
  memcpy(Header.Magic, LEVEL_MAGIC, sizeof(Header.Magic));
  LevelGeneratorInfo Generator = {
      .GeneratorVersion = (uint32_t)WORLDGEN_VERSION, .Reserved = 0};
  if (fwrite(&Header, sizeof(Header), 1, FileVal) != 1 ||
      fwrite(&Generator, sizeof(Generator), 1, FileVal) != 1) {
    LogWarn("WORLD_SAVE: Failed to write level.bin");
  }
  fclose(FileVal);
}

void InitWorldSave(void) {
  WorldSaveState *State = GetWorldSaveState();
  // Before InitChunkWorker creates any thread, so no lookup ever initialises.
  for (int IdxI = 0; IdxI < REGION_MUTEX_STRIPES; IdxI++) {
    pthread_mutex_init(&State->RegionMutexes[IdxI],
                       (const pthread_mutexattr_t *)0);
  }

  if (State->ReadOnly) {
    State->WorldSeed = State->HasSeedOverride ? State->SeedOverride
                                              : SCRIPT_DEFAULT_WORLD_SEED;
    LogInfo("WORLD_SAVE: Read-only run using deterministic seed: %llu",
            (unsigned long long)State->WorldSeed);
    return;
  }

  if (make_dir("world") != 0 && errno != EEXIST) {
    LogWarn("WORLD_SAVE: Failed to create world directory (errno=%d)", errno);
  }

  uint64_t LoadedSeed = 0;
  uint32_t OldVersion = 0;
  LevelStatus Status = ReadLevelFile(&LoadedSeed, &OldVersion);

  if (Status == LEVEL_LOADED) {
    State->WorldSeed = LoadedSeed;
    LogInfo("WORLD_SAVE: Loaded existing world seed: %llu",
            (unsigned long long)State->WorldSeed);
    return;
  }

  if (Status == LEVEL_OUTDATED_FORMAT || Status == LEVEL_OTHER_GENERATOR) {
    bool IsFormat = (Status == LEVEL_OUTDATED_FORMAT);
    bool Moved = IsFormat ? MoveWorldAside("v", OldVersion, LEVEL_FORMAT_VERSION)
                          : MoveWorldAside("gen", OldVersion,
                                           (uint32_t)WORLDGEN_VERSION);
    if (!Moved) {
      // Never mix the old regions with new writes or reads.
      State->ReadOnly = true;
      State->WorldSeed =
          State->HasSeedOverride ? State->SeedOverride : GenerateRandomSeed();
      return;
    }
    if (make_dir("world") != 0 && errno != EEXIST) {
    LogWarn("WORLD_SAVE: Failed to create world directory (errno=%d)", errno);
  }
  }

  State->WorldSeed =
      State->HasSeedOverride ? State->SeedOverride : GenerateRandomSeed();
  LogInfo("WORLD_SAVE: Generated new random world seed: %llu",
          (unsigned long long)State->WorldSeed);
  WriteLevelFile(State->WorldSeed);
}

void CloseWorldSave(void) {
  WorldSaveState *State = GetWorldSaveState();
  for (int IdxI = 0; IdxI < REGION_MUTEX_STRIPES; IdxI++) {
    pthread_mutex_destroy(&State->RegionMutexes[IdxI]);
  }
  LogInfo("WORLD_SAVE: Closed save system.");
}

uint64_t GetWorldSeed(void) {
  return GetWorldSaveState()->WorldSeed;
}

static int FloorDiv8(int N) {
  if (N < 0) {
    return (N - (REGION_AXIS_SIZE - 1)) / REGION_AXIS_SIZE;
  }
  return N / REGION_AXIS_SIZE;
}

static int LocalIndex(int ChunkX, int ChunkY, int ChunkZ) {
  int Rx = ChunkX % REGION_AXIS_SIZE; if (Rx < 0) { Rx += REGION_AXIS_SIZE; }
  int Ry = ChunkY % REGION_AXIS_SIZE; if (Ry < 0) { Ry += REGION_AXIS_SIZE; }
  int Rz = ChunkZ % REGION_AXIS_SIZE; if (Rz < 0) { Rz += REGION_AXIS_SIZE; }
  return (Rx * REGION_LOCAL_SLICE) + (Ry * REGION_AXIS_SIZE) + Rz;
}

static FILE* OpenFileWithRetry(const char *Path, const char *Mode) {
  FILE *FileVal = (FILE *)0;
  int Retries = REGION_OPEN_RETRIES;
  while (Retries-- > 0) {
    FileVal = fopen(Path, Mode);
    if (FileVal != (FILE *)0) {
      break;
    }
    if (errno == ENOENT) {
      break;
    }
    OsSleepMillis(REGION_WAIT_ON_BUSY_MS);
  }
  return FileVal;
}

bool SaveChunkToDisk(Chunk *ChunkVal) {
  // The single guard every write path funnels through: chunk eviction, /save
  // and the shutdown sweep all end up here.
  if (GetWorldSaveState()->ReadOnly) {
    return true;
  }

  uint8_t TempBuffer[REGION_SLOT_SIZE];
  bool IsRaw = false;
  int DataSize = ChunkSerialize(ChunkVal, TempBuffer, &IsRaw);

  int Rx = FloorDiv8(ChunkVal->ChunkX);
  int Ry = FloorDiv8(ChunkVal->ChunkY);
  int Rz = FloorDiv8(ChunkVal->ChunkZ);

  pthread_mutex_t *RegionMutex = GetRegionMutex(Rx, Ry, Rz);
  pthread_mutex_lock(RegionMutex);

  char Path[REGION_PATH_BUF_SIZE];
  snprintf(Path, sizeof(Path), "world/r.%d.%d.%d.bin", Rx, Ry, Rz);

  FILE *FileVal = OpenFileWithRetry(Path, "r+b");
  if (FileVal == (FILE *)0) {
    FileVal = OpenFileWithRetry(Path, "w+b");
    if (FileVal == (FILE *)0) {
      LogWarn("WORLD_SAVE: Failed to create region file %s", Path);
      pthread_mutex_unlock(RegionMutex);
      return false;
    }
    uint8_t EmptyHeader[REGION_HEADER_SIZE];
    for (int IdxI = 0; IdxI < REGION_HEADER_SIZE; IdxI++) {
      EmptyHeader[IdxI] = 0;
    }
    if (fwrite(EmptyHeader, 1, sizeof(EmptyHeader), FileVal) != sizeof(EmptyHeader)) {
      LogWarn("WORLD_SAVE: Failed to write empty header to %s", Path);
      fclose(FileVal);
      pthread_mutex_unlock(RegionMutex);
      return false;
    }
  }

  int Idx = LocalIndex(ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ);

  uint8_t Flags = 1;
  if (IsRaw) {
    Flags |= 2;
  }

  uint8_t Entry[REGION_HEADER_ENTRY_BYTES];
  Entry[0] = Flags;
  Entry[1] = (uint8_t)(DataSize & BYTE_MASK);
  Entry[2] = (uint8_t)((DataSize >> BYTE_SHIFT) & BYTE_MASK);

  // Write the body before committing the header entry so a failed body write
  // cannot leave the region header pointing at partial or stale bytes.
  long SlotOffset = REGION_HEADER_SIZE + ((long)Idx * REGION_SLOT_SIZE);
  if (fseek(FileVal, SlotOffset, SEEK_SET) != 0) {
    LogWarn("WORLD_SAVE: Failed to seek body slot in %s", Path);
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }
  if (fwrite(TempBuffer, 1, DataSize, FileVal) != (size_t)DataSize) {
    LogWarn("WORLD_SAVE: Failed to write body slot in %s", Path);
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  if (fseek(FileVal, (long)Idx * REGION_HEADER_ENTRY_BYTES, SEEK_SET) != 0) {
    LogWarn("WORLD_SAVE: Failed to seek header entry in %s", Path);
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }
  if (fwrite(Entry, 1, REGION_HEADER_ENTRY_BYTES, FileVal) != REGION_HEADER_ENTRY_BYTES) {
    LogWarn("WORLD_SAVE: Failed to write header entry in %s", Path);
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  bool ClosedOk = (fclose(FileVal) == 0);
  pthread_mutex_unlock(RegionMutex);
  return ClosedOk;
}

bool LoadChunkFromDisk(Chunk *ChunkVal) {
  if (GetWorldSaveState()->ReadOnly) {
    return false;
  }

  int Rx = FloorDiv8(ChunkVal->ChunkX);
  int Ry = FloorDiv8(ChunkVal->ChunkY);
  int Rz = FloorDiv8(ChunkVal->ChunkZ);

  pthread_mutex_t *RegionMutex = GetRegionMutex(Rx, Ry, Rz);
  pthread_mutex_lock(RegionMutex);

  char Path[REGION_PATH_BUF_SIZE];
  snprintf(Path, sizeof(Path), "world/r.%d.%d.%d.bin", Rx, Ry, Rz);

  FILE *FileVal = OpenFileWithRetry(Path, "rb");
  if (FileVal == (FILE *)0) {
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  int Idx = LocalIndex(ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ);

  if (fseek(FileVal, (long)Idx * REGION_HEADER_ENTRY_BYTES, SEEK_SET) != 0) {
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  uint8_t Entry[REGION_HEADER_ENTRY_BYTES];
  if (fread(Entry, 1, REGION_HEADER_ENTRY_BYTES, FileVal) != REGION_HEADER_ENTRY_BYTES) {
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  uint8_t Flags = Entry[0];
  uint16_t DataSize = (uint16_t)(Entry[1] | ((uint16_t)Entry[2] << BYTE_SHIFT));

  // A size past the slot is a corrupt header; reading it would overrun the
  // stack buffer below.
  if ((Flags & 1) == 0 || DataSize > REGION_SLOT_SIZE) {
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  long SlotOffset = REGION_HEADER_SIZE + ((long)Idx * REGION_SLOT_SIZE);
  if (fseek(FileVal, SlotOffset, SEEK_SET) != 0) {
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  uint8_t TempBuffer[REGION_SLOT_SIZE];
  if (fread(TempBuffer, 1, DataSize, FileVal) != DataSize) {
    fclose(FileVal);
    pthread_mutex_unlock(RegionMutex);
    return false;
  }

  fclose(FileVal);
  pthread_mutex_unlock(RegionMutex);

  bool IsRaw = (Flags & 2) != 0;
  bool Success = ChunkDeserialize(ChunkVal, TempBuffer, DataSize, IsRaw);
  if (Success) {
    ChunkVal->IsModified = false;
  }
  return Success;
}

// One "<int>." field of a region file name; advances *Cursor past the dot.
static bool ParseRegionCoord(const char **Cursor, int *Out) {
  char *End = (char *)0;
  errno = 0;
  long Value = strtol(*Cursor, &End, REGION_NAME_BASE);
  if (End == *Cursor || *End != '.' || errno != 0 || Value < INT_MIN ||
      Value > INT_MAX) {
    return false;
  }
  *Out = (int)Value;
  *Cursor = End + 1;
  return true;
}

// "r.<x>.<y>.<z>.bin", as SaveChunkToDisk names region files.
static bool ParseRegionFileName(const char *Name, int *OutRx, int *OutRy,
                                int *OutRz) {
  if (strncmp(Name, "r.", 2) != 0) {
    return false;
  }
  const char *Cursor = Name + 2;
  return ParseRegionCoord(&Cursor, OutRx) && ParseRegionCoord(&Cursor, OutRy) &&
         ParseRegionCoord(&Cursor, OutRz) && strcmp(Cursor, "bin") == 0;
}

void WorldSaveForEachSavedChunk(SavedChunkVisitor Visitor, void *UserData) {
  if (GetWorldSaveState()->ReadOnly || Visitor == (SavedChunkVisitor)0) {
    return;
  }
  DIR *Dir = opendir("world");
  if (Dir == (DIR *)0) {
    return;
  }

  int Regions = 0;
  int Chunks = 0;
  for (struct dirent *Entry = readdir(Dir); Entry != (struct dirent *)0;
       Entry = readdir(Dir)) {
    int Rx = 0;
    int Ry = 0;
    int Rz = 0;
    if (!ParseRegionFileName(Entry->d_name, &Rx, &Ry, &Rz)) {
      continue;
    }

    char Path[REGION_PATH_BUF_SIZE];
    snprintf(Path, sizeof(Path), "world/r.%d.%d.%d.bin", Rx, Ry, Rz);
    pthread_mutex_t *RegionMutex = GetRegionMutex(Rx, Ry, Rz);
    pthread_mutex_lock(RegionMutex);
    uint8_t Header[REGION_HEADER_SIZE];
    FILE *FileVal = OpenFileWithRetry(Path, "rb");
    size_t Read = 0;
    if (FileVal != (FILE *)0) {
      Read = fread(Header, 1, sizeof(Header), FileVal);
      fclose(FileVal);
    }
    pthread_mutex_unlock(RegionMutex);
    if (Read != sizeof(Header)) {
      continue;
    }

    Regions++;
    for (int Idx = 0; Idx < REGION_TOTAL_CHUNKS; Idx++) {
      if ((Header[(size_t)Idx * REGION_HEADER_ENTRY_BYTES] & 1U) == 0U) {
        continue;
      }
      int LocalX = Idx / REGION_LOCAL_SLICE;
      int LocalY = (Idx / REGION_AXIS_SIZE) % REGION_AXIS_SIZE;
      int LocalZ = Idx % REGION_AXIS_SIZE;
      Visitor(UserData, (Rx * REGION_AXIS_SIZE) + LocalX,
              (Ry * REGION_AXIS_SIZE) + LocalY,
              (Rz * REGION_AXIS_SIZE) + LocalZ);
      Chunks++;
    }
  }
  closedir(Dir);
  LogInfo("WORLD_SAVE: indexed %d saved chunks in %d region files", Chunks,
          Regions);
}
