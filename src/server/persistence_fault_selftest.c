#include "server/persistence_fault_selftest.h"

#include "core/fileio.h"
#include "core/log.h"
#include "persistence/world_save.h"
#include "platform/os_file.h"
#include "platform/os_time.h"
#include "world/chunk.h"
#include "world/world.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <share.h>
#define CHANGE_DIR(Path) _chdir(Path)
#else
#include <sys/stat.h>
#include <unistd.h>
#define CHANGE_DIR(Path) chdir(Path)
#endif

#define FILE_SCRATCH "persistence_fault_files.tmp"
#define WORLD_SCRATCH "persistence_fault_world.tmp"
#define LEVEL_FILE "world/level.bin"
#define REGION_FILE "world/r.0.0.0.bin"
#define KEPT_FILE "kept.bin"
#define FIRST_SEED 0x1122334455667788ULL
#define OTHER_SEED 0x99AABBCCDDEEFF00ULL

enum {
  PATH_CAPACITY = 512,
  TEXT_CHARS = 160,
  ID_A = 0x0102,
  ID_B = 0x0304,
  LEVEL_BYTES = 24,
  LEVEL_HEADER_BYTES = 16,
  REGION_AXIS = 8,
  // A chunk outside region (0, 0, 0).
  OTHER_REGION_X = 100,
  // The longest hold outlasts the retries of one open, but not of two, at the
  // coarse timer resolution of Windows; the short ones do at a fine one.
  LOCK_ROUNDS = 28,
  LOCK_STEP_MS = 5,
  SETTLE_SECONDS = 60,
  RETRY_SECONDS = 20,
  POLL_MS = 2
};

typedef struct {
  int Checks;
  int Failures;
} Tally;

static Tally *GetTally(void) {
  static Tally Counts;
  return &Counts;
}

static bool Check(bool Condition, const char *What) {
  Tally *Counts = GetTally();
  Counts->Checks++;
  if (!Condition) {
    Counts->Failures++;
    LogError("PERSISTENCE_FAULT_TEST: FAIL %s", What);
  }
  return Condition;
}

static bool CheckNamed(bool Condition, const char *Name, const char *What) {
  char Text[TEXT_CHARS];
  snprintf(Text, sizeof(Text), "%s: %s", Name, What);
  return Check(Condition, Text);
}

static bool Finish(const char *Name) {
  Tally *Counts = GetTally();
  bool Passed = Counts->Failures == 0;
  if (Passed) {
    LogInfo("PERSISTENCE_FAULT_TEST: PASS %s, %d checks", Name, Counts->Checks);
  }
  *Counts = (Tally){0};
  return Passed;
}

// --- files ------------------------------------------------------------------

static void RemoveTree(const char *Path) {
  DIR *Dir = opendir(Path);
  if (Dir == NULL) {
    return;
  }
  char Child[PATH_CAPACITY];
  for (struct dirent *Entry = readdir(Dir); Entry != NULL; Entry = readdir(Dir)) {
    if (strcmp(Entry->d_name, ".") == 0 || strcmp(Entry->d_name, "..") == 0) {
      continue;
    }
    snprintf(Child, sizeof(Child), "%s/%s", Path, Entry->d_name);
    if (IsDirectory(Child)) {
      RemoveTree(Child);
    } else {
      (void)remove(Child);
    }
  }
  closedir(Dir);
  (void)OsRemoveDirectory(Path);
}

static int CountEntries(const char *Path) {
  DIR *Dir = opendir(Path);
  if (Dir == NULL) {
    return 0;
  }
  int Count = 0;
  for (struct dirent *Entry = readdir(Dir); Entry != NULL; Entry = readdir(Dir)) {
    Count += (Entry->d_name[0] != '.') ? 1 : 0;
  }
  closedir(Dir);
  return Count;
}

typedef struct {
  unsigned char *Bytes;
  int Size;
} FileCopy;

static FileCopy ReadCopy(const char *Path) {
  FileCopy Copy = {NULL, 0};
  Copy.Bytes = ReadBinaryFile(Path, &Copy.Size);
  Check(Copy.Bytes != NULL, "file to compare with read");
  return Copy;
}

