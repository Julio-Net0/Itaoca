#include "core/launch_options.h"

#include "core/log.h"
#include "world/chunk_worker.h"
#include "world/lod/lod_quality.h"
#include "world/world.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Bounds on a framebuffer size given on the command line. The lower bound only
// has to keep the HUD from being degenerate; the upper one is 8K.
#define MIN_REQUESTED_DIMENSION 160
#define MAX_REQUESTED_DIMENSION 7680
#define DECIMAL_BASE 10

#define MIN_CPU_SLOWDOWN 1.0
#define MAX_CPU_SLOWDOWN 16.0
#define MAX_RAM_LIMIT_MB 1048576L

#define MIN_SCRIPT_TIMEOUT_SECONDS 1L
#define MAX_SCRIPT_TIMEOUT_SECONDS 3600L

enum {
  MAX_POSITIONAL_ARGS = 3
};

static LaunchOptions *GetMutableLaunchOptions(void) {
  static LaunchOptions Options = {
      .Window =
          {
              .Width = INITIAL_WIDTH,
              .Height = INITIAL_HEIGHT,
              .Fullscreen = true,
          },
      .WorkerCount = 0,
      .CoreCount = 0,
      .CpuSlowdown = 1.0,
      .RamLimitMb = 0,
      .RenderDistance = 0,
      .HasSeed = false,
      .Seed = 0,
      .ScriptPath = (const char *)0,
      .ScriptOutDir = SCRIPT_DEFAULT_OUT_DIR,
      .ScriptTimeoutSeconds = SCRIPT_DEFAULT_TIMEOUT_SECONDS,
      .GlTierCap = GL_TIER_CAP_NONE,
      .GlVersionCap = GL_VERSION_CAP_NONE,
      .Hidden = false,
      .Monitor = LAUNCH_MONITOR_DEFAULT,
      .LodDisabled = false,
      .LodNoIndirectCount = false,
      .LodNoCull = false,
      .LodNoHiz = false,
      .LodNoFog = false,
      .LodFogEnd = 0,
      .LodNoReversedZ = false,
      .LodArenaMb = 0,
      .LodDistance = 0,
      .LodNoGen = false,
      .LodNoCache = false,
      .LodCacheDir = (const char *)0,
      .LodQuality = LOD_QUALITY_UNSET,
  };
  return &Options;
}

const LaunchOptions *GetLaunchOptions(void) {
  return GetMutableLaunchOptions();
}

int LaunchLodDistance(void) {
  const LaunchOptions *Options = GetMutableLaunchOptions();
  return (Options->LodDistance > 0) ? Options->LodDistance : LOD_DISTANCE_DEFAULT;
}

int LaunchLodFogEnd(void) {
  const LaunchOptions *Options = GetMutableLaunchOptions();
  return (Options->LodFogEnd > 0) ? Options->LodFogEnd
                                  : LaunchLodDistance() * LOD_BLOCKS_PER_CHUNK;
}

bool LaunchLodFogEndLocked(void) { return GetMutableLaunchOptions()->LodFogEnd > 0; }

int LaunchLodQuality(void) {
  const LaunchOptions *Options = GetMutableLaunchOptions();
  return (Options->LodQuality == LOD_QUALITY_UNSET) ? LOD_QUALITY_MEDIUM
                                                    : Options->LodQuality;
}

void SetAppliedCoreCount(int CoreCount) {
  GetMutableLaunchOptions()->CoreCount = (CoreCount > 0) ? CoreCount : 0;
}

void SetAppliedRamLimitMb(size_t RamLimitMb) {
  GetMutableLaunchOptions()->RamLimitMb = RamLimitMb;
}

// A token starting with '-' is treated as a flag unless its second character is
// a digit, so negative numbers passed as flag values ("--workers -1") reach the
// flag's own validation rather than being misread as a new flag.
static bool IsFlagToken(const char *Arg) {
  if (Arg == (const char *)0 || Arg[0] != '-' || Arg[1] == '\0') {
    return false;
  }
  if (Arg[1] == '-') {
    return true;
  }
  return (Arg[1] < '0') || (Arg[1] > '9');
}

static bool ParseStrictLong(const char *Str, long *OutValue) {
  if (Str == (const char *)0 || Str[0] == '\0') {
    return false;
  }
  errno = 0;
  char *End = (char *)0;
  long Value = strtol(Str, &End, DECIMAL_BASE);
  if (errno == ERANGE || End == Str || *End != '\0') {
    return false;
  }
  *OutValue = Value;
  return true;
}

