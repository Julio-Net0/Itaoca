#include "server/persistence_selftest.h"

#include "core/fileio.h"
#include "core/log.h"
#include "persistence/chunk_serial.h"
#include "persistence/world_save.h"
#include "platform/os_file.h"
#include "world/chunk.h"
#include "world/dense_pool.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define CHANGE_DIR(Path) _chdir(Path)
#else
#include <unistd.h>
#define CHANGE_DIR(Path) chdir(Path)
#endif

#define SCRATCH_DIR "persistence_selftest.tmp"
#define TEST_SEED 0x1234ABCD5678EF01ULL

enum {
  PATH_CAPACITY = 512,
  TEXT_CHARS = 160,
  // Both bytes of these ids are used, so a swapped byte order shows.
  ID_A = 0x0102,
  ID_B = 0x0304,
  ID_C = 0x0506,
  // Held by a chunk before a read, so an untouched or partly read one shows.
  ID_MARKER = 0x7777,
  SOLID_SENTINEL = -5,
  NOISE_ID_BASE = 0x1000,
  LAYER_IDS = 5,
  TRIPLE = 3,
  // Runs of a uniform chunk: 16 of 255 cells and one of 16.
  UNIFORM_RUNS = 17,
  UNIFORM_BYTES = UNIFORM_RUNS * TRIPLE,
  // The most runs that stay below the raw size of 8192 bytes.
  LAST_RLE_RUNS = 2730,
  // One run more than that: a stream that decodes and is one byte past a slot.
  OVERSIZED_RUNS = LAST_RLE_RUNS + 1,
  OVERSIZED_BYTES = OVERSIZED_RUNS * TRIPLE,
  SLOT_COUNT = 512,
  ENTRY_BYTES = 3,
  HEADER_BYTES = SLOT_COUNT * ENTRY_BYTES,
  BYTE_BITS = 8,
  BYTE_VALUE_MASK = 0xFF,
  // Offsets in level.bin: magic, format version, generator version.
  MAGIC_AT = 0,
  FORMAT_AT = 4,
  GENERATOR_AT = 16,
  OLD_FORMAT = 2,
  MAX_VISITS = 64,
  PARTIAL_BODY_BYTES = 100,
  // A chunk X in a region that no case saves to.
  FAR_CHUNK_X = 100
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
    LogError("PERSISTENCE_TEST: FAIL %s", What);
  }
  return Condition;
}

static bool CheckNamed(bool Condition, const char *Name, const char *What) {
  char Text[TEXT_CHARS];
  snprintf(Text, sizeof(Text), "%s: %s", Name, What);
  return Check(Condition, Text);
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

static int CountFiles(const char *Path) {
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

static bool WriteBytes(const char *Path, const unsigned char *Bytes, int Size) {
  FILE *File = fopen(Path, "wb");
  if (File == NULL) {
    return false;
  }
  bool Written = Size == 0 || fwrite(Bytes, 1, (size_t)Size, File) == (size_t)Size;
  return (fclose(File) == 0) && Written;
}

static bool PatchBytes(const char *Path, long Offset, const void *Bytes,
                       size_t Size) {
  FILE *File = fopen(Path, "r+b");
  if (File == NULL) {
    return false;
  }
  bool Written = fseek(File, Offset, SEEK_SET) == 0 &&
                 fwrite(Bytes, 1, Size, File) == Size;
  return (fclose(File) == 0) && Written;
}

static bool SameFile(const char *Path, const unsigned char *Bytes, int Size) {
  int NowSize = 0;
  unsigned char *Now = ReadBinaryFile(Path, &NowSize);
  bool Same = Now != NULL && Bytes != NULL && NowSize == Size &&
              memcmp(Now, Bytes, (size_t)Size) == 0;
  free(Now);
  return Same;
}

// --- chunks -----------------------------------------------------------------

static BlockID *Cells(Chunk *ChunkVal) { return &(*ChunkVal->Blocks)[0][0][0]; }

static void FillUniform(Chunk *ChunkVal, BlockID Id) {
  for (int Idx = 0; Idx < (int)CHUNK_VOLUME; Idx++) {
    Cells(ChunkVal)[Idx] = Id;
  }
}

static void FillLayers(Chunk *ChunkVal) {
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        int Id = (Y % LAYER_IDS == 0) ? BLOCK_ID_AIR : ID_A + (Y % LAYER_IDS);
        (*ChunkVal->Blocks)[X][Y][Z] = (BlockID)((X == Z) ? ID_C : Id);
      }
    }
  }
}