static bool SameAsCopy(const char *Path, const FileCopy *Copy) {
  int Size = 0;
  unsigned char *Now = ReadBinaryFile(Path, &Size);
  bool Same = Now != NULL && Copy->Bytes != NULL && Size == Copy->Size &&
              memcmp(Now, Copy->Bytes, (size_t)Size) == 0;
  free(Now);
  return Same;
}

static bool WriteBytes(const char *Path, const void *Bytes, int Size) {
  FILE *File = fopen(Path, "wb");
  if (File == NULL) {
    return false;
  }
  bool Written = Size == 0 || fwrite(Bytes, 1, (size_t)Size, File) == (size_t)Size;
  return (fclose(File) == 0) && Written;
}

// A directory at a file's path is a file that exists and cannot be opened, on
// every platform and for every user.
static bool Block(const char *Path) {
  return rename(Path, KEPT_FILE) == 0 && OsMakeDirectories(Path);
}

static bool Unblock(const char *Path) {
  return OsRemoveDirectory(Path) && rename(KEPT_FILE, Path) == 0;
}

static bool EnterScratch(const char *Path) {
  RemoveTree(Path);
  return Check(OsMakeDirectories(Path) && CHANGE_DIR(Path) == 0,
               "scratch directory entered");
}

static void LeaveScratch(const char *Path) {
  if (CHANGE_DIR("..") != 0) {
    LogFatal("PERSISTENCE_FAULT_TEST: FAIL could not leave %s", Path);
  }
  RemoveTree(Path);
  Check(!IsDirectory(Path), "scratch directory removed");
}

// --- file cases -------------------------------------------------------------

static void Fill(Chunk *ChunkVal, int X, int Y, int Z, BlockID Id) {
  ChunkVal->ChunkX = X;
  ChunkVal->ChunkY = Y;
  ChunkVal->ChunkZ = Z;
  BlockID *Cells = &(*ChunkVal->Blocks)[0][0][0];
  for (int Idx = 0; Idx < (int)CHUNK_VOLUME; Idx++) {
    Cells[Idx] = Id;
  }
}

static bool Holds(const Chunk *ChunkVal, BlockID Id) {
  for (unsigned Cell = 0; Cell < CHUNK_VOLUME; Cell++) {
    if (ChunkGetCell(ChunkVal, Cell) != Id) {
      return false;
    }
  }
  return true;
}

static bool Saves(Chunk *Source, int X, int Y, int Z, BlockID Id) {
  Fill(Source, X, Y, Z, Id);
  return SaveChunkToDisk(Source);
}

static bool LoadsAs(Chunk *Target, int X, int Y, int Z, BlockID Id) {
  Fill(Target, X, Y, Z, BLOCK_ID_AIR);
  return LoadChunkFromDisk(Target) && !Target->SaveUnreadable &&
         Holds(Target, Id);
}

static void OpenSave(uint64_t NewWorldSeed) {
  WorldSaveSetSeedOverride(NewWorldSeed);
  WorldSaveSetReadOnly(false);
  InitWorldSave();
}

// Leaves a closed world of FIRST_SEED with chunk (0, 0, 0) saved in it.
static void BuildWorld(Chunk *Source) {
  OpenSave(FIRST_SEED);
  Check(!WorldSaveIsReadOnly() && Saves(Source, 0, 0, 0, ID_A),
        "world to damage saved");
  CloseWorldSave();
}

