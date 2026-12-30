#include "world/prefab.h"
#include "world/block_system.h"
#include "world/cave_fields.h"
#include "world/chunk.h"
#include "world/lod/lod_canopy.h"
#include "world/world.h"
#include "third_party/cJSON.h"
#include "core/fileio.h"
#include "core/utils.h"
#include "core/log.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  MAX_FILES_LIMIT = 1024,
  MAX_PALETTE_SIZE = 256,
  MAX_AXIS_SIZE = 255,
  CELL_FIELD_COUNT = 4,
  // Distinct leaf blocks a prefab's canopy tallies; more are ignored.
  MAX_CANOPY_KINDS = 8
};

// One pointer per prefab, NULL past the last. A release store publishes a
// finished Prefab, so an acquire load sees all of it.
static _Atomic(Prefab *) *GetPrefabRegistry(void) {
  static _Atomic(Prefab *) SPrefabRegistry[MAX_PREFABS];
  return SPrefabRegistry;
}

// Raised after the slot it covers is published.
static _Atomic int *GetPrefabCountPtr(void) {
  static _Atomic int SPrefabCount = 0;
  return &SPrefabCount;
}

void InitPrefabRegistry(void) {
  _Atomic(Prefab *) *Registry = GetPrefabRegistry();
  atomic_store(GetPrefabCountPtr(), 0);
  for (int Idx = 0; Idx < MAX_PREFABS; Idx++) {
    Prefab *Version = atomic_exchange(&Registry[Idx], (Prefab *)NULL);
    while (Version != NULL) {
      Prefab *Older = Version->Replaced;
      free(Version->Cells);
      free(Version->Crown);
      free(Version);
      Version = Older;
    }
  }
}

const Prefab *GetPrefab(const char *Name) {
  return GetPrefabByIndex(GetPrefabIndexByName(Name));
}

const Prefab *GetPrefabByIndex(int Index) {
  if (Index < 0 || Index >= MAX_PREFABS) {
    return NULL;
  }
  return atomic_load_explicit(&GetPrefabRegistry()[Index],
                              memory_order_acquire);
}

int GetLoadedPrefabsCount(void) {
  return atomic_load_explicit(GetPrefabCountPtr(), memory_order_acquire);
}

// Read three positive axis sizes from the "size" array. Returns false on any
// malformed or out-of-range value.
static bool ParseSize(const cJSON *SizeItem, int *OutX, int *OutY, int *OutZ) {
  if (cJSON_IsArray(SizeItem) == 0 || cJSON_GetArraySize(SizeItem) != 3) {
    return false;
  }

  int Dims[3];
  for (int Idx = 0; Idx < 3; Idx++) {
    const cJSON *DimItem = cJSON_GetArrayItem(SizeItem, Idx);
    if (cJSON_IsNumber(DimItem) == 0) {
      return false;
    }
    int Dim = DimItem->valueint;
    if (Dim <= 0 || Dim > MAX_AXIS_SIZE) {
      return false;
    }
    Dims[Idx] = Dim;
  }

  *OutX = Dims[0];
  *OutY = Dims[1];
  *OutZ = Dims[2];
  return true;
}

// Resolve each palette name to a block id via the registry. Unresolved names
// become -1 so referencing cells can be skipped. Returns the palette size, or
// -1 when the palette is missing or too large.
static int ResolvePalette(const cJSON *PaletteItem, int *OutIds,
                          const char *FilePath) {
  if (cJSON_IsArray(PaletteItem) == 0) {
    return -1;
  }

  int PaletteSize = cJSON_GetArraySize(PaletteItem);
  if (PaletteSize <= 0 || PaletteSize > MAX_PALETTE_SIZE) {
    return -1;
  }

  for (int Idx = 0; Idx < PaletteSize; Idx++) {
    const cJSON *NameItem = cJSON_GetArrayItem(PaletteItem, Idx);
    if (cJSON_IsString(NameItem) == 0) {
      OutIds[Idx] = -1;
      continue;
    }
    int BlockId = GetBlockIdByName(NameItem->valuestring);
    if (BlockId < 0) {
      LogWarn("PREFAB: %s palette entry '%s' is not a loaded block", FilePath,
              NameItem->valuestring);
    }
    OutIds[Idx] = BlockId;
  }

  return PaletteSize;
}

