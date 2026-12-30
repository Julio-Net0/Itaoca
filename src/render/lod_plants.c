#include "render/lod_plants.h"

#include "core/color.h"
#include "core/log.h"
#include "core/tint.h"
#include "render/backend.h"
#include "world/biome.h"
#include "world/block_system.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
  RGB = 3,
  // Blocks that are ground for plants somewhere; slot 0 is every other block.
  GROUND_SLOTS = 16,
  KINDS_MAX = BIOME_REGISTRY_SIZE * 4
};

#define CHANNEL_MAX 255.0F
// Length of the two crossed quads of a plant as seen from the side, in blocks:
// each is sqrt(2) long and turned by a random angle, so 2 * sqrt(2) * (2 / pi).
#define CROSS_WIDTH 1.80F
// The slant (horizontal over vertical) two kinds of ground are compared at.
#define COMPARE_SLANT 4.0F
// Weight of the hidden share of the ground next to a colour channel.
#define COMPARE_COVER 0.5F

// Plants on one kind of ground. Sums over the plants of the visible area of
// their texture per column of ground, and of that times their colour: Tinted
// for those that take the ground's own tint, Own for the rest, and OwnSquares
// and OwnProducts with the squares and products of the colour's channels
// (RenderLayerLook).
typedef struct {
  float Tinted[RGB];
  float Own[RGB];
  float OwnSquares[RGB];
  float OwnProducts[RGB];
  float TintedArea;
  float OwnArea;
  float GroundTint[RGB];
  // The ground's side overlay; only ground with an equal one shares a slot.
  int OverlayLayer;
  bool TintedGround;
  int Members;
} PlantKind;

typedef struct {
  uint8_t GroundSlot[BLOCK_REGISTRY_SIZE];
  uint8_t Slots[GROUND_SLOTS][BIOME_REGISTRY_SIZE];
  int GroundCount;
} PlantState;

static PlantState *GetPlantState(void) {
  static PlantState State;
  return &State;
}

int LodPlantSlot(BlockID Ground, int BiomeId) {
  const PlantState *State = GetPlantState();
  if (Ground >= BLOCK_REGISTRY_SIZE || BiomeId < 0 || BiomeId >= BIOME_REGISTRY_SIZE) {
    return 0;
  }
  return State->Slots[State->GroundSlot[Ground]][BiomeId];
}

static void TintToFloats(Color8 Tint, float Out[RGB]) {
  Out[0] = (float)Tint.R / CHANNEL_MAX;
  Out[1] = (float)Tint.G / CHANNEL_MAX;
  Out[2] = (float)Tint.B / CHANNEL_MAX;
}

// Adds the block of a plant that grows on Share of the columns.
static void AddPlant(PlantKind *Kind, int BlockId, float Share, int BiomeId) {
  if (BlockId < 0) {
    return;
  }
  const BlockType *Def = GetBlockDef(BlockId);
  RenderLayerLook Look;
  if (!RenderBlockLayerLook(Def->TexTop, &Look)) {
    return;
  }
  float Area = Share * Look.Share;
  if (Kind->TintedGround && Def->Tint == TINT_GRASS) {
    for (int Channel = 0; Channel < RGB; Channel++) {
      Kind->Tinted[Channel] += Area * Look.Color[Channel];
    }
    Kind->TintedArea += Area;
    return;
  }
  float Tint[RGB];
  TintToFloats((Def->Tint == TINT_CONSTANT) ? Def->TintColor
                                            : GetBiomeTint(BiomeId, Def->Tint),
               Tint);
  for (int Channel = 0; Channel < RGB; Channel++) {
    Kind->Own[Channel] += Area * Look.Color[Channel] * Tint[Channel];
    Kind->OwnSquares[Channel] +=
        Area * Look.ColorSquares[Channel] * Tint[Channel] * Tint[Channel];
    Kind->OwnProducts[Channel] += Area * Look.ColorProducts[Channel] * Tint[Channel] *
                                  Tint[(Channel + 1) % RGB];
  }
  Kind->OwnArea += Area;
}

// Adds what grows in one ground cover zone, on ZoneShare of the biome.
static void AddZone(PlantKind *Kind, const BiomeType *Biome, FloraZone Zone,
                    float ZoneShare) {
  if (Biome->FloraZoneWeight[Zone] <= 0) {
    return;
  }
  float PerWeight = ZoneShare * Biome->FloraZoneDensity[Zone] /
                    (float)Biome->FloraZoneWeight[Zone];
  for (int Idx = 0; Idx < Biome->FloraCount; Idx++) {
    const BiomeFloraEntry *Entry = &Biome->Flora[Idx];
    if (Zone != FLORA_ZONE_ANY && Entry->Zone != FLORA_ZONE_ANY &&
        Entry->Zone != Zone) {
      continue;
    }
    float Share = PerWeight * (float)Entry->Weight;
    AddPlant(Kind, Entry->BlockId, Share, Biome->Id);
    AddPlant(Kind, Entry->TopId, Share, Biome->Id);
  }
}

