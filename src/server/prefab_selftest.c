#include "server/prefab_selftest.h"

#include "core/log.h"
#include "platform/os_file.h"
#include "platform/os_time.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/prefab.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRATCH_DIR "prefab_selftest.tmp"

enum {
  PATH_CAPACITY = 128,
  TEXT_CHARS = 160,
  AXES = 3,
  AXIS_Y = 1,
  AXIS_Z = 2,
  // Where every test stamps its anchor in the chunk at the origin.
  STAMP_AT = 8,
  // The turned prefab: a 9x5x9 box around its anchor, which keeps every offset
  // inside it under any orientation.
  TURN_CELLS = 6,
  TURN_SIZE_XZ = 9,
  TURN_SIZE_Y = 5,
  TURN_CENTER_XZ = 4,
  TURN_CENTER_Y = 1,
  ORIENTATIONS = 8,
  QUARTER_TURN = 1,
  QUARTER_TURNS = 4,
  MIRROR = 4,
  // The concurrent test.
  STAMPERS = 4,
  REPLACEMENTS = 300,
  // Every so many replacements a prefab of a new name is added too.
  ADD_EVERY = 3
};

static const double STAMP_WAIT_SECONDS = 20.0;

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
    LogError("PREFAB_TEST: FAIL %s", What);
  }
  return Condition;
}

static bool CheckNamed(bool Condition, const char *Name, const char *What) {
  char Text[TEXT_CHARS];
  snprintf(Text, sizeof(Text), "%s: %s", Name, What);
  return Check(Condition, Text);
}

// --- files ------------------------------------------------------------------

static void ScratchPath(char *Out, size_t Size, const char *File) {
  snprintf(Out, Size, "%s/%s", SCRATCH_DIR, File);
}

static bool WriteScratch(const char *File, const char *Text) {
  char Path[PATH_CAPACITY];
  ScratchPath(Path, sizeof(Path), File);
  FILE *Out = fopen(Path, "wb");
  if (Out == NULL) {
    return false;
  }
  bool Written = fputs(Text, Out) >= 0;
  return (fclose(Out) == 0) && Written;
}

static void RemoveScratch(const char *File) {
  char Path[PATH_CAPACITY];
  ScratchPath(Path, sizeof(Path), File);
  (void)remove(Path);
}

static bool RegisterScratch(const char *File) {
  char Path[PATH_CAPACITY];
  ScratchPath(Path, sizeof(Path), File);
  return RegisterPrefabFile(Path);
}

// Writes Text to a scratch file, registers it and removes the file.
static bool RegisterText(const char *Text) {
  const char *const FILE_NAME = "prefab.json";
  if (!Check(WriteScratch(FILE_NAME, Text), "scratch file written")) {
    return false;
  }
  bool Registered = RegisterScratch(FILE_NAME);
  RemoveScratch(FILE_NAME);
  return Registered;
}

// A box of one block, filled, as a prefab file. Origin NULL leaves it out.
static bool WriteBox(const char *File, const char *Name, const int Size[AXES],
                     const int *Origin, const char *Block) {
  char Path[PATH_CAPACITY];
  ScratchPath(Path, sizeof(Path), File);
  FILE *Out = fopen(Path, "wb");
  if (Out == NULL) {
    return false;
  }
  fprintf(Out, "{\"name\":\"%s\",\"size\":[%d,%d,%d],\"palette\":[\"%s\"],",
          Name, Size[0], Size[AXIS_Y], Size[AXIS_Z], Block);
  if (Origin != NULL) {
    fprintf(Out, "\"origin\":[%d,%d,%d],", Origin[0], Origin[AXIS_Y],
            Origin[AXIS_Z]);
  }
  fprintf(Out, "\"blocks\":[");
  const char *Separator = "";
  for (int X = 0; X < Size[0]; X++) {
    for (int Y = 0; Y < Size[AXIS_Y]; Y++) {
      for (int Z = 0; Z < Size[AXIS_Z]; Z++) {
        fprintf(Out, "%s[%d,%d,%d,0]", Separator, X, Y, Z);
        Separator = ",";
      }
    }
  }
  fprintf(Out, "]}");
  bool Written = ferror(Out) == 0;
  return (fclose(Out) == 0) && Written;
}