// Every cell differs from the one before it.
static void FillDistinct(Chunk *ChunkVal) {
  for (int Idx = 0; Idx < (int)CHUNK_VOLUME; Idx++) {
    Cells(ChunkVal)[Idx] = (BlockID)(NOISE_ID_BASE + Idx);
  }
}

// Exactly Runs runs, the first ones of two cells and the rest of one.
static void FillRuns(Chunk *ChunkVal, int Runs) {
  int Doubled = (int)CHUNK_VOLUME - Runs;
  int Idx = 0;
  for (int Run = 0; Run < Runs; Run++) {
    BlockID Id = (BlockID)((Run % 2 == 0) ? ID_A : ID_B);
    Cells(ChunkVal)[Idx++] = Id;
    if (Run < Doubled) {
      Cells(ChunkVal)[Idx++] = Id;
    }
  }
}

static int SolidCells(const Chunk *ChunkVal) {
  int Count = 0;
  for (unsigned Cell = 0; Cell < CHUNK_VOLUME; Cell++) {
    Count += (ChunkGetCell(ChunkVal, Cell) != BLOCK_ID_AIR) ? 1 : 0;
  }
  return Count;
}

static bool SameCells(const Chunk *A, const Chunk *B) {
  for (unsigned Cell = 0; Cell < CHUNK_VOLUME; Cell++) {
    if (ChunkGetCell(A, Cell) != ChunkGetCell(B, Cell)) {
      return false;
    }
  }
  return true;
}

static bool AllCells(const Chunk *ChunkVal, BlockID Id) {
  for (unsigned Cell = 0; Cell < CHUNK_VOLUME; Cell++) {
    if (ChunkGetCell(ChunkVal, Cell) != Id) {
      return false;
    }
  }
  return true;
}

static void Place(Chunk *ChunkVal, int X, int Y, int Z) {
  ChunkVal->ChunkX = X;
  ChunkVal->ChunkY = Y;
  ChunkVal->ChunkZ = Z;
}

// --- chunk encoding ---------------------------------------------------------

static void RoundTrip(const char *Name, const Chunk *Source, Chunk *Target,
                      Chunk *Pooled, bool ExpectRaw, int ExpectSize) {
  uint8_t Buffer[CHUNK_SERIAL_MAX_BYTES];
  bool IsRaw = !ExpectRaw;
  int Size = ChunkSerialize(Source, Buffer, &IsRaw);
  CheckNamed(IsRaw == ExpectRaw, Name, "encoded in the expected form");
  CheckNamed(Size == ExpectSize, Name, "encoded size");

  Chunk *Targets[] = {Target, Pooled};
  FillUniform(Target, ID_MARKER);
  for (int Idx = 0; Idx < 2; Idx++) {
    Targets[Idx]->IsDirty = false;
    Targets[Idx]->SolidBlockCount = SOLID_SENTINEL;
    CheckNamed(ChunkDeserialize(Targets[Idx], Buffer, Size, IsRaw), Name,
               "decodes");
    CheckNamed(SameCells(Source, Targets[Idx]), Name, "same blocks back");
    CheckNamed(Targets[Idx]->SolidBlockCount == SolidCells(Source), Name,
               "solid block count");
    CheckNamed(Targets[Idx]->IsDirty, Name, "marked for meshing");
  }
}

static void Rejects(const char *Name, Chunk *Target, const uint8_t *Buffer,
                    int Size, bool IsRaw) {
  FillUniform(Target, ID_MARKER);
  CheckNamed(!ChunkDeserialize(Target, Buffer, Size, IsRaw), Name, "rejected");
  CheckNamed(AllCells(Target, ID_MARKER), Name, "leaves the chunk alone");
}

