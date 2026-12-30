#!/usr/bin/env python3
"""Standard gates of a change, in one command and one summary.

    python scripts/run_gates.py --base old/build --golden automation_out/golden_c25 --hidden
    python scripts/run_gates.py --base old/build --new build --golden G --since master --hidden
    python scripts/run_gates.py --base old/build --golden G --files src/world/world.c --steps tidy

--base and --new are build folders holding Itaoca.exe, ItaocaServer.exe and
assets/ (--new defaults to build). The steps:

1. Self-tests of both builds, base and new at the same time: worldgen and lod at
   the regression seed, seed 1 and seed 20261201, then light, noise,
   persistence, protocol, load volumes and prefab, read-only, each build from a
   copy of its own. A test fails when its exit code differs between the builds,
   when its log differs from base's once timing values are masked (LOG_MASKS,
   DROPPED_LINES), when it fails and is not in KNOWN_FAILURES, or when it exits
   with 0 without its "<NAME>_TEST: PASS" line or without what run_regression.py
   also expects of it (check_selftest_log). A test whose flag base's --help does
   not list yet is judged on the new build alone.
2. clang-tidy on the changed C files, alongside step 1, one process per file:
   the .c files changed against HEAD (or --since, or --files), plus the .c files
   that include a changed header. Any warning fails.
3. One idle machine wait, then the golden suite at R8 (golden8) and at R16
   (golden16) against --golden, the R8 goldens at OpenGL 3.3 (golden33) and the
   plain suite at R16 (suite16), one after another with nothing else of this
   command running. When step 1 ran, the suites get --skip-server, so they do
   not repeat its self-tests; golden33 always does. golden33 covers the paths
   without LOD, with the scenarios of GOLDEN33_SCENARIOS only.

Every step runs and is reported even after a failure, so one run gives the whole
picture; --fail-fast skips step 3 after a failure in steps 1 and 2 and the rest
of step 3 after a failure there. A known failure shows as KNOWN FAIL and passes
only while it fails the same way, with the same messages, on both builds.

Logs land in a new folder (default under the system temp folder; --out-root);
the summary names the log of every failing step. Building the base is left to
the caller.

Exit code: 0 when every step that ran passed, 1 when any failed, 2 for bad
arguments.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
from bench_load import wait_idle  # noqa: E402
from run_regression import EXPECTED_SEED, RegressionFailure, check_selftest_log  # noqa: E402

# (flag, seed): None runs with the read-only seed, which is the regression seed.
SELF_TESTS: tuple[tuple[str, str | None], ...] = (
    ("--test-worldgen", EXPECTED_SEED),
    ("--test-worldgen", "1"),
    ("--test-worldgen", "20261201"),
    ("--test-lod", EXPECTED_SEED),
    ("--test-lod", "1"),
    ("--test-lod", "20261201"),
    ("--test-light", None),
    ("--test-noise", None),
    ("--test-persistence", None),
    ("--test-protocol", None),
    ("--test-load-volumes", None),
    ("--test-prefab", None),
)
SELF_TEST_TIMEOUT = 900
# The "<NAME>_TEST: PASS" line each self-test ends with.
PASS_MARKERS: dict[str, str] = {
    "--test-worldgen": "WORLDGEN_TEST",
    "--test-lod": "LOD_TEST",
    "--test-light": "LIGHT_TEST",
    "--test-noise": "NOISE_TEST",
    "--test-persistence": "PERSISTENCE_TEST",
    "--test-protocol": "PROTOCOL_TEST",
    "--test-load-volumes": "LOAD_VOLUME_TEST",
    "--test-prefab": "PREFAB_TEST",
}


@dataclass(frozen=True)
class KnownFailure:
    flag: str
    seed: str | None
    # Every exact "<NAME>_TEST: FAIL ..." text of the test, without the log level,
    # in the order logged.
    messages: tuple[str, ...]


# Self-test failures that fail on master too and are tracked apart. Each must keep
# failing with exactly these messages, the same on both builds; remove an entry
# once its test passes.
KNOWN_FAILURES: tuple[KnownFailure, ...] = (
    KnownFailure("--test-worldgen", "20261201", (
        "WORLDGEN_TEST: FAIL no structure within 64 grid cells of the origin, "
        "so the structure pass went unchecked",
        "WORLDGEN_TEST: FAIL no flooded cave water in 24 candidate cubes, so the flood "
        "checks went unchecked",
        "WORLDGEN_TEST: FAIL no cube in the stone-deepslate band holds both blocks",
    )),
    KnownFailure("--test-lod", "1", (
        "LOD_TEST: FAIL synthetic light follows the terrain",
        "LOD_TEST: FAIL level 3 agreement with trees above its minimums (94/25)",
    )),
)

# Applied to every line of both logs before they are compared: (what, pattern,
# replacement). Durations are numbers followed by a time unit (12 us, 3.5 ms,
# 0.8 s, 41 ns/sample, 7 us/column), taken with the spaces before them, which
# column-aligned bench lines pad to the number's width; ratios are numbers
# followed by x (2.4x).
LOG_MASKS: tuple[tuple[str, re.Pattern[str], str], ...] = (
    ("duration", re.compile(r"[ \t]*\d+(?:\.\d+)?(?=[ \t]?(?:ns|us|ms|s)\b)"), " <t>"),
    ("ratio", re.compile(r"\b\d+(?:\.\d+)?x\b"), "<x>"),
)
# Lines left out of the comparison, since their count depends on timing: logged
# once per settle edge the polling happens to see, at most once per period, or
# only while another thread still blocks the file.
DROPPED_LINES: tuple[str, ...] = (
    "WORLD: generation settle counters agree with the volume walk",
    "WORLD_SAVE: could not ",
    "LOD_CACHE: could not write lod_cache_selftest.tmp/unreadable/",
)
FAIL_LINE = re.compile(r"\b[A-Z_]+_TEST: FAIL\b.*")

TIDY_TARGET = "--extra-arg=--target=x86_64-w64-mingw32"
STEPS = ("selftests", "tidy", "golden8", "golden16", "golden33", "suite16")
# Scenarios whose checks pass at --gl-max 3.3 and whose images equal the R8
# goldens, which are captured at 4.3. Left out: lod_edge needs LOD,
# spawn_overview and loaded show it, and interact, inventory and deep differ
# from those goldens by rounding, 1 of 255 in scattered pixels.
GOLDEN33_SCENARIOS = ("smoke", "worldgen", "translucent", "occlusion")


@dataclass
class Row:
    step: str
    status: str  # PASS, FAIL, KNOWN FAIL, NOT TIDIED or SKIPPED
    seconds: float | None = None
    detail: str = ""
    log: Path | None = None


def mask_log(text: str) -> list[str]:
    lines = []
    for line in text.splitlines():
        if any(dropped in line for dropped in DROPPED_LINES):
            continue
        for _, pattern, replacement in LOG_MASKS:
            line = pattern.sub(replacement, line)
        lines.append(line)
    return lines


def fail_messages(text: str) -> list[str]:
    return [m.group(0).strip() for m in map(FAIL_LINE.search, text.splitlines()) if m]


def test_name(flag: str, seed: str | None) -> str:
    return flag[2:] + (f" seed {seed}" if seed is not None else "")


def stage(build: Path, dest: Path) -> Path:
    """Copies the server, its DLLs and assets/, so a self-test's scratch files and
    working directory are its build's own."""
    dest.mkdir(parents=True)
    for item in build.iterdir():
        if item.name.startswith("ItaocaServer") or item.suffix.lower() == ".dll":
            shutil.copy2(item, dest / item.name)
    shutil.copytree(build / "assets", dest / "assets")
    return next(p for p in dest.iterdir() if p.name.startswith("ItaocaServer"))