// --- registration -----------------------------------------------------------

static const char *const KEEP_JSON =
    "{\"name\":\"keep\",\"size\":[3,2,1],\"palette\":[\"Stone\",\"Dirt\"],"
    "\"origin\":[2,0,0],\"allowMirror\":false,"
    "\"blocks\":[[0,0,0,0],[2,1,0,1]]}";
static const char *const OTHER_JSON =
    "{\"name\":\"other\",\"size\":[1,1,1],\"palette\":[\"Dirt\"],"
    "\"blocks\":[[0,0,0,0]]}";

static bool HasCell(const Prefab *PrefabVal, int Index, int X, int Y, int Z,
                    const char *Block) {
  if (Index >= PrefabVal->CellCount) {
    return false;
  }
  PrefabCell Cell = PrefabVal->Cells[Index];
  return Cell.X == X && Cell.Y == Y && Cell.Z == Z &&
         (int)Cell.BlockId == GetBlockIdByName(Block);
}

// Whether PrefabVal is what KEEP_JSON describes.
static bool IsKeep(const Prefab *PrefabVal) {
  return PrefabVal != NULL && strcmp(PrefabVal->Name, "keep") == 0 &&
         PrefabVal->SizeX == 3 && PrefabVal->SizeY == 2 &&
         PrefabVal->SizeZ == 1 && PrefabVal->HasOrigin &&
         PrefabVal->OriginX == 2 && PrefabVal->OriginY == 0 &&
         PrefabVal->OriginZ == 0 && PrefabVal->AllowRotation &&
         !PrefabVal->AllowMirror && PrefabVal->CellCount == 2 &&
         HasCell(PrefabVal, 0, 0, 0, 0, "Stone") &&
         HasCell(PrefabVal, 1, 2, 1, 0, "Dirt");
}

static bool FillRegistry(void) {
  InitPrefabRegistry();
  return Check(RegisterText(KEEP_JSON) && RegisterText(OTHER_JSON) &&
                   GetLoadedPrefabsCount() == 2 && IsKeep(GetPrefab("keep")),
               "two prefabs registered");
}

static void TestRejected(void) {
  static const struct {
    const char *Name;
    // NULL for a file that does not exist.
    const char *Text;
  } CASES[] = {
      {"missing file", NULL},
      {"empty file", ""},
      {"cut off JSON", "{\"name\":\"keep\",\"size\":[1,1,1],"},
      {"no name",
       "{\"size\":[1,1,1],\"palette\":[\"Stone\"],\"blocks\":[[0,0,0,0]]}"},
      {"zero size", "{\"name\":\"keep\",\"size\":[1,0,1],\"palette\":[\"Stone\"],"
                    "\"blocks\":[[0,0,0,0]]}"},
      {"size over the footprint limit",
       "{\"name\":\"keep\",\"size\":[17,1,1],\"palette\":[\"Stone\"],"
       "\"blocks\":[[0,0,0,0]]}"},
      {"empty palette", "{\"name\":\"keep\",\"size\":[1,1,1],\"palette\":[],"
                        "\"blocks\":[[0,0,0,0]]}"},
      {"no blocks",
       "{\"name\":\"new\",\"size\":[1,1,1],\"palette\":[\"Stone\"]}"}};
  if (!FillRegistry()) {
    return;
  }
  const Prefab *Keep = GetPrefabByIndex(0);
  const Prefab *Other = GetPrefabByIndex(1);
  for (size_t Idx = 0; Idx < sizeof(CASES) / sizeof(CASES[0]); Idx++) {
    bool Registered = (CASES[Idx].Text != NULL) ? RegisterText(CASES[Idx].Text)
                                                : RegisterScratch("absent.json");
    CheckNamed(!Registered, CASES[Idx].Name, "rejected");
    CheckNamed(GetLoadedPrefabsCount() == 2 && GetPrefabByIndex(2) == NULL,
               CASES[Idx].Name, "count unchanged");
    CheckNamed(GetPrefabByIndex(0) == Keep && IsKeep(Keep) &&
                   GetPrefabByIndex(1) == Other &&
                   HasCell(Other, 0, 0, 0, 0, "Dirt"),
               CASES[Idx].Name, "registered prefabs unchanged");
  }
}