// Compile one cell array [x, y, z, paletteIndex] into OutCell. Returns false
// when the cell is malformed, out of bounds, or references an unresolved
// palette entry.
static bool ParseCell(const cJSON *CellItem, int SizeX, int SizeY, int SizeZ,
                      const int *PaletteIds, int PaletteSize,
                      PrefabCell *OutCell) {
  if (cJSON_IsArray(CellItem) == 0 ||
      cJSON_GetArraySize(CellItem) < CELL_FIELD_COUNT) {
    return false;
  }

  int Fields[CELL_FIELD_COUNT];
  for (int Idx = 0; Idx < CELL_FIELD_COUNT; Idx++) {
    const cJSON *FieldItem = cJSON_GetArrayItem(CellItem, Idx);
    if (cJSON_IsNumber(FieldItem) == 0) {
      return false;
    }
    Fields[Idx] = FieldItem->valueint;
  }

  int PosX = Fields[0];
  int PosY = Fields[1];
  int PosZ = Fields[2];
  int PaletteIndex = Fields[3];

  if (PosX < 0 || PosX >= SizeX || PosY < 0 || PosY >= SizeY || PosZ < 0 ||
      PosZ >= SizeZ) {
    return false;
  }
  if (PaletteIndex < 0 || PaletteIndex >= PaletteSize) {
    return false;
  }

  int BlockId = PaletteIds[PaletteIndex];
  if (BlockId < 0) {
    return false;
  }

  OutCell->X = (unsigned char)PosX;
  OutCell->Y = (unsigned char)PosY;
  OutCell->Z = (unsigned char)PosZ;
  OutCell->BlockId = (BlockID)BlockId;
  OutCell->WetBlockId = (BlockID)BlockId;
  OutCell->RootDepth = 0;
  return true;
}

// Read an optional [ox, oy, oz] anchor, requiring each value to fall within the
// declared size. Returns false when present but malformed or out of range.
static bool ParseOrigin(const cJSON *OriginItem, int SizeX, int SizeY,
                        int SizeZ, int *OutX, int *OutY, int *OutZ) {
  if (cJSON_IsArray(OriginItem) == 0 || cJSON_GetArraySize(OriginItem) != 3) {
    return false;
  }

  int Coords[3];
  int Bounds[3] = {SizeX, SizeY, SizeZ};
  for (int Idx = 0; Idx < 3; Idx++) {
    const cJSON *Item = cJSON_GetArrayItem(OriginItem, Idx);
    if (cJSON_IsNumber(Item) == 0) {
      return false;
    }
    int Value = Item->valueint;
    if (Value < 0 || Value >= Bounds[Idx]) {
      return false;
    }
    Coords[Idx] = Value;
  }

  *OutX = Coords[0];
  *OutY = Coords[1];
  *OutZ = Coords[2];
  return true;
}

// Read an optional boolean flag, defaulting to true when absent. A present but
// non-boolean value is warned about and falls back to the default, mirroring the
// tolerant parse used for the optional origin.
static bool ParseOptionalBool(const cJSON *Item, const char *FieldName,
                              const char *FilePath) {
  if (Item == NULL) {
    return true;
  }
  if (cJSON_IsBool(Item) == 0) {
    LogWarn("PREFAB: %s has a non-boolean '%s', defaulting to true", FilePath,
            FieldName);
    return true;
  }
  return cJSON_IsTrue(Item) != 0;
}

static int PrefabClamp(int Value, int Low, int High) {
  if (Value < Low) {
    return Low;
  }
  return (Value > High) ? High : Value;
}

static int ReadPrefabBlock(const cJSON *Item, const char *FilePath) {
  if (cJSON_IsString(Item) == 0) {
    return -1;
  }
  int BlockId = GetBlockIdByName(Item->valuestring);
  if (BlockId < 0) {
    LogWarn("PREFAB: %s names '%s', which is not a loaded block", FilePath,
            Item->valuestring);
  }
  return BlockId;
}

// Optional water keys: "maxWaterDepth", "minWaterDepth", "underwater": {
// "block": "wet block" } and "rootBlocks": [names] with "rootDepth": the
// lowest cell of a column holding a root block becomes a leg.
static void ParseWaterKeys(const cJSON *Json, const char *FilePath,
                           Prefab *Slot) {
  const int MAX_DEPTH = 15;
  const int MAX_WATER_DEPTH = 64;
  const cJSON *DepthItem =
      cJSON_GetObjectItemCaseSensitive(Json, "maxWaterDepth");
  Slot->MaxWaterDepth =
      (cJSON_IsNumber(DepthItem) != 0)
          ? PrefabClamp(DepthItem->valueint, 0, MAX_WATER_DEPTH)
          : 0;
  const cJSON *MinDepthItem =
      cJSON_GetObjectItemCaseSensitive(Json, "minWaterDepth");
  Slot->MinWaterDepth =
      (cJSON_IsNumber(MinDepthItem) != 0 && Slot->MaxWaterDepth > 0)
          ? PrefabClamp(MinDepthItem->valueint, 0, Slot->MaxWaterDepth)
          : 0;
  const cJSON *Wet = cJSON_GetObjectItemCaseSensitive(Json, "underwater");
  const cJSON *Pair = NULL;
  cJSON_ArrayForEach(Pair, Wet) {
    int From = GetBlockIdByName(Pair->string);
    int To = ReadPrefabBlock(Pair, FilePath);
    for (int Idx = 0; From >= 0 && To >= 0 && Idx < Slot->CellCount; Idx++) {
      if (Slot->Cells[Idx].BlockId == (BlockID)From) {
        Slot->Cells[Idx].WetBlockId = (BlockID)To;
      }
    }
  }
  const cJSON *RootDepthItem =
      cJSON_GetObjectItemCaseSensitive(Json, "rootDepth");
  int RootDepth = (cJSON_IsNumber(RootDepthItem) != 0)
                      ? PrefabClamp(RootDepthItem->valueint, 0, MAX_DEPTH)
                      : 0;
  Slot->RootDepth = 0;
  const cJSON *Root = NULL;
  cJSON_ArrayForEach(
      Root, cJSON_GetObjectItemCaseSensitive(Json, "rootBlocks")) {
    int RootId = ReadPrefabBlock(Root, FilePath);
    for (int Idx = 0; RootDepth > 0 && RootId >= 0 && Idx < Slot->CellCount;
         Idx++) {
      PrefabCell *Cell = &Slot->Cells[Idx];
      bool Lowest = Cell->BlockId == (BlockID)RootId;
      for (int Other = 0; Lowest && Other < Slot->CellCount; Other++) {
        const PrefabCell *Below = &Slot->Cells[Other];
        Lowest = !(Below->X == Cell->X && Below->Z == Cell->Z &&
                   Below->Y < Cell->Y);
      }
      if (Lowest) {
        Cell->RootDepth = (unsigned char)RootDepth;
        Slot->RootDepth = RootDepth;
      }
    }
  }
}