def run_self_tests(server: Path, log_dir: Path) -> dict[tuple[str, str | None], tuple[int, Path, float]]:
    log_dir.mkdir(parents=True)
    usage = subprocess.run([str(server), "--help"], cwd=server.parent, capture_output=True, text=True,
                           errors="replace", timeout=SELF_TEST_TIMEOUT, check=False).stdout
    results = {}
    for flag, seed in SELF_TESTS:
        # A server ignores a flag it does not know and serves until killed.
        if not re.search(re.escape(flag) + r"(?![\w-])", usage):
            continue
        cmd = [str(server), flag, "--read-only"] + (["--seed", seed] if seed is not None else [])
        log = log_dir / (test_name(flag, seed).replace(" seed ", "_") + ".log")
        start = time.monotonic()
        try:
            done = subprocess.run(cmd, cwd=server.parent, capture_output=True, text=True,
                                  errors="replace", timeout=SELF_TEST_TIMEOUT, check=False)
            code, output = done.returncode, (done.stdout or "") + (done.stderr or "")
        except subprocess.TimeoutExpired as exc:
            code, output = -1, f"{exc}\n"
        log.write_text(output, encoding="utf-8", newline="\n")
        results[(flag, seed)] = (code, log, time.monotonic() - start)
    return results


def judge_self_test(flag: str, seed: str | None, base: tuple[int, Path, float] | None,
                    new: tuple[int, Path, float] | None, diff_dir: Path) -> Row:
    name = test_name(flag, seed)
    if new is None:
        return Row(f"self-test {name}", "FAIL", None, "the new build's --help does not list the flag")
    detail = ""
    if base is None:
        base, detail = new, "new build only, the base lacks the flag"
    base_text = base[1].read_text(encoding="utf-8")
    new_text = new[1].read_text(encoding="utf-8")
    known = next((k for k in KNOWN_FAILURES if k.flag == flag and k.seed == seed), None)
    problems = []
    if base[0] != new[0]:
        problems.append(f"exit code {new[0]}, base {base[0]}")
    diff = [line for line in difflib.unified_diff(mask_log(base_text), mask_log(new_text), "base", "new",
                                                  lineterm="", n=0)
            if not line.startswith(("---", "+++", "@@"))]
    log = new[1]
    if diff:
        diff_dir.mkdir(parents=True, exist_ok=True)
        log = diff_dir / (new[1].stem + ".diff")
        log.write_text("\n".join(diff) + "\n", encoding="utf-8", newline="\n")
        problems.append(f"log differs from base in {len(diff)} lines, first: {diff[0][:100]}")
    new_fails, base_fails = fail_messages(new_text), fail_messages(base_text)
    if new[0] == 0 and known is not None:
        problems.append("known failure now passes, remove it from KNOWN_FAILURES")
    elif new[0] == 0 and new_fails:
        problems.append(f"FAIL line with exit code 0: {new_fails[0]}")
    elif new[0] == 0:
        marker = f"{PASS_MARKERS[flag]}: PASS"
        if marker not in new_text:
            problems.append(f"exit code 0 with no '{marker}' line")
        else:
            try:
                check_selftest_log(flag, name, new_text)
            except RegressionFailure as exc:
                problems.append(str(exc))
    elif new[0] != 0 and known is None:
        shown = new_fails[0] if new_fails else f"exit code {new[0]} with no FAIL line"
        problems.append(f"fails: {shown}")
    elif new[0] != 0 and known is not None:
        if new_fails != list(known.messages):
            problems.append(f"known failure changed: expected {list(known.messages)}, got "
                            f"{new_fails or ['no FAIL line']}")
        if base_fails != new_fails:
            problems.append(f"base fails differently: {base_fails or ['no FAIL line']}")
    if problems:
        return Row(f"self-test {name}", "FAIL", new[2], "; ".join(problems), log)
    if known is not None:
        return Row(f"self-test {name}", "KNOWN FAIL", new[2], "; ".join(known.messages), None)
    return Row(f"self-test {name}", "PASS", new[2], detail)


