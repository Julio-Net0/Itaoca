#!/usr/bin/env python3
"""World load benchmark: compares the load time of two builds, run in pairs.

    python scripts/bench_load.py --base old/build/MineGame.exe --new build/MineGame.exe --hidden
    python scripts/bench_load.py --base A --new A --hidden        # A/A run: how much noise to expect
    python scripts/bench_load.py --base A --new B --pairs 20 --poses spawn,reef
    python scripts/bench_load.py --analyse automation_out/bench_load/20260101-120000

Every round loads each pose once with each build, and the build that goes first
alternates between rounds, so drift and warm caches hit both alike. The second
run of a pair can be several percent slower, so use an even number of pairs. The
seed is fixed and scripted runs never write the world. Before each round the script
waits for an idle machine: five back-to-back 1 s CPU samples all under 20 %, with
none of the programs named with --busy-process running; a busy sample restarts the
window, and while busy the machine is sampled every 5 s.

Compare runs made in the same window mode only: a hidden window skips the
desktop compositor. The mode is recorded in the report.

Each invocation writes a folder of its own: every run's log, state dump and
profiler capture, run.json with the settings and outcome of every run, and
report.md and summary.json with the comparison. --analyse recomputes those two
from such a folder without running the game, also after an interrupted run.

There is no pass or fail threshold: read the change with its 95 % interval.

Exit code: 0 when every planned pair is in the report, 1 when a run failed or a
pair is missing, 2 for bad arguments, 130 when interrupted with Ctrl+C.
"""

from __future__ import annotations

import argparse
import csv
import ctypes
import hashlib
import json
import os
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Any

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

from run_regression import (  # noqa: E402
    EXPECTED_SEED,
    MAX_RENDER_DISTANCE,
    MIN_RENDER_DISTANCE,
    add_window_arguments,
    render_distance_flag,
    window_flags,
)

# Teleport of each pose. The reef and mountain positions hold for EXPECTED_SEED
# and the current terrain only.
POSES = {
    "spawn": "~ ~40 ~",
    "reef": "-3248 40 -8836",
    "mtn": "3000 360 -3400",
}
POSE_SCRIPT = """/profile start
/noclip 1
/tp {position}
look 0 -20
wait loaded
/profile stop
state load
quit
"""
SCRIPT_TIMEOUT_EXIT = 3
SIDES = ("base", "new")
NEAR_LOAD = re.compile(r"milestone near R<=16 meshed after \d+ frames, ([0-9.]+) ms")

# An idle machine: IDLE_WINDOW_SAMPLES back-to-back samples of CPU_SAMPLE_SECONDS,
# each under IDLE_CPU_PERCENT. The window has no gaps, so a burst inside it is
# seen; a busy sample restarts it after a pause of BUSY_PAUSE_SECONDS.
IDLE_CPU_PERCENT = 20
IDLE_WINDOW_SAMPLES = 5
CPU_SAMPLE_SECONDS = 1
BUSY_PAUSE_SECONDS = 5

BOOTSTRAP_SAMPLES = 10000
# Two-sided 95 % points of Student's t for 1 to 30 degrees of freedom.
T_95 = (12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
        2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
        2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042)


def parse_poses(text: str) -> list[str]:
    poses = list(dict.fromkeys(p.strip() for p in text.split(",") if p.strip()))
    unknown = [p for p in poses if p not in POSES]
    if unknown or not poses:
        raise argparse.ArgumentTypeError(f"poses must be among {', '.join(POSES)}: {text}")
    return poses


def bounded_int(low: int, high: int | None = None):
    def parse(text: str) -> int:
        try:
            value = int(text)
        except ValueError as exc:
            raise argparse.ArgumentTypeError(f"not an integer: {text}") from exc
        if value < low or (high is not None and value > high):
            raise argparse.ArgumentTypeError(
                f"must be at least {low}" if high is None else f"must be in [{low}, {high}]")
        return value
    return parse


# --- idle wait ---------------------------------------------------------------

def cpu_times() -> tuple[int, int] | None:
    """Idle and total CPU time since boot, or None where it cannot be read."""
    if sys.platform == "win32":
        idle, kernel, user = (ctypes.c_ulonglong() for _ in range(3))
        if not ctypes.windll.kernel32.GetSystemTimes(
                ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)):
            return None
        return idle.value, kernel.value + user.value  # kernel time includes idle
    try:
        fields = Path("/proc/stat").read_text(encoding="ascii").splitlines()[0].split()
    except OSError:
        return None
    ticks = [int(v) for v in fields[1:9]]
    return ticks[3] + ticks[4], sum(ticks)