static void CaseRegionErrors(Chunk *Source, Chunk *Target) {
  OpenSave(FIRST_SEED);
  Check(Saves(Source, 0, 0, 0, ID_A) && Saves(Source, 1, 0, 0, ID_B),
        "chunks saved");
  FileCopy Region = ReadCopy(REGION_FILE);

  Fill(Target, 2, 0, 0, BLOCK_ID_AIR);
  Check(!LoadChunkFromDisk(Target) && !Target->SaveUnreadable,
        "a chunk never saved in a saved region is absent");
  Fill(Target, OTHER_REGION_X, 0, 0, BLOCK_ID_AIR);
  Check(!LoadChunkFromDisk(Target) && !Target->SaveUnreadable,
        "a chunk of a region without a file is absent");

  Check(Block(REGION_FILE), "region made unopenable");
  Fill(Target, 0, 0, 0, BLOCK_ID_AIR);
  Check(!LoadChunkFromDisk(Target) && Target->SaveUnreadable,
        "a chunk of an unopenable region is unreadable, not absent");
  Check(!Saves(Source, 1, 0, 0, ID_A), "a save to an unopenable region fails");
  Check(IsDirectory(REGION_FILE) && Unblock(REGION_FILE), "region restored");

  // As if the region became readable again after the terrain was generated.
  Check(!SaveChunkToDisk(Target), "a stand-in for an unreadable chunk never saves");
  Check(SameAsCopy(REGION_FILE, &Region), "unopenable region left as it was");
  Check(LoadsAs(Target, 0, 0, 0, ID_A) && LoadsAs(Target, 1, 0, 0, ID_B),
        "both chunks load once the region opens again");

  // Cut inside the blocks of the second chunk, then inside the header.
  Check(WriteBytes(REGION_FILE, Region.Bytes, Region.Size - 1), "region cut");
  Fill(Target, 1, 0, 0, BLOCK_ID_AIR);
  Check(!LoadChunkFromDisk(Target) && Target->SaveUnreadable,
        "a chunk with missing bytes is unreadable");
  Check(LoadsAs(Target, 0, 0, 0, ID_A), "a whole chunk of a cut region loads");
  Check(WriteBytes(REGION_FILE, Region.Bytes, 2), "region cut to 2 bytes");
  Fill(Target, 0, 0, 0, BLOCK_ID_AIR);
  Check(!LoadChunkFromDisk(Target) && Target->SaveUnreadable,
        "a chunk without its header entry is unreadable");
  free(Region.Bytes);
  CloseWorldSave();
}

#ifdef _WIN32
typedef struct {
  FILE *Lock;
  unsigned int HoldMs;
} RegionLock;

static void *ReleaseLock(void *Arg) {
  RegionLock *Held = (RegionLock *)Arg;
  OsSleepMillis(Held->HoldMs);
  fclose(Held->Lock);
  return NULL;
}
#endif

// Another program holding the region for a moment, as a virus scanner does: a
// save that gave up on opening it must not go on to create it. Only Windows
// refuses an open for that reason.
static void CaseRegionNeverTruncated(Chunk *Source, Chunk *Target) {
  OpenSave(FIRST_SEED);
  Check(Saves(Source, 0, 0, 0, ID_A), "chunk of a region to lock saved");
#ifdef _WIN32
  int Survived = 0;
  for (int Round = 0; Round < LOCK_ROUNDS; Round++) {
    RegionLock Held = {.Lock = _fsopen(REGION_FILE, "rb", _SH_DENYRW),
                       .HoldMs = (unsigned int)(Round * LOCK_STEP_MS)};
    pthread_t Thread;
    if (!Check(Held.Lock != NULL, "region locked")) {
      break;
    }
    if (!Check(pthread_create(&Thread, NULL, ReleaseLock, &Held) == 0,
               "thread to release the lock started")) {
      fclose(Held.Lock);
      break;
    }
    (void)Saves(Source, 1, 0, 0, ID_B);
    pthread_join(Thread, NULL);
    Survived += LoadsAs(Target, 0, 0, 0, ID_A) ? 1 : 0;
  }
  Check(Survived == LOCK_ROUNDS, "a region locked for a moment is not truncated");
#endif
  Check(LoadsAs(Target, 0, 0, 0, ID_A), "chunk of the locked region loads");
  CloseWorldSave();
}

// Opening the world must keep all of it under the backup name and start one
// that saves.
static void StartsOver(const char *Name, Chunk *Source, Chunk *Target,
                       const FileCopy *Region) {
  OpenSave(OTHER_SEED);
  CheckNamed(!WorldSaveIsReadOnly(), Name, "the new world saves");
  CheckNamed(GetWorldSeed() == OTHER_SEED, Name, "the new world has its seed");
  CheckNamed(SameAsCopy("world_damaged_backup/r.0.0.0.bin", Region), Name,
             "old region kept aside");
  Fill(Target, 0, 0, 0, BLOCK_ID_AIR);
  CheckNamed(!LoadChunkFromDisk(Target) && !Target->SaveUnreadable, Name,
             "no old chunk in the new world");
  CheckNamed(Saves(Source, 0, 0, 0, ID_B), Name, "a chunk saves");
  CloseWorldSave();

  OpenSave(FIRST_SEED);
  CheckNamed(GetWorldSeed() == OTHER_SEED && LoadsAs(Target, 0, 0, 0, ID_B), Name,
             "the new world opens again");
  CloseWorldSave();
  RemoveTree("world");
  RemoveTree("world_damaged_backup");
}