static void TestRoundTrips(Chunk *Source, Chunk *Target, Chunk *Pooled) {
  ChunkResetStorage(Pooled, ID_B);
  Chunk Uniform = *Pooled;
  RoundTrip("uniform stored chunk", &Uniform, Target, Pooled, false,
            UNIFORM_BYTES);
  Check(Pooled->IsUniform && Pooled->Blocks == NULL && Pooled->Packed == NULL,
        "uniform stream loads without a block buffer");

  ChunkResetStorage(&Uniform, BLOCK_ID_AIR);
  RoundTrip("all-air chunk", &Uniform, Target, Pooled, false, UNIFORM_BYTES);

  FillUniform(Source, ID_A);
  RoundTrip("uniform dense chunk", Source, Target, Pooled, false,
            UNIFORM_BYTES);

  FillLayers(Source);
  uint8_t Buffer[CHUNK_SERIAL_MAX_BYTES];
  bool IsRaw = false;
  int Mixed = ChunkSerialize(Source, Buffer, &IsRaw);
  Check(Mixed % TRIPLE == 0 && Mixed > UNIFORM_BYTES, "mixed chunk is a run list");
  RoundTrip("mixed chunk", Source, Target, Pooled, false, Mixed);

  FillRuns(Source, LAST_RLE_RUNS);
  RoundTrip("longest run list", Source, Target, Pooled, false,
            LAST_RLE_RUNS * TRIPLE);
  FillRuns(Source, LAST_RLE_RUNS + 1);
  RoundTrip("one run too many", Source, Target, Pooled, true,
            CHUNK_SERIAL_MAX_BYTES);

  FillDistinct(Source);
  RoundTrip("high-entropy chunk", Source, Target, Pooled, true,
            CHUNK_SERIAL_MAX_BYTES);
}

static void TestMalformed(Chunk *Source, Chunk *Target) {
  // Zeroed past the encoded runs, and longer than a raw chunk.
  uint8_t Buffer[CHUNK_SERIAL_MAX_BYTES + TRIPLE] = {0};
  bool IsRaw = false;
  FillUniform(Source, ID_A);
  if (!Check(ChunkSerialize(Source, Buffer, &IsRaw) == UNIFORM_BYTES && !IsRaw,
             "uniform run list to corrupt")) {
    return;
  }
  // The last triple is whole in the buffer, so only the size gives these away.
  Rejects("size one short of a triple", Target, Buffer, UNIFORM_BYTES - 1, false);
  Rejects("size two short of a triple", Target, Buffer, UNIFORM_BYTES - 2, false);
  Rejects("empty run list", Target, Buffer, 0, false);
  Rejects("negative size", Target, Buffer, -TRIPLE, false);

  // An extra triple of length 0 leaves the sum at CHUNK_VOLUME.
  Buffer[UNIFORM_BYTES] = (uint8_t)ID_A;
  Rejects("run of 0", Target, Buffer, UNIFORM_BYTES + TRIPLE, false);

  uint8_t LastRun = Buffer[UNIFORM_BYTES - 1];
  Buffer[UNIFORM_BYTES - 1] = (uint8_t)(LastRun + 1U);
  Rejects("runs summing to 4097", Target, Buffer, UNIFORM_BYTES, false);
  Buffer[UNIFORM_BYTES - 1] = (uint8_t)(LastRun - 1U);
  Rejects("runs summing to 4095", Target, Buffer, UNIFORM_BYTES, false);

  Rejects("raw size 0", Target, Buffer, 0, true);
  Rejects("raw size 8190", Target, Buffer, CHUNK_SERIAL_MAX_BYTES - 2, true);
  Rejects("raw size 8191", Target, Buffer, CHUNK_SERIAL_MAX_BYTES - 1, true);
  Rejects("raw size 8193", Target, Buffer, CHUNK_SERIAL_MAX_BYTES + 1, true);
  Rejects("raw size 8194", Target, Buffer, CHUNK_SERIAL_MAX_BYTES + 2, true);
}

// --- world save -------------------------------------------------------------

static void OpenSave(bool ReadOnly) {
  WorldSaveSetReadOnly(ReadOnly);
  InitWorldSave();
}

static bool Loads(Chunk *Target, int X, int Y, int Z) {
  Place(Target, X, Y, Z);
  FillUniform(Target, ID_MARKER);
  Target->IsModified = true;
  return LoadChunkFromDisk(Target);
}

static void Misses(const char *Name, Chunk *Target, int X, int Y, int Z) {
  CheckNamed(!Loads(Target, X, Y, Z), Name, "does not load");
  CheckNamed(AllCells(Target, ID_MARKER), Name, "leaves the chunk alone");
}

