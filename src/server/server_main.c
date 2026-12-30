#include "core/log.h"
#include "core/profiler.h"
#include "persistence/world_save.h"
#include "platform/os_limits.h"
#include "platform/os_time.h"
#include "server/light_selftest.h"
#include "server/lod_selftest.h"
#include "server/noise_selftest.h"
#include "server/persistence_fault_selftest.h"
#include "server/persistence_selftest.h"
#include "server/prefab_selftest.h"
#include "server/protocol_selftest.h"
#include "server/worldgen_selftest.h"
#include "server/server.h"
#include "world/chunk_worker.h"
#include "world/world.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BYTES_PER_MEGABYTE (1024ULL * 1024ULL)
#define DECIMAL_BASE 10
#define MIN_CPU_SLOWDOWN 1.0
#define MAX_CPU_SLOWDOWN 16.0
#define MAX_RAM_LIMIT_MB 1048576L
#define MILLIS_PER_SECOND_D 1000.0
#define SERVER_DEFAULT_SETTLE_TIMEOUT_SECONDS 60.0

typedef struct {
  ServerConfig Config;
  long MaxTicks;
  bool HasMaxTicks;
  bool PaceRealtime;
  bool TestProtocol;
  bool TestWorldgen;
  bool TestLod;
  bool TestLight;
  bool TestNoise;
  bool TestPersistence;
  bool TestLoadVolumes;
  bool TestPrefab;
  const char *NoiseCdfDesc;
  const char *NoiseCdfOut;
  bool ShowHelp;
  int CoreCount;
  double CpuSlowdown;
  size_t RamLimitMb;
} ServerLaunchOptions;

static volatile sig_atomic_t GStopRequested = 0;

static void HandleStopSignal(int SignalValue) {
  (void)SignalValue;
  GStopRequested = 1;
}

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