def cpu_percent(before: tuple[int, int] | None,
                after: tuple[int, int] | None) -> float | None:
    """Mean CPU load between two cpu_times() readings."""
    if before is None or after is None or after[1] <= before[1]:
        return None
    return 100.0 * (1.0 - (after[0] - before[0]) / (after[1] - before[1]))


def process_names() -> set[str]:
    if sys.platform == "win32":
        listing = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True,
                                 text=True, errors="replace", check=True).stdout
        return {row[0].lower() for row in csv.reader(listing.splitlines()) if row}
    names = set()
    for entry in Path("/proc").glob("[0-9]*/exe"):
        try:
            names.add(os.path.basename(os.readlink(entry)).lower())
        except OSError:
            continue  # gone already, or another user's
    return names


def wait_idle(busy_processes: list[str], cpu_limit: float = IDLE_CPU_PERCENT,
              window_samples: int = IDLE_WINDOW_SAMPLES,
              sample_seconds: float = CPU_SAMPLE_SECONDS,
              busy_pause_seconds: float = BUSY_PAUSE_SECONDS) -> None:
    """Returns once window_samples back-to-back CPU samples of sample_seconds were
    all under cpu_limit percent with none of busy_processes running. Each sample
    starts where the previous one ended, so the process check of one sample falls
    inside the next and the window has no gaps. A busy sample restarts the window
    after busy_pause_seconds without sampling. Prints one line per sample."""
    if cpu_times() is None:
        print("  idle wait skipped: the CPU load cannot be read on this system", flush=True)
        return
    idle_samples = 0
    before = cpu_times()
    while True:
        time.sleep(sample_seconds)
        after = cpu_times()
        load = cpu_percent(before, after)
        before = after
        running = process_names() if busy_processes else set()
        busy = [name for name in busy_processes if name.lower() in running]
        is_idle = not busy and load is not None and load < cpu_limit
        idle_samples = idle_samples + 1 if is_idle else 0
        shown = "unknown" if load is None else f"{load:.0f} %"
        print(f"  {datetime.now():%H:%M:%S} poll: CPU {shown}, "
              + (f"running: {', '.join(busy)}, " if busy else "")
              + f"idle samples {idle_samples}/{window_samples}", flush=True)
        if idle_samples >= window_samples:
            print(f"  {datetime.now():%H:%M:%S} idle: {window_samples} samples of "
                  f"{sample_seconds:g} s in a row under {cpu_limit:g} % CPU", flush=True)
            return
        if not is_idle:
            time.sleep(busy_pause_seconds)
            before = cpu_times()


# --- running -----------------------------------------------------------------

def run_dir(root: Path, pose: str, pair: int, side: str) -> Path:
    return root / pose / f"pair_{pair:02d}" / side


def as_text(output: str | bytes | None) -> str:
    return output.decode("utf-8", "replace") if isinstance(output, bytes) else output or ""


def run_once(binary: Path, script: Path, out_dir: Path, settings: dict[str, Any]) -> list[str]:
    """Loads one pose with one build into out_dir; returns what went wrong."""
    out_dir.mkdir(parents=True)
    before = set(binary.parent.glob("profile_*.csv"))
    timeout = settings["timeoutSeconds"]
    cmd = [str(binary), "--script", str(script), "--script-out", str(out_dir),
           "--script-timeout", str(timeout), "--seed", settings["seed"],
           *render_distance_flag(settings["renderDistance"]), *settings["window"]]
    errors = []
    output = ""
    try:
        # On a timeout or Ctrl+C subprocess.run kills the game before it raises.
        done = subprocess.run(cmd, cwd=binary.parent, capture_output=True, text=True,
                              encoding="utf-8", errors="replace",
                              timeout=timeout + 30, check=False)
        output = done.stdout + done.stderr
        if done.returncode != 0:
            timed_out = done.returncode == SCRIPT_TIMEOUT_EXIT
            errors.append(f"exit code {done.returncode}"
                          + (f" (timed out after {timeout} s)" if timed_out else ""))
    except subprocess.TimeoutExpired as exc:
        output = as_text(exc.stdout) + as_text(exc.stderr)
        errors.append(f"killed after {timeout + 30} s")
    except OSError as exc:
        errors.append(f"could not start: {exc}")
    finally:
        # The game writes captures beside its executable, so they are moved out
        # even when the run is lost.
        captures = sorted(set(binary.parent.glob("profile_*.csv")) - before)
        for index, capture in enumerate(captures):
            shutil.move(str(capture), str(out_dir / ("load.csv" if index == 0 else capture.name)))
        (out_dir / "engine.log").write_text(output, encoding="utf-8", newline="\n")
    if not errors:
        try:
            read_metrics(out_dir)
        except (OSError, ValueError, KeyError) as exc:
            errors.append(f"unusable output: {exc}")
    return errors