static void CaseDamagedLevel(Chunk *Source, Chunk *Target) {
  const int LENGTHS[] = {0, 3, LEVEL_HEADER_BYTES, LEVEL_BYTES - 1};
  for (size_t Idx = 0; Idx < sizeof(LENGTHS) / sizeof(LENGTHS[0]); Idx++) {
    BuildWorld(Source);
    FileCopy Level = ReadCopy(LEVEL_FILE);
    FileCopy Region = ReadCopy(REGION_FILE);
    char Name[TEXT_CHARS];
    snprintf(Name, sizeof(Name), "level.bin cut to %d bytes", LENGTHS[Idx]);
    CheckNamed(Level.Size == LEVEL_BYTES &&
                   WriteBytes(LEVEL_FILE, Level.Bytes, LENGTHS[Idx]),
               Name, "written");
    StartsOver(Name, Source, Target, &Region);
    free(Level.Bytes);
    free(Region.Bytes);
  }

  BuildWorld(Source);
  FileCopy Region = ReadCopy(REGION_FILE);
  const unsigned char GARBAGE[LEVEL_BYTES] = {'X', 'X', 'X', 'X'};
  Check(WriteBytes(LEVEL_FILE, GARBAGE, LEVEL_BYTES), "bad magic written");
  StartsOver("bad magic in level.bin", Source, Target, &Region);

  BuildWorld(Source);
  Check(remove(LEVEL_FILE) == 0, "level.bin removed");
  StartsOver("level.bin missing next to regions", Source, Target, &Region);
  free(Region.Bytes);
}

static void CaseNewWorld(Chunk *Source, Chunk *Target) {
  // The LOD cache alone is no world to keep.
  Check(OsMakeDirectories(WORLD_SAVE_LOD_DIR), "world without regions made");
  OpenSave(FIRST_SEED);
  Check(!WorldSaveIsReadOnly() && GetWorldSeed() == FIRST_SEED &&
            CountEntries(".") == 1,
        "a world without level.bin and regions starts in place");
  Check(CountEntries("world") == 2, "no temporary level.bin left behind");
  Check(Saves(Source, 0, 0, 0, ID_A) && LoadsAs(Target, 0, 0, 0, ID_A),
        "a new world saves and loads");
  CloseWorldSave();
}

// Nothing may be written while the world cannot be opened, and it must be whole
// once it can.
static void CaseUnopenableLevel(Chunk *Source, Chunk *Target) {
  BuildWorld(Source);
  FileCopy Region = ReadCopy(REGION_FILE);
  Check(Block(LEVEL_FILE), "level.bin made unopenable");
  OpenSave(OTHER_SEED);
  Check(WorldSaveIsReadOnly(), "an unopenable level.bin makes the run read-only");
  (void)Saves(Source, 0, 0, 0, ID_B);
  (void)Saves(Source, OTHER_REGION_X, 0, 0, ID_B);
  Check(!LoadsAs(Target, 0, 0, 0, ID_A), "no chunk of it is read");
  CloseWorldSave();
  Check(IsDirectory(LEVEL_FILE) && CountEntries("world") == 2 &&
            SameAsCopy(REGION_FILE, &Region),
        "nothing written next to an unopenable level.bin");
  Check(Unblock(LEVEL_FILE), "level.bin restored");

  OpenSave(OTHER_SEED);
  Check(!WorldSaveIsReadOnly() && GetWorldSeed() == FIRST_SEED &&
            LoadsAs(Target, 0, 0, 0, ID_A),
        "the world opens as it was once level.bin does");
  CloseWorldSave();
  free(Region.Bytes);
}