// How ground with these plants differs from the same ground without: colour,
// then the share hidden.
static void KindLook(const PlantKind *Kind, float Out[RGB + 1]) {
  float Area = Kind->TintedArea + Kind->OwnArea;
  float Cover = 1.0F - expf(-CROSS_WIDTH * Area * COMPARE_SLANT);
  for (int Channel = 0; Channel < RGB; Channel++) {
    float Sum = (Kind->Tinted[Channel] * Kind->GroundTint[Channel]) + Kind->Own[Channel];
    Out[Channel] = (Area > 0.0F) ? Cover * Sum / Area : 0.0F;
  }
  Out[RGB] = Cover * COMPARE_COVER;
}

static float LookDistance(const float A[RGB + 1], const float B[RGB + 1]) {
  float Sum = 0.0F;
  for (int Part = 0; Part <= RGB; Part++) {
    float Delta = A[Part] - B[Part];
    Sum += Delta * Delta;
  }
  return Sum;
}

static float MergeMean(float A, int MembersA, float B, int MembersB) {
  return ((A * (float)MembersA) + (B * (float)MembersB)) / (float)(MembersA + MembersB);
}

static void MergeKind(PlantKind *Into, const PlantKind *From) {
  int A = Into->Members;
  int B = From->Members;
  for (int Channel = 0; Channel < RGB; Channel++) {
    Into->Tinted[Channel] = MergeMean(Into->Tinted[Channel], A, From->Tinted[Channel], B);
    Into->Own[Channel] = MergeMean(Into->Own[Channel], A, From->Own[Channel], B);
    Into->OwnSquares[Channel] =
        MergeMean(Into->OwnSquares[Channel], A, From->OwnSquares[Channel], B);
    Into->OwnProducts[Channel] =
        MergeMean(Into->OwnProducts[Channel], A, From->OwnProducts[Channel], B);
    Into->GroundTint[Channel] =
        MergeMean(Into->GroundTint[Channel], A, From->GroundTint[Channel], B);
  }
  Into->TintedArea = MergeMean(Into->TintedArea, A, From->TintedArea, B);
  Into->OwnArea = MergeMean(Into->OwnArea, A, From->OwnArea, B);
  Into->Members = A + B;
}

typedef struct {
  PlantKind Kinds[KINDS_MAX];
  // Per kind: its ground and biome, and the kind it was merged into
  // (itself while it stands, -1 once it counts as bare ground).
  int Grounds[KINDS_MAX];
  int Biomes[KINDS_MAX];
  int Owner[KINDS_MAX];
  int Count;
} KindList;

static void AddGround(PlantState *State, KindList *List, const BiomeType *Biome,
                      int BlockId) {
  if (BlockId <= 0 || BlockId >= BLOCK_REGISTRY_SIZE || List->Count >= KINDS_MAX) {
    return;
  }
  if (State->GroundSlot[BlockId] == 0U) {
    if (State->GroundCount + 1 >= GROUND_SLOTS) {
      LogWarn("LOD: more than %d kinds of ground grow plants; '%s' is drawn without",
              GROUND_SLOTS - 1, GetBlockDef(BlockId)->Name);
      return;
    }
    State->GroundCount++;
    State->GroundSlot[BlockId] = (uint8_t)State->GroundCount;
  }
  int GroundSlot = State->GroundSlot[BlockId];
  for (int Idx = 0; Idx < List->Count; Idx++) {
    if (List->Grounds[Idx] == GroundSlot && List->Biomes[Idx] == Biome->Id) {
      return;
    }
  }
  int Index = List->Count++;
  PlantKind *Kind = &List->Kinds[Index];
  const BlockType *Ground = GetBlockDef(BlockId);
  *Kind = (PlantKind){.OverlayLayer = Ground->TexSideOverlay,
                      .TintedGround = Ground->Tint == TINT_GRASS,
                      .Members = 1};
  TintToFloats(Biome->GrassTint, Kind->GroundTint);
  if (Biome->HasForest) {
    AddZone(Kind, Biome, FLORA_ZONE_CLEARING, 1.0F - Biome->ForestShare);
    AddZone(Kind, Biome, FLORA_ZONE_FOREST, Biome->ForestShare);
  } else {
    AddZone(Kind, Biome, FLORA_ZONE_ANY, 1.0F);
  }
  List->Grounds[Index] = GroundSlot;
  List->Biomes[Index] = Biome->Id;
  List->Owner[Index] = Index;
}