def die(message: str) -> None:
    """Bad arguments or setup: exit code 2."""
    print(f"run_gates: {message}", file=sys.stderr)
    sys.exit(2)


def git_lines(*args: str) -> list[str]:
    done = subprocess.run(["git", *args], cwd=REPO_ROOT, capture_output=True, text=True, check=False)
    if done.returncode != 0:
        die(f"git {' '.join(args)} failed: {done.stderr.strip()}")
    return [line.strip() for line in done.stdout.splitlines() if line.strip()]


def repo_relative(name: str) -> str | None:
    """name, absolute or relative to the repository, with either separator, as a
    repository-relative POSIX path; None when it lies outside the repository."""
    path = (REPO_ROOT / name).resolve()
    try:
        return path.relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return None


def is_c_source(name: str) -> bool:
    return name.startswith("src/") and name.endswith((".c", ".h"))


def tidy_targets(args: argparse.Namespace, database: set[str]) -> tuple[list[str], list[Row]]:
    """The .c files to tidy, and rows for changed files that cannot be tidied.
    A --files entry that is not an existing .c or .h file under src/ is an error;
    changed files outside src/ are other kinds of change and are left out."""
    if args.files:
        changed = []
        for name in args.files:
            relative = repo_relative(name)
            if relative is None or not is_c_source(relative):
                die(f"--files {name}: not a .c or .h file under {REPO_ROOT / 'src'}")
            if not (REPO_ROOT / relative).is_file():
                die(f"--files {name}: no such file")
            changed.append(relative)
    else:
        changed = git_lines("diff", "--name-only", args.since or "HEAD", "--")
        changed += git_lines("ls-files", "--others", "--exclude-standard")
        changed = [r for r in map(repo_relative, changed) if r is not None and is_c_source(r)]
    changed = sorted(set(changed))
    targets, notes = [], []
    sources = sorted(p.relative_to(REPO_ROOT).as_posix() for p in (REPO_ROOT / "src").rglob("*.c"))
    for name in changed:
        if name.endswith(".c"):
            targets.append(name)
            continue
        include = f'#include "{name[len("src/"):]}"'
        users = [s for s in sources
                 if include in (REPO_ROOT / s).read_text(encoding="utf-8", errors="replace")]
        if users:
            targets += users
        else:
            notes.append(Row(f"tidy {name}", "NOT TIDIED", None,
                             "header: no .c file includes it directly"))
    result = []
    for name in sorted(set(targets)):
        if not (REPO_ROOT / name).is_file():
            continue  # deleted by the change
        if str((REPO_ROOT / name).resolve()).lower() not in database:
            notes.append(Row(f"tidy {name}", "NOT TIDIED", None, "not in the compile database"))
            continue
        result.append(name)
    return result, notes