#ifdef _WIN32
typedef struct {
  FILE *Lock;
  atomic_bool Done;
} LevelLock;

// Lets go of level.bin the moment a replacement for it shows up, so that a build
// that writes one gets it in place.
static void *ReleaseOnReplacement(void *Arg) {
  LevelLock *Held = (LevelLock *)Arg;
  while (!atomic_load(&Held->Done) && _access("world/level.bin.tmp", 0) != 0) {
    OsSleepMillis(1);
  }
  fclose(Held->Lock);
  return NULL;
}
#endif

// A level.bin that cannot be read but could be replaced, which a directory in
// its place does not allow: only leaving it alone keeps the seed.
static void CaseUnreadableLevel(Chunk *Source, Chunk *Target) {
  BuildWorld(Source);
  FileCopy Level = ReadCopy(LEVEL_FILE);
#ifdef _WIN32
  LevelLock Held = {.Lock = _fsopen(LEVEL_FILE, "rb", _SH_DENYRW), .Done = false};
  pthread_t Thread;
  if (Check(Held.Lock != NULL, "level.bin locked") &&
      Check(pthread_create(&Thread, NULL, ReleaseOnReplacement, &Held) == 0,
            "thread to release level.bin started")) {
    OpenSave(OTHER_SEED);
    Check(WorldSaveIsReadOnly(), "a locked level.bin makes the run read-only");
    CloseWorldSave();
    atomic_store(&Held.Done, true);
    pthread_join(Thread, NULL);
  }
#else
  // Permissions do not hold back the superuser.
  if (geteuid() != 0 && Check(chmod(LEVEL_FILE, 0) == 0, "level.bin locked")) {
    OpenSave(OTHER_SEED);
    Check(WorldSaveIsReadOnly(), "a locked level.bin makes the run read-only");
    CloseWorldSave();
    (void)chmod(LEVEL_FILE, S_IRUSR | S_IWUSR);
  }
#endif
  Check(SameAsCopy(LEVEL_FILE, &Level), "a locked level.bin is not replaced");
  free(Level.Bytes);
  OpenSave(OTHER_SEED);
  Check(GetWorldSeed() == FIRST_SEED && LoadsAs(Target, 0, 0, 0, ID_A),
        "the world opens as it was once level.bin is released");
  CloseWorldSave();
}

static void CaseUnwritableLevel(Chunk *Source, Chunk *Target) {
  (void)Target;
  Check(OsMakeDirectories("world/level.bin.tmp"), "level.bin made unwritable");
  OpenSave(FIRST_SEED);
  Check(WorldSaveIsReadOnly(), "a seed that cannot be stored makes the run "
                               "read-only");
  (void)Saves(Source, 0, 0, 0, ID_A);
  CloseWorldSave();
  Check(CountEntries("world") == 1, "no region saved without its seed");
}

typedef void (*FaultCase)(Chunk *Source, Chunk *Target);

static void RunFileCase(const char *Name, FaultCase Case, Chunk *Source,
                        Chunk *Target) {
  if (!CheckNamed(OsMakeDirectories(Name) && CHANGE_DIR(Name) == 0, Name,
                  "scratch directory entered")) {
    return;
  }
  Source->SaveUnreadable = false;
  Target->SaveUnreadable = false;
  Case(Source, Target);
  if (CHANGE_DIR("..") != 0) {
    LogFatal("PERSISTENCE_FAULT_TEST: FAIL could not leave the %s directory",
             Name);
  }
}

bool RunPersistenceFaultFileTest(void) {
  Chunk *Source = ChunkCreateStandalone();
  Chunk *Target = ChunkCreateStandalone();
  if (Check(Source != NULL && Target != NULL, "test chunks allocated") &&
      EnterScratch(FILE_SCRATCH)) {
    RunFileCase("region_errors", CaseRegionErrors, Source, Target);
    RunFileCase("region_locked", CaseRegionNeverTruncated, Source, Target);
    RunFileCase("damaged_level", CaseDamagedLevel, Source, Target);
    RunFileCase("new_world", CaseNewWorld, Source, Target);
    RunFileCase("unopenable_level", CaseUnopenableLevel, Source, Target);
    RunFileCase("unreadable_level", CaseUnreadableLevel, Source, Target);
    RunFileCase("unwritable_level", CaseUnwritableLevel, Source, Target);
    LeaveScratch(FILE_SCRATCH);
  }
  ChunkFreeStandalone(Source);
  ChunkFreeStandalone(Target);
  return Finish("files");
}