def save_json(path: Path, data: Any) -> None:
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8", newline="\n")


def run_benchmark(root: Path, manifest: dict[str, Any], busy_processes: list[str],
                  idle_wait: bool) -> None:
    settings = manifest["settings"]
    scripts = {}
    for pose in settings["poses"]:
        scripts[pose] = root / f"{pose}.mgs"
        scripts[pose].write_text(POSE_SCRIPT.format(position=POSES[pose]),
                                 encoding="utf-8", newline="\n")
    save_json(root / "run.json", manifest)
    for pair in range(1, settings["pairs"] + 1):
        order = SIDES if pair % 2 == 1 else SIDES[::-1]
        print(f"Round {pair}/{settings['pairs']}, {order[0]} first", flush=True)
        if idle_wait:
            wait_idle(busy_processes)
        for pose in settings["poses"]:
            for side in order:
                out_dir = run_dir(root, pose, pair, side)
                errors = run_once(Path(manifest["binaries"][side]["path"]), scripts[pose],
                                  out_dir, settings)
                manifest["runs"].append({"pose": pose, "pair": pair, "side": side,
                                         "first": order[0], "errors": errors})
                save_json(root / "run.json", manifest)
                shown = ("FAIL: " + "; ".join(errors) + f" (see {out_dir})" if errors
                         else f"near load {read_metrics(out_dir)['nearLoadMs']:.1f} ms")
                print(f"  {pose:<5} {side:<4} {shown}", flush=True)


# --- analysis ----------------------------------------------------------------

METRICS = {
    "nearLoadMs": "Near load, ms",
    "featuresCpuMs": "Gen features CPU per load, ms",
    "workerGenCpuMs": "All worker generation CPU per load, ms",
    "featuresUs": "Gen features per call, us",
    "columnUs": "Gen column per call, us",
    "terrainUs": "Gen terrain per call, us",
    "meshBuildUs": "Mesh build per call, us",
}
SPLIT_METRICS = ("nearLoadMs", "featuresCpuMs", "workerGenCpuMs")


def read_metrics(out_dir: Path) -> dict[str, float]:
    near = NEAR_LOAD.search((out_dir / "run.log").read_text(encoding="utf-8"))
    if near is None:
        raise ValueError("run.log has no near load milestone")
    with (out_dir / "load.csv").open(newline="", encoding="utf-8") as handle:
        rows = list(csv.DictReader(handle))

    def total(column: str) -> int:
        return sum(int(row[column]) for row in rows)

    def per_call(scope: str) -> float:
        calls = total(f"{scope} n")
        if calls == 0:
            raise ValueError(f"load.csv has no {scope} call")
        return total(f"{scope} us") / calls

    return {
        "nearLoadMs": float(near.group(1)),
        "featuresCpuMs": total("Gen features us") / 1000,
        "workerGenCpuMs": total("Worker gen us") / 1000,
        "featuresUs": per_call("Gen features"),
        "columnUs": per_call("Gen column"),
        "terrainUs": per_call("Gen terrain"),
        "meshBuildUs": per_call("Mesh build"),
    }


def compare(pairs: list[tuple[float, float]]) -> dict[str, Any]:
    """Change from base to new of each pair in percent, with 95 % intervals: a
    bootstrap one for the median (fixed random seed) and Student's for the mean."""
    changes = [100.0 * (new - base) / base for base, new in pairs]
    count = len(changes)
    result: dict[str, Any] = {
        "pairs": count,
        "baseMedian": statistics.median(base for base, _ in pairs),
        "newMedian": statistics.median(new for _, new in pairs),
        "changeMedian": statistics.median(changes),
        "changeMean": statistics.mean(changes),
    }
    if count >= 2:
        rng = random.Random(1)
        medians = sorted(statistics.median(rng.choices(changes, k=count))
                         for _ in range(BOOTSTRAP_SAMPLES))
        tail = BOOTSTRAP_SAMPLES * 25 // 1000
        freedom = count - 1
        t_95 = T_95[freedom - 1] if freedom <= len(T_95) else 1.96 + 2.4 / freedom
        deviation = statistics.stdev(changes)
        half = t_95 * deviation / count ** 0.5
        result["changeSd"] = deviation
        result["changeMedianInterval"] = [medians[tail], medians[-1 - tail]]
        result["changeMeanInterval"] = [result["changeMean"] - half, result["changeMean"] + half]
    return result