static ServerLaunchOptions ParseServerOptions(int Argc, char **Argv) {
  ServerLaunchOptions Options = {
      .Config =
          {
              // 0 picks the detected default once --cores has been applied.
              .WorkerCount = 0,
              .RenderDistance = DEFAULT_RENDER_DISTANCE,
              .HasSeed = false,
              .Seed = 0,
              .ReadOnly = false,
              .SettleTimeoutSeconds = SERVER_DEFAULT_SETTLE_TIMEOUT_SECONDS,
          },
      .MaxTicks = 0,
      .HasMaxTicks = false,
      .PaceRealtime = false,
      .TestProtocol = false,
      .TestWorldgen = false,
      .TestLod = false,
      .TestLight = false,
      .TestNoise = false,
      .TestPersistence = false,
      .TestLoadVolumes = false,
      .TestPrefab = false,
      .NoiseCdfDesc = (const char *)0,
      .NoiseCdfOut = (const char *)0,
      .ShowHelp = false,
      .CoreCount = 0,
      .CpuSlowdown = 1.0,
      .RamLimitMb = 0,
  };

  for (int Idx = 1; Idx < Argc; Idx++) {
    const char *Arg = Argv[Idx];
    if (strcmp(Arg, "--help") == 0 || strcmp(Arg, "-h") == 0) {
      Options.ShowHelp = true;
      continue;
    }
    if (strcmp(Arg, "--read-only") == 0) {
      Options.Config.ReadOnly = true;
      continue;
    }
    if (strcmp(Arg, "--pace-realtime") == 0) {
      Options.PaceRealtime = true;
      continue;
    }
    if (strcmp(Arg, "--test-protocol") == 0) {
      Options.TestProtocol = true;
      continue;
    }
    if (strcmp(Arg, "--test-worldgen") == 0) {
      Options.TestWorldgen = true;
      continue;
    }
    if (strcmp(Arg, "--test-lod") == 0) {
      Options.TestLod = true;
      continue;
    }
    if (strcmp(Arg, "--test-light") == 0) {
      Options.TestLight = true;
      continue;
    }
    if (strcmp(Arg, "--test-noise") == 0) {
      Options.TestNoise = true;
      continue;
    }
    if (strcmp(Arg, "--test-persistence") == 0) {
      Options.TestPersistence = true;
      continue;
    }
    if (strcmp(Arg, "--test-load-volumes") == 0) {
      Options.TestLoadVolumes = true;
      continue;
    }
    if (strcmp(Arg, "--test-prefab") == 0) {
      Options.TestPrefab = true;
      continue;
    }
    if (strcmp(Arg, "--noise-cdf") == 0) {
      if (Idx + 2 >= Argc || IsFlagToken(Argv[Idx + 1]) ||
          IsFlagToken(Argv[Idx + 2])) {
        LogWarn("SERVER: --noise-cdf needs <desc.json> <out.json>; ignoring");
        continue;
      }
      Options.NoiseCdfDesc = Argv[++Idx];
      Options.NoiseCdfOut = Argv[++Idx];
      continue;
    }

    bool NeedsValue = (strcmp(Arg, "--ticks") == 0) ||
                      (strcmp(Arg, "--seed") == 0) ||
                      (strcmp(Arg, "--render-distance") == 0) ||
                      (strcmp(Arg, "--workers") == 0) ||
                      (strcmp(Arg, "--cores") == 0) ||
                      (strcmp(Arg, "--cpu-slowdown") == 0) ||
                      (strcmp(Arg, "--ram-limit") == 0) ||
                      (strcmp(Arg, "--settle-timeout") == 0);
    if (!NeedsValue) {
      LogWarn("SERVER: unknown launch flag \"%s\"; ignoring", Arg);
      continue;
    }

    if (Idx + 1 >= Argc || IsFlagToken(Argv[Idx + 1])) {
      LogWarn("SERVER: launch flag \"%s\" is missing a value; ignoring", Arg);
      continue;
    }

    const char *ValueStr = Argv[++Idx];
    if (strcmp(Arg, "--ticks") == 0) {
      long Value = 0;
      if (ParseStrictLong(ValueStr, &Value) && Value >= 0) {
        Options.MaxTicks = Value;
        Options.HasMaxTicks = true;
      } else {
        LogWarn("SERVER: --ticks must be a non-negative integer; ignoring \"%s\"",
                ValueStr);
      }
    } else if (strcmp(Arg, "--seed") == 0) {
      uint64_t Value = 0;
      if (ParseStrictUint64(ValueStr, &Value)) {
        Options.Config.HasSeed = true;
        Options.Config.Seed = Value;
      } else {
        LogWarn("SERVER: --seed must be an unsigned 64-bit integer; ignoring \"%s\"",
                ValueStr);
      }
    } else if (strcmp(Arg, "--render-distance") == 0) {
      long Value = 0;
      if (ParseStrictLong(ValueStr, &Value) && Value >= MIN_RENDER_DISTANCE &&
          Value <= MAX_RENDER_DISTANCE) {
        Options.Config.RenderDistance = (int)Value;
      } else {
        LogWarn("SERVER: --render-distance must be in [%d, %d]; ignoring \"%s\"",
                MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE, ValueStr);
      }
    } else if (strcmp(Arg, "--workers") == 0) {
      long Value = 0;
      if (ParseStrictLong(ValueStr, &Value) && Value >= 1 &&
          Value <= CHUNK_WORKER_MAX_THREADS) {
        Options.Config.WorkerCount = (int)Value;
      } else {
        LogWarn("SERVER: --workers must be in [1, %d]; ignoring \"%s\"",
                CHUNK_WORKER_MAX_THREADS, ValueStr);
      }
    } else if (strcmp(Arg, "--cores") == 0) {
      long Value = 0;
      if (ParseStrictLong(ValueStr, &Value) && Value >= 1 && Value <= INT_MAX) {
        Options.CoreCount = (int)Value;
      } else {
        LogWarn("SERVER: --cores must be a positive integer; ignoring \"%s\"",
                ValueStr);
      }
    } else if (strcmp(Arg, "--cpu-slowdown") == 0) {
      double Value = 0.0;
      if (ParseStrictDouble(ValueStr, &Value) && Value >= MIN_CPU_SLOWDOWN &&
          Value <= MAX_CPU_SLOWDOWN) {
        Options.CpuSlowdown = Value;
      } else {
        LogWarn("SERVER: --cpu-slowdown must be in [%.1f, %.1f]; ignoring \"%s\"",
                MIN_CPU_SLOWDOWN, MAX_CPU_SLOWDOWN, ValueStr);
      }
    } else if (strcmp(Arg, "--ram-limit") == 0) {
      long Value = 0;
      if (ParseStrictLong(ValueStr, &Value) && Value >= 1 &&
          Value <= MAX_RAM_LIMIT_MB) {
        Options.RamLimitMb = (size_t)Value;
      } else {
        LogWarn("SERVER: --ram-limit must be a positive integer (MB); ignoring \"%s\"",
                ValueStr);
      }
    } else if (strcmp(Arg, "--settle-timeout") == 0) {
      double Value = 0.0;
      if (ParseStrictDouble(ValueStr, &Value) && Value > 0.0) {
        Options.Config.SettleTimeoutSeconds = Value;
      } else {
        LogWarn("SERVER: --settle-timeout must be a positive number; ignoring \"%s\"",
                ValueStr);
      }
    }
  }

  // The self-tests break and place blocks and assume the terrain a fresh seed
  // generates. Against the save next to the binary they would read whatever
  // earlier runs or play left there and write their own edits back, so each
  // run would start from a different world. Read-only mode neither reads nor
  // writes the save and fixes the seed.
  if (Options.TestProtocol || Options.TestWorldgen || Options.TestLod ||
      Options.TestLight || Options.TestLoadVolumes) {
    Options.Config.ReadOnly = true;
  }

  return Options;
}