static void SavesAndLoads(const char *Name, Chunk *Source, Chunk *Target) {
  CheckNamed(SaveChunkToDisk(Source), Name, "saves");
  CheckNamed(Loads(Target, Source->ChunkX, Source->ChunkY, Source->ChunkZ), Name,
             "loads");
  CheckNamed(SameCells(Source, Target), Name, "same blocks back");
  CheckNamed(!Target->IsModified, Name, "loaded chunk is not modified");
}

static void CaseSaveLoad(Chunk *Source, Chunk *Target) {
  OpenSave(false);
  Place(Source, 1, 2, 3);
  FillLayers(Source);
  Source->IsModified = true;
  SavesAndLoads("run-length chunk", Source, Target);

  Place(Source, 2, 2, 3);
  FillDistinct(Source);
  SavesAndLoads("raw chunk", Source, Target);

  // The same slot, now with a much shorter body.
  FillUniform(Source, ID_B);
  SavesAndLoads("overwritten chunk", Source, Target);

  Misses("unsaved chunk of a saved region", Target, 3, 2, 3);
  Misses("chunk of a missing region", Target, FAR_CHUNK_X, 0, 0);

  // A current level.bin keeps the world where it is.
  CloseWorldSave();
  OpenSave(false);
  Check(GetWorldSeed() == TEST_SEED, "reopened world keeps its seed");
  Check(Loads(Target, 2, 2, 3) && SameCells(Source, Target),
        "reopened world keeps its chunks");
  CloseWorldSave();
}

typedef struct {
  const char *Region;
  int X;
  int Y;
  int Z;
  int Slot;
} SlotCase;

static const SlotCase SLOTS[] = {
    {"world/r.0.0.0.bin", 0, 0, 0, 0},
    {"world/r.0.0.0.bin", 1, 1, 1, 73},
    {"world/r.0.0.0.bin", 7, 7, 7, 511},
    {"world/r.1.0.0.bin", 8, 0, 0, 0},
    {"world/r.-1.-1.-1.bin", -1, -1, -1, 511},
    {"world/r.-1.-1.-1.bin", -7, -7, -7, 73},
    {"world/r.-1.0.0.bin", -8, 0, 0, 0},
    {"world/r.-2.0.0.bin", -9, 0, 3, 451},
};

enum { SLOT_CASES = sizeof(SLOTS) / sizeof(SLOTS[0]), SLOT_REGIONS = 5 };

typedef struct {
  int Count;
  int Positions[MAX_VISITS][3];
} Visits;

static void RecordVisit(void *UserData, int ChunkX, int ChunkY, int ChunkZ) {
  Visits *Seen = (Visits *)UserData;
  if (Seen->Count < MAX_VISITS) {
    Seen->Positions[Seen->Count][0] = ChunkX;
    Seen->Positions[Seen->Count][1] = ChunkY;
    Seen->Positions[Seen->Count][2] = ChunkZ;
  }
  Seen->Count++;
}

static int TimesVisited(const Visits *Seen, const SlotCase *Slot) {
  int Times = 0;
  for (int Idx = 0; Idx < Seen->Count && Idx < MAX_VISITS; Idx++) {
    Times += (Seen->Positions[Idx][0] == Slot->X &&
              Seen->Positions[Idx][1] == Slot->Y &&
              Seen->Positions[Idx][2] == Slot->Z)
                 ? 1
                 : 0;
  }
  return Times;
}

static bool SlotHeld(const SlotCase *Slot) {
  int Size = 0;
  unsigned char *Bytes = ReadBinaryFile(Slot->Region, &Size);
  bool Held = Bytes != NULL && Size > HEADER_BYTES &&
              (Bytes[(size_t)Slot->Slot * ENTRY_BYTES] & 1U) != 0U;
  free(Bytes);
  return Held;
}

static void FillSlotCase(Chunk *ChunkVal, int Idx) {
  Place(ChunkVal, SLOTS[Idx].X, SLOTS[Idx].Y, SLOTS[Idx].Z);
  FillUniform(ChunkVal, (BlockID)(ID_A + Idx));
}