// The loader leaves out a cell it cannot use and keeps the rest of the prefab.
static void TestBadCells(void) {
  if (!FillRegistry()) {
    return;
  }
  const Prefab *Keep = GetPrefabByIndex(0);
  Check(RegisterText("{\"name\":\"cells\",\"size\":[2,2,2],"
                     "\"palette\":[\"Stone\",\"no such block\"],"
                     "\"blocks\":[[2,0,0,0],[0,2,0,0],[0,0,2,0],[-1,0,0,0],"
                     "[0,0,0,2],[0,0,0,1],[0,0,0],[1,1,1,0]]}"),
        "prefab with bad cells registered");
  const Prefab *Cells = GetPrefab("cells");
  Check(Cells != NULL && Cells->CellCount == 1 &&
            HasCell(Cells, 0, 1, 1, 1, "Stone"),
        "only the valid cell is kept");
  Check(GetLoadedPrefabsCount() == 3 && GetPrefabByIndex(0) == Keep &&
            IsKeep(Keep),
        "bad cells leave the other prefabs alone");
}

static void TestReplace(void) {
  if (!FillRegistry()) {
    return;
  }
  const Prefab *Old = GetPrefab("keep");
  const Prefab *Other = GetPrefab("other");
  Check(RegisterText("{\"name\":\"keep\",\"size\":[1,1,2],"
                     "\"palette\":[\"Dirt\"],\"blocks\":[[0,0,1,0]]}"),
        "replacement registered");
  const Prefab *New = GetPrefab("keep");
  Check(GetLoadedPrefabsCount() == 2 && GetPrefabIndexByName("keep") == 0 &&
            GetPrefabByIndex(0) == New && GetPrefabByIndex(1) == Other,
        "replacement takes the same index");
  Check(New != NULL && New->SizeX == 1 && New->SizeY == 1 && New->SizeZ == 2 &&
            !New->HasOrigin && New->AllowMirror && New->CellCount == 1 &&
            HasCell(New, 0, 0, 0, 1, "Dirt"),
        "replacement holds the new content only");
  // A worker may still hold the old one.
  Check(IsKeep(Old), "replaced prefab stays intact");
}

// --- orientation ------------------------------------------------------------

typedef struct {
  int At[TURN_CELLS][AXES];
} OffsetSet;

static bool SameOffsets(const OffsetSet *A, const OffsetSet *B) {
  return memcmp(A, B, sizeof(*A)) == 0;
}

// Registers a prefab whose cells lie at the offsets In from its anchor and
// returns where Orientation puts them, in the same order.
static bool Turn(const OffsetSet *In, int Orientation, OffsetSet *Out) {
  char Text[PATH_CAPACITY * TURN_CELLS];
  int Used = snprintf(Text, sizeof(Text),
                      "{\"name\":\"turn\",\"size\":[%d,%d,%d],"
                      "\"palette\":[\"Stone\"],\"origin\":[%d,%d,%d],"
                      "\"blocks\":[",
                      TURN_SIZE_XZ, TURN_SIZE_Y, TURN_SIZE_XZ, TURN_CENTER_XZ,
                      TURN_CENTER_Y, TURN_CENTER_XZ);
  for (int Idx = 0; Idx < TURN_CELLS; Idx++) {
    Used += snprintf(Text + Used, sizeof(Text) - (size_t)Used,
                     "%s[%d,%d,%d,0]", (Idx > 0) ? "," : "",
                     In->At[Idx][0] + TURN_CENTER_XZ,
                     In->At[Idx][AXIS_Y] + TURN_CENTER_Y,
                     In->At[Idx][AXIS_Z] + TURN_CENTER_XZ);
  }
  snprintf(Text + Used, sizeof(Text) - (size_t)Used, "]}");
  if (!RegisterText(Text)) {
    return false;
  }
  const Prefab *Turned = GetPrefab("turn");
  if (Turned == NULL || Turned->CellCount != TURN_CELLS) {
    return false;
  }
  for (int Idx = 0; Idx < TURN_CELLS; Idx++) {
    PrefabCellOffset(Turned, Idx, Orientation, &Out->At[Idx][0],
                     &Out->At[Idx][AXIS_Y], &Out->At[Idx][AXIS_Z]);
  }
  return true;
}