def compile_database(build: Path) -> set[str]:
    path = build / "compile_commands.json"
    if not path.is_file():
        die(f"no compile database at {path}; configure with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON")
    entries = json.loads(path.read_text(encoding="utf-8"))
    return {str(Path(e["directory"], e["file"]).resolve()).lower() for e in entries}


def run_tidy(name: str, build: Path, log_dir: Path) -> Row:
    log = log_dir / (name.replace("/", "_") + ".log")
    start = time.monotonic()
    done = subprocess.run(["clang-tidy", "-p", str(build), "--quiet", TIDY_TARGET, name], cwd=REPO_ROOT,
                          capture_output=True, text=True, errors="replace", check=False)
    output = (done.stdout or "") + (done.stderr or "")
    log.write_text(output, encoding="utf-8", newline="\n")
    root = str(REPO_ROOT) + os.sep
    findings = [line.replace(root, "") for line in output.splitlines()
                if re.search(r"\b(warning|error):", line)]
    seconds = time.monotonic() - start
    if done.returncode != 0 or findings:
        first = findings[0].strip() if findings else f"clang-tidy exit code {done.returncode}"
        return Row(f"tidy {name}", "FAIL", seconds, f"{len(findings)} findings, first: {first[:140]}", log)
    return Row(f"tidy {name}", "PASS", seconds)


