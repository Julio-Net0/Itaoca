#include "persistence/world_save.h"
#include "core/log.h"
#include "platform/os_file.h"
#include "platform/os_time.h"
#include "world/chunk.h"
#include "persistence/chunk_serial.h"
#include <dirent.h>
#include <limits.h>
#include <stdatomic.h>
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
#define MILLIS_PER_SECOND 1000.0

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
#define LEVEL_PATH             "world/level.bin"
#define LEVEL_TEMP_PATH        "world/level.bin.tmp"
#define MAX_BACKUP_SUFFIX      100
#define BACKUP_LABEL_BUF_SIZE  32
#define REGION_PATH_BUF_SIZE   256
#define REGION_NAME_BASE       10
#define REGION_COORD_SHIFT_MID 20
#define REGION_COORD_SHIFT_TOP 40
#define REGION_LCG_MULTIPLIER  6364136223846793005ULL
#define REGION_OPEN_RETRIES    5
#define REGION_WAIT_ON_BUSY_MS 1
// Opened once per run, and giving up on it costs the session its saving, so a
// virus scanner or a sync client holding it is waited out for longer.
#define LEVEL_OPEN_RETRIES     200
#define FAILURE_LOG_PERIOD_MS  5000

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
  // When the next failure of each kind may be logged: a full disk or a locked
  // region fails once per chunk and retry.
  _Atomic int64_t SaveLogDueMs;
  _Atomic int64_t LoadLogDueMs;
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

// On failure errno says why: ENOENT when there is no such file, anything else
// when there may be one that cannot be opened now.
static FILE* OpenFileWithRetry(const char *Path, const char *Mode, int Retries) {
  FILE *FileVal = (FILE *)0;
  int Error = 0;
  while (Retries-- > 0) {
    FileVal = fopen(Path, Mode);
    if (FileVal != (FILE *)0) {
      return FileVal;
    }
    Error = errno;
    if (Error == ENOENT) {
      break;
    }
    OsSleepMillis(REGION_WAIT_ON_BUSY_MS);
  }
  errno = Error;
  return (FILE *)0;
}

static bool FailureLogDue(_Atomic int64_t *DueMs) {
  int64_t Now = (int64_t)(OsGetTimeSeconds() * MILLIS_PER_SECOND);
  int64_t Due = atomic_load(DueMs);
  return Now >= Due &&
         atomic_compare_exchange_strong(DueMs, &Due, Now + FAILURE_LOG_PERIOD_MS);
}