static bool ParseStrictUint64(const char *Str, uint64_t *OutValue) {
  if (Str == (const char *)0 || Str[0] < '0' || Str[0] > '9') {
    return false;
  }
  errno = 0;
  char *End = (char *)0;
  unsigned long long Value = strtoull(Str, &End, DECIMAL_BASE);
  if (errno == ERANGE || End == Str || *End != '\0') {
    return false;
  }
  *OutValue = (uint64_t)Value;
  return true;
}

static bool ParseStrictDouble(const char *Str, double *OutValue) {
  if (Str == (const char *)0 || Str[0] == '\0') {
    return false;
  }
  errno = 0;
  char *End = (char *)0;
  double Value = strtod(Str, &End);
  if (errno == ERANGE || End == Str || *End != '\0' || !isfinite(Value)) {
    return false;
  }
  *OutValue = Value;
  return true;
}

static int CountFollowingNonFlags(int Argc, char **Argv, int FlagIdx) {
  int Count = 0;
  for (int Idx = FlagIdx + 1; Idx < Argc; Idx++) {
    if (IsFlagToken(Argv[Idx])) {
      break;
    }
    Count++;
  }
  return Count;
}

// Parses an optional "<width> <height>" pair from the positionals left after
// flags are consumed. Anything else -- no positionals, a wrong count, a
// non-number, a dimension out of range -- leaves the request fullscreen, so a
// malformed invocation starts the game normally.
static WindowRequest ParseWindowPositionals(int PositionalCount,
                                            const char *const *Positionals) {
  WindowRequest Request = {
      .Width = INITIAL_WIDTH,
      .Height = INITIAL_HEIGHT,
      .Fullscreen = true,
  };

  if (PositionalCount != 2) {
    if (PositionalCount > 0) {
      LogWarn("MAIN: expected \"<width> <height>\" or no arguments; starting "
              "fullscreen");
    }
    return Request;
  }

  long Width = 0;
  long Height = 0;
  bool Parsed = ParseStrictLong(Positionals[0], &Width) &&
                ParseStrictLong(Positionals[1], &Height);
  bool InRange = (Width >= MIN_REQUESTED_DIMENSION) &&
                 (Width <= MAX_REQUESTED_DIMENSION) &&
                 (Height >= MIN_REQUESTED_DIMENSION) &&
                 (Height <= MAX_REQUESTED_DIMENSION);

  if (!Parsed || !InRange) {
    LogWarn("MAIN: window size must be two integers in [%d, %d]; starting "
            "fullscreen",
            MIN_REQUESTED_DIMENSION, MAX_REQUESTED_DIMENSION);
    return Request;
  }

  Request.Width = (int)Width;
  Request.Height = (int)Height;
  Request.Fullscreen = false;
  LogInfo("MAIN: windowed at %dx%d", Request.Width, Request.Height);
  return Request;
}

static void ParseWorkersValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < 1 ||
      Value > CHUNK_WORKER_MAX_THREADS) {
    LogWarn("MAIN: --workers must be an integer in [1, %d]; ignoring \"%s\"",
            CHUNK_WORKER_MAX_THREADS, ValueStr);
    return;
  }
  Options->WorkerCount = (int)Value;
}

static void ParseCoresValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < 1 || Value > INT_MAX) {
    LogWarn("MAIN: --cores must be a positive integer; ignoring \"%s\"",
            ValueStr);
    return;
  }
  Options->CoreCount = (int)Value;
}

static void ParseCpuSlowdownValue(const char *ValueStr,
                                  LaunchOptions *Options) {
  double Value = 0.0;
  if (!ParseStrictDouble(ValueStr, &Value) || Value < MIN_CPU_SLOWDOWN ||
      Value > MAX_CPU_SLOWDOWN) {
    LogWarn(
        "MAIN: --cpu-slowdown must be a number in [%.1f, %.1f]; ignoring \"%s\"",
        MIN_CPU_SLOWDOWN, MAX_CPU_SLOWDOWN, ValueStr);
    return;
  }
#ifdef ITAOCA_PROFILE
  Options->CpuSlowdown = Value;
#else
  (void)Options;
  LogWarn("MAIN: --cpu-slowdown requires ITAOCA_PROFILE=ON; ignoring");
#endif
}