static void ClearChunk(Chunk *ChunkVal) {
  memset(ChunkVal->Blocks, 0, sizeof(*ChunkVal->Blocks));
  ChunkVal->SolidBlockCount = 0;
}

// Whether stamping the prefab "turn" fills exactly the cells at Offsets.
static bool StampFills(Chunk *ChunkVal, int Orientation,
                       const OffsetSet *Offsets) {
  ClearChunk(ChunkVal);
  StampPrefabIntoChunk(ChunkVal, GetPrefab("turn"), STAMP_AT, STAMP_AT,
                       STAMP_AT, Orientation);
  BlockID Stone = (BlockID)GetBlockIdByName("Stone");
  bool Filled = ChunkVal->SolidBlockCount == TURN_CELLS;
  for (int Idx = 0; Idx < TURN_CELLS; Idx++) {
    const int *At = Offsets->At[Idx];
    Filled = Filled &&
             (*ChunkVal->Blocks)[STAMP_AT + At[0]][STAMP_AT + At[AXIS_Y]]
                                [STAMP_AT + At[AXIS_Z]] == Stone;
  }
  return Filled;
}

static void TestOrientation(Chunk *ChunkVal) {
  // No two alike and none symmetric under a turn or the mirror as a set.
  static const OffsetSet START = {{{0, 0, 0},
                                   {1, 0, 0},
                                   {3, 2, 1},
                                   {-2, 1, 4},
                                   {-4, 3, -3},
                                   {0, -1, -2}}};
  InitPrefabRegistry();
  OffsetSet Once[ORIENTATIONS];
  for (int Code = 0; Code < ORIENTATIONS; Code++) {
    if (!Check(Turn(&START, Code, &Once[Code]), "prefab to turn registered")) {
      return;
    }
    Check(StampFills(ChunkVal, Code, &Once[Code]),
          "a stamp fills the cells PrefabCellOffset gives");
    for (int Other = 0; Other < Code; Other++) {
      Check(!SameOffsets(&Once[Code], &Once[Other]), "orientations differ");
    }
  }
  Check(SameOffsets(&Once[0], &START), "orientation 0 changes nothing");

  OffsetSet Turned = START;
  for (int Quarter = 1; Quarter <= QUARTER_TURNS; Quarter++) {
    OffsetSet Next;
    if (!Check(Turn(&Turned, QUARTER_TURN, &Next), "turned prefab registered")) {
      return;
    }
    Turned = Next;
    Check(SameOffsets(&Turned, &Once[Quarter % QUARTER_TURNS]),
          (Quarter == QUARTER_TURNS)
              ? "four quarter turns give the original"
              : "a code's rotation is that many quarter turns");
  }

  OffsetSet Twice;
  Check(Turn(&Once[MIRROR], MIRROR, &Twice) && SameOffsets(&Twice, &START),
        "mirroring twice gives the original");
  Check(Turn(&Once[MIRROR], QUARTER_TURN, &Twice) &&
            SameOffsets(&Twice, &Once[MIRROR + QUARTER_TURN]),
        "the mirror comes before the rotation");
}

// --- replacement while threads stamp ----------------------------------------