def analyse(root: Path, manifest: dict[str, Any]) -> dict[str, Any]:
    settings = manifest["settings"]
    problems = []
    metrics: dict[tuple[str, int, str], dict[str, float]] = {}
    first = {}
    for run in manifest["runs"]:
        key = (run["pose"], run["pair"], run["side"])
        errors = list(run["errors"])
        if not errors:
            try:
                metrics[key] = read_metrics(run_dir(root, *key))
            except (OSError, ValueError, KeyError) as exc:
                errors.append(f"unusable output: {exc}")
        first[key[:2]] = run["first"]
        problems += [f"{key[0]} pair {key[1]} {key[2]}: {error}" for error in errors]

    poses = {}
    for pose in settings["poses"]:
        complete = [pair for pair in range(1, settings["pairs"] + 1)
                    if all((pose, pair, side) in metrics for side in SIDES)]
        if len(complete) < settings["pairs"]:
            missing = [str(p) for p in range(1, settings["pairs"] + 1) if p not in complete]
            problems.append(f"{pose}: {len(complete)} of {settings['pairs']} pairs compared; "
                            f"left out: {', '.join(missing)}")
        poses[pose] = {}
        for metric in METRICS:
            values = [(first[pose, pair], tuple(metrics[pose, pair, side][metric] for side in SIDES))
                      for pair in complete]
            if not values:
                continue
            poses[pose][metric] = compare([pair for _, pair in values])
            for side in SIDES:
                half = [pair for leader, pair in values if leader == side]
                if half:
                    poses[pose][metric][f"{side}First"] = compare(half)
    return {"settings": settings, "machine": manifest["machine"],
            "binaries": manifest["binaries"], "date": manifest["date"],
            "problems": problems, "poses": poses}


def signed_interval(value: float, interval: list[float] | None) -> str:
    if interval is None:
        return f"{value:+.1f} %"
    return f"{value:+.1f} % [{interval[0]:+.1f}, {interval[1]:+.1f}]"


def build_report(summary: dict[str, Any], gpu: str) -> str:
    settings, machine, binaries = summary["settings"], summary["machine"], summary["binaries"]
    distance = settings["renderDistance"]
    lines = [
        "# World load benchmark",
        "",
        f"- Date: {summary['date']}",
        f"- CPU: {machine['cpu']}, {machine['logicalProcessors']} logical processors ({machine['system']})",
        f"- GPU: {gpu}",
        *(f"- {side.capitalize()}: `{binaries[side]['path']}` (SHA-256 `{binaries[side]['sha256']}`)"
          for side in SIDES),
        f"- Window: {' '.join(settings['window']) or 'visible, primary monitor'}",
        f"- Render distance: {distance if distance is not None else 'engine default'}",
        f"- Seed: {settings['seed']}",
        f"- Idle wait: {'before every round' if settings['idleWait'] else 'off'}",
        "",
    ]
    if binaries["base"]["sha256"] == binaries["new"]["sha256"]:
        lines += ["The two executables are identical, so this is an A/A run: any change is noise,",
                  "unless the assets beside them differ.", ""]
    lines += ["Change is from base to new within each pair, in percent, with 95 % intervals in",
              "brackets. CPU per load adds up all workers.", ""]
    for pose, metrics in summary["poses"].items():
        lines += [f"## {pose}", ""]
        if not metrics:
            lines += ["No complete pair.", ""]
            continue
        lines += ["| metric | pairs | base median | new median | median change | mean change | sd |",
                  "|---|---|---|---|---|---|---|"]
        for metric, name in METRICS.items():
            m = metrics[metric]
            lines.append(
                f"| {name} | {m['pairs']} | {m['baseMedian']:.1f} | {m['newMedian']:.1f} | "
                f"{signed_interval(m['changeMedian'], m.get('changeMedianInterval'))} | "
                f"{signed_interval(m['changeMean'], m.get('changeMeanInterval'))} | "
                + (f"{m['changeSd']:.1f} |" if "changeSd" in m else "- |"))
        lines += ["", "| metric | ran first | pairs | median change | mean change |",
                  "|---|---|---|---|---|"]
        for metric in SPLIT_METRICS:
            for side in SIDES:
                m = metrics[metric].get(f"{side}First")
                if m is not None:
                    lines.append(
                        f"| {METRICS[metric]} | {side} | {m['pairs']} | "
                        f"{signed_interval(m['changeMedian'], m.get('changeMedianInterval'))} | "
                        f"{signed_interval(m['changeMean'], m.get('changeMeanInterval'))} |")
        lines.append("")
    lines += ["## Checks", ""]
    lines += [f"- FAIL {problem}" for problem in summary["problems"]] or \
             ["- OK: every planned pair ran and is included."]
    return "\n".join(lines) + "\n"