// The load volume check sweeps every render distance and resolves the column
// bounds out to the largest one, which takes seconds, so it runs here once per
// regression suite. A world of its own keeps it apart from the chunks the
// server loaded: its column bounds start cold and no edit raises a column.
static bool RunLoadVolumeSelfTest(void) {
  World *WorldVal = (World *)malloc(sizeof(World));
  if (WorldVal == (World *)0) {
    LogError("LOAD_VOLUME_TEST: out of memory allocating world (%zu bytes)",
             sizeof(World));
    return false;
  }
  InitWorld(WorldVal);
  bool Passed = WorldCheckLoadVolumes(WorldVal);
  DestroyWorld(WorldVal);
  free(WorldVal);
  return Passed;
}

static void ApplyProcessLimits(const ServerLaunchOptions *Options) {
  if (Options->CoreCount > 0) {
    int AppliedCores = 0;
    if (OsLimitPhysicalCores(Options->CoreCount, &AppliedCores)) {
      LogInfo("SERVER: simulation --cores %d", AppliedCores);
    }
  }
  if (Options->RamLimitMb > 0) {
    LogInfo("SERVER: simulation --ram-limit %zu MB", Options->RamLimitMb);
    (void)OsLimitProcessMemory(Options->RamLimitMb * BYTES_PER_MEGABYTE);
  }
#ifdef ITAOCA_PROFILE
  if (Options->CpuSlowdown > 1.0) {
    ProfilerSetSlowdown(Options->CpuSlowdown);
    LogInfo("SERVER: simulation --cpu-slowdown %.2f", Options->CpuSlowdown);
  }
#endif
}