static void ParseScriptTimeoutValue(const char *ValueStr,
                                    LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < MIN_SCRIPT_TIMEOUT_SECONDS ||
      Value > MAX_SCRIPT_TIMEOUT_SECONDS) {
    LogWarn("MAIN: --script-timeout must be an integer in [%ld, %ld] seconds; "
            "ignoring \"%s\"",
            MIN_SCRIPT_TIMEOUT_SECONDS, MAX_SCRIPT_TIMEOUT_SECONDS, ValueStr);
    return;
  }
  Options->ScriptTimeoutSeconds = (double)Value;
}

static void ParseRamLimitValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < 1 ||
      Value > MAX_RAM_LIMIT_MB) {
    LogWarn("MAIN: --ram-limit must be a positive integer (MB); ignoring \"%s\"",
            ValueStr);
    return;
  }
  Options->RamLimitMb = (size_t)Value;
}

static void ParseRenderDistanceValue(const char *ValueStr,
                                     LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < MIN_RENDER_DISTANCE ||
      Value > MAX_RENDER_DISTANCE) {
    LogWarn("MAIN: --render-distance must be an integer in [%d, %d]; ignoring "
            "\"%s\"",
            MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE, ValueStr);
    return;
  }
  Options->RenderDistance = (int)Value;
}

static void ParseGlTierValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < 0 ||
      Value > GL_TIER_CAP_MAX) {
    LogWarn("MAIN: --gl-tier must be an integer in [0, %d]; ignoring \"%s\"",
            GL_TIER_CAP_MAX, ValueStr);
    return;
  }
  Options->GlTierCap = (int)Value;
}

static void ParseGlMaxValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "3.3") == 0) {
    Options->GlVersionCap = GL_VERSION_CAP_33;
  } else if (strcmp(ValueStr, "4.3") == 0) {
    Options->GlVersionCap = GL_VERSION_CAP_43;
  } else {
    LogWarn("MAIN: --gl-max must be 3.3 or 4.3; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodDisabled = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodDisabled = true;
  } else {
    LogWarn("MAIN: --lod must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodIndirectCountValue(const char *ValueStr,
                                       LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoIndirectCount = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoIndirectCount = true;
  } else {
    LogWarn("MAIN: --lod-indirect-count must be on or off; ignoring \"%s\"",
            ValueStr);
  }
}

static void ParseLodCullValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoCull = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoCull = true;
  } else {
    LogWarn("MAIN: --lod-cull must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodHizValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoHiz = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoHiz = true;
  } else {
    LogWarn("MAIN: --lod-hiz must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodFogValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoFog = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoFog = true;
  } else {
    LogWarn("MAIN: --lod-fog must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodFogEndValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < LOD_FOG_END_MIN ||
      Value > LOD_FOG_END_MAX) {
    LogWarn("MAIN: --lod-fog-end must be an integer in [%d, %d]; ignoring \"%s\"",
            LOD_FOG_END_MIN, LOD_FOG_END_MAX, ValueStr);
    return;
  }
  Options->LodFogEnd = (int)Value;
}

static void ParseLodReversedZValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoReversedZ = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoReversedZ = true;
  } else {
    LogWarn("MAIN: --lod-reversed-z must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodArenaValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < LOD_ARENA_MB_MIN ||
      Value > LOD_ARENA_MB_MAX) {
    LogWarn("MAIN: --lod-arena-mb must be an integer in [%d, %d]; ignoring \"%s\"",
            LOD_ARENA_MB_MIN, LOD_ARENA_MB_MAX, ValueStr);
    return;
  }
  Options->LodArenaMb = (int)Value;
}

static void ParseLodDistanceValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < LOD_DISTANCE_MIN ||
      Value > LOD_DISTANCE_MAX) {
    LogWarn("MAIN: --lod-distance must be an integer in [%d, %d]; ignoring \"%s\"",
            LOD_DISTANCE_MIN, LOD_DISTANCE_MAX, ValueStr);
    return;
  }
  Options->LodDistance = (int)Value;
}