def read_gpu(root: Path, manifest: dict[str, Any]) -> str:
    for run in manifest["runs"]:
        state = run_dir(root, run["pose"], run["pair"], run["side"]) / "load.json"
        if not run["errors"] and state.is_file():
            render = json.loads(state.read_text(encoding="utf-8")).get("render", {})
            return f"{render.get('glRenderer', '?')} (OpenGL {render.get('glVersion', '?')})"
    return "?"


def write_results(root: Path, manifest: dict[str, Any]) -> int:
    summary = analyse(root, manifest)
    report = build_report(summary, read_gpu(root, manifest))
    save_json(root / "summary.json", summary)
    (root / "report.md").write_text(report, encoding="utf-8", newline="\n")
    print()
    print(report)
    print(f"Report written to {root / 'report.md'}")
    return 1 if summary["problems"] else 0


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", type=Path, help="MineGame executable to compare against.")
    parser.add_argument("--new", type=Path, help="MineGame executable to judge; may be the same file.")
    parser.add_argument("--pairs", type=bounded_int(2), default=8,
                        help="Rounds, each one pair per pose (default 8). Keep it even; a few percent need 20 or more.")
    parser.add_argument("--poses", type=parse_poses, default=list(POSES),
                        help=f"Comma-separated poses to load (default {','.join(POSES)}).")
    parser.add_argument("--render-distance", type=bounded_int(MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE),
                        default=None, help="Render distance (engine default if omitted).")
    parser.add_argument("--timeout", type=bounded_int(1), default=120,
                        help="Per-run script timeout in seconds (default 120).")
    parser.add_argument("--no-idle-wait", action="store_true",
                        help="Start every round at once instead of waiting for an idle machine.")
    parser.add_argument("--busy-process", action="append", default=[], metavar="NAME",
                        help="Executable name that counts as a busy machine while it runs; repeatable.")
    parser.add_argument("--out-root", type=Path, default=None,
                        help="New or empty folder for the output (default automation_out/bench_load/<time>).")
    parser.add_argument("--analyse", type=Path, default=None, metavar="FOLDER",
                        help="Recompute the report of an earlier run's folder without running the game.")
    add_window_arguments(parser)
    args = parser.parse_args()

    if args.analyse is not None:
        root = args.analyse.resolve()
        try:
            manifest = json.loads((root / "run.json").read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(f"[FAIL] cannot read the run: {exc}", file=sys.stderr)
            return 1
        return write_results(root, manifest)

    if args.base is None or args.new is None:
        parser.error("--base and --new are required unless --analyse is given")
    binaries = {}
    for side, path in (("base", args.base), ("new", args.new)):
        if not path.is_file():
            print(f"[FAIL] --{side}: no such file: {path}", file=sys.stderr)
            return 1
        binaries[side] = {"path": str(path.resolve()),
                          "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
    now = datetime.now()
    root = (args.out_root or repo / "automation_out" / "bench_load" / f"{now:%Y%m%d-%H%M%S}").resolve()
    if root.exists() and (not root.is_dir() or any(root.iterdir())):
        print(f"[FAIL] --out-root is not an empty folder: {root}", file=sys.stderr)
        return 1
    root.mkdir(parents=True, exist_ok=True)

    manifest = {
        "date": now.isoformat(timespec="seconds"),
        "machine": {"cpu": platform.processor() or platform.machine(),
                    "logicalProcessors": os.cpu_count(),
                    "system": f"{platform.system()} {platform.release()}"},
        "binaries": binaries,
        "settings": {"pairs": args.pairs, "poses": args.poses, "seed": EXPECTED_SEED,
                     "renderDistance": args.render_distance, "timeoutSeconds": args.timeout,
                     "window": window_flags(args), "idleWait": not args.no_idle_wait},
        "runs": [],
    }
    print(f"Comparing {binaries['base']['path']}\n     with {binaries['new']['path']}\nOutput in {root}")
    try:
        run_benchmark(root, manifest, args.busy_process, not args.no_idle_wait)
    except KeyboardInterrupt:
        print(f"\nInterrupted. --analyse {root} reports the pairs that finished.", file=sys.stderr)
        return 130
    return write_results(root, manifest)


if __name__ == "__main__":
    sys.exit(main())