static void PrintServerHelp(const char *ProgramName) {
  const char *Name =
      (ProgramName != (const char *)0 && ProgramName[0] != '\0')
          ? ProgramName
          : "ItaocaServer";
  (void)printf(
      "Usage: %s [options]\n\n"
      "Options:\n"
      "  -h, --help                   Show this help message and exit\n"
      "  --read-only                  Do not read or write the world save\n"
      "  --pace-realtime              Pace ticks at real-time 20 Hz\n"
      "  --ticks <count>              Run for a fixed number of ticks\n"
      "  --seed <uint64>              Use a fixed world seed\n"
      "  --render-distance <chunks>   Render distance (%d..%d)\n"
      "  --workers <count>            Chunk worker threads (1..%d)\n"
      "  --cores <count>              Limit usable physical cores\n"
      "  --cpu-slowdown <factor>      Simulate slower CPU (%.1f..%.1f)\n"
      "  --ram-limit <MB>             Cap process committed memory\n"
      "  --settle-timeout <seconds>   World settle wait timeout (default %.0f)\n"
      "  --test-protocol              Run protocol codec self-test\n"
      "  --test-worldgen              Run worldgen self-test\n"
      "  --test-lod                   Run LOD self-test\n"
      "  --test-light                 Run sky light self-test\n"
      "  --test-noise                 Run noise toolkit self-test and bench\n"
      "  --test-persistence           Run chunk encoding and world save self-test\n"
      "  --test-load-volumes          Run chunk load volume self-test\n"
      "  --test-prefab                Run prefab registry and stamp self-test\n"
      "  --noise-cdf <desc> <out>     Build a noise CDF quantile table\n",
      Name, MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE, CHUNK_WORKER_MAX_THREADS,
      MIN_CPU_SLOWDOWN, MAX_CPU_SLOWDOWN,
      SERVER_DEFAULT_SETTLE_TIMEOUT_SECONDS);
}