static void CaseRegions(Chunk *Source, Chunk *Target) {
  OpenSave(false);
  for (int Idx = 0; Idx < SLOT_CASES; Idx++) {
    FillSlotCase(Source, Idx);
    Check(SaveChunkToDisk(Source), "chunk at either sign saves");
  }
  // All saved first, so a shared slot would show as another chunk's blocks.
  for (int Idx = 0; Idx < SLOT_CASES; Idx++) {
    const SlotCase *Slot = &SLOTS[Idx];
    char Name[TEXT_CHARS];
    snprintf(Name, sizeof(Name), "chunk (%d, %d, %d)", Slot->X, Slot->Y, Slot->Z);
    CheckNamed(SlotHeld(Slot), Name, "in its region file and slot");
    FillSlotCase(Source, Idx);
    CheckNamed(Loads(Target, Slot->X, Slot->Y, Slot->Z) &&
                   SameCells(Source, Target),
               Name, "loads its own blocks");
  }
  Check(CountFiles("world") == SLOT_REGIONS + 1,
        "one file per region besides level.bin");

  // Not region files, or one too short to hold a header.
  unsigned char Stray[HEADER_BYTES];
  memset(Stray, BYTE_VALUE_MASK, sizeof(Stray));
  Check(WriteBytes("world/r.5.5.bin", Stray, HEADER_BYTES) &&
            WriteBytes("world/r.3.3.3.bin.tmp", Stray, HEADER_BYTES) &&
            WriteBytes("world/r.4.4.4.bin", Stray, ENTRY_BYTES * 4),
        "stray files written");

  Visits Seen = {0};
  WorldSaveForEachSavedChunk(RecordVisit, &Seen);
  Check(Seen.Count == SLOT_CASES, "visitor lists as many chunks as were saved");
  for (int Idx = 0; Idx < SLOT_CASES; Idx++) {
    Check(TimesVisited(&Seen, &SLOTS[Idx]) == 1,
          "visitor lists every saved chunk once");
  }
  CloseWorldSave();
}

static bool PatchEntry(int Flags, int DataSize) {
  unsigned char Entry[ENTRY_BYTES] = {
      (unsigned char)Flags, (unsigned char)(DataSize & BYTE_VALUE_MASK),
      (unsigned char)((unsigned)DataSize >> BYTE_BITS)};
  return PatchBytes("world/r.0.0.0.bin", 0, Entry, sizeof(Entry));
}

static void CaseBadEntry(Chunk *Source, Chunk *Target) {
  OpenSave(false);
  Place(Source, 0, 0, 0);
  FillDistinct(Source);
  SavesAndLoads("chunk before its header is corrupted", Source, Target);

  // Flag bits of a header entry: 1 is present, 2 is raw.
  Check(PatchEntry(3, UINT16_MAX), "header patched");
  Misses("data size 65535", Target, 0, 0, 0);
  Check(PatchEntry(2, CHUNK_SERIAL_MAX_BYTES), "header patched");
  Misses("entry without the present flag", Target, 0, 0, 0);

  // A stream that would decode, so only the size check stands between it and
  // the slot-sized read buffer.
  static unsigned char Region[HEADER_BYTES + OVERSIZED_BYTES];
  for (int Idx = 0; Idx < OVERSIZED_RUNS; Idx++) {
    unsigned char *Run = &Region[HEADER_BYTES + ((size_t)Idx * TRIPLE)];
    Run[0] = (unsigned char)ID_A;
    Run[2] = (Idx < (int)CHUNK_VOLUME - OVERSIZED_RUNS) ? 2 : 1;
  }
  Check(WriteBytes("world/r.0.0.0.bin", Region, sizeof(Region)) &&
            PatchEntry(1, OVERSIZED_BYTES),
        "oversized region written");
  Misses("decodable data one byte past the slot", Target, 0, 0, 0);
  CloseWorldSave();
}

static void CaseTruncated(Chunk *Source, Chunk *Target) {
  OpenSave(false);
  Place(Source, 0, 0, 0);
  FillDistinct(Source);
  SavesAndLoads("chunk before its region is truncated", Source, Target);

  int Size = 0;
  unsigned char *Good = ReadBinaryFile("world/r.0.0.0.bin", &Size);
  if (Check(Good != NULL && Size == HEADER_BYTES + CHUNK_SERIAL_MAX_BYTES,
            "region file read")) {
    const int LENGTHS[] = {0, ENTRY_BYTES - 1, HEADER_BYTES, HEADER_BYTES + PARTIAL_BODY_BYTES,
                           Size - 1};
    for (size_t Idx = 0; Idx < sizeof(LENGTHS) / sizeof(LENGTHS[0]); Idx++) {
      char Name[TEXT_CHARS];
      snprintf(Name, sizeof(Name), "region cut to %d bytes", LENGTHS[Idx]);
      CheckNamed(WriteBytes("world/r.0.0.0.bin", Good, LENGTHS[Idx]), Name,
                 "written");
      Misses(Name, Target, 0, 0, 0);
    }
    Check(WriteBytes("world/r.0.0.0.bin", Good, 0), "region emptied");
    SavesAndLoads("chunk saved over an emptied region", Source, Target);
  }
  free(Good);
  CloseWorldSave();
}