// The prefab cell stamped at the anchor column: an explicit origin, otherwise
// the horizontal center with the base at Y so the trunk lands on the chosen
// column.
static void PrefabAnchor(const Prefab *PrefabVal, int *OutX, int *OutY,
                         int *OutZ) {
  if (PrefabVal->HasOrigin) {
    *OutX = PrefabVal->OriginX;
    *OutY = PrefabVal->OriginY;
    *OutZ = PrefabVal->OriginZ;
    return;
  }
  *OutX = PrefabVal->SizeX / 2;
  *OutY = 0;
  *OutZ = PrefabVal->SizeZ / 2;
}

static bool IsLeafBlock(BlockID Id) {
  return Id != BLOCK_ID_AIR && BlockIsFoliage(GetBlockDef((int)Id));
}

static bool IsWoodBlock(BlockID Id) {
  const BlockType *Def = GetBlockDef((int)Id);
  return Id != BLOCK_ID_AIR && Def->RenderType == BLOCK_RENDER_CUBE && Def->IsSolid &&
         !BlockIsFoliage(Def);
}

typedef struct {
  BlockID Ids[MAX_CANOPY_KINDS];
  int Counts[MAX_CANOPY_KINDS];
  int Count;
} BlockTally;

static void TallyBlock(BlockTally *Tally, BlockID Id) {
  for (int Idx = 0; Idx < Tally->Count; Idx++) {
    if (Tally->Ids[Idx] == Id) {
      Tally->Counts[Idx]++;
      return;
    }
  }
  if (Tally->Count < MAX_CANOPY_KINDS) {
    Tally->Ids[Tally->Count] = Id;
    Tally->Counts[Tally->Count] = 1;
    Tally->Count++;
  }
}

static BlockID MostFrequent(const BlockTally *Tally) {
  int Kind = 0;
  for (int Idx = 1; Idx < Tally->Count; Idx++) {
    Kind = (Tally->Counts[Idx] > Tally->Counts[Kind]) ? Idx : Kind;
  }
  return (Tally->Count > 0) ? Tally->Ids[Kind] : (BlockID)BLOCK_ID_AIR;
}

static PrefabCanopy MeasureCanopy(const Prefab *PrefabVal) {
  PrefabCanopy Out = {0};
  int AnchorX = 0;
  int AnchorY = 0;
  int AnchorZ = 0;
  PrefabAnchor(PrefabVal, &AnchorX, &AnchorY, &AnchorZ);

  // Heights with a leaf at or above them, per column.
  int Heights[MAX_PREFAB_FOOTPRINT][MAX_PREFAB_FOOTPRINT] = {{0}};
  BlockTally Leaves = {.Count = 0};
  BlockTally Trunk = {.Count = 0};
  int Radius = 0;
  for (int Idx = 0; Idx < PrefabVal->CellCount; Idx++) {
    PrefabCell Cell = PrefabVal->Cells[Idx];
    if (IsLeafBlock(Cell.BlockId)) {
      int *Height = &Heights[Cell.X][Cell.Z];
      int Above = PrefabClamp((int)Cell.Y - AnchorY + 1, 1, PREFAB_CANOPY_HEIGHTS);
      *Height = (Above > *Height) ? Above : *Height;
      TallyBlock(&Leaves, Cell.BlockId);
      Out.CanopyLeafCount++;
    } else if (IsWoodBlock(Cell.BlockId)) {
      TallyBlock(&Trunk, Cell.BlockId);
    } else {
      continue;
    }
    int Dx = abs((int)Cell.X - AnchorX);
    int Dz = abs((int)Cell.Z - AnchorZ);
    Radius = (Dx > Radius) ? Dx : Radius;
    Radius = (Dz > Radius) ? Dz : Radius;
  }
  if (Leaves.Count == 0) {
    return (PrefabCanopy){0};
  }
  for (int X = 0; X < MAX_PREFAB_FOOTPRINT; X++) {
    for (int Z = 0; Z < MAX_PREFAB_FOOTPRINT; Z++) {
      for (int Y = 0; Y < Heights[X][Z]; Y++) {
        Out.CanopyColumnsAbove[Y]++;
      }
    }
  }
  Out.CanopyBlock = MostFrequent(&Leaves);
  Out.TrunkBlock = MostFrequent(&Trunk);
  Out.CanopyRadius = (int16_t)Radius;
  Out.HasCanopy = true;
  return Out;
}