def run_suite(step: str, binary: Path, render_distance: int, golden: Path | None, hidden: bool,
              work: Path, skip_server: bool, extra: tuple[str, ...] = ()) -> Row:
    log = work / f"{step}.log"
    cmd = [sys.executable, str(SCRIPTS / "run_regression.py"), "--binary", str(binary),
           "--render-distance", str(render_distance), "--out-root", str(work / step)]
    cmd += ["--golden", str(golden)] if golden is not None else []
    cmd += ["--hidden"] if hidden else []
    cmd += ["--skip-server"] if skip_server else []
    cmd += extra
    start = time.monotonic()
    done = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, errors="replace", check=False)
    output = (done.stdout or "") + (done.stderr or "")
    log.write_text(output, encoding="utf-8", newline="\n")
    seconds = time.monotonic() - start
    lines = output.splitlines()
    if done.returncode != 0:
        failed = next((line for line in lines if line.startswith("[FAIL]")), f"exit code {done.returncode}")
        return Row(step, "FAIL", seconds, failed[:200], log)
    return Row(step, "PASS", seconds, lines[-1] if lines else "")


def check_build(path: Path, what: str) -> None:
    missing = [n for n in ("Itaoca", "ItaocaServer")
               if not any((path / (n + ext)).is_file() for ext in (".exe", ""))]
    if missing or not (path / "assets").is_dir():
        die(f"{what} {path} lacks {', '.join(missing) or 'assets/'}")


def binary(build: Path, name: str) -> Path:
    return next(p for p in (build / (name + ".exe"), build / name) if p.is_file())


def print_summary(rows: list[Row], work: Path, steps: list[str], seconds: float) -> None:
    lines = ["| step | status | seconds | detail |", "|---|---|---|---|"]
    for row in rows:
        shown = "" if row.seconds is None else f"{row.seconds:.1f}"
        lines.append(f"| {row.step} | {row.status} | {shown} | {row.detail.replace('|', '/')} |")
    failing = [row for row in rows if row.status == "FAIL"]
    lines.append("")
    lines.append(f"Total {seconds:.1f} s. Logs: {work}")
    if len(steps) < len(STEPS):
        lines.append(f"Partial gate set: {', '.join(s for s in STEPS if s not in steps)} not run (--steps).")
    for row in failing:
        lines.append(f"FAIL {row.step}: {row.log or 'see the detail column'}")
    lines.append(f"Result: {'FAIL' if failing else 'PASS'} ({len(failing)} failing)")
    text = "\n".join(lines)
    print("\n" + text, flush=True)
    (work / "summary.md").write_text(text + "\n", encoding="utf-8", newline="\n")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    parser.add_argument("--base", type=Path, required=True, help="Build folder of the base.")
    parser.add_argument("--new", type=Path, default=REPO_ROOT / "build", help="Build folder of the change.")
    parser.add_argument("--golden", type=Path, help="Golden suite folder (holds r8/ and r16/).")
    changes = parser.add_mutually_exclusive_group()
    changes.add_argument("--files", nargs="+", help="C files to tidy instead of the changed ones.")
    changes.add_argument("--since", help="Tidy the C files changed against this git ref instead of HEAD.")
    parser.add_argument("--steps", default=",".join(STEPS),
                        help=f"Comma-separated steps to run, among {', '.join(STEPS)} (default: all).")
    parser.add_argument("--hidden", action="store_true", help="Pass --hidden to the suites.")
    parser.add_argument("--fail-fast", action="store_true", help="Skip what is left after a failure.")
    parser.add_argument("--no-idle-wait", action="store_true", help="Start the suites without the idle wait.")
    parser.add_argument("--busy-process", action="append", default=[], metavar="NAME",
                        help="Executable that counts as a busy machine for the idle wait; repeatable.")
    parser.add_argument("--out-root", type=Path, default=Path(tempfile.gettempdir()) / "itaoca_gates",
                        help="Parent of the log folder (default: the system temp folder).")
    args = parser.parse_args()
    args.steps = [s.strip() for s in args.steps.split(",") if s.strip()]
    unknown = [s for s in args.steps if s not in STEPS]
    if unknown or not args.steps:
        parser.error(f"--steps must be among {', '.join(STEPS)}")
    if {"golden8", "golden16", "golden33"} & set(args.steps) and args.golden is None:
        parser.error("--golden is required for the golden steps")
    return args