// A saved world with chunk (0, 0, 0) in it, whose level.bin then gets Size
// bytes at Offset replaced.
static bool BuildPatchedWorld(Chunk *Source, Chunk *Target, long Offset,
                              const void *Bytes, size_t Size) {
  OpenSave(false);
  Place(Source, 0, 0, 0);
  FillLayers(Source);
  SavesAndLoads("chunk of a world to be replaced", Source, Target);
  CloseWorldSave();
  return Check(PatchBytes("world/level.bin", Offset, Bytes, Size),
               "level.bin patched");
}

// Name of a directory next to "world" that holds its region file.
static bool FindBackup(char *Out, size_t Capacity) {
  DIR *Dir = opendir(".");
  if (Dir == NULL) {
    return false;
  }
  bool Found = false;
  for (struct dirent *Entry = readdir(Dir); !Found && Entry != NULL;
       Entry = readdir(Dir)) {
    if (strncmp(Entry->d_name, "world_", strlen("world_")) != 0) {
      continue;
    }
    char Region[PATH_CAPACITY];
    snprintf(Region, sizeof(Region), "%s/r.0.0.0.bin", Entry->d_name);
    FILE *File = fopen(Region, "rb");
    if (File != NULL) {
      fclose(File);
      snprintf(Out, Capacity, "%s", Entry->d_name);
      Found = true;
    }
  }
  closedir(Dir);
  return Found;
}

// Opening the patched world must keep it whole under another name and start an
// empty one.
static void MovesAside(const char *Name, Chunk *Target,
                       const char *ExpectedBackup) {
  int LevelSize = 0;
  unsigned char *Level = ReadBinaryFile("world/level.bin", &LevelSize);
  OpenSave(false);
  char Backup[PATH_CAPACITY] = "";
  if (CheckNamed(FindBackup(Backup, sizeof(Backup)), Name,
                 "old world moved aside")) {
    Misses(Name, Target, 0, 0, 0);
    CheckNamed(ExpectedBackup == NULL || strcmp(Backup, ExpectedBackup) == 0,
               Name, "backup name");
    char Path[PATH_CAPACITY * 2];
    snprintf(Path, sizeof(Path), "%s/level.bin", Backup);
    CheckNamed(SameFile(Path, Level, LevelSize), Name,
               "old level.bin kept as it was");
  }
  CloseWorldSave();
  free(Level);
}

static void CaseOldGenerator(Chunk *Source, Chunk *Target) {
  uint32_t Version = (uint32_t)WORLDGEN_VERSION - 1U;
  char Backup[PATH_CAPACITY];
  snprintf(Backup, sizeof(Backup), "world_gen%u_backup", (unsigned)Version);
  if (BuildPatchedWorld(Source, Target, GENERATOR_AT, &Version,
                        sizeof(Version))) {
    MovesAside("old generator version", Target, Backup);
  }
}

static void CaseOldFormat(Chunk *Source, Chunk *Target) {
  uint32_t Version = OLD_FORMAT;
  if (BuildPatchedWorld(Source, Target, FORMAT_AT, &Version, sizeof(Version))) {
    MovesAside("old format version", Target, "world_v2_backup");
  }
}

static void CaseBadMagic(Chunk *Source, Chunk *Target) {
  if (BuildPatchedWorld(Source, Target, MAGIC_AT, "XXXX", 4)) {
    MovesAside("bad magic in level.bin", Target, NULL);
  }
}