enum {
  PHASE_ODD_X = 1,
  PHASE_ODD_Z = 2,
  PHASE_ODD_Y = 4,
  // Level-1 voxels per axis a prefab can touch around its anchor's.
  CROWN_SPAN = MAX_PREFAB_FOOTPRINT + 2,
  // Rank of a voxel its own leaves keep, above any count of them.
  CROWN_HELD_RANK = 9
};

// Blocks of one tree in each level-1 voxel around its anchor's.
typedef struct {
  uint8_t Leaves[CROWN_SPAN][CROWN_SPAN][PREFAB_CROWN_ROWS];
  uint8_t Wood[CROWN_SPAN][CROWN_SPAN][PREFAB_CROWN_ROWS];
  uint8_t Rank[CROWN_SPAN][CROWN_SPAN][PREFAB_CROWN_ROWS];
} CrownVoxels;

// Counts the tree's blocks for one phase; false when some lie above the last
// row.
static bool CountCrown(const Prefab *Fresh, int Phase, CrownVoxels *Out) {
  int AnchorX = 0;
  int AnchorY = 0;
  int AnchorZ = 0;
  PrefabAnchor(Fresh, &AnchorX, &AnchorY, &AnchorZ);
  int OddX = ((Phase & PHASE_ODD_X) != 0) ? 1 : 0;
  int OddY = ((Phase & PHASE_ODD_Y) != 0) ? 1 : 0;
  int OddZ = ((Phase & PHASE_ODD_Z) != 0) ? 1 : 0;
  memset(Out, 0, sizeof(*Out));
  bool Fits = true;
  for (int Idx = 0; Idx < Fresh->CellCount; Idx++) {
    PrefabCell Cell = Fresh->Cells[Idx];
    bool Leaf = IsLeafBlock(Cell.BlockId);
    int Above = (int)Cell.Y - AnchorY;
    if ((!Leaf && !IsWoodBlock(Cell.BlockId)) || Above < OddY) {
      continue;
    }
    int Row = (Above + OddY) / 2;
    if (Row >= PREFAB_CROWN_ROWS) {
      Fits = false;
      continue;
    }
    // The span is even, so half of it in voxels is a whole number of them.
    int X = ((int)Cell.X - AnchorX + OddX + CROWN_SPAN) / 2;
    int Z = ((int)Cell.Z - AnchorZ + OddZ + CROWN_SPAN) / 2;
    if (Leaf) {
      Out->Leaves[X][Z][Row]++;
    } else {
      Out->Wood[X][Z][Row]++;
    }
  }
  return Fits;
}

static void RankCrown(CrownVoxels *Voxels) {
  for (int X = 0; X < CROWN_SPAN; X++) {
    for (int Z = 0; Z < CROWN_SPAN; Z++) {
      for (int Row = 0; Row < PREFAB_CROWN_ROWS; Row++) {
        // One leaf already shows more faces than the single log beside it, and
        // two show more than any wood they surround.
        uint8_t Leaves = Voxels->Leaves[X][Z][Row];
        int Wood = Voxels->Wood[X][Z][Row];
        int Needed = (Wood == 1) ? 1 : LodCanopyMinMembers(1);
        Voxels->Rank[X][Z][Row] = (Leaves >= Needed) ? (uint8_t)CROWN_HELD_RANK : Leaves;
      }
    }
  }
}

// Whether no voxel around this one shows the tree better, the later one on a
// tie.
static bool IsCrownPeak(const CrownVoxels *Voxels, int X, int Z, int Row) {
  int Rank = Voxels->Rank[X][Z][Row];
  for (int Nx = PrefabClamp(X - 1, 0, X); Nx <= X + 1 && Nx < CROWN_SPAN; Nx++) {
    for (int Ny = PrefabClamp(Row - 1, 0, Row); Ny <= Row + 1 && Ny < PREFAB_CROWN_ROWS; Ny++) {
      for (int Nz = PrefabClamp(Z - 1, 0, Z); Nz <= Z + 1 && Nz < CROWN_SPAN; Nz++) {
        int Other = Voxels->Rank[Nx][Nz][Ny];
        bool Later = Nx > X || (Nx == X && (Ny > Row || (Ny == Row && Nz > Z)));
        if (Other > Rank || (Other == Rank && Later)) {
          return false;
        }
      }
    }
  }
  return true;
}