def new_log_folder(root: Path) -> Path:
    """A folder of its own under root, named by the start time; a run started in
    the same second gets a numbered suffix."""
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    root.mkdir(parents=True, exist_ok=True)
    for suffix in range(1000):
        work = root / (stamp if suffix == 0 else f"{stamp}-{suffix}")
        try:
            work.mkdir()
            return work
        except FileExistsError:
            continue
    die(f"no free log folder name under {root}")
    raise AssertionError("unreachable")


def main() -> int:
    args = parse_args()
    args.base, args.new = args.base.resolve(), args.new.resolve()
    check_build(args.new, "--new")
    if "selftests" in args.steps:
        check_build(args.base, "--base")
    # Arguments are checked before anything is written.
    tidy_rows: list[Row] = []
    tidy_names: list[str] = []
    if "tidy" in args.steps:
        tidy_names, notes = tidy_targets(args, compile_database(args.new))
        tidy_rows += notes
        if not tidy_names and not notes:
            tidy_rows.append(Row("tidy", "PASS", 0.0, "no changed C file"))
    work = new_log_folder(args.out_root.resolve())
    print(f"Gates: base {args.base}, new {args.new}; logs in {work}", flush=True)
    total_start = time.monotonic()
    rows: list[Row] = []

    # Steps 1 and 2, side by side.
    tests: dict[str, dict] = {}

    def self_tests(side: str, build: Path) -> None:
        server = stage(build, work / f"bin_{side}")
        tests[side] = run_self_tests(server, work / "selftests" / side)

    threads = [threading.Thread(target=self_tests, args=(side, build))
               for side, build in (("base", args.base), ("new", args.new))] if "selftests" in args.steps else []
    for thread in threads:
        thread.start()
    if tidy_names:
        (work / "tidy").mkdir()
        workers = max(1, min(len(tidy_names), os.cpu_count() or 1))
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            tidy_rows += list(pool.map(lambda name: run_tidy(name, args.new, work / "tidy"), tidy_names))
    for thread in threads:
        thread.join()
    if threads:
        if set(tests) != {"base", "new"}:
            rows.append(Row("self-tests", "FAIL", None, "a self-test runner stopped; see the console"))
        else:
            for flag, seed in SELF_TESTS:
                rows.append(judge_self_test(flag, seed, tests["base"].get((flag, seed)),
                                            tests["new"].get((flag, seed)), work / "selftests" / "diff"))
    rows += tidy_rows
    # The suites repeat some of the self-tests; not needed when this run made them.
    self_tested = set(tests) == {"base", "new"}
    print(f"Self-tests and tidy done in {time.monotonic() - total_start:.1f} s", flush=True)

    # Step 3, alone and in series.
    gl33 = ("--gl-max", "3.3", *(a for name in GOLDEN33_SCENARIOS for a in ("--only", name)))
    suites = [(s, r, g, e) for s, r, g, e in (("golden8", 8, args.golden, ()), ("golden16", 16, args.golden, ()),
                                               ("golden33", 8, args.golden, gl33), ("suite16", 16, None, ()))
              if s in args.steps]
    failed = any(row.status == "FAIL" for row in rows)
    if suites and not (args.fail_fast and failed):
        if not args.no_idle_wait:
            wait_idle(args.busy_process)
        for step, render_distance, golden, extra in suites:
            if args.fail_fast and failed:
                rows.append(Row(step, "SKIPPED", None, "--fail-fast after a failure"))
                continue
            print(f"Running {step}", flush=True)
            row = run_suite(step, binary(args.new, "Itaoca"), render_distance, golden, args.hidden, work,
                            self_tested or step == "golden33", extra)
            failed = failed or row.status == "FAIL"
            rows.append(row)
    else:
        rows += [Row(step, "SKIPPED", None, "--fail-fast after a failure") for step, _, _, _ in suites]

    print_summary(rows, work, args.steps, time.monotonic() - total_start)
    return 1 if any(row.status == "FAIL" for row in rows) else 0


if __name__ == "__main__":
    sys.exit(main())