// Region files of another format version cannot be read with this slot layout,
// and chunks of another generator or seed would sit next to regenerated terrain
// with seams, so the whole directory is kept intact under a backup name instead
// of being loaded or overwritten.
static bool MoveWorldAside(const char *Label) {
  char BackupPath[REGION_PATH_BUF_SIZE];
  for (int Suffix = 0; Suffix < MAX_BACKUP_SUFFIX; Suffix++) {
    if (Suffix == 0) {
      snprintf(BackupPath, sizeof(BackupPath), "world_%s_backup", Label);
    } else {
      snprintf(BackupPath, sizeof(BackupPath), "world_%s_backup_%d", Label,
               Suffix);
    }
    if (rename("world", BackupPath) == 0) {
      LogError("WORLD_SAVE: moved the world to %s and creating a new one",
               BackupPath);
      return true;
    }
  }
  LogError("WORLD_SAVE: the world directory could not be moved aside");
  return false;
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

typedef enum {
  LEVEL_MISSING,
  LEVEL_LOADED,
  LEVEL_OUTDATED_FORMAT,
  LEVEL_OTHER_GENERATOR,
  LEVEL_DAMAGED,
  // Nothing is known about the world, so nothing in it may be touched.
  LEVEL_UNREADABLE
} LevelStatus;

// Without level.bin: a directory that still holds region files is a world that
// lost its seed, not a new one.
static LevelStatus ClassifyMissingLevel(void) {
  DIR *Dir = opendir("world");
  if (Dir == (DIR *)0) {
    LogError("WORLD_SAVE: the world directory cannot be listed (%s)",
             strerror(errno));
    return LEVEL_UNREADABLE;
  }
  LevelStatus Status = LEVEL_MISSING;
  errno = 0;
  for (struct dirent *Entry = readdir(Dir); Entry != (struct dirent *)0;
       Entry = readdir(Dir)) {
    int Coord[3];
    if (ParseRegionFileName(Entry->d_name, &Coord[0], &Coord[1], &Coord[2])) {
      LogError("WORLD_SAVE: level.bin is missing next to saved regions");
      Status = LEVEL_DAMAGED;
      break;
    }
    errno = 0;
  }
  if (Status == LEVEL_MISSING && errno != 0) {
    LogError("WORLD_SAVE: listing the world directory failed (%s)",
             strerror(errno));
    Status = LEVEL_UNREADABLE;
  }
  closedir(Dir);
  return Status;
}

// Reads level.bin and says what to do with the world directory. On
// LEVEL_OUTDATED_FORMAT / LEVEL_OTHER_GENERATOR, *OldVersion holds the version
// that did not match.
static LevelStatus ReadLevelFile(uint64_t *Seed, uint32_t *OldVersion) {
  FILE *FileVal = OpenFileWithRetry(LEVEL_PATH, "rb", LEVEL_OPEN_RETRIES);
  if (FileVal == (FILE *)0) {
    if (errno == ENOENT) {
      return ClassifyMissingLevel();
    }
    LogError("WORLD_SAVE: level.bin exists but cannot be opened (%s)",
             strerror(errno));
    return LEVEL_UNREADABLE;
  }

  LevelStatus Status = LEVEL_DAMAGED;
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

  // A failed read is not a short file: its content is still unknown.
  if (ferror(FileVal) != 0) {
    Status = LEVEL_UNREADABLE;
  }
  fclose(FileVal);
  return Status;
}

static bool ReplaceLevelFile(void) {
  for (int Try = 0; Try < LEVEL_OPEN_RETRIES; Try++) {
    if (OsReplaceFile(LEVEL_TEMP_PATH, LEVEL_PATH)) {
      return true;
    }
    OsSleepMillis(REGION_WAIT_ON_BUSY_MS);
  }
  return false;
}

// Through a temporary file, so level.bin is never seen half written.
static bool WriteLevelFile(uint64_t Seed) {
  FILE *FileVal = OpenFileWithRetry(LEVEL_TEMP_PATH, "wb", LEVEL_OPEN_RETRIES);
  if (FileVal == (FILE *)0) {
    LogError("WORLD_SAVE: Failed to create level.bin (%s)", strerror(errno));
    return false;
  }

  LevelHeader Header = {.Version = LEVEL_FORMAT_VERSION, .Seed = Seed};
  memcpy(Header.Magic, LEVEL_MAGIC, sizeof(Header.Magic));
  LevelGeneratorInfo Generator = {
      .GeneratorVersion = (uint32_t)WORLDGEN_VERSION, .Reserved = 0};
  bool Written = fwrite(&Header, sizeof(Header), 1, FileVal) == 1 &&
                 fwrite(&Generator, sizeof(Generator), 1, FileVal) == 1 &&
                 fflush(FileVal) == 0;
  Written = (fclose(FileVal) == 0) && Written;
  if (!Written || !ReplaceLevelFile()) {
    LogError("WORLD_SAVE: Failed to write level.bin");
    (void)remove(LEVEL_TEMP_PATH);
    return false;
  }
  return true;
}

static void MakeWorldDirectory(void) {
  if (make_dir("world") != 0 && errno != EEXIST) {
    LogWarn("WORLD_SAVE: Failed to create world directory (errno=%d)", errno);
  }
}

// Makes "world" a place this run can save to and settles its seed. False when
// it must be left as it is.
static bool OpenWorldDirectory(WorldSaveState *State) {
  MakeWorldDirectory();

  uint64_t LoadedSeed = 0;
  uint32_t OldVersion = 0;
  char Label[BACKUP_LABEL_BUF_SIZE] = "";
  switch (ReadLevelFile(&LoadedSeed, &OldVersion)) {
  case LEVEL_LOADED:
    State->WorldSeed = LoadedSeed;
    LogInfo("WORLD_SAVE: Loaded existing world seed: %llu",
            (unsigned long long)State->WorldSeed);
    return true;
  case LEVEL_MISSING:
    break;
  case LEVEL_OUTDATED_FORMAT:
    LogError("WORLD_SAVE: world format %u is not supported (current %u)",
             (unsigned)OldVersion, LEVEL_FORMAT_VERSION);
    snprintf(Label, sizeof(Label), "v%u", (unsigned)OldVersion);
    break;
  case LEVEL_OTHER_GENERATOR:
    LogError("WORLD_SAVE: world generator %u is not supported (current %u)",
             (unsigned)OldVersion, (unsigned)WORLDGEN_VERSION);
    snprintf(Label, sizeof(Label), "gen%u", (unsigned)OldVersion);
    break;
  case LEVEL_DAMAGED:
    LogError("WORLD_SAVE: the seed of the world cannot be recovered");
    snprintf(Label, sizeof(Label), "damaged");
    break;
  case LEVEL_UNREADABLE:
  default:
    return false;
  }

  if (Label[0] != '\0') {
    // Never mix the old regions with new writes or reads.
    if (!MoveWorldAside(Label)) {
      return false;
    }
    MakeWorldDirectory();
  }
  LogInfo("WORLD_SAVE: Generated new random world seed: %llu",
          (unsigned long long)State->WorldSeed);
  // Regions saved without their seed on disk would be useless to the next run.
  return WriteLevelFile(State->WorldSeed);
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

  State->WorldSeed =
      State->HasSeedOverride ? State->SeedOverride : GenerateRandomSeed();
  if (!OpenWorldDirectory(State)) {
    State->ReadOnly = true;
    LogError("WORLD_SAVE: the world cannot be opened for saving; this session "
             "runs in a temporary world and NOTHING IN IT WILL BE SAVED");
  }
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

static FILE *CreateRegionFile(const char *Path) {
  FILE *FileVal = OpenFileWithRetry(Path, "w+b", REGION_OPEN_RETRIES);
  if (FileVal == (FILE *)0) {
    return (FILE *)0;
  }
  static const uint8_t EMPTY_HEADER[REGION_HEADER_SIZE] = {0};
  if (fwrite(EMPTY_HEADER, 1, sizeof(EMPTY_HEADER), FileVal) !=
          sizeof(EMPTY_HEADER) ||
      fflush(FileVal) != 0) {
    int Error = errno;
    fclose(FileVal);
    // A region without a whole header would read as damaged from now on.
    (void)remove(Path);
    errno = Error;
    return (FILE *)0;
  }
  return FileVal;
}

// Caller holds the region's mutex. Returns the step that failed, or NULL.
static const char *WriteRegionSlot(const char *Path, int Idx,
                                   const uint8_t *Entry, const uint8_t *Body,
                                   size_t DataSize) {
  FILE *FileVal = OpenFileWithRetry(Path, "r+b", REGION_OPEN_RETRIES);
  if (FileVal == (FILE *)0) {
    // Creating truncates, so only where there is no file: one that is merely
    // locked holds other chunks.
    if (errno != ENOENT) {
      return "open";
    }
    FileVal = CreateRegionFile(Path);
    if (FileVal == (FILE *)0) {
      return "create";
    }
  }

  // Write the body before committing the header entry so a failed body write
  // cannot leave the region header pointing at partial or stale bytes. Flushed
  // here because fseek need not report a failed flush.
  const char *Failed = (const char *)0;
  if (fseek(FileVal, REGION_HEADER_SIZE + ((long)Idx * REGION_SLOT_SIZE),
            SEEK_SET) != 0 ||
      fwrite(Body, 1, DataSize, FileVal) != DataSize || fflush(FileVal) != 0) {
    Failed = "write the blocks to";
  } else if (fseek(FileVal, (long)Idx * REGION_HEADER_ENTRY_BYTES, SEEK_SET) !=
                 0 ||
             fwrite(Entry, 1, REGION_HEADER_ENTRY_BYTES, FileVal) !=
                 REGION_HEADER_ENTRY_BYTES ||
             fflush(FileVal) != 0) {
    Failed = "write the header entry to";
  }
  int Error = errno;
  if (fclose(FileVal) != 0 && Failed == (const char *)0) {
    return "close";
  }
  errno = Error;
  return Failed;
}

bool SaveChunkToDisk(Chunk *ChunkVal) {
  // The single guard every write path funnels through: chunk eviction, /save
  // and the shutdown sweep all end up here.
  if (GetWorldSaveState()->ReadOnly) {
    return true;
  }
  // Its blocks are not what the save holds for it.
  if (ChunkVal->SaveUnreadable) {
    return false;
  }

  uint8_t TempBuffer[REGION_SLOT_SIZE];
  bool IsRaw = false;
  int DataSize = ChunkSerialize(ChunkVal, TempBuffer, &IsRaw);

  int Rx = FloorDiv8(ChunkVal->ChunkX);
  int Ry = FloorDiv8(ChunkVal->ChunkY);
  int Rz = FloorDiv8(ChunkVal->ChunkZ);
  int Idx = LocalIndex(ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ);

  uint8_t Flags = 1;
  if (IsRaw) {
    Flags |= 2;
  }

  uint8_t Entry[REGION_HEADER_ENTRY_BYTES];
  Entry[0] = Flags;
  Entry[1] = (uint8_t)(DataSize & BYTE_MASK);
  Entry[2] = (uint8_t)((DataSize >> BYTE_SHIFT) & BYTE_MASK);

  char Path[REGION_PATH_BUF_SIZE];
  snprintf(Path, sizeof(Path), "world/r.%d.%d.%d.bin", Rx, Ry, Rz);

  pthread_mutex_t *RegionMutex = GetRegionMutex(Rx, Ry, Rz);
  pthread_mutex_lock(RegionMutex);
  const char *Failed =
      WriteRegionSlot(Path, Idx, Entry, TempBuffer, (size_t)DataSize);
  int Error = errno;
  pthread_mutex_unlock(RegionMutex);

  if (Failed != (const char *)0 &&
      FailureLogDue(&GetWorldSaveState()->SaveLogDueMs)) {
    LogError("WORLD_SAVE: could not save chunk (%d, %d, %d): failed to %s %s "
             "(%s)",
             ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ, Failed, Path,
             strerror(Error));
  }
  return Failed == (const char *)0;
}

typedef enum {
  SLOT_ABSENT,
  SLOT_READ,
  // The save may hold the chunk, but it could not be read.
  SLOT_ERROR
} SlotStatus;

// Caller holds the region's mutex. Body has room for REGION_SLOT_SIZE bytes.
static SlotStatus ReadRegionSlot(const char *Path, int Idx, uint8_t *Body,
                                 int *DataSize, bool *IsRaw) {
  FILE *FileVal = OpenFileWithRetry(Path, "rb", REGION_OPEN_RETRIES);
  if (FileVal == (FILE *)0) {
    return (errno == ENOENT) ? SLOT_ABSENT : SLOT_ERROR;
  }

  SlotStatus Status = SLOT_ERROR;
  uint8_t Entry[REGION_HEADER_ENTRY_BYTES];
  if (fseek(FileVal, (long)Idx * REGION_HEADER_ENTRY_BYTES, SEEK_SET) == 0 &&
      fread(Entry, 1, REGION_HEADER_ENTRY_BYTES, FileVal) ==
          REGION_HEADER_ENTRY_BYTES) {
    size_t Size = (size_t)Entry[1] | ((size_t)Entry[2] << BYTE_SHIFT);
    if ((Entry[0] & 1) == 0) {
      Status = SLOT_ABSENT;
    } else if (Size <= REGION_SLOT_SIZE &&
               fseek(FileVal,
                     REGION_HEADER_SIZE + ((long)Idx * REGION_SLOT_SIZE),
                     SEEK_SET) == 0 &&
               fread(Body, 1, Size, FileVal) == Size) {
      // A size past the slot is a corrupt header; reading it would overrun Body.
      *DataSize = (int)Size;
      *IsRaw = (Entry[0] & 2) != 0;
      Status = SLOT_READ;
    }
  }
  fclose(FileVal);
  return Status;
}

bool LoadChunkFromDisk(Chunk *ChunkVal) {
  ChunkVal->SaveUnreadable = false;
  if (GetWorldSaveState()->ReadOnly) {
    return false;
  }

  int Rx = FloorDiv8(ChunkVal->ChunkX);
  int Ry = FloorDiv8(ChunkVal->ChunkY);
  int Rz = FloorDiv8(ChunkVal->ChunkZ);
  int Idx = LocalIndex(ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ);

  char Path[REGION_PATH_BUF_SIZE];
  snprintf(Path, sizeof(Path), "world/r.%d.%d.%d.bin", Rx, Ry, Rz);

  uint8_t TempBuffer[REGION_SLOT_SIZE];
  int DataSize = 0;
  bool IsRaw = false;
  pthread_mutex_t *RegionMutex = GetRegionMutex(Rx, Ry, Rz);
  pthread_mutex_lock(RegionMutex);
  SlotStatus Status = ReadRegionSlot(Path, Idx, TempBuffer, &DataSize, &IsRaw);
  pthread_mutex_unlock(RegionMutex);

  if (Status == SLOT_ABSENT) {
    return false;
  }
  if (Status == SLOT_READ &&
      ChunkDeserialize(ChunkVal, TempBuffer, DataSize, IsRaw)) {
    ChunkVal->IsModified = false;
    return true;
  }

  ChunkVal->SaveUnreadable = true;
  if (FailureLogDue(&GetWorldSaveState()->LoadLogDueMs)) {
    LogError("WORLD_SAVE: could not read chunk (%d, %d, %d) from %s; it shows "
             "generated terrain and cannot be edited, so that its saved copy is "
             "not overwritten (other chunks may be affected)",
             ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ, Path);
  }
  return false;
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
    FILE *FileVal = OpenFileWithRetry(Path, "rb", REGION_OPEN_RETRIES);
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