static PrefabCrownColumn ThinCrownColumn(const CrownVoxels *Voxels, int X, int Z) {
  PrefabCrownColumn Out = {.X = (int8_t)(X - (CROWN_SPAN / 2)),
                           .Z = (int8_t)(Z - (CROWN_SPAN / 2))};
  for (int Row = 0; Row < PREFAB_CROWN_ROWS; Row++) {
    uint32_t Bit = (uint32_t)1U << (unsigned)Row;
    int Rank = Voxels->Rank[X][Z][Row];
    if (Rank == CROWN_HELD_RANK || (Rank > 0 && IsCrownPeak(Voxels, X, Z, Row))) {
      Out.Leaves |= Bit;
    } else if (Voxels->Wood[X][Z][Row] > 0U) {
      Out.Wood |= Bit;
    }
  }
  return Out;
}

// Fills Fresh->Crown from its cells; false when out of memory.
static bool BuildCrown(Prefab *Fresh) {
  if (!Fresh->Canopy.HasCanopy) {
    return true;
  }
  size_t Capacity = (size_t)PREFAB_CROWN_PHASES * CROWN_SPAN * CROWN_SPAN;
  CrownVoxels *Voxels = (CrownVoxels *)malloc(sizeof(CrownVoxels));
  PrefabCrownColumn *Crown =
      (PrefabCrownColumn *)malloc(sizeof(PrefabCrownColumn) * Capacity);
  if (Voxels == NULL || Crown == NULL) {
    free(Voxels);
    free(Crown);
    return false;
  }
  int Count = 0;
  bool Fits = true;
  for (int Phase = 0; Phase < PREFAB_CROWN_PHASES; Phase++) {
    Fresh->CrownStart[Phase] = Count;
    Fits = CountCrown(Fresh, Phase, Voxels) && Fits;
    RankCrown(Voxels);
    for (int X = 0; X < CROWN_SPAN; X++) {
      for (int Z = 0; Z < CROWN_SPAN; Z++) {
        PrefabCrownColumn Column = ThinCrownColumn(Voxels, X, Z);
        if ((Column.Leaves | Column.Wood) != 0U) {
          Crown[Count] = Column;
          Count++;
        }
      }
    }
  }
  Fresh->CrownStart[PREFAB_CROWN_PHASES] = Count;
  free(Voxels);
  if (!Fits) {
    LogWarn("PREFAB: '%s' is a tree over %d blocks tall, the LOD leaves its top out",
            Fresh->Name, (PREFAB_CROWN_ROWS - 1) * 2);
  }
  if (Count == 0) {
    free(Crown);
    return true;
  }
  PrefabCrownColumn *Fitted =
      (PrefabCrownColumn *)realloc(Crown, sizeof(PrefabCrownColumn) * (size_t)Count);
  Fresh->Crown = (Fitted != NULL) ? Fitted : Crown;
  return true;
}

// Locate a registered prefab slot by name. Returns its index, or -1 if absent.
static int FindPrefabSlot(const char *Name) {
  int Count = GetLoadedPrefabsCount();
  for (int Idx = 0; Idx < Count; Idx++) {
    if (CompareString(GetPrefabByIndex(Idx)->Name, Name) == 0) {
      return Idx;
    }
  }
  return -1;
}

int GetPrefabIndexByName(const char *Name) {
  if (Name == NULL) {
    return -1;
  }
  return FindPrefabSlot(Name);
}