// --- world cases ------------------------------------------------------------

typedef struct {
  ServerState *Server;
  Vec3 Home;
  Vec3 Far;
  // The edited block, in the chunk at Home.
  Vec3 BlockPos;
  int Generated;
  int Edited;
  char Region[PATH_CAPACITY];
} WorldCase;

static int FloorDiv(int Value, int Divisor) {
  int Quotient = Value / Divisor;
  return (Value % Divisor < 0) ? Quotient - 1 : Quotient;
}

static Chunk *HomeChunk(const WorldCase *Case) {
  return GetChunkFromWorld(Case->Server->WorldVal,
                           (int)__builtin_floorf(Case->BlockPos.x / CHUNK_SIZE),
                           (int)__builtin_floorf(Case->BlockPos.y / CHUNK_SIZE),
                           (int)__builtin_floorf(Case->BlockPos.z / CHUNK_SIZE));
}

static int BlockNow(const WorldCase *Case) {
  return GetBlockIDFromWorld(Case->Server->WorldVal, Case->BlockPos);
}

// The loaded chunks are the volume around Center plus Kept unsaved ones: a
// chunk created twice, or one forgotten, shows here.
static bool LoadedIs(const WorldCase *Case, Vec3 Center, int Kept) {
  World *WorldVal = Case->Server->WorldVal;
  LoadVolumeStats Volume = {0};
  WorldGetLoadVolumeStats(WorldVal, Center, Case->Server->RenderDistance, &Volume);
  return WorldVal->HasLoadedOnce && WorldVal->DeferredEvictionCount == Kept &&
         WorldActiveChunkCount(WorldVal) == Volume.Chunks + Kept;
}

// Loads around Center until generation has settled and nothing is left to load.
static bool SettleAt(const WorldCase *Case, Vec3 Center) {
  World *WorldVal = Case->Server->WorldVal;
  int RenderDist = Case->Server->RenderDistance;
  double Deadline = OsGetTimeSeconds() + SETTLE_SECONDS;
  while (OsGetTimeSeconds() < Deadline) {
    UpdateWorld(WorldVal, Center, RenderDist);
    ServerUpdateWorldChunks(WorldVal);
    if (WorldVal->HasLoadedOnce &&
        WorldIsGenerationSettled(WorldVal, Center, RenderDist)) {
      return true;
    }
    OsSleepMillis(POLL_MS);
  }
  return false;
}

// One chunk at a time, so every load is a diff against the one before.
static bool WalkTo(const WorldCase *Case, Vec3 From, Vec3 To) {
  int Steps = (int)(To.x - From.x) / CHUNK_SIZE;
  int Sign = (Steps < 0) ? -1 : 1;
  bool Settled = true;
  for (int Step = 1; Step <= Steps * Sign; Step++) {
    Vec3 At = From;
    At.x += (float)(Step * Sign * CHUNK_SIZE);
    Settled = SettleAt(Case, At) && Settled;
  }
  return Settled;
}