static void CaseReadOnly(Chunk *Source, Chunk *Target) {
  OpenSave(true);
  Place(Source, 0, 0, 0);
  FillLayers(Source);
  Check(SaveChunkToDisk(Source), "read-only save reports success");
  Misses("read-only load without a world", Target, 0, 0, 0);
  Check(CountFiles(".") == 0, "read-only run creates nothing");
  CloseWorldSave();

  OpenSave(false);
  SavesAndLoads("chunk of a world to be read", Source, Target);
  CloseWorldSave();

  int RegionSize = 0;
  int LevelSize = 0;
  unsigned char *Region = ReadBinaryFile("world/r.0.0.0.bin", &RegionSize);
  unsigned char *Level = ReadBinaryFile("world/level.bin", &LevelSize);
  OpenSave(true);
  FillUniform(Source, ID_B);
  Check(SaveChunkToDisk(Source), "read-only save over a chunk");
  Place(Source, FAR_CHUNK_X, 0, 0);
  Check(SaveChunkToDisk(Source), "read-only save of a new region");
  Misses("read-only load of a saved chunk", Target, 0, 0, 0);
  Visits Seen = {0};
  WorldSaveForEachSavedChunk(RecordVisit, &Seen);
  Check(Seen.Count == 0, "read-only visitor lists nothing");
  CloseWorldSave();
  Check(CountFiles("world") == 2 && CountFiles(".") == 1 &&
            SameFile("world/r.0.0.0.bin", Region, RegionSize) &&
            SameFile("world/level.bin", Level, LevelSize),
        "read-only run leaves the world byte for byte");
  free(Region);
  free(Level);
}

typedef void (*SaveCase)(Chunk *Source, Chunk *Target);

// Each case gets an empty working directory, so its "world" is its own.
static void RunSaveCase(const char *Name, SaveCase Case, Chunk *Source,
                        Chunk *Target) {
  if (!CheckNamed(OsMakeDirectories(Name) && CHANGE_DIR(Name) == 0, Name,
                  "scratch directory entered")) {
    return;
  }
  if (CheckNamed(!IsDirectory("world"), Name, "starts without a world")) {
    Case(Source, Target);
  }
  if (CHANGE_DIR("..") != 0) {
    LogFatal("PERSISTENCE_TEST: FAIL could not leave the %s directory", Name);
  }
}

static void TestWorldSave(Chunk *Source, Chunk *Target) {
  RemoveTree(SCRATCH_DIR);
  if (!Check(OsMakeDirectories(SCRATCH_DIR) && CHANGE_DIR(SCRATCH_DIR) == 0,
             "scratch directory entered")) {
    return;
  }
  WorldSaveSetSeedOverride(TEST_SEED);
  RunSaveCase("save_load", CaseSaveLoad, Source, Target);
  RunSaveCase("regions", CaseRegions, Source, Target);
  RunSaveCase("bad_entry", CaseBadEntry, Source, Target);
  RunSaveCase("truncated", CaseTruncated, Source, Target);
  RunSaveCase("old_generator", CaseOldGenerator, Source, Target);
  RunSaveCase("old_format", CaseOldFormat, Source, Target);
  RunSaveCase("bad_magic", CaseBadMagic, Source, Target);
  RunSaveCase("read_only", CaseReadOnly, Source, Target);
  if (CHANGE_DIR("..") != 0) {
    LogFatal("PERSISTENCE_TEST: FAIL could not leave the scratch directory");
  }
  RemoveTree(SCRATCH_DIR);
  Check(!IsDirectory(SCRATCH_DIR), "scratch directory removed");
}

bool RunPersistenceSelfTest(void) {
  Chunk *Source = ChunkCreateStandalone();
  Chunk *Target = ChunkCreateStandalone();
  Chunk *Pooled = (Chunk *)calloc(1, sizeof(Chunk));
  DenseBlockPool *Pool = (DenseBlockPool *)malloc(sizeof(DenseBlockPool));
  if (Check(Source != NULL && Target != NULL && Pooled != NULL && Pool != NULL,
            "test chunks allocated")) {
    DensePoolInit(Pool);
    Pooled->Pool = Pool;
    TestRoundTrips(Source, Target, Pooled);
    TestMalformed(Source, Target);
    TestWorldSave(Source, Target);
    ChunkResetStorage(Pooled, BLOCK_ID_AIR);
    DensePoolDestroy(Pool);
  }
  ChunkFreeStandalone(Source);
  ChunkFreeStandalone(Target);
  free(Pooled);
  free(Pool);

  const Tally *Counts = GetTally();
  if (Counts->Failures > 0) {
    return false;
  }
  LogInfo("PERSISTENCE_TEST: PASS %d checks", Counts->Checks);
  return true;
}