typedef struct {
  // The chunk each version of the prefab stamps.
  Chunk *Expected[2];
  Chunk *Own[STAMPERS];
  _Atomic int NextStamper;
  // Stamps that came out as each version, and as neither.
  _Atomic int Seen[2];
  _Atomic int Mixed;
  // Stamps of a prefab held across a replacement that changed.
  _Atomic int Changed;
  // Registered indices that gave no whole prefab.
  _Atomic int Unready;
  _Atomic bool Stop;
} StampRace;

// Which version ChunkVal holds, -1 for neither.
static int StampedVersion(const StampRace *Race, const Chunk *ChunkVal) {
  for (int Version = 0; Version < 2; Version++) {
    const Chunk *Expected = Race->Expected[Version];
    if (ChunkVal->SolidBlockCount == Expected->SolidBlockCount &&
        memcmp(ChunkVal->Blocks, Expected->Blocks, sizeof(*Expected->Blocks)) ==
            0) {
      return Version;
    }
  }
  return -1;
}

static int StampVersion(const StampRace *Race, const Prefab *PrefabVal,
                        Chunk *ChunkVal) {
  ClearChunk(ChunkVal);
  StampPrefabIntoChunk(ChunkVal, PrefabVal, STAMP_AT, STAMP_AT, STAMP_AT, 0);
  return StampedVersion(Race, ChunkVal);
}

static void *StampLoop(void *Context) {
  StampRace *Race = (StampRace *)Context;
  Chunk *ChunkVal = Race->Own[atomic_fetch_add(&Race->NextStamper, 1)];
  while (!atomic_load(&Race->Stop)) {
    const Prefab *Held = GetPrefabByIndex(0);
    int Version = StampVersion(Race, Held, ChunkVal);
    atomic_fetch_add((Version < 0) ? &Race->Mixed : &Race->Seen[Version], 1);
    sched_yield();
    if (StampVersion(Race, Held, ChunkVal) != Version) {
      atomic_fetch_add(&Race->Changed, 1);
    }
    int Count = GetLoadedPrefabsCount();
    for (int Idx = 0; Idx < Count; Idx++) {
      const Prefab *PrefabVal = GetPrefabByIndex(Idx);
      if (PrefabVal == NULL || PrefabVal->Index != Idx ||
          PrefabVal->Name[0] == '\0' || PrefabVal->CellCount == 0) {
        atomic_fetch_add(&Race->Unready, 1);
      }
    }
  }
  return NULL;
}

// Waits until a stamp that shows Version ends. False when none does.
static bool WaitForVersion(StampRace *Race, int Version, int Before) {
  double Deadline = OsGetTimeSeconds() + STAMP_WAIT_SECONDS;
  while (atomic_load(&Race->Seen[Version]) == Before) {
    if (atomic_load(&Race->Mixed) > 0 || OsGetTimeSeconds() > Deadline) {
      return false;
    }
    sched_yield();
  }
  return true;
}

static void ReplaceWhileStamping(StampRace *Race, const char *const Files[2]) {
  int Added = 0;
  for (int Round = 1; Round <= REPLACEMENTS; Round++) {
    int Version = Round % 2;
    int Before = atomic_load(&Race->Seen[Version]);
    if (!Check(RegisterScratch(Files[Version]), "replaced while stamped") ||
        !Check(WaitForVersion(Race, Version, Before),
               "the stamps show the replacement")) {
      return;
    }
    if (Round % ADD_EVERY == 0) {
      char Text[TEXT_CHARS];
      snprintf(Text, sizeof(Text),
               "{\"name\":\"added%d\",\"size\":[1,1,1],\"palette\":[\"Dirt\"],"
               "\"blocks\":[[0,0,0,0]]}",
               Added);
      Added++;
      if (!Check(RegisterText(Text) && GetLoadedPrefabsCount() == Added + 1,
                 "added while stamped")) {
        return;
      }
    }
  }
}