int main(int Argc, char **Argv) {
  (void)signal(SIGINT, HandleStopSignal);
  (void)signal(SIGTERM, HandleStopSignal);

  ServerLaunchOptions Options = ParseServerOptions(Argc, Argv);
  if (Options.ShowHelp) {
    PrintServerHelp((Argc > 0 && Argv != (char **)0) ? Argv[0] : (const char *)0);
    return EXIT_SUCCESS;
  }
  ApplyProcessLimits(&Options);

  if (Options.TestProtocol && !RunProtocolCodecSelfTest()) {
    return EXIT_FAILURE;
  }

  // The noise toolkit needs no world, so these run before the server starts.
  if (Options.TestNoise) {
    if (!RunNoiseSelfTest()) {
      return EXIT_FAILURE;
    }
    LogInfo("NOISE_TEST: PASS");
    return EXIT_SUCCESS;
  }
  // Runs on a save of its own in a scratch directory, so before the server,
  // which would open the one next to the binary. The part that needs a world
  // runs below, on a read-only server.
  if (Options.TestPersistence) {
    bool Passed = RunPersistenceSelfTest();
    Passed = RunPersistenceFaultFileTest() && Passed;
    if (!Passed) {
      return EXIT_FAILURE;
    }
    Options.Config.ReadOnly = true;
    Options.Config.RenderDistance = MIN_RENDER_DISTANCE;
  }
  if (Options.NoiseCdfDesc != (const char *)0) {
    return RunNoiseCdfBuilder(Options.NoiseCdfDesc, Options.NoiseCdfOut)
               ? EXIT_SUCCESS
               : EXIT_FAILURE;
  }
  // Replaces prefabs under threads of its own, so no server may use them.
  if (Options.TestPrefab) {
    return RunPrefabSelfTest() ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  ServerState Server = {0};
  if (!ServerInit(&Server, &Options.Config)) {
    return EXIT_FAILURE;
  }

  if (Options.TestWorldgen) {
    bool Passed = RunWorldgenSelfTest();
    ServerShutdown(&Server);
    if (!Passed) {
      return EXIT_FAILURE;
    }
    LogInfo("WORLDGEN_TEST: PASS");
    return EXIT_SUCCESS;
  }

  // The LOD hierarchy is a client structure; the dedicated server only builds
  // it here, for the self-test, and never during a normal run.
  if (Options.TestLod) {
    bool Passed = RunLodSelfTest();
    ServerShutdown(&Server);
    if (!Passed) {
      return EXIT_FAILURE;
    }
    LogInfo("LOD_TEST: PASS");
    return EXIT_SUCCESS;
  }

  if (Options.TestLight) {
    bool Passed = RunLightSelfTest(&Server);
    ServerShutdown(&Server);
    if (!Passed) {
      return EXIT_FAILURE;
    }
    LogInfo("LIGHT_TEST: PASS");
    return EXIT_SUCCESS;
  }

  if (Options.TestPersistence) {
    bool Passed = RunPersistenceFaultWorldTest(&Server);
    ServerShutdown(&Server);
    return Passed ? EXIT_SUCCESS : EXIT_FAILURE;
  }

  if (Options.TestLoadVolumes) {
    bool Passed = RunLoadVolumeSelfTest();
    ServerShutdown(&Server);
    if (!Passed) {
      LogError("LOAD_VOLUME_TEST: FAIL");
      return EXIT_FAILURE;
    }
    LogInfo("LOAD_VOLUME_TEST: PASS");
    return EXIT_SUCCESS;
  }

  if (Options.TestProtocol) {
    bool Passed = RunProtocolServerSelfTest(&Server);
    ServerShutdown(&Server);
    if (!Passed) {
      return EXIT_FAILURE;
    }
    LogInfo("PROTOCOL_TEST: PASS");
    return EXIT_SUCCESS;
  }

  LogInfo("SERVER: started headless 20 TPS loop (seed=%llu)",
          (unsigned long long)GetWorldSeed());

  bool Paced = !Options.HasMaxTicks || Options.PaceRealtime;
  while (GStopRequested == 0) {
    if (Options.HasMaxTicks && Server.TickCount >= (uint64_t)Options.MaxTicks) {
      break;
    }

    double TickStart = OsGetTimeSeconds();
    ServerStepTick(&Server);
    PROFILE_FRAME_END();

    if (Paced) {
      double ElapsedMs =
          (OsGetTimeSeconds() - TickStart) * MILLIS_PER_SECOND_D;
      if (ElapsedMs < (double)SERVER_TICK_MS) {
        unsigned int RemainingMs =
            (unsigned int)((double)SERVER_TICK_MS - ElapsedMs);
        if (RemainingMs > 0U) {
          OsSleepMillis(RemainingMs);
        }
      }
    }
  }

  if (!Paced) {
    (void)ServerWaitForWorldSettle(&Server, Options.Config.SettleTimeoutSeconds);
  }

  int Generated = 0;
  int Generating = 0;
  int Dirty = 0;
  int Meshing = 0;
  WorldGetLoadCounts(Server.WorldVal, &Generated, &Generating, &Dirty,
                     &Meshing);
  bool Settled = WorldIsGenerationSettled(
      Server.WorldVal, Server.PlayerVal.Position, Server.RenderDistance);
  LoadVolumeStats Volume = {0};
  WorldGetLoadVolumeStats(Server.WorldVal, Server.PlayerVal.Position,
                          Server.RenderDistance, &Volume);

  LogInfo("SERVER: summary ticks=%llu seed=%llu settled=%s active=%d "
          "volume=%d generated=%d generating=%d meshing=%d "
          "pos=(%.1f, %.1f, %.1f) vel=(%.1f, %.1f, %.1f) grounded=%s",
          (unsigned long long)Server.TickCount,
          (unsigned long long)GetWorldSeed(), Settled ? "true" : "false",
          WorldActiveChunkCount(Server.WorldVal), Volume.Chunks, Generated,
          Generating, Meshing,
          (double)Server.PlayerVal.Position.x,
          (double)Server.PlayerVal.Position.y,
          (double)Server.PlayerVal.Position.z,
          (double)Server.PlayerVal.Velocity.x,
          (double)Server.PlayerVal.Velocity.y,
          (double)Server.PlayerVal.Velocity.z,
          Server.PlayerVal.IsGrounded ? "true" : "false");

  ServerShutdown(&Server);

  size_t PeakBytes = OsGetPeakProcessMemory();
  if (PeakBytes > 0) {
    double PeakMb = (double)PeakBytes / (double)BYTES_PER_MEGABYTE;
    LogInfo("SERVER: peak process memory (%s): %.1f MB",
            OsGetPeakProcessMemoryKind(), PeakMb);
  }

  return EXIT_SUCCESS;
}