bool RegisterPrefabFile(const char *FilePath) {
  char *FileContent = ReadTextFile(FilePath);
  if (FileContent == NULL) {
    LogError("PREFAB: failed to read file: %s", FilePath);
    return false;
  }

  cJSON *Json = cJSON_Parse(FileContent);
  if (Json == NULL) {
    LogError("PREFAB: JSON syntax error in %s before: %s", FilePath,
             cJSON_GetErrorPtr());
    free(FileContent);
    return false;
  }

  const cJSON *NameItem = cJSON_GetObjectItemCaseSensitive(Json, "name");
  const cJSON *SizeItem = cJSON_GetObjectItemCaseSensitive(Json, "size");
  const cJSON *PaletteItem = cJSON_GetObjectItemCaseSensitive(Json, "palette");
  const cJSON *BlocksItem = cJSON_GetObjectItemCaseSensitive(Json, "blocks");
  const cJSON *OriginItem = cJSON_GetObjectItemCaseSensitive(Json, "origin");
  const cJSON *AllowRotationItem =
      cJSON_GetObjectItemCaseSensitive(Json, "allowRotation");
  const cJSON *AllowMirrorItem =
      cJSON_GetObjectItemCaseSensitive(Json, "allowMirror");

  int SizeX = 0;
  int SizeY = 0;
  int SizeZ = 0;
  int PaletteIds[MAX_PALETTE_SIZE];

  if (cJSON_IsString(NameItem) == 0) {
    LogError("PREFAB: %s missing a valid 'name'", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }
  if (ParseSize(SizeItem, &SizeX, &SizeY, &SizeZ) == false) {
    LogError("PREFAB: %s has an invalid 'size'", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }
  // The structure pass reads candidate surfaces from the column cache entries of
  // a cube's column and its eight neighbours, which covers a reach of 16 blocks.
  if (SizeX > MAX_PREFAB_FOOTPRINT || SizeZ > MAX_PREFAB_FOOTPRINT) {
    LogError("PREFAB: %s footprint %dx%d exceeds the %d-block limit", FilePath,
             SizeX, SizeZ, MAX_PREFAB_FOOTPRINT);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }
  int PaletteSize = ResolvePalette(PaletteItem, PaletteIds, FilePath);
  if (PaletteSize < 0) {
    LogError("PREFAB: %s has an invalid 'palette'", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }
  if (cJSON_IsArray(BlocksItem) == 0) {
    LogError("PREFAB: %s has an invalid 'blocks' array", FilePath);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }

  int BlockEntries = cJSON_GetArraySize(BlocksItem);
  PrefabCell *Cells = NULL;
  if (BlockEntries > 0) {
    Cells = (PrefabCell *)malloc(sizeof(PrefabCell) * (size_t)BlockEntries);
    if (Cells == NULL) {
      LogError("PREFAB: out of memory compiling %s", FilePath);
      cJSON_Delete(Json);
      free(FileContent);
      return false;
    }
  }

  int CellCount = 0;
  for (int Idx = 0; Idx < BlockEntries; Idx++) {
    const cJSON *CellItem = cJSON_GetArrayItem(BlocksItem, Idx);
    PrefabCell Cell;
    if (ParseCell(CellItem, SizeX, SizeY, SizeZ, PaletteIds, PaletteSize,
                  &Cell)) {
      Cells[CellCount] = Cell;
      CellCount++;
    } else {
      LogWarn("PREFAB: %s cell %d is invalid and was skipped", FilePath, Idx);
    }
  }

  int OriginX = 0;
  int OriginY = 0;
  int OriginZ = 0;
  bool HasOrigin = false;
  if (OriginItem != NULL) {
    if (ParseOrigin(OriginItem, SizeX, SizeY, SizeZ, &OriginX, &OriginY,
                    &OriginZ)) {
      HasOrigin = true;
    } else {
      LogWarn("PREFAB: %s has an invalid 'origin', ignoring it", FilePath);
    }
  }

  // Replace an existing prefab of the same name in place, otherwise append a
  // new slot.
  int SlotIndex = FindPrefabSlot(NameItem->valuestring);
  bool Replacing = (SlotIndex >= 0);

  if (Replacing == false) {
    SlotIndex = GetLoadedPrefabsCount();
    if (SlotIndex >= MAX_PREFABS) {
      LogWarn("PREFAB: registry full, skipping %s", FilePath);
      free(Cells);
      cJSON_Delete(Json);
      free(FileContent);
      return false;
    }
  }

  Prefab *Fresh = (Prefab *)malloc(sizeof(Prefab));
  if (Fresh == NULL) {
    LogError("PREFAB: out of memory registering %s", FilePath);
    free(Cells);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }
  _Atomic(Prefab *) *Slot = &GetPrefabRegistry()[SlotIndex];
  *Fresh = (Prefab){
      .Index = SlotIndex,
      .Replaced = atomic_load_explicit(Slot, memory_order_relaxed),
      .SizeX = SizeX,
      .SizeY = SizeY,
      .SizeZ = SizeZ,
      .OriginX = OriginX,
      .OriginY = OriginY,
      .OriginZ = OriginZ,
      .Cells = Cells,
      .CellCount = CellCount,
      .HasOrigin = HasOrigin,
      .AllowRotation =
          ParseOptionalBool(AllowRotationItem, "allowRotation", FilePath),
      .AllowMirror =
          ParseOptionalBool(AllowMirrorItem, "allowMirror", FilePath)};
  SafeStrncpy(Fresh->Name, NameItem->valuestring, MAX_PREFAB_NAME_SIZE);
  ParseWaterKeys(Json, FilePath, Fresh);
  Fresh->Canopy = MeasureCanopy(Fresh);
  if (!BuildCrown(Fresh)) {
    LogError("PREFAB: out of memory registering %s", FilePath);
    free(Fresh);
    free(Cells);
    cJSON_Delete(Json);
    free(FileContent);
    return false;
  }

  // Workers may be reading the registry: nothing writes to Fresh from here on.
  atomic_store_explicit(Slot, Fresh, memory_order_release);
  if (Replacing == false) {
    atomic_store_explicit(GetPrefabCountPtr(), SlotIndex + 1,
                          memory_order_release);
  }

  LogInfo("PREFAB: %s '%s' (%dx%dx%d, %d cells)",
          Replacing ? "Replaced" : "Loaded", Fresh->Name, SizeX, SizeY, SizeZ,
          CellCount);

  cJSON_Delete(Json);
  free(FileContent);
  return true;
}

void StampPrefab(struct World *WorldVal, const Prefab *PrefabVal, Vec3 Origin) {
  if (WorldVal == NULL || PrefabVal == NULL) {
    return;
  }

  for (int Idx = 0; Idx < PrefabVal->CellCount; Idx++) {
    PrefabCell Cell = PrefabVal->Cells[Idx];
    Vec3 Pos = {Origin.x + (float)Cell.X, Origin.y + (float)Cell.Y,
                Origin.z + (float)Cell.Z};
    SetBlockInWorld(WorldVal, Pos, Cell.BlockId);
  }
}

// Apply an orientation code (bits 0-1 rotation, bit 2 mirror) to a horizontal
// offset measured from the anchor column. The mirror flips local X first, then
// the rotation turns the offset about the vertical axis. Heights never pass
// through here.
static void OrientOffset(int Orientation, int Dx, int Dz, int *OutDx,
                         int *OutDz) {
  const int MIRROR_BIT = 0x4;
  const int ROTATION_MASK = 0x3;

  if ((Orientation & MIRROR_BIT) != 0) {
    Dx = -Dx;
  }

  switch (Orientation & ROTATION_MASK) {
  case 1: // 90 degrees
    *OutDx = -Dz;
    *OutDz = Dx;
    break;
  case 2: // 180 degrees
    *OutDx = -Dx;
    *OutDz = -Dz;
    break;
  case 3: // 270 degrees
    *OutDx = Dz;
    *OutDz = -Dx;
    break;
  default: // 0 degrees
    *OutDx = Dx;
    *OutDz = Dz;
    break;
  }
}

void StampPrefabIntoChunk(struct Chunk *ChunkVal, const Prefab *PrefabVal,
                          int WorldOriginX, int WorldOriginY, int WorldOriginZ,
                          int Orientation) {
  if (ChunkVal == NULL || PrefabVal == NULL) {
    return;
  }

  // The anchor maps to (WorldOriginX, WorldOriginZ) and is the pivot the
  // orientation rotates every other cell about.
  int AnchorX = 0;
  int AnchorY = 0;
  int AnchorZ = 0;
  PrefabAnchor(PrefabVal, &AnchorX, &AnchorY, &AnchorZ);

  int ChunkOriginX = ChunkVal->ChunkX * CHUNK_SIZE;
  int ChunkOriginY = ChunkVal->ChunkY * CHUNK_SIZE;
  int ChunkOriginZ = ChunkVal->ChunkZ * CHUNK_SIZE;

  for (int Idx = 0; Idx < PrefabVal->CellCount; Idx++) {
    PrefabCell Cell = PrefabVal->Cells[Idx];

    // Offset from the anchor, oriented horizontally; Y is unaffected.
    int Dx = 0;
    int Dz = 0;
    OrientOffset(Orientation, (int)Cell.X - AnchorX, (int)Cell.Z - AnchorZ, &Dx,
                 &Dz);

    int LocalX = (WorldOriginX + Dx) - ChunkOriginX;
    int LocalY = (WorldOriginY + ((int)Cell.Y - AnchorY)) - ChunkOriginY;
    int LocalZ = (WorldOriginZ + Dz) - ChunkOriginZ;

    if (LocalX < 0 || LocalX >= CHUNK_SIZE || LocalY < 0 ||
        LocalY >= CHUNK_SIZE || LocalZ < 0 || LocalZ >= CHUNK_SIZE) {
      continue;
    }

    // Air is structurally 0; keep any terrain block already occupying the
    // cell, and water unless the prefab stands in it.
    BlockID Existing = ChunkGetLocal(ChunkVal, LocalX, LocalY, LocalZ);
    BlockID Block = Cell.BlockId;
    if (Existing != 0) {
      if (PrefabVal->MaxWaterDepth == 0 ||
          Existing != TerrainFluidBlock(CAVE_FLUID_WATER)) {
        continue;
      }
      Block = Cell.WetBlockId;
    }
    // A sky cube generated as uniform air takes a buffer only once a structure
    // from a neighbouring column actually reaches into it.
    if (!PromoteChunkToDense(ChunkVal)) {
      return;
    }

    (*ChunkVal->Blocks)[LocalX][LocalY][LocalZ] = Block;
    ChunkVal->SolidBlockCount += (Existing == 0) ? 1 : 0;
  }
}

void PrefabCellOffset(const Prefab *PrefabVal, int Index, int Orientation,
                      int *OutDx, int *OutDy, int *OutDz) {
  int AnchorX = 0;
  int AnchorY = 0;
  int AnchorZ = 0;
  PrefabAnchor(PrefabVal, &AnchorX, &AnchorY, &AnchorZ);
  PrefabCell Cell = PrefabVal->Cells[Index];
  OrientOffset(Orientation, (int)Cell.X - AnchorX, (int)Cell.Z - AnchorZ,
               OutDx, OutDz);
  *OutDy = (int)Cell.Y - AnchorY;
}

// Turning an axis round moves the voxel borders to the other side of the
// anchor's block, so it changes which half of its voxel that block is.
int PrefabCrownPhase(int Orientation, int AnchorX, int AnchorY, int AnchorZ) {
  int XToX = 0;
  int XToZ = 0;
  int ZToX = 0;
  int ZToZ = 0;
  OrientOffset(Orientation, 1, 0, &XToX, &XToZ);
  OrientOffset(Orientation, 0, 1, &ZToX, &ZToZ);
  bool WorldOddX = (AnchorX & 1) != 0;
  bool WorldOddZ = (AnchorZ & 1) != 0;
  bool OddX = ((XToX != 0) ? WorldOddX : WorldOddZ) != (XToX + XToZ < 0);
  bool OddZ = ((ZToX != 0) ? WorldOddX : WorldOddZ) != (ZToX + ZToZ < 0);
  return (OddX ? PHASE_ODD_X : 0) | (OddZ ? PHASE_ODD_Z : 0) |
         (((AnchorY & 1) != 0) ? PHASE_ODD_Y : 0);
}

void PrefabCrownOffset(const PrefabCrownColumn *Column, int Orientation, int *OutDx,
                       int *OutDz) {
  OrientOffset(Orientation, Column->X, Column->Z, OutDx, OutDz);
}

bool PrefabAnchorTakesWater(const Prefab *PrefabVal, int Surface,
                            int WaterLevel) {
  if (PrefabVal->MaxWaterDepth > 0) {
    return WaterLevel - Surface <= PrefabVal->MaxWaterDepth &&
           (PrefabVal->MinWaterDepth == 0 ||
            WaterLevel - Surface >= PrefabVal->MinWaterDepth);
  }
  return Surface > WaterLevel;
}

void StampPrefabRoots(struct Chunk *ChunkVal, const Prefab *PrefabVal,
                      int WorldOriginX, int WorldOriginY, int WorldOriginZ,
                      int Orientation, PrefabTopFn TopAt, void *Context) {
  if (ChunkVal == NULL || PrefabVal == NULL || PrefabVal->RootDepth == 0) {
    return;
  }
  int AnchorX = 0;
  int AnchorY = 0;
  int AnchorZ = 0;
  PrefabAnchor(PrefabVal, &AnchorX, &AnchorY, &AnchorZ);
  int ChunkOriginX = ChunkVal->ChunkX * CHUNK_SIZE;
  int ChunkOriginY = ChunkVal->ChunkY * CHUNK_SIZE;
  int ChunkOriginZ = ChunkVal->ChunkZ * CHUNK_SIZE;
  BlockID Water = TerrainFluidBlock(CAVE_FLUID_WATER);
  for (int Idx = 0; Idx < PrefabVal->CellCount; Idx++) {
    PrefabCell Cell = PrefabVal->Cells[Idx];
    if (Cell.RootDepth == 0) {
      continue;
    }
    int Dx = 0;
    int Dz = 0;
    OrientOffset(Orientation, (int)Cell.X - AnchorX, (int)Cell.Z - AnchorZ, &Dx,
                 &Dz);
    int LocalX = (WorldOriginX + Dx) - ChunkOriginX;
    int LocalZ = (WorldOriginZ + Dz) - ChunkOriginZ;
    int LegY = WorldOriginY + ((int)Cell.Y - AnchorY);
    if (LocalX < 0 || LocalX >= CHUNK_SIZE || LocalZ < 0 ||
        LocalZ >= CHUNK_SIZE || LegY - Cell.RootDepth > ChunkOriginY + CHUNK_SIZE - 1 ||
        LegY - 1 < ChunkOriginY) {
      continue;
    }
    // Everything between a leg above the terrain top and that top is air or
    // water, in whichever cube it lies.
    int Top = TopAt(WorldOriginX + Dx, WorldOriginZ + Dz, Context);
    int Low = (Top + 1 > LegY - Cell.RootDepth) ? Top + 1 : LegY - Cell.RootDepth;
    for (int Y = LegY - 1; Y >= Low; Y--) {
      int LocalY = Y - ChunkOriginY;
      if (LocalY < 0 || LocalY >= CHUNK_SIZE) {
        continue;
      }
      BlockID Existing = ChunkGetLocal(ChunkVal, LocalX, LocalY, LocalZ);
      if (Existing != 0 && Existing != Water) {
        continue;
      }
      if (!PromoteChunkToDense(ChunkVal)) {
        return;
      }
      (*ChunkVal->Blocks)[LocalX][LocalY][LocalZ] =
          (Existing == 0) ? Cell.BlockId : Cell.WetBlockId;
      ChunkVal->SolidBlockCount += (Existing == 0) ? 1 : 0;
    }
  }
}

void LoadAllPrefabs(const char *DirectoryPath) {
  char Path[FILEIO_MAX_PATH];
  snprintf(Path, sizeof(Path), "./%s", DirectoryPath);

  LogInfo("PREFAB: Attempting to load from: %s", Path);

  static char FilePaths[MAX_FILES_LIMIT][FILEIO_MAX_PATH];
  int FilesCount = ListDirectoryFiles(Path, FilePaths, MAX_FILES_LIMIT);
  if (FilesCount == 0) {
    LogWarn("PREFAB: Directory not found or empty %s", Path);
    return;
  }

  for (int Idx = 0; Idx < FilesCount; Idx++) {
    if (HasFileExtension(FilePaths[Idx], ".json")) {
      RegisterPrefabFile(FilePaths[Idx]);
    }
  }

  int LoadedCount = GetLoadedPrefabsCount();
  if (LoadedCount == 0) {
    LogWarn("PREFAB: No valid prefab loaded from %s", Path);
  } else {
    LogInfo("PREFAB: Loaded %d prefabs", LoadedCount);
  }
}