// Merges the two kinds that look most alike, or drops the one that looks most
// like bare ground, whichever changes less.
static void MergeClosest(KindList *List) {
  static const float BARE[RGB + 1] = {0.0F};
  float Best = INFINITY;
  int BestA = -1;
  int BestB = -1;
  for (int A = 0; A < List->Count; A++) {
    if (List->Owner[A] != A) {
      continue;
    }
    const PlantKind *Kind = &List->Kinds[A];
    float Look[RGB + 1];
    KindLook(Kind, Look);
    float Bare = LookDistance(Look, BARE);
    if (Bare < Best) {
      Best = Bare;
      BestA = A;
      BestB = -1;
    }
    for (int B = A + 1; B < List->Count; B++) {
      const PlantKind *Other = &List->Kinds[B];
      if (List->Owner[B] != B || Other->TintedGround != Kind->TintedGround ||
          Other->OverlayLayer != Kind->OverlayLayer) {
        continue;
      }
      float OtherLook[RGB + 1];
      KindLook(Other, OtherLook);
      float Distance = LookDistance(Look, OtherLook);
      if (Distance < Best) {
        Best = Distance;
        BestA = A;
        BestB = B;
      }
    }
  }
  if (BestA < 0) {
    return;
  }
  int Gone = (BestB >= 0) ? BestB : BestA;
  int Into = (BestB >= 0) ? BestA : -1;
  if (BestB >= 0) {
    MergeKind(&List->Kinds[BestA], &List->Kinds[BestB]);
  }
  for (int Idx = 0; Idx < List->Count; Idx++) {
    if (List->Owner[Idx] == Gone) {
      List->Owner[Idx] = Into;
    }
  }
}

static void FillOwn(float Own[RGB + 1], float Spread[RGB + 1], const PlantKind *Kind) {
  if (Kind->OwnArea <= 0.0F) {
    return;
  }
  for (int Channel = 0; Channel < RGB; Channel++) {
    float Mean = Kind->Own[Channel] / Kind->OwnArea;
    float Variance = (Kind->OwnSquares[Channel] / Kind->OwnArea) - (Mean * Mean);
    Own[Channel] = Mean;
    Spread[Channel] = sqrtf(fmaxf(Variance, 0.0F));
  }
  float Shared = 0.0F;
  float Full = 0.0F;
  for (int Channel = 0; Channel < RGB; Channel++) {
    int Next = (Channel + 1) % RGB;
    Shared += (Kind->OwnProducts[Channel] / Kind->OwnArea) - (Own[Channel] * Own[Next]);
    Full += Spread[Channel] * Spread[Next];
  }
  Spread[RGB] = (Full > 0.0F) ? fminf(fmaxf(Shared / Full, 0.0F), 1.0F) : 0.0F;
}

static void FillSlot(RenderLodPlants *Plants, int Slot, const PlantKind *Kind) {
  float Area = Kind->TintedArea + Kind->OwnArea;
  for (int Channel = 0; Channel < RGB; Channel++) {
    Plants->Tinted[Slot][Channel] =
        (Kind->TintedArea > 0.0F) ? Kind->Tinted[Channel] / Kind->TintedArea : 0.0F;
  }
  FillOwn(Plants->Own[Slot], Plants->Spread[Slot], Kind);
  Plants->Tinted[Slot][RGB] = CROSS_WIDTH * Area;
  Plants->Own[Slot][RGB] = (Area > 0.0F) ? Kind->OwnArea / Area : 0.0F;
  Plants->OverlayLayers[Slot] = Kind->OverlayLayer;
}

void LodPlantsInit(void) {
  static KindList List;
  PlantState *State = GetPlantState();
  *State = (PlantState){0};
  List.Count = 0;
  for (int Id = 0; Id < BIOME_REGISTRY_SIZE; Id++) {
    const BiomeType *Biome = GetBiomeDef(Id);
    if (Biome->Id != Id || Biome->FloraCount == 0 || Biome->FloraTotalWeight <= 0 ||
        strcmp(Biome->Family, "underground") == 0) {
      continue;
    }
    AddGround(State, &List, Biome, Biome->SurfaceBlockId);
    for (int Slot = 0; Slot < Biome->PatchCount; Slot++) {
      const BiomeSurfacePatch *Patch = &Biome->Patches[Slot];
      AddGround(State, &List, Biome, Patch->BlockId);
      for (int Mix = 0; Mix < Patch->MixCount; Mix++) {
        AddGround(State, &List, Biome, Patch->MixIds[Mix]);
      }
    }
  }

  RenderLodPlants Plants = {.First = 1};
  for (int Slot = 0; Slot < RENDER_LOD_SLOTS; Slot++) {
    Plants.OverlayLayers[Slot] = GetOverlaySlotLayers()[Slot];
    if (Plants.OverlayLayers[Slot] != NO_TEXTURE_OVERLAY) {
      Plants.First = Slot + 1;
    }
  }
  int Standing = List.Count;
  while (Standing > RENDER_LOD_SLOTS - Plants.First) {
    MergeClosest(&List);
    Standing--;
  }

  int Numbers[KINDS_MAX] = {0};
  int Next = Plants.First;
  for (int Idx = 0; Idx < List.Count; Idx++) {
    if (List.Owner[Idx] == Idx) {
      Numbers[Idx] = Next;
      FillSlot(&Plants, Next, &List.Kinds[Idx]);
      Next++;
    }
  }
  for (int Idx = 0; Idx < List.Count; Idx++) {
    int Owner = List.Owner[Idx];
    int Slot = (Owner >= 0) ? Numbers[Owner] : 0;
    State->Slots[List.Grounds[Idx]][List.Biomes[Idx]] = (uint8_t)Slot;
  }
  RenderLodSetPlants(&Plants);
  LogInfo("LOD: %d kinds of ground with plants in %d of %d slots", List.Count,
          Next - Plants.First, RENDER_LOD_SLOTS - Plants.First);
}