static void CaseEvictionKeeps(WorldCase *Case) {
  World *WorldVal = Case->Server->WorldVal;
  SetBlockInWorld(WorldVal, Case->BlockPos, (BlockID)Case->Edited);
  Check(BlockNow(Case) == Case->Edited && HomeChunk(Case)->IsModified,
        "block edited");

  Check(OsMakeDirectories(Case->Region), "region made unopenable");
  Check(SettleAt(Case, Case->Far), "a jump settles though a save fails");
  Check(HomeChunk(Case) != NULL && BlockNow(Case) == Case->Edited &&
            HomeChunk(Case)->IsModified && LoadedIs(Case, Case->Far, 1),
        "a chunk that could not be saved stays loaded");

  Check(SettleAt(Case, Case->Home) && LoadedIs(Case, Case->Home, 0) &&
            BlockNow(Case) == Case->Edited,
        "a jump back takes the kept chunk up again");
  Check(WalkTo(Case, Case->Home, Case->Far) && LoadedIs(Case, Case->Far, 1) &&
            BlockNow(Case) == Case->Edited,
        "a walk away keeps it");
  Check(WalkTo(Case, Case->Far, Case->Home) && LoadedIs(Case, Case->Home, 0) &&
            BlockNow(Case) == Case->Edited,
        "a walk back takes it up again");
  Check(SettleAt(Case, Case->Far) && LoadedIs(Case, Case->Far, 1),
        "a second jump keeps it");

  // At rest: no further load request may be needed for the retry.
  Check(OsRemoveDirectory(Case->Region), "region made creatable");
  double Deadline = OsGetTimeSeconds() + RETRY_SECONDS;
  while (HomeChunk(Case) != NULL && OsGetTimeSeconds() < Deadline) {
    UpdateWorld(WorldVal, Case->Far, Case->Server->RenderDistance);
    OsSleepMillis(POLL_MS);
  }
  Check(HomeChunk(Case) == NULL && LoadedIs(Case, Case->Far, 0),
        "it is saved and evicted once the region can be written");
  Check(SettleAt(Case, Case->Home) && BlockNow(Case) == Case->Edited &&
            !HomeChunk(Case)->IsModified,
        "the edit loads from disk");
}

static void CaseUnreadableChunk(WorldCase *Case) {
  World *WorldVal = Case->Server->WorldVal;
  FileCopy Region = ReadCopy(Case->Region);
  Check(SettleAt(Case, Case->Far) && HomeChunk(Case) == NULL, "chunk evicted");
  Check(Block(Case->Region), "saved region made unopenable");
  Check(SettleAt(Case, Case->Home), "loading settles though a region is unopenable");
  Check(HomeChunk(Case) != NULL && HomeChunk(Case)->SaveUnreadable &&
            BlockNow(Case) == Case->Generated,
        "generated terrain stands in for the unreadable chunk");
  Check(Unblock(Case->Region), "saved region restored");

  // The region opens again, so only the refusal protects the saved chunk.
  SetBlockInWorld(WorldVal, Case->BlockPos, (BlockID)Case->Edited);
  Check(BlockNow(Case) == Case->Generated && !HomeChunk(Case)->IsModified,
        "a stand-in takes no edit");
  Check(SettleAt(Case, Case->Far) && LoadedIs(Case, Case->Far, 0),
        "a stand-in is evicted");
  Check(SameAsCopy(Case->Region, &Region), "the saved region is unchanged");
  Check(SettleAt(Case, Case->Home) && BlockNow(Case) == Case->Edited &&
            !HomeChunk(Case)->SaveUnreadable,
        "the saved edit loads once the region opens again");
  free(Region.Bytes);
}

bool RunPersistenceFaultWorldTest(ServerState *Server) {
  Vec3 Home = Server->PlayerVal.Position;
  WorldCase Case = {.Server = Server, .Home = Home, .Far = Home, .BlockPos = Home};
  Case.Far.x += (float)(((2 * Server->RenderDistance) + 2) * CHUNK_SIZE);
  if (!Check(WorldSaveIsReadOnly(), "server started read-only") ||
      !Check(HomeChunk(&Case) != NULL, "chunk at the spawn loaded") ||
      !EnterScratch(WORLD_SCRATCH)) {
    return Finish("world");
  }

  const Chunk *ChunkVal = HomeChunk(&Case);
  snprintf(Case.Region, sizeof(Case.Region), "world/r.%d.%d.%d.bin",
           FloorDiv(ChunkVal->ChunkX, REGION_AXIS),
           FloorDiv(ChunkVal->ChunkY, REGION_AXIS),
           FloorDiv(ChunkVal->ChunkZ, REGION_AXIS));
  Case.Generated = BlockNow(&Case);
  Case.Edited = (Case.Generated == 1) ? 2 : 1;

  // The workers are idle, so nothing reads the flag while it changes.
  WorldSaveSetReadOnly(false);
  CaseEvictionKeeps(&Case);
  CaseUnreadableChunk(&Case);
  WorldSaveSetReadOnly(true);
  LeaveScratch(WORLD_SCRATCH);
  return Finish("world");
}