static void ParseLodGenValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoGen = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoGen = true;
  } else {
    LogWarn("MAIN: --lod-gen must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodCacheValue(const char *ValueStr, LaunchOptions *Options) {
  if (strcmp(ValueStr, "on") == 0) {
    Options->LodNoCache = false;
  } else if (strcmp(ValueStr, "off") == 0) {
    Options->LodNoCache = true;
  } else {
    LogWarn("MAIN: --lod-cache must be on or off; ignoring \"%s\"", ValueStr);
  }
}

static void ParseLodQualityValue(const char *ValueStr, LaunchOptions *Options) {
  LodQuality Quality = LOD_QUALITY_MEDIUM;
  if (!LodQualityParse(ValueStr, &Quality)) {
    LogWarn("MAIN: --lod-quality must be low, medium or high; ignoring \"%s\"",
            ValueStr);
    return;
  }
  Options->LodQuality = (int)Quality;
}

static void ParseMonitorValue(const char *ValueStr, LaunchOptions *Options) {
  long Value = 0;
  if (!ParseStrictLong(ValueStr, &Value) || Value < 1 ||
      Value > LAUNCH_MONITOR_MAX) {
    LogWarn("MAIN: --monitor must be an integer in [1, %d]; ignoring \"%s\"",
            LAUNCH_MONITOR_MAX, ValueStr);
    return;
  }
  Options->Monitor = (int)Value;
}

static void ParseSeedValue(const char *ValueStr, LaunchOptions *Options) {
  uint64_t Value = 0;
  if (!ParseStrictUint64(ValueStr, &Value)) {
    LogWarn("MAIN: --seed must be an unsigned 64-bit integer; ignoring \"%s\"",
            ValueStr);
    return;
  }
  Options->HasSeed = true;
  Options->Seed = Value;
}

void ParseLaunchOptions(int Argc, char **Argv) {
  LaunchOptions *Options = GetMutableLaunchOptions();
  *Options = (LaunchOptions){
      .Window =
          {
              .Width = INITIAL_WIDTH,
              .Height = INITIAL_HEIGHT,
              .Fullscreen = true,
          },
      .WorkerCount = 0,
      .CoreCount = 0,
      .CpuSlowdown = 1.0,
      .RamLimitMb = 0,
      .RenderDistance = 0,
      .HasSeed = false,
      .Seed = 0,
      .ScriptPath = (const char *)0,
      .ScriptOutDir = SCRIPT_DEFAULT_OUT_DIR,
      .ScriptTimeoutSeconds = SCRIPT_DEFAULT_TIMEOUT_SECONDS,
      .GlTierCap = GL_TIER_CAP_NONE,
      .GlVersionCap = GL_VERSION_CAP_NONE,
      .Hidden = false,
      .Monitor = LAUNCH_MONITOR_DEFAULT,
      .LodDisabled = false,
      .LodNoIndirectCount = false,
      .LodNoCull = false,
      .LodNoHiz = false,
      .LodNoFog = false,
      .LodFogEnd = 0,
      .LodNoReversedZ = false,
      .LodArenaMb = 0,
      .LodDistance = 0,
      .LodNoGen = false,
      .LodNoCache = false,
      .LodCacheDir = (const char *)0,
      .LodQuality = LOD_QUALITY_UNSET,
      .ShowHelp = false,
  };

  if (Argc <= 1 || Argv == (char **)0) {
    return;
  }

  const char *Positionals[MAX_POSITIONAL_ARGS] = {0};
  int PositionalCount = 0;
  bool SawScriptOutDir = false;
  bool SawScriptTimeout = false;

  for (int Idx = 1; Idx < Argc; Idx++) {
    const char *Arg = Argv[Idx];
    if (strcmp(Arg, "--help") == 0 || strcmp(Arg, "-h") == 0) {
      Options->ShowHelp = true;
      continue;
    }
    if (strcmp(Arg, "--hidden") == 0) {
      Options->Hidden = true;
      continue;
    }
    if (!IsFlagToken(Arg)) {
      if (PositionalCount < MAX_POSITIONAL_ARGS) {
        Positionals[PositionalCount] = Arg;
      }
      PositionalCount++;
      continue;
    }

    bool KnownFlag = (strcmp(Arg, "--workers") == 0) ||
                     (strcmp(Arg, "--cores") == 0) ||
                     (strcmp(Arg, "--cpu-slowdown") == 0) ||
                     (strcmp(Arg, "--ram-limit") == 0) ||
                     (strcmp(Arg, "--seed") == 0) ||
                     (strcmp(Arg, "--render-distance") == 0) ||
                     (strcmp(Arg, "--gl-tier") == 0) ||
                     (strcmp(Arg, "--gl-max") == 0) ||
                     (strcmp(Arg, "--lod") == 0) ||
                     (strcmp(Arg, "--lod-indirect-count") == 0) ||
                     (strcmp(Arg, "--lod-cull") == 0) ||
                     (strcmp(Arg, "--lod-hiz") == 0) ||
                     (strcmp(Arg, "--lod-fog") == 0) ||
                     (strcmp(Arg, "--lod-fog-end") == 0) ||
                     (strcmp(Arg, "--lod-reversed-z") == 0) ||
                     (strcmp(Arg, "--lod-arena-mb") == 0) ||
                     (strcmp(Arg, "--lod-distance") == 0) ||
                     (strcmp(Arg, "--lod-gen") == 0) ||
                     (strcmp(Arg, "--lod-cache") == 0) ||
                     (strcmp(Arg, "--lod-cache-dir") == 0) ||
                     (strcmp(Arg, "--lod-quality") == 0) ||
                     (strcmp(Arg, "--monitor") == 0) ||
                     (strcmp(Arg, "--script") == 0) ||
                     (strcmp(Arg, "--script-out") == 0) ||
                     (strcmp(Arg, "--script-timeout") == 0);
    if (!KnownFlag) {
      LogWarn("MAIN: unknown launch flag \"%s\"; ignoring", Arg);
      int Following = CountFollowingNonFlags(Argc, Argv, Idx);
      if (Following > 0 && Following != 2) {
        Idx++;
      }
      continue;
    }

    if (Idx + 1 >= Argc || IsFlagToken(Argv[Idx + 1])) {
      LogWarn("MAIN: launch flag \"%s\" is missing a value; ignoring", Arg);
      continue;
    }

    const char *ValueStr = Argv[++Idx];
    if (strcmp(Arg, "--workers") == 0) {
      ParseWorkersValue(ValueStr, Options);
    } else if (strcmp(Arg, "--cores") == 0) {
      ParseCoresValue(ValueStr, Options);
    } else if (strcmp(Arg, "--cpu-slowdown") == 0) {
      ParseCpuSlowdownValue(ValueStr, Options);
    } else if (strcmp(Arg, "--ram-limit") == 0) {
      ParseRamLimitValue(ValueStr, Options);
    } else if (strcmp(Arg, "--seed") == 0) {
      ParseSeedValue(ValueStr, Options);
    } else if (strcmp(Arg, "--render-distance") == 0) {
      ParseRenderDistanceValue(ValueStr, Options);
    } else if (strcmp(Arg, "--gl-tier") == 0) {
      ParseGlTierValue(ValueStr, Options);
    } else if (strcmp(Arg, "--gl-max") == 0) {
      ParseGlMaxValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod") == 0) {
      ParseLodValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-indirect-count") == 0) {
      ParseLodIndirectCountValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-cull") == 0) {
      ParseLodCullValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-hiz") == 0) {
      ParseLodHizValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-fog") == 0) {
      ParseLodFogValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-fog-end") == 0) {
      ParseLodFogEndValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-reversed-z") == 0) {
      ParseLodReversedZValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-arena-mb") == 0) {
      ParseLodArenaValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-distance") == 0) {
      ParseLodDistanceValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-gen") == 0) {
      ParseLodGenValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-cache") == 0) {
      ParseLodCacheValue(ValueStr, Options);
    } else if (strcmp(Arg, "--lod-cache-dir") == 0) {
      if (ValueStr[0] == '\0') {
        LogWarn("MAIN: --lod-cache-dir cannot be empty; ignoring");
      } else {
        Options->LodCacheDir = ValueStr;
      }
    } else if (strcmp(Arg, "--lod-quality") == 0) {
      ParseLodQualityValue(ValueStr, Options);
    } else if (strcmp(Arg, "--monitor") == 0) {
      ParseMonitorValue(ValueStr, Options);
    } else if (strcmp(Arg, "--script") == 0) {
      if (ValueStr[0] == '\0') {
        LogWarn("MAIN: --script path cannot be empty; ignoring");
      } else {
        Options->ScriptPath = ValueStr;
      }
    } else if (strcmp(Arg, "--script-out") == 0) {
      if (ValueStr[0] == '\0') {
        LogWarn("MAIN: --script-out path cannot be empty; ignoring");
      } else {
        SawScriptOutDir = true;
        Options->ScriptOutDir = ValueStr;
      }
    } else if (strcmp(Arg, "--script-timeout") == 0) {
      SawScriptTimeout = true;
      ParseScriptTimeoutValue(ValueStr, Options);
    }
  }

  Options->Window = ParseWindowPositionals(PositionalCount, Positionals);

  // Fullscreen would cover a monitor and take focus, which is exactly what a
  // hidden window exists to avoid.
  if (Options->Hidden) {
    Options->Window.Fullscreen = false;
    LogInfo("MAIN: hidden window at %dx%d", Options->Window.Width,
            Options->Window.Height);
  }

  if (Options->ScriptPath == (const char *)0) {
    if (SawScriptOutDir || SawScriptTimeout) {
      LogWarn("MAIN: --script-out and --script-timeout need --script; ignoring");
      Options->ScriptOutDir = SCRIPT_DEFAULT_OUT_DIR;
      Options->ScriptTimeoutSeconds = SCRIPT_DEFAULT_TIMEOUT_SECONDS;
    }
    return;
  }

  // A script's screenshots are only comparable between runs at a fixed size, so
  // script mode never inherits the fullscreen default. An explicit size on the
  // command line still wins; the fallback is the windowed default already in
  // WindowRequest.
  if (Options->Window.Fullscreen) {
    Options->Window.Fullscreen = false;
    LogInfo("MAIN: script mode is windowed at %dx%d", Options->Window.Width,
            Options->Window.Height);
  }
}

void PrintLaunchHelp(const char *ProgramName) {
  const char *Name =
      (ProgramName != (const char *)0 && ProgramName[0] != '\0') ? ProgramName
                                                                 : "Itaoca";
  (void)printf(
      "Usage: %s [width height | fullscreen] [options]\n\n"
      "Options:\n"
      "  -h, --help                     Show this help message and exit\n"
      "  --hidden                       Start with a hidden window\n"
      "  --monitor <index>              Select target monitor index\n"
      "  --seed <uint64>                Use a fixed world seed\n"
      "  --render-distance <chunks>     1:1 render distance (%d..%d)\n"
      "  --workers <count>              Chunk worker threads (1..%d)\n"
      "  --cores <count>                Limit usable physical cores\n"
      "  --cpu-slowdown <factor>        Simulate slower CPU (%.1f..%.1f)\n"
      "  --ram-limit <MB>               Cap process committed memory\n"
      "  --gl-tier <0|1|2>              Force render tier\n"
      "  --gl-max <3.3|4.1|4.3>         Cap OpenGL context version\n"
      "  --lod <on|off>                 Enable/disable LOD pipeline\n"
      "  --lod-distance <chunks>        LOD view distance (%d..%d)\n"
      "  --lod-quality <low|medium|high> LOD quality preset\n"
      "  --lod-fog <on|off>             Enable/disable LOD fog\n"
      "  --lod-fog-end <blocks>         LOD fog end distance (%d..%d)\n"
      "  --lod-cull <on|off>            Enable/disable GPU LOD culling\n"
      "  --lod-hiz <on|off>             Enable/disable Hi-Z occlusion\n"
      "  --lod-indirect-count <on|off>  Enable/disable indirect count draw\n"
      "  --lod-reversed-z <on|off>      Enable/disable LOD reversed-Z\n"
      "  --lod-arena-mb <MB>            LOD vertex arena cap (%d..%d)\n"
      "  --lod-gen <on|off>             Enable/disable synthetic LOD fill\n"
      "  --lod-cache <on|off>           Enable/disable LOD disk cache\n"
      "  --lod-cache-dir <path>         Override LOD disk cache directory\n"
      "  --script <path>                Run automation script (.mgs)\n"
      "  --script-out <dir>             Output directory for script artifacts\n"
      "  --script-timeout <seconds>     Script wall-clock timeout (%ld..%ld)\n",
      Name, MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE, CHUNK_WORKER_MAX_THREADS,
      MIN_CPU_SLOWDOWN, MAX_CPU_SLOWDOWN, LOD_DISTANCE_MIN, LOD_DISTANCE_MAX,
      LOD_FOG_END_MIN, LOD_FOG_END_MAX, LOD_ARENA_MB_MIN, LOD_ARENA_MB_MAX,
      MIN_SCRIPT_TIMEOUT_SECONDS, MAX_SCRIPT_TIMEOUT_SECONDS);
}