static void TestConcurrentReplace(StampRace *Race) {
  static const char *const FILES[2] = {"old.json", "new.json"};
  static const int OLD_SIZE[AXES] = {10, 6, 10};
  static const int NEW_SIZE[AXES] = {8, 11, 7};
  static const int NEW_ORIGIN[AXES] = {1, 3, 2};
  if (!Check(WriteBox(FILES[0], "race", OLD_SIZE, NULL, "Stone") &&
                 WriteBox(FILES[1], "race", NEW_SIZE, NEW_ORIGIN, "Dirt"),
             "both versions written")) {
    return;
  }
  // The new version first, so the old one is what the threads start on.
  InitPrefabRegistry();
  for (int Version = 1; Version >= 0; Version--) {
    if (!Check(RegisterScratch(FILES[Version]), "version registered")) {
      return;
    }
    StampPrefabIntoChunk(Race->Expected[Version], GetPrefabByIndex(0), STAMP_AT,
                         STAMP_AT, STAMP_AT, 0);
  }
  Check(Race->Expected[0]->SolidBlockCount ==
                OLD_SIZE[0] * OLD_SIZE[AXIS_Y] * OLD_SIZE[AXIS_Z] &&
            Race->Expected[1]->SolidBlockCount ==
                NEW_SIZE[0] * NEW_SIZE[AXIS_Y] * NEW_SIZE[AXIS_Z],
        "both versions stamp whole");

  pthread_t Threads[STAMPERS];
  int Started = 0;
  while (Started < STAMPERS && pthread_create(&Threads[Started], NULL,
                                              StampLoop, Race) == 0) {
    Started++;
  }
  if (Check(Started == STAMPERS, "stamping threads started")) {
    ReplaceWhileStamping(Race, FILES);
  }
  atomic_store(&Race->Stop, true);
  for (int Idx = 0; Idx < Started; Idx++) {
    pthread_join(Threads[Idx], NULL);
  }
  Check(atomic_load(&Race->Mixed) == 0,
        "every stamp is entirely the old or the new prefab");
  Check(atomic_load(&Race->Changed) == 0,
        "a prefab held across a replacement does not change");
  Check(atomic_load(&Race->Unready) == 0,
        "every index below the count gives a whole prefab");
  RemoveScratch(FILES[0]);
  RemoveScratch(FILES[1]);
}

bool RunPrefabSelfTest(void) {
  (void)OsAnchorWorkingDirectoryToExecutable();
  InitBlockRegistry();
  LoadAllBlockDefinitions("assets/blocks");

  StampRace Race = {0};
  bool Allocated = true;
  for (int Idx = 0; Idx < 2; Idx++) {
    Race.Expected[Idx] = ChunkCreateStandalone();
    Allocated = Allocated && Race.Expected[Idx] != NULL;
  }
  for (int Idx = 0; Idx < STAMPERS; Idx++) {
    Race.Own[Idx] = ChunkCreateStandalone();
    Allocated = Allocated && Race.Own[Idx] != NULL;
  }
  if (Check(Allocated, "test chunks allocated") &&
      Check(GetBlockIdByName("Stone") > 0 && GetBlockIdByName("Dirt") > 0,
            "blocks loaded") &&
      Check(OsMakeDirectories(SCRATCH_DIR), "scratch directory created")) {
    TestRejected();
    TestBadCells();
    TestReplace();
    TestOrientation(Race.Own[0]);
    TestConcurrentReplace(&Race);
    Check(OsRemoveDirectory(SCRATCH_DIR), "scratch directory removed");
  }
  InitPrefabRegistry();
  for (int Idx = 0; Idx < 2; Idx++) {
    ChunkFreeStandalone(Race.Expected[Idx]);
  }
  for (int Idx = 0; Idx < STAMPERS; Idx++) {
    ChunkFreeStandalone(Race.Own[Idx]);
  }

  const Tally *Counts = GetTally();
  if (Counts->Failures > 0) {
    return false;
  }
  LogInfo("PREFAB_TEST: PASS %d checks", Counts->Checks);
  return true;
}
