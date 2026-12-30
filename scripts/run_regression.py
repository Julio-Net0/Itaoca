#!/usr/bin/env python3
"""Automated end-to-end regression suite runner for Itaoca.

    python scripts/run_regression.py --hidden
    python scripts/run_regression.py --golden G --render-distance 8 --gl-max 3.3 --only translucent --hidden

--only and --skip (both repeatable) select the scripted scenarios; the
headless server and, without --skip-server, the server self-tests run either way.
With --gl-max 3.3 there is no LOD: lod_edge is left out and the verifiers skip
the checks that need LOD sections.
"""

from __future__ import annotations

import argparse
import json
import math
import re
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import zlib
from typing import Any, Callable

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
EXPECTED_WIDTH = 1280
EXPECTED_HEIGHT = 720
EXPECTED_SEED = "16412814131703521744"
# Number of "PROTOCOL_TEST: ok" lines ItaocaServer --test-protocol logs; a
# mismatch means a check was silently skipped or added without updating this.
EXPECTED_PROTOCOL_CHECKS = 44
# Buffers per dense pool slab; keep in sync with src/world/dense_pool.h.
DENSE_SLAB_CAPACITY = 512

# Mirror of the engine's vertical load window, used to check the loadWindow the
# state dumps report. Keep in sync with src/world/world_limits.h (render
# distance limits, VERTICAL_RENDER_RADIUS) and ComputeLayerWindow /
# BuildWindowLayers in src/world/world.c. The active set itself also holds each
# column's terrain band, which depends on the terrain, so its size is checked
# against the engine's own loadVolume count instead of mirrored here. WORLD_LO/HI_CHUNK_Y are the chunk layers holding the
# bedrock band's lowest Y and the generation ceiling for the default strata;
# SEA_CHUNK_Y is the chunk layer holding SEA_LEVEL.
CHUNK_SIZE = 16
MIN_RENDER_DISTANCE = 2
DEFAULT_RENDER_DISTANCE = 8
MAX_RENDER_DISTANCE = 128
VERTICAL_RENDER_RADIUS = 8
DEPTH_SHIFT_PER_LAYER = 1
MIN_UP_LAYERS = 2
SEA_CHUNK_Y = 0
WORLD_LO_CHUNK_Y = -33
WORLD_HI_CHUNK_Y = 40
NEAR_LOAD_RADIUS = 16
MAX_LOADED_COLUMNS = 51433
MAX_ACTIVE_CHUNKS = 524288


def disc_columns(render_distance: int) -> int:
    r = render_distance
    return sum(1 for dx in range(-r, r + 1) for dz in range(-r, r + 1) if dx * dx + dz * dz <= r * r)


def chunk_layer(position_y: float) -> int:
    return math.floor(float(position_y) / CHUNK_SIZE)


def load_layers(center_y: int, render_distance: int, reference_y: int = SEA_CHUNK_Y) -> list[int]:
    """Active chunk layers for a load centre layer, as ComputeLayerWindow and
    BuildLoadVolume produce them. reference_y is the layer the downward bias
    counts from: the sea-level chunk, or the ocean floor's under deep water."""
    vertical = min(render_distance, VERTICAL_RENDER_RADIUS)
    depth = min((reference_y - 1) - center_y, vertical)
    shift = max(0, min(depth * DEPTH_SHIFT_PER_LAYER, vertical - MIN_UP_LAYERS))
    lo = center_y - (vertical + shift)
    hi = center_y + (vertical - shift)

    # Slide off the ceiling, then the floor, each stopping one layer short of
    # the centre so [center_y - 1, center_y + 1] always stays inside.
    if hi > WORLD_HI_CHUNK_Y:
        move = min(hi - WORLD_HI_CHUNK_Y, (hi - center_y) - 1)
        lo -= move
        hi -= move
    if lo < WORLD_LO_CHUNK_Y:
        move = min(WORLD_LO_CHUNK_Y - lo, (center_y - lo) - 1)
        lo += move
        hi += move

    layers = set(range(max(lo, WORLD_LO_CHUNK_Y), min(hi, WORLD_HI_CHUNK_Y) + 1))
    layers.update((center_y - 1, center_y, center_y + 1))
    return sorted(layers)


def load_window(center_y: int, render_distance: int, reference_y: int = SEA_CHUNK_Y) -> tuple[int, int, int]:
    """(lo, hi, layers) as the state dump's loadWindow reports them."""
    layers = load_layers(center_y, render_distance, reference_y)
    return layers[0], layers[-1], len(layers)


def assert_load_volume(state: dict[str, Any], label: str, render_distance: int) -> int:
    """Shape checks of the engine-reported load volume; returns its chunk count.

    Every disc column carries a band, the near columns also carry the window,
    and the total fits the slot pool."""
    volume = state.get("loadVolume")
    require(volume is not None, f"{label}: missing loadVolume")
    columns = disc_columns(render_distance)
    near = disc_columns(min(render_distance, NEAR_LOAD_RADIUS))
    require(volume.get("columns") == columns, f"{label}: expected loadVolume.columns == {columns}, got {volume.get('columns')}")
    require(volume.get("nearColumns") == near, f"{label}: expected loadVolume.nearColumns == {near}, got {volume.get('nearColumns')}")
    require(
        volume.get("bandColumns") == columns,
        f"{label}: expected every column to carry a band, got {volume.get('bandColumns')} of {columns}",
    )
    require(volume.get("trimmedColumns") == 0, f"{label}: expected no trimmed columns, got {volume.get('trimmedColumns')}")
    chunks = volume.get("chunks")
    window_layers = state.get("loadWindow", {}).get("layers", 0)
    require(
        near * window_layers <= chunks <= MAX_ACTIVE_CHUNKS,
        f"{label}: expected {near * window_layers} <= loadVolume.chunks <= {MAX_ACTIVE_CHUNKS}, got {chunks}",
    )
    return chunks


def effective_render_distance(render_distance_arg: int | None) -> int:
    return DEFAULT_RENDER_DISTANCE if render_distance_arg is None else render_distance_arg


def render_distance_flag(render_distance_arg: int | None) -> list[str]:
    """Forwarded only when given, so a default run checks the engine default."""
    return [] if render_distance_arg is None else ["--render-distance", str(render_distance_arg)]


def self_check_loader_mirror() -> None:
    """Checks the mirror against the cylindrical-chunk-loading spec scenarios."""
    require(disc_columns(8) == 197, f"loader mirror: disc_columns(8) == {disc_columns(8)}, expected 197")
    require(disc_columns(16) == 797, f"loader mirror: disc_columns(16) == {disc_columns(16)}, expected 797")
    require(disc_columns(32) == 3209, f"loader mirror: disc_columns(32) == {disc_columns(32)}, expected 3209")
    require(disc_columns(64) == 12853, f"loader mirror: disc_columns(64) == {disc_columns(64)}, expected 12853")
    require(disc_columns(128) == 51433, f"loader mirror: disc_columns(128) == {disc_columns(128)}, expected 51433")
    window_cases = (
        (4, 8, list(range(-4, 13))),
        (-1, 8, list(range(-9, 8))),
        (-8, 8, list(range(-22, -5))),
        (-32, 8, list(range(-33, -16))),
        (38, 8, list(range(24, 41))),
        (60, 8, [59, 60, 61]),
    )
    for center_y, r, expected in window_cases:
        actual = load_layers(center_y, r)
        require(
            actual == expected,
            f"loader mirror: layers for Cy={center_y} R={r} are {actual}, expected {expected}",
        )
    for r in range(MIN_RENDER_DISTANCE, MAX_RENDER_DISTANCE + 1):
        budget = 2 * min(r, VERTICAL_RENDER_RADIUS) + 1
        for center_y in range(-40, 71):
            layers = load_layers(center_y, r)
            require(
                len(layers) <= budget,
                f"loader mirror: Cy={center_y} R={r} has {len(layers)} layers, budget {budget}",
            )
            require(
                all(y in layers for y in (center_y - 1, center_y, center_y + 1)),
                f"loader mirror: Cy={center_y} R={r} misses a layer around the centre",
            )
            # Two layers above the centre exist only when both are in the world.
            if r == 3 and WORLD_LO_CHUNK_Y <= center_y and center_y + 2 <= WORLD_HI_CHUNK_Y:
                above = sum(1 for y in layers if y > center_y)
                require(above >= 2, f"loader mirror: Cy={center_y} R=3 keeps {above} layers above the centre")

PROFILER_SCOPES = (
    "frame",
    "Mesh build",
    "Mesh snap",
    "Mesh upload",
    "World draw",
    "World update",
    "Frame setup",
    "UI build",
    "UI submit",
    "Present",
    "Player",
    "Worker gen",
)

IDLE_ZERO_SCOPES = (
    "Mesh build",
    "Mesh snap",
    "Mesh upload",
    "World update",
    "Worker gen",
)


class RegressionFailure(Exception):
    """Raised when a scenario assertion fails."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise RegressionFailure(message)


def approx_equal(actual: float, expected: float, tol: float = 1e-3) -> bool:
    return abs(float(actual) - float(expected)) <= tol


def assert_vec3(node: dict[str, Any], x: float, y: float, z: float, label: str, tol: float = 1e-2) -> None:
    require(
        approx_equal(node["x"], x, tol)
        and approx_equal(node["y"], y, tol)
        and approx_equal(node["z"], z, tol),
        f"{label}: expected ({x}, {y}, {z}), got ({node['x']}, {node['y']}, {node['z']})",
    )


def load_json(path: Path) -> dict[str, Any]:
    require(path.is_file(), f"missing state dump: {path}")
    with path.open("r", encoding="utf-8") as handle:
        state = json.load(handle)
    if isinstance(state.get("chunks"), dict) and "uniformAir" in state["chunks"]:
        assert_chunk_storage(state, path.name)
    return state


def assert_chunk_storage(state: dict[str, Any], label: str) -> None:
    """Storage breakdown invariants of the sparse chunk representation.

    Every active chunk is exactly one of uniform air, uniform non-air, packed or
    dense, and each packed or dense chunk holds one buffer of its pool class.
    While generation is in flight a worker may be between leasing a buffer and
    flagging the chunk, so the lease counts are compared only once no chunk is
    generating.
    """
    chunks = state["chunks"]
    active = chunks.get("active")
    air = chunks.get("uniformAir")
    solid = chunks.get("uniformSolid")
    packed = chunks.get("packed")
    dense = chunks.get("dense")
    require(
        air + solid + packed + dense == active,
        f"{label}: expected uniformAir + uniformSolid + packed + dense == active, "
        f"got {air} + {solid} + {packed} + {dense} != {active}",
    )
    require(0 <= dense <= active, f"{label}: expected 0 <= dense <= active, got {dense} / {active}")
    require(0 <= packed <= active, f"{label}: expected 0 <= packed <= active, got {packed} / {active}")
    for prefix, count in (("densePool", dense), ("packedPool", packed)):
        used = chunks.get(f"{prefix}Used")
        capacity = chunks.get(f"{prefix}Capacity")
        slabs = chunks.get(f"{prefix}Slabs")
        require(
            capacity == slabs * DENSE_SLAB_CAPACITY and 0 <= used <= capacity,
            f"{label}: expected {prefix}Used {used} within capacity {capacity} of {slabs} slabs",
        )
        if chunks.get("generating") == 0:
            require(used == count, f"{label}: expected {prefix}Used == chunk count, got {used} != {count}")


def assert_png(path: Path, width: int = EXPECTED_WIDTH, height: int = EXPECTED_HEIGHT) -> bytes:
    require(path.is_file(), f"missing screenshot: {path}")
    data = path.read_bytes()
    require(len(data) > 1024, f"screenshot is unexpectedly small ({len(data)} bytes): {path}")
    require(data[:8] == PNG_SIGNATURE, f"invalid PNG signature in {path}")
    require(data[12:16] == b"IHDR", f"missing IHDR chunk in {path}")
    img_w, img_h = struct.unpack(">II", data[16:24])
    require(
        img_w == width and img_h == height,
        f"{path.name}: expected {width}x{height}, got {img_w}x{img_h}",
    )
    return data


def decode_png_rgba(path: Path) -> tuple[int, int, int, bytes]:
    """Width, height, bytes per pixel and unfiltered pixel rows of an 8-bit PNG."""
    data = path.read_bytes()
    pos = len(PNG_SIGNATURE)
    width = height = channels = 0
    idat = bytearray()
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            width, height, depth, color = struct.unpack(">IIBB", body[:10])
            require(depth == 8, f"{path.name}: unsupported PNG bit depth {depth}")
            channels = {0: 1, 2: 3, 4: 2, 6: 4}[color]
        elif kind == b"IDAT":
            idat += body
        pos += 12 + length
    raw = zlib.decompress(bytes(idat))
    stride = width * channels
    out = bytearray()
    prev = bytearray(stride)
    offset = 0
    for _ in range(height):
        kind = raw[offset]
        line = bytearray(raw[offset + 1:offset + 1 + stride])
        offset += 1 + stride
        for x in range(stride):
            left = line[x - channels] if x >= channels else 0
            up = prev[x]
            if kind == 1:
                line[x] = (line[x] + left) & 0xFF
            elif kind == 2:
                line[x] = (line[x] + up) & 0xFF
            elif kind == 3:
                line[x] = (line[x] + ((left + up) >> 1)) & 0xFF
            elif kind == 4:
                corner = prev[x - channels] if x >= channels else 0
                guess = left + up - corner
                dl, du, dc = abs(guess - left), abs(guess - up), abs(guess - corner)
                pred = left if dl <= du and dl <= dc else (up if du <= dc else corner)
                line[x] = (line[x] + pred) & 0xFF
        out += line
        prev = line
    return width, height, channels, bytes(out)


def differing_pixels(a: Path, b: Path) -> list[tuple[int, int]]:
    """Pixel coordinates where two same-sized PNGs differ."""
    if a.read_bytes() == b.read_bytes():
        return []
    wa, ha, ca, pa = decode_png_rgba(a)
    wb, hb, cb, pb = decode_png_rgba(b)
    require((wa, ha, ca) == (wb, hb, cb), f"{a.name} and {b.name} differ in size or format")
    if pa == pb:
        return []
    return [
        ((k // ca) % wa, (k // ca) // wa)
        for k in range(0, len(pa), ca)
        if pa[k:k + ca] != pb[k:k + ca]
    ]


# Golden-image parity. A golden suite is captured from a reference binary on one
# machine and compared against later builds on the same machine and driver, so
# a renderer swap can be proven pixel-identical. Screenshots that differ between
# the reference runs themselves (the F3 timing figures, for example) are kept
# comparable outside the tiles that changed; everything else must match exactly.
GOLDEN_MANIFEST = "manifest.json"
GOLDEN_TILE = 16
# Unstable tiles are grown by this many tiles in every direction: a figure that
# happened to repeat across the reference runs sits next to one that did not.
GOLDEN_TILE_DILATION = 1
GOLDEN_DIFF_SUFFIX = "_golden_diff.png"


def scenario_pngs(out_dir: Path) -> list[Path]:
    return sorted(
        p for p in out_dir.rglob("*.png") if not p.name.endswith(GOLDEN_DIFF_SUFFIX)
    )


def unstable_regions(diff: list[tuple[int, int]], width: int, height: int) -> list[list[int]]:
    """Dilated GOLDEN_TILE tiles covering the differing pixels, merged into
    horizontal runs per tile row, as [x0, y0, x1, y1) boxes."""
    cols = (width + GOLDEN_TILE - 1) // GOLDEN_TILE
    rows = (height + GOLDEN_TILE - 1) // GOLDEN_TILE
    tiles: set[tuple[int, int]] = set()
    for x, y in diff:
        tx, ty = x // GOLDEN_TILE, y // GOLDEN_TILE
        for dy in range(-GOLDEN_TILE_DILATION, GOLDEN_TILE_DILATION + 1):
            for dx in range(-GOLDEN_TILE_DILATION, GOLDEN_TILE_DILATION + 1):
                if 0 <= tx + dx < cols and 0 <= ty + dy < rows:
                    tiles.add((tx + dx, ty + dy))
    regions: list[list[int]] = []
    for ty in range(rows):
        tx = 0
        while tx < cols:
            if (tx, ty) not in tiles:
                tx += 1
                continue
            start = tx
            while tx < cols and (tx, ty) in tiles:
                tx += 1
            regions.append([
                start * GOLDEN_TILE,
                ty * GOLDEN_TILE,
                min(tx * GOLDEN_TILE, width),
                min((ty + 1) * GOLDEN_TILE, height),
            ])
    return regions


def inside_regions(x: int, y: int, regions: list[list[int]]) -> bool:
    return any(x0 <= x < x1 and y0 <= y < y1 for x0, y0, x1, y1 in regions)


def png_dimensions(path: Path) -> tuple[int, int]:
    data = path.read_bytes()[:24]
    require(data[:8] == PNG_SIGNATURE, f"invalid PNG signature in {path}")
    return struct.unpack(">II", data[16:24])


def write_rgb_png(path: Path, width: int, height: int, rgb: bytes) -> None:
    def chunk(kind: bytes, body: bytes) -> bytes:
        crc = zlib.crc32(kind + body) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", crc)

    stride = width * 3
    raw = b"".join(b"\x00" + rgb[row * stride:(row + 1) * stride] for row in range(height))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(
        PNG_SIGNATURE + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    )


def write_golden_diff(actual: Path, failing: list[tuple[int, int]]) -> Path:
    """The actual image dimmed to a third, with every failing pixel in red."""
    width, height, channels, pixels = decode_png_rgba(actual)
    rgb = bytearray(width * height * 3)
    for i in range(width * height):
        src = pixels[i * channels:i * channels + 3] if channels >= 3 else pixels[i * channels:i * channels + 1] * 3
        rgb[i * 3:i * 3 + 3] = bytes(c // 3 for c in src)
    for x, y in failing:
        k = (y * width + x) * 3
        rgb[k:k + 3] = b"\xff\x00\x00"
    out = actual.with_name(actual.stem + GOLDEN_DIFF_SUFFIX)
    write_rgb_png(out, width, height, bytes(rgb))
    return out


def read_gl_renderer(out_dir: Path) -> str:
    """The GL renderer string the state dumps report, or "" if none does."""
    for path in sorted(out_dir.rglob("*.json")):
        try:
            state = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        render = state.get("render") if isinstance(state, dict) else None
        if isinstance(render, dict) and render.get("glRenderer"):
            return str(render["glRenderer"])
    return ""


def mesh_signatures(run_dir: Path) -> dict[Path, str | None]:
    """The meshing variant each screenshot of a run was taken against.

    Chunk meshing is asynchronous: whether a border chunk was meshed before or
    after its neighbour arrived or left can change how its faces merge, so two
    runs of one script can draw a few pixels differently with an identical
    renderer. The mesh vertex totals of the nearest state dump identify that
    variant: the dump with the screenshot's own name, otherwise the last one
    written before it, otherwise the first one after it. None when the scenario
    dumps no state.
    """
    dumps: list[tuple[float, Path, str]] = []
    for path in run_dir.rglob("*.json"):
        try:
            state = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if isinstance(state, dict) and isinstance(state.get("meshVertices"), dict):
            dumps.append((path.stat().st_mtime, path, json.dumps(state["meshVertices"], sort_keys=True)))
    dumps.sort()
    by_stem = {path.with_suffix(""): sig for _, path, sig in dumps}
    signatures: dict[Path, str | None] = {}
    for png in scenario_pngs(run_dir):
        sig = by_stem.get(png.with_suffix(""))
        if sig is None and dumps:
            written = png.stat().st_mtime
            before = [d for d in dumps if d[0] <= written]
            sig = (before[-1] if before else dumps[0])[2]
        signatures[png] = sig
    return signatures


class GoldenCapture:
    """Accumulates one render distance's golden images and manifest."""

    def __init__(self, root: Path, render_distance: int, binary: Path, runs: int) -> None:
        self.dir = root / f"r{render_distance}"
        self.manifest: dict[str, Any] = {
            "binary": str(binary),
            "renderDistance": render_distance,
            "runs": runs,
            "tile": GOLDEN_TILE,
            "glRenderer": "",
            "images": {},
        }
        if self.dir.exists():
            shutil.rmtree(self.dir)
        self.dir.mkdir(parents=True)

    def record(self, name: str, run_dirs: list[Path]) -> tuple[int, int, int]:
        """Stores one golden image per meshing variant seen across the runs.

        Returns (images, extra variants, images with unstable regions).
        """
        first = run_dirs[0]
        if not self.manifest["glRenderer"]:
            self.manifest["glRenderer"] = read_gl_renderer(first)
        run_sigs = [mesh_signatures(run) for run in run_dirs]
        images = extra_variants = unstable = 0
        for png in scenario_pngs(first):
            rel = png.relative_to(first)
            copies = [run / rel for run in run_dirs]
            for copy in copies:
                require(copy.is_file(), f"golden capture: {name}/{rel} missing from a reference run")
            sigs = [run_sig.get(copy) for run_sig, copy in zip(run_sigs, copies)]
            width, height = png_dimensions(png)

            # Runs that drew against the same meshes must agree; whatever still
            # differs between them is timing, kept comparable outside its tiles.
            variants: list[dict[str, Any]] = []
            for sig in dict.fromkeys(sigs):
                members = [c for c, s in zip(copies, sigs) if s == sig]
                diff: set[tuple[int, int]] = set()
                for other in members[1:]:
                    diff.update(differing_pixels(members[0], other))
                index = len(variants)
                rel_file = rel if index == 0 else rel.with_name(f"{rel.stem}.v{index}{rel.suffix}")
                dest = self.dir / name / rel_file
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(members[0], dest)
                variants.append({
                    "signature": sig,
                    "file": f"{name}/{rel_file.as_posix()}",
                    "runs": len(members),
                    "unstable": unstable_regions(sorted(diff), width, height) if diff else [],
                })
            all_diff: set[tuple[int, int]] = set()
            for other in copies[1:]:
                all_diff.update(differing_pixels(png, other))

            self.manifest["images"][f"{name}/{rel.as_posix()}"] = {
                "width": width,
                "height": height,
                # Fallback for a run whose meshing variant no reference run had.
                "unstable": unstable_regions(sorted(all_diff), width, height) if all_diff else [],
                "variants": variants,
            }
            images += 1
            extra_variants += len(variants) - 1
            unstable += 1 if any(v["unstable"] for v in variants) else 0
        return images, extra_variants, unstable

    def write(self) -> Path:
        path = self.dir / GOLDEN_MANIFEST
        path.write_text(json.dumps(self.manifest, indent=2) + "\n", encoding="utf-8")
        return path


class GoldenComparison:
    """Compares a run's screenshots against one render distance's golden images."""

    def __init__(self, root: Path, render_distance: int) -> None:
        self.dir = root / f"r{render_distance}"
        manifest_path = self.dir / GOLDEN_MANIFEST
        require(manifest_path.is_file(), f"golden: no manifest at {manifest_path}; capture one first")
        self.manifest: dict[str, Any] = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.renderer_checked = False

    def compare(self, name: str, out_dir: Path) -> tuple[int, int, int]:
        """Raises on any mismatch.

        Returns (images compared, images matched against their own meshing
        variant, images that fell back to the all-runs unstable regions).
        """
        # Checked on the first scenario that dumps state; some take only screenshots.
        actual_renderer = "" if self.renderer_checked else read_gl_renderer(out_dir)
        if actual_renderer:
            expected = self.manifest.get("glRenderer", "")
            require(
                actual_renderer == expected,
                f"golden: captured on renderer '{expected}', this run reports '{actual_renderer}'",
            )
            self.renderer_checked = True

        images: dict[str, Any] = self.manifest["images"]
        expected_keys = {k for k in images if k.split("/", 1)[0] == name}
        actual_pngs = {f"{name}/{p.relative_to(out_dir).as_posix()}": p for p in scenario_pngs(out_dir)}
        missing = sorted(expected_keys - actual_pngs.keys())
        extra = sorted(actual_pngs.keys() - expected_keys)
        require(not missing, f"golden: {name} did not produce {', '.join(missing)}")
        require(not extra, f"golden: {name} produced screenshots with no golden image: {', '.join(extra)}")

        signatures = mesh_signatures(out_dir)
        matched = fallback = 0
        for key, actual in sorted(actual_pngs.items()):
            entry = images[key]
            width, height = png_dimensions(actual)
            require(
                (width, height) == (entry["width"], entry["height"]),
                f"golden: {key} is {width}x{height}, golden is {entry['width']}x{entry['height']}",
            )
            sig = signatures.get(actual)
            variant = next((v for v in entry["variants"] if v["signature"] == sig), None)
            if variant is not None:
                golden = self.dir / variant["file"]
                regions = variant["unstable"]
                matched += 1
            else:
                golden = self.dir / entry["variants"][0]["file"]
                regions = entry["unstable"]
                fallback += 1
            require(golden.is_file(), f"golden: missing golden image {golden}")
            failing = [
                (x, y) for x, y in differing_pixels(golden, actual) if not inside_regions(x, y, regions)
            ]
            if failing:
                diff_path = write_golden_diff(actual, failing)
                cause = (
                    f"against its meshing variant {golden.name}"
                    if variant is not None
                    else f"in a meshing variant no reference run had ({sig})"
                )
                raise RegressionFailure(
                    f"golden: {key} differs from the golden image in {len(failing)} pixel(s) "
                    f"{cause} (diff: {diff_path})"
                )
        return len(actual_pngs), matched, fallback


# Rendered chunk counts per camera pose, with occlusion culling on (the engine
# default). They depend on the generated terrain, on the loaded cylinder and on
# which chunks are reachable from the camera, so they are recorded per generator
# version (worldgen.generatorVersion in the dumps) and then per render distance;
# a missing entry fails instead of comparing against other numbers. A scripted run steps one tick per frame,
# so the camera sits exactly on the last tick's position and the counts are
# exact: there is no frame-timing variation left to tolerate.
EXPECTED_RENDERED: dict[int, dict[int, dict[str, int]]] = {
    # Only the current generator's counts are kept: every terrain change
    # replaces them, and an older version's numbers could only mislead.
    # Calibrated with per-column terrain bands, stone caps where unloaded rock
    # borders open cells, and frustum fallback for frames whose sight lines
    # reach the open sky above the loaded columns (most R=32 poses), which the
    # horizon cull then trims (R=16 after_walk, R=32 spawn and after_walk).
    # Version 10 (relief v2: mountain belts, valleys, hills, gully erosion):
    # the spawn sits on forested lowland south of a mountain belt, which the
    # erosion leaves as version 9 had it; recorded from repeated identical
    # runs. The interact poses after the break look straight down a
    # one-block shaft, so only the chunks under it render.
    # Version 12 (lakes): no lake or river reached the regression poses, so
    # every count equalled versions 10 and 11.
    # Version 13 (climate v2): the relief matches version 12, but the spawn
    # turns from forest to snowy plains and the landform modifiers follow the
    # new biomes, so the trees and surface the sight lines cross change.
    # Version 14 (lake shores follow the terrain): no lake reached the
    # regression poses, so every count equalled version 13.
    # Version 15 (climate share tuning): the spawn turns from snowy plains to
    # taiga and the snow and forest borders move.
    # Version 16 (sub-biomes, 5 x 5 tint blend): no sub-biome reached the
    # regression poses, so every count equalled version 15.
    # Version 17 (surface rules): the relief and trees are version 16's.
    # Version 18 (foliage field, forest patches, larger crowns): the closed
    # canopies and clearings change what the sight lines cross; the relief is
    # version 17's.
    # Version 19 (signature trees, ground cover zones, two-block plants): no
    # signature tree biome reaches the regression poses and the flora leaves
    # the rendered chunks as they were, so every count equals version 18.
    # Version 20 (coral reefs): no Coral Reef reaches the regression poses, so
    # every count equals version 19.
    20: {
        8: {
            "spawn": 212,
            "far": 137,
            "after_ticks": 137,
            "landed": 32,
            "after_walk": 187,
            "after_break": 2,
            "after_place": 2,
            "after_jump": 2,
        },
        16: {
            "spawn": 679,
            "far": 194,
            "after_ticks": 194,
            "landed": 64,
            "after_walk": 1706,
            "after_break": 2,
            "after_place": 2,
            "after_jump": 2,
        },
        32: {
            "spawn": 3131,
            "far": 194,
            "after_ticks": 194,
            "landed": 64,
            "after_walk": 3149,
            "after_break": 2,
            "after_place": 2,
            "after_jump": 2,
        },
    },
}


def lookup_versioned(
    table: dict[int, dict[int, Any]], state: dict[str, Any], render_distance: int, what: str
) -> Any:
    version = state.get("worldgen", {}).get("generatorVersion")
    entry = table.get(version, {}).get(render_distance)
    require(
        entry is not None,
        f"no expected {what} recorded for generator version {version} at render distance {render_distance}",
    )
    return entry


def expected_rendered(state: dict[str, Any], render_distance: int, pose: str) -> int:
    return lookup_versioned(EXPECTED_RENDERED, state, render_distance, "rendered chunk counts")[pose]


def assert_load_window(state: dict[str, Any], label: str, render_distance: int) -> None:
    window = state.get("loadWindow")
    if window is None:
        return
    center_y = chunk_layer(state["player"]["position"]["y"])
    reference_y = window.get("referenceY", SEA_CHUNK_Y)
    require(
        reference_y <= SEA_CHUNK_Y,
        f"{label}: loadWindow.referenceY {reference_y} lies above the sea-level chunk {SEA_CHUNK_Y}",
    )
    lo, hi, layers = load_window(center_y, render_distance, reference_y)
    actual = (window.get("lo"), window.get("hi"), window.get("layers"))
    require(
        actual == (lo, hi, layers),
        f"{label}: expected loadWindow (lo, hi, layers) == {(lo, hi, layers)} for chunk layer {center_y}, got {actual}",
    )


def assert_occlusion_counts(state: dict[str, Any], label: str) -> None:
    chunks = state.get("chunks", {})
    if "occluded" not in chunks:
        return
    occluded = chunks["occluded"]
    visible = chunks.get("cull", {}).get("visible")
    require(
        visible is not None and 0 <= occluded <= visible,
        f"{label}: expected 0 <= chunks.occluded <= chunks.cull.visible, got {occluded} and {visible}",
    )
    if chunks.get("occlusion") is False:
        require(occluded == 0, f"{label}: occlusion is off but chunks.occluded == {occluded}")
    cull = chunks.get("cull", {})
    if "horizonCulled" in cull:
        horizon_culled = cull["horizonCulled"]
        require(
            0 <= horizon_culled <= visible - occluded,
            f"{label}: expected 0 <= cull.horizonCulled <= visible - occluded, got {horizon_culled}",
        )
        if not cull.get("horizonActive"):
            require(horizon_culled == 0, f"{label}: horizon idle but cull.horizonCulled == {horizon_culled}")
        if cull.get("horizonActive"):
            require(
                occluded == 0 and cull.get("occlusionFallback") is True,
                f"{label}: horizon ran on a frame the occlusion traversal did not fall back on",
            )


def assert_settled_chunks(
    state: dict[str, Any], label: str, render_distance: int, pose: str | None = None
) -> None:
    """Settled-world checks; pose selects the rendered count, None skips it."""
    require(state.get("settled") is True, f"{label}: expected settled == true")
    require(
        state.get("renderDistance") == render_distance,
        f"{label}: expected renderDistance == {render_distance}, got {state.get('renderDistance')}",
    )
    active = assert_load_volume(state, label, render_distance)
    chunks = state.get("chunks", {})
    require(
        chunks.get("active") == active,
        f"{label}: expected chunks.active == {active}, got {chunks.get('active')}",
    )
    require(
        chunks.get("generated") == active,
        f"{label}: expected chunks.generated == {active}, got {chunks.get('generated')}",
    )
    require(chunks.get("generating") == 0, f"{label}: expected chunks.generating == 0")
    require(chunks.get("dirty") == 0, f"{label}: expected chunks.dirty == 0")
    require(chunks.get("meshing") == 0, f"{label}: expected chunks.meshing == 0")
    require(chunks.get("meshUploadPending") is False, f"{label}: expected meshUploadPending == false")
    assert_load_window(state, label, render_distance)
    assert_occlusion_counts(state, label)
    if pose is not None:
        rendered = expected_rendered(state, render_distance, pose)
        if isinstance(rendered, tuple):
            require(
                chunks.get("rendered") in rendered,
                f"{label}: expected chunks.rendered in {rendered}, got {chunks.get('rendered')}",
            )
        else:
            require(
                chunks.get("rendered") == rendered,
                f"{label}: expected chunks.rendered == {rendered}, got {chunks.get('rendered')}",
            )


def assert_idle_profiler(state: dict[str, Any], label: str) -> None:
    profiler = state.get("profiler")
    if profiler is None:
        return

    for scope in PROFILER_SCOPES:
        require(scope in profiler, f"{label}: missing profiler scope '{scope}'")
        scope_node = profiler[scope]
        for metric in ("averageUs", "maxUs", "onePercentLowUs"):
            require(metric in scope_node, f"{label}: scope '{scope}' missing '{metric}'")
            require(scope_node[metric] >= 0, f"{label}: scope '{scope}' has negative '{metric}'")

    # Once the world has settled, no generation, meshing, upload or load work
    # runs: none of these scopes may open in the window, nor record any time.
    for scope in IDLE_ZERO_SCOPES:
        entries = profiler[scope].get("entries")
        require(
            entries == 0,
            f"{label}: expected '{scope}.entries' == 0 at rest, got {entries}",
        )
        avg_us = profiler[scope]["averageUs"]
        require(
            avg_us == 0,
            f"{label}: expected '{scope}.averageUs' == 0 at rest, got {avg_us}",
        )

    if "solidSamples" in profiler:
        require(profiler["solidSamples"] > 0, f"{label}: expected solidSamples > 0")
        overdraw = float(profiler.get("solidOverdraw", 0.0))
        require(0.05 < overdraw < 3.0, f"{label}: unexpected solidOverdraw {overdraw}")


def verify_smoke(out_dir: Path, run_log: str, render_distance: int) -> None:
    require("Noclip activated" in run_log, "smoke: missing 'Noclip activated' in run.log")
    require("Tp to X:0.0 Y:360.0 Z:0.0" in run_log, "smoke: missing teleport confirmation in run.log")
    # The whole line: "Tp to X:..." holds the same coordinates.
    require(
        re.search(r"^\s*\| X:0\.0 Y:360\.0 Z:0\.0$", run_log, re.MULTILINE) is not None,
        "smoke: missing /pos output in run.log",
    )
    require(
        f"World Seed: {EXPECTED_SEED}" in run_log,
        f"smoke: expected 'World Seed: {EXPECTED_SEED}' in run.log",
    )


def verify_spawn_overview(out_dir: Path, _run_log: str, render_distance: int) -> None:
    normal_png = assert_png(out_dir / "spawn.png")
    wireframe_png = assert_png(out_dir / "spawn_wireframe.png")
    require(
        normal_png != wireframe_png,
        "spawn_overview: spawn.png and spawn_wireframe.png are byte-identical",
    )

    spawn = load_json(out_dir / "spawn.json")
    assert_settled_chunks(spawn, "spawn.json", render_distance, "spawn")
    assert_idle_profiler(spawn, "spawn.json")

    # The script teleports 40 blocks above the spawn feet position.
    player = spawn["player"]
    origin = spawn["worldgen"]["spawn"]
    require(player["noclip"] is True, "spawn.json: expected player.noclip == true")
    assert_vec3(
        player["position"],
        float(origin["x"]),
        float(origin["feetY"]) + 40.0,
        float(origin["z"]),
        "spawn.json player.position",
    )

    assert_lod_tint_reuse(out_dir, "spawn_overview")


def verify_lod_edge(out_dir: Path, _run_log: str, _render_distance: int) -> None:
    lod = load_json(out_dir / "lod_settled.json")["lod"]
    require(
        lod["drawn"] and lod["genEnabled"],
        f"lod_settled.json: LOD is not active (drawn {lod['drawn']}, genEnabled {lod['genEnabled']}), "
        "so nothing was checked; pass --skip lod_edge for a run without LOD",
    )
    require(lod["genIdle"] is True, "lod_settled.json: the LOD fill is not idle")
    require(
        lod["heldCoarse"] == 0,
        f"lod_settled.json: {lod['heldCoarse']} LOD sections near enough to refine are drawn "
        "coarse for want of a child",
    )


# False under --gl-max 3.3, where the engine has no LOD to check.
lod_available = True


def assert_lod_tint_reuse(out_dir: Path, scenario: str) -> None:
    """The lod_check.json a scenario's lod_mesh_check wrote. The statement
    already fails the run on a mismatch; this also makes sure the check had
    level-1 sections to compare, so it never passes empty."""
    if not lod_available:
        return
    lod_check = load_json(out_dir / "lod_check.json")
    require(
        lod_check["tintReuseSections"] > 0,
        f"{scenario}: lod_check.json: no level-1 LOD section was meshed twice",
    )
    require(
        lod_check["tintReuseMismatches"] == 0,
        f"{scenario}: lod_check.json: {lod_check['tintReuseMismatches']} level-1 LOD sections "
        "mesh differently through a reused input",
    )


def verify_loaded(out_dir: Path, _run_log: str, render_distance: int) -> None:
    assert_png(out_dir / "far.png")

    far = load_json(out_dir / "far.json")
    after_ticks = load_json(out_dir / "after_ticks.json")

    assert_settled_chunks(far, "far.json", render_distance, "far")
    assert_settled_chunks(after_ticks, "after_ticks.json", render_distance, "after_ticks")
    assert_idle_profiler(far, "far.json")
    assert_idle_profiler(after_ticks, "after_ticks.json")

    assert_vec3(far["player"]["position"], 500.0, 90.0, 500.0, "far.json player.position")
    assert_vec3(
        after_ticks["player"]["position"],
        500.0,
        90.0,
        500.0,
        "after_ticks.json player.position",
    )

    tick_delta = int(after_ticks["tick"]) - int(far["tick"])
    require(
        tick_delta >= 40,
        f"loaded: expected tick advance >= 40, got {tick_delta} ({far['tick']} -> {after_ticks['tick']})",
    )
    require(
        int(after_ticks["frame"]) > int(far["frame"]),
        "loaded: expected frame counter to advance during wait ticks 40",
    )


def verify_interact(out_dir: Path, _run_log: str, render_distance: int) -> None:
    break_png = assert_png(out_dir / "after_break.png")
    place_png = assert_png(out_dir / "after_place.png")
    require(
        break_png != place_png,
        "interact: after_break.png and after_place.png are byte-identical",
    )

    landed = load_json(out_dir / "landed.json")
    before_walk = load_json(out_dir / "before_walk.json")
    after_walk = load_json(out_dir / "after_walk.json")
    before_break = load_json(out_dir / "before_break.json")
    after_break = load_json(out_dir / "after_break.json")
    after_place = load_json(out_dir / "after_place.json")
    after_jump = load_json(out_dir / "after_jump.json")

    # Expected coordinates come from the generator, not from literals: the
    # spawn column and the surface the dump reports for it.
    spawn = landed["worldgen"]["spawn"]
    sx = float(spawn["x"])
    sz = float(spawn["z"])
    surface = float(landed["worldgen"]["surfaceY"])
    require(
        int(surface) == int(spawn["surface"]),
        f"landed.json: player column surface {surface} differs from spawn surface {spawn['surface']}",
    )

    # 1. Gravity & ground collision after falling from the spawn height. Blocks
    #    are centered on integer coordinates, so feet rest at surface + 0.5.
    assert_settled_chunks(landed, "landed.json", render_distance, "landed")
    assert_idle_profiler(landed, "landed.json")
    require(landed["player"]["grounded"] is True, "landed.json: expected player.grounded == true")
    require(landed["player"]["noclip"] is False, "landed.json: expected player.noclip == false")
    assert_vec3(landed["player"]["position"], sx, surface + 0.5, sz, "landed.json player.position")
    assert_vec3(landed["player"]["velocity"], 0.0, 0.0, 0.0, "landed.json player.velocity", tol=1e-4)
    require(landed["targetBlock"]["hit"] is True, "landed.json: expected targetBlock.hit == true")

    # 2. Walking forward along +Z with real collision.
    assert_settled_chunks(after_walk, "after_walk.json", render_distance, "after_walk")
    require(after_walk["player"]["grounded"] is True, "after_walk.json: expected player.grounded == true")
    z_before = float(before_walk["player"]["position"]["z"])
    z_after = float(after_walk["player"]["position"]["z"])
    require(
        z_after > z_before + 0.05,
        f"interact: expected forward walk to increase Z ({z_before} -> {z_after})",
    )

    # 3. Looking straight down hits either the surface block of the player's
    #    column or flora standing on it. Breaking it must expose the block one
    #    below, whichever of the two was hit.
    target = before_break["targetBlock"]
    require(target["hit"] is True, "before_break.json: expected targetBlock.hit == true")
    bx = float(target["position"]["x"])
    by = float(target["position"]["y"])
    bz = float(target["position"]["z"])
    break_surface = float(before_break["worldgen"]["surfaceY"])
    require(
        by in (break_surface, break_surface + 1.0),
        f"before_break.json: expected target at surface {break_surface} or the flora above it, got y={by}",
    )
    if by == break_surface:
        require(
            target["blockName"] == before_break["worldgen"]["surfaceBlock"],
            f"before_break.json: expected {before_break['worldgen']['surfaceBlock']}, got {target.get('blockName')}",
        )

    assert_settled_chunks(after_break, "after_break.json", render_distance, "after_break")
    require(after_break["targetBlock"]["hit"] is True, "after_break.json: expected targetBlock.hit == true")
    assert_vec3(after_break["targetBlock"]["position"], bx, by - 1.0, bz, "after_break.json targetBlock.position")
    require(
        after_break["targetBlock"]["blockId"] != 0,
        "after_break.json: expected a solid block under the broken one",
    )

    # 4. The block picked before breaking lands in the active slot (the
    #    initial hotbar is empty, so slot 1 / index 0) and is placed back where
    #    the broken block was.
    picked_id = target["blockId"]
    assert_settled_chunks(after_place, "after_place.json", render_distance, "after_place")
    require(
        after_place["player"]["hotbarSlot"] == 0,
        f"after_place.json: expected hotbarSlot == 0, got {after_place['player']['hotbarSlot']}",
    )
    require(
        after_place["player"]["hotbar"][0] == picked_id,
        f"after_place.json: expected the picked block {picked_id} in slot 1, got {after_place['player']['hotbar'][0]}",
    )
    require(after_place["targetBlock"]["hit"] is True, "after_place.json: expected targetBlock.hit == true")
    assert_vec3(after_place["targetBlock"]["position"], bx, by, bz, "after_place.json targetBlock.position")
    require(
        after_place["targetBlock"]["blockId"] == picked_id,
        f"after_place.json: expected the picked block {picked_id}, got {after_place['targetBlock']['blockId']}",
    )

    # 5. Jumping leaves the ground with positive vertical velocity.
    assert_settled_chunks(after_jump, "after_jump.json", render_distance, "after_jump")
    require(after_jump["player"]["grounded"] is False, "after_jump.json: expected player.grounded == false")
    require(
        float(after_jump["player"]["velocity"]["y"]) > 0.0,
        f"after_jump.json: expected velocity.y > 0, got {after_jump['player']['velocity']['y']}",
    )
    require(
        float(after_jump["player"]["position"]["y"]) > float(after_place["player"]["position"]["y"]),
        "after_jump.json: expected player.position.y to rise above after_place",
    )


GLASS_BLOCK_ID = 6


INVENTORY_TABS = ("building", "colored", "natural")
INVENTORY_PAGES_CAPTURED = 4
INVENTORY_ROWS_PER_PAGE = 5


def verify_inventory_tab(out_dir: Path, tab: str) -> bytes:
    state = load_json(out_dir / f"inv_{tab}.json")
    inventory = state["inventory"]
    require(inventory["tab"] == tab, f"inv_{tab}.json: expected tab {tab}, got {inventory['tab']}")
    max_row = int(inventory["maxScrollRow"])
    require(max_row > 0, f"inv_{tab}.json: expected the {tab} tab to scroll, maxScrollRow is {max_row}")
    require(
        state["render"]["missingBlockTextures"] == 0,
        f"inv_{tab}.json: {state['render']['missingBlockTextures']} block textures fell back to the checkerboard",
    )

    pages = [assert_png(out_dir / f"{tab}_p{page}.png") for page in range(1, INVENTORY_PAGES_CAPTURED + 1)]
    # Scrolling clamps at maxScrollRow, so only the first real pages must differ.
    real_pages = min(INVENTORY_PAGES_CAPTURED, -(-max_row // INVENTORY_ROWS_PER_PAGE) + 1)
    for page in range(1, real_pages):
        require(
            pages[page - 1] != pages[page],
            f"inventory: {tab}_p{page}.png and {tab}_p{page + 1}.png render identically",
        )
    return pages[0]


def verify_inventory(out_dir: Path, _run_log: str, render_distance: int) -> None:
    first_pages = [verify_inventory_tab(out_dir, tab) for tab in INVENTORY_TABS]
    require(len(set(first_pages)) == len(first_pages), "inventory: two tabs render identically")
    tooltip_png = assert_png(out_dir / "inv_tooltip.png")
    assert_png(out_dir / "after_place.png")
    require(tooltip_png != first_pages[2], "inventory: natural tab with tooltip renders like without it")

    inv_open = load_json(out_dir / "inv_open.json")
    after_put = load_json(out_dir / "after_put.json")
    inv_closed = load_json(out_dir / "inv_closed.json")
    after_place = load_json(out_dir / "after_place.json")

    inventory = inv_open["inventory"]
    require(inventory["open"] is True, "inv_open.json: expected inventory.open == true")
    require(inventory["tab"] == "building", f"inv_open.json: expected tab building, got {inventory['tab']}")

    # The pick/put edit reaches the player through the intent on the next tick.
    hotbar = after_put["player"]["hotbar"]
    require(len(hotbar) == 9, f"after_put.json: expected 9 hotbar slots, got {len(hotbar)}")
    require(hotbar[8] == GLASS_BLOCK_ID, f"after_put.json: expected glass in slot 9, got {hotbar[8]}")
    # An edit to slot 9 must leave every other slot as it was before the put.
    before = inv_open["player"]["hotbar"]
    require(
        hotbar[:8] == before[:8],
        f"after_put.json: slots 1-8 changed from {before[:8]} to {hotbar[:8]}",
    )
    require(after_put["inventory"]["carried"] == 0, "after_put.json: expected nothing carried after put")

    require(inv_closed["inventory"]["open"] is False, "inv_closed.json: expected inventory.open == false")

    target = after_place["targetBlock"]
    require(target["hit"] is True, "after_place.json: expected targetBlock.hit == true")
    require(
        target["blockId"] == GLASS_BLOCK_ID,
        f"after_place.json: expected the placed glass to be targeted, got {target['blockId']}",
    )


WORLDGEN_PREVIEW_SIZE = 256
# One pixel per Y from the bedrock floor (-516) to the generation ceiling (640).
WORLDGEN_SLICE_HEIGHT = 1157
OVERWORLD_MIN_Y = -511
# worldgen_biome_map world spawn spawn 32768 32: 1024 samples per side.
BIOME_MAP_SIDE = 1024
# Biomes whose surface is snow or ice, and the forest biomes, for the land
# cover gates (snowLandShareMax, forestLandShareMin).
SNOW_BIOMES = (
    "Snowy Plains",
    "Snowy Slopes",
    "Snowy Beach",
    "Grove",
    "Frozen Peaks",
    "Jagged Peaks",
    "Frozen River",
    "Frozen Lake",
    "Snowy Taiga",
    "Ice Spikes",
)
FOREST_BIOMES = (
    "Forest",
    "Birch Forest",
    "Taiga",
    "Swamp",
    "Jungle",
    "Grove",
    "Snowy Taiga",
    "Old Growth Taiga",
    "Dark Forest",
    "Sparse Jungle",
    "Mangrove Swamp",
)
# Biome map thresholds per generator version (generatorVersion in
# spawn_worldgen.json). Every terrain change re-records its own entry; a missing
# entry fails instead of judging the new world against older numbers.
# Version 6 measured on the regression seed: 24 distinct biomes, largest land
# share 0.142, ocean match 1.0, peak match 0.94, modifier agreement >= 0.957.
# Version 7: 24 distinct biomes, largest land share 0.152 (Plains), ocean match
# 1.0, peak match 0.907, modifier agreement >= 0.961.
# Version 8: 24 distinct biomes, largest land share 0.149 (Plains), ocean match
# 1.0, peak match 0.93, modifier agreement >= 0.961.
# Version 9 (relief v2): 24 distinct biomes, largest land share 0.188 (Plains),
# ocean match 1.0, peak match 1.0, modifier agreement >= 0.859 (Badlands).
# Version 10 (relief erosion): 24 distinct biomes, ocean match 1.0, peak match
# 1.0, modifier agreement >= 0.836 (Badlands).
# Version 13 (climate v2): 31 distinct biomes, largest land share 0.178
# (Plains), ocean match 1.0, peak match 1.0, modifier agreement >= 0.999 over
# dry cells (Stony Peaks); river and lake cells over a landform take the water
# biome and are reported as fullWaterFraction (Desert 0.082) instead.
# Version 14 (lake shores follow the terrain): as version 13; dry ground inside
# a lake's cell is land again, so it keeps its land biome.
# Version 15 (climate share tuning, 65536-block window at 64 per sample): 32
# distinct biomes, largest land share 0.172 (Plains), snow on 0.139 and forest
# on 0.332 of the land, ocean match 1.0, peak match 1.0, modifier agreement
# >= 0.997 (Stony Peaks). The 64k atlas of seeds s1-s3 shows all 32 surface
# biomes, snow on 13-15% and forest on 28-33% of the land.
# Version 16 (11 sub-biomes, a continent axis for tropical islands): 43
# distinct biomes, largest land share 0.157 (Plains), snow on 0.139 and forest
# on 0.349 of the land, ocean match 1.0, peak match 1.0, modifier agreement
# >= 0.997 (Stony Peaks). The 64k atlas of seeds s1-s3 shows all 43 surface
# biomes, snow on 13-15% and forest on 30-35% of the land.
# Version 17 (surface rules: soil depth, rock on every steep slope, a snow
# line with gullies and hollows, shores, patches): the biome map is version
# 16's. The worldgen_surface statement (8 x 8 tiles over the 64k window of the
# regression seed) adds the surface gates: rock on at least surfaceSteepRockMin
# of the non-snow ground steeper than 1.4 and soil on at most
# surfaceSteepSoilMax of it, rock on at most surfaceFlatRockMax of the ground
# flatter than 0.5 and stone on at most surfacePavementMax of it outside the
# biomes whose own surface is stone, snow blocks on
# surfaceSnowMin..surfaceSnowMax of the land, on at most surfaceLowlandSnowMax
# of the land off the mountains (mountainness below 0.1) that is warmer than
# 0.125, the ground of biomes with a snowMountain floor left out, on at least
# surfacePeakSnowMin of the ground no steeper than 1.0 of the cold mountain
# biomes and on at least surfaceLiftedSnowMin of that ground of every biome
# with a snowMountain floor, and patch blocks on some ground of every biome
# that declares patches.
# Version 18 (foliage field, forest patches and clearings, tree slope limit and
# treeline, larger oak, birch and spruce crowns): the biome map and the ground
# blocks are version 17's. The same statement adds the canopy gates: leaves over
# forestDenseCover of the dense forest biomes' land and forestOpenCover of the
# open ones', clearings (groups of at least 13 open 8-block cells, a
# 32-block disc, each at most a quarter under a canopy) on at least
# forestClearingMin of the dense forest land, Plains and Savanna together inside
# forestWoodlotCover, Meadow at most forestMeadowCoverMax, at most
# forestCliffCoverMax of the ground steeper than 1.4 under a canopy, no tree
# anchored above its biome's treeMaxSlope, and at most forestMountainSnowMax of
# the trees at mountainness 0.3 and above on snow.
# Version 19 (palm, mangrove, dark oak and huge spruce prefabs, ground cover
# zones, two-block plants): the relief, biome map and ground blocks are
# version 18's, and every version 18 gate holds. The same statement adds the
# ground cover gates: in every biome zone (clearing, edge, forest, or the
# whole biome) with at least floraZoneMinEligible eligible columns, flora on
# its JSON target share within floraZoneTolerance, and no flora on rock or on
# the snow rule's snow.
# Version 20 (coral reefs: a mixed coral and sand floor on Coral Reef, coral
# heads, submerged coral plants and fans): every version 19 gate holds. The
# worldgen_reef statement (6 Coral Reef sites located from the window) adds the
# reef gates: at least reefMinColumns reef floor columns, no coral block on more
# than reefCoralMaxShare of them, sand on reefSandShare, a p50 run of coral
# floor along x inside reefRunP50 blocks, plants on reefPlantShare of the
# columns, none under less than 2 blocks of water, and no air beside a plant.
WORLDGEN_THRESHOLDS: dict[int, dict[str, Any]] = {
    20: {
        "biomeMinDistinct": 40,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
        "surfaceSteepRockMin": 0.8,
        "surfaceSteepSoilMax": 0.15,
        "surfaceFlatRockMax": 0.03,
        "surfacePavementMax": 0.006,
        "surfaceSnowMin": 0.05,
        "surfaceSnowMax": 0.25,
        "surfaceLowlandSnowMax": 0.005,
        "surfacePeakSnowMin": 0.65,
        "surfaceLiftedSnowMin": 0.85,
        "surfacePatchBiomes": ("Taiga", "Savanna"),
        "forestDenseCover": (0.55, 0.8),
        "forestOpenCover": (0.25, 0.5),
        "forestClearingMin": 0.1,
        "forestWoodlotCover": (0.05, 0.15),
        "forestMeadowCoverMax": 0.03,
        "forestCliffCoverMax": 0.05,
        "forestMountainSnowMax": 0.01,
        "floraZoneTolerance": 0.25,
        "floraZoneMinEligible": 2000,
        "reefMinColumns": 5000,
        "reefCoralMaxShare": 0.35,
        "reefSandShare": (0.3, 0.55),
        "reefRunP50": (6, 16),
        "reefPlantShare": (0.1, 0.25),
    },
    19: {
        "biomeMinDistinct": 40,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
        "surfaceSteepRockMin": 0.8,
        "surfaceSteepSoilMax": 0.15,
        "surfaceFlatRockMax": 0.03,
        "surfacePavementMax": 0.006,
        "surfaceSnowMin": 0.05,
        "surfaceSnowMax": 0.25,
        "surfaceLowlandSnowMax": 0.005,
        "surfacePeakSnowMin": 0.65,
        "surfaceLiftedSnowMin": 0.85,
        "surfacePatchBiomes": ("Taiga", "Savanna"),
        "forestDenseCover": (0.55, 0.8),
        "forestOpenCover": (0.25, 0.5),
        "forestClearingMin": 0.1,
        "forestWoodlotCover": (0.05, 0.15),
        "forestMeadowCoverMax": 0.03,
        "forestCliffCoverMax": 0.05,
        "forestMountainSnowMax": 0.01,
        "floraZoneTolerance": 0.25,
        "floraZoneMinEligible": 2000,
    },
    18: {
        "biomeMinDistinct": 40,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
        "surfaceSteepRockMin": 0.8,
        "surfaceSteepSoilMax": 0.15,
        "surfaceFlatRockMax": 0.03,
        "surfacePavementMax": 0.006,
        "surfaceSnowMin": 0.05,
        "surfaceSnowMax": 0.25,
        "surfaceLowlandSnowMax": 0.005,
        "surfacePeakSnowMin": 0.65,
        "surfaceLiftedSnowMin": 0.85,
        "surfacePatchBiomes": ("Taiga", "Savanna"),
        "forestDenseCover": (0.55, 0.8),
        "forestOpenCover": (0.25, 0.5),
        "forestClearingMin": 0.1,
        "forestWoodlotCover": (0.05, 0.15),
        "forestMeadowCoverMax": 0.03,
        "forestCliffCoverMax": 0.05,
        "forestMountainSnowMax": 0.01,
    },
    17: {
        "biomeMinDistinct": 40,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
        "surfaceSteepRockMin": 0.8,
        "surfaceSteepSoilMax": 0.15,
        "surfaceFlatRockMax": 0.03,
        "surfacePavementMax": 0.006,
        "surfaceSnowMin": 0.05,
        "surfaceSnowMax": 0.25,
        "surfaceLowlandSnowMax": 0.005,
        "surfacePeakSnowMin": 0.65,
        "surfaceLiftedSnowMin": 0.85,
        "surfacePatchBiomes": ("Taiga", "Savanna"),
    },
    16: {
        "biomeMinDistinct": 40,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
    },
    15: {
        "biomeMinDistinct": 30,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
        # Earth-like cover on the 64k window: snow and ice on about 10-15% of
        # the land, forest on about 25-32%.
        "snowLandShareMax": 0.18,
        "forestLandShareMin": 0.2,
    },
    14: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
    },
    13: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        # Climate v2: the modifiers read the same pre-modifier lattice climate
        # the biome cells blend, so the landforms follow their biomes again.
        "modifierMinAgreement": 0.95,
        "riverRidgeShareReported": 0.19,
    },
    12: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        # As version 11: lakes fill hollows but leave the biomes alone.
        "modifierMinAgreement": 0.80,
        # Reported, not gated (the atlas is not part of this run): river links
        # whose route crosses pre-river terrain more than 16 blocks above their
        # upstream level, islands 64k atlas on the three atlas seeds.
        "riverRidgeShareReported": 0.19,
    },
    11: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        # As version 10: rivers carve through the landforms but leave their
        # biomes alone (B4 restores the Badlands gate).
        "modifierMinAgreement": 0.80,
    },
    10: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        # The shattered landform was retired with relief erosion (D5).
        "modifierBiomes": ("Badlands", "Stony Peaks", "Desert"),
        # Badlands agreement 0.836 over about 350 cells: the gullies move the
        # surface its temperature lapse reads; terraces are re-keyed with the
        # Badlands biome in B4. Spires and dunes agree at 1.0.
        "modifierMinAgreement": 0.80,
    },
    9: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Shattered Hills", "Desert"),
        # Badlands (hot, rugged lowland) covers under 0.1% of the land since
        # relief v2, so its agreement rests on a few hundred cells (0.859);
        # the other landforms agree at 0.989 or better. Step B2b decides
        # which landforms stay.
        "modifierMinAgreement": 0.85,
    },
    8: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Shattered Hills", "Desert"),
        "modifierMinAgreement": 0.95,
    },
    7: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        "modifierBiomes": ("Badlands", "Stony Peaks", "Shattered Hills", "Desert"),
        "modifierMinAgreement": 0.95,
    },
    6: {
        "biomeMinDistinct": 20,
        "biomeMaxLandShare": 0.25,
        "biomeMinFamilyMatch": 0.9,
        # Landform modifiers shipped in assets/worldgen/shape_modifiers.json.
        "modifierBiomes": ("Badlands", "Stony Peaks", "Shattered Hills", "Desert"),
        "modifierMinAgreement": 0.95,
    },
}
# Ore veins shipped in assets/worldgen/filler.json; the spawn slice must show at
# least this many kinds.
ORE_MIN_KINDS = 4

# Ground block classes of the surface gates (worldgen_surface ground blocks).
SURFACE_SNOW_BLOCKS = frozenset(("snow_block", "packed_ice", "ice", "powder_snow", "blue_ice"))
SURFACE_ROCK_BLOCKS = frozenset(
    (
        "Stone", "andesite", "diorite", "granite", "tuff", "deepslate", "calcite",
        "sandstone", "gravel", "cobblestone", "smooth_basalt", "basalt", "dripstone_block",
    )
)
SURFACE_STEEP_SLOPE = 1.4
SURFACE_FLAT_SLOPE = 0.5
# Biomes whose own surface is stone or ice, left out of the pavement gate, and
# the cold mountain biomes of the snow cap gate.
SURFACE_STONE_BIOMES = frozenset(
    ("Stony Peaks", "Stony Shore", "Cave", "Snowy Slopes", "Jagged Peaks", "Frozen Peaks")
)
SURFACE_PEAK_BIOMES = frozenset(("Snowy Slopes", "Grove", "Jagged Peaks", "Frozen Peaks"))
# The tool's lowland: mountainness below 0.1 and lapse-corrected temperature
# from this value, where the ground must hold no snow.
SURFACE_LOWLAND_TEMPERATURE = 0.125
# Forest cover classes of the canopy gates: closed forests grown in foliage
# patches with clearings, open forests, and the open land with woodlots.
FOREST_DENSE_BIOMES = (
    "Forest", "Birch Forest", "Taiga", "Old Growth Taiga", "Dark Forest", "Snowy Taiga", "Jungle",
    "Mangrove Swamp",
)
FOREST_OPEN_BIOMES = ("Sparse Jungle", "Grove", "Swamp")
FOREST_WOODLOT_BIOMES = ("Plains", "Savanna")


def surface_class(block: str) -> str:
    if block in SURFACE_SNOW_BLOCKS:
        return "snow"
    if block in SURFACE_ROCK_BLOCKS or "terracotta" in block:
        return "rock"
    return "soil"


def verify_surface(out_dir: Path, limits: dict[str, Any]) -> None:
    report = load_json(out_dir / "surface_surface.json")
    land = report["landColumns"]
    require(land > 0, "worldgen: the surface statistics hold no land column")
    steep = {"soil": 0, "rock": 0, "snow": 0}
    flat = {"soil": 0, "rock": 0, "snow": 0}
    snow_blocks = 0
    for band in report["slope"]:
        for block, count in band["blocks"].items():
            kind = surface_class(block)
            if band["lo"] >= SURFACE_STEEP_SLOPE - 1e-6:
                steep[kind] += count
            if band["lo"] < SURFACE_FLAT_SLOPE:
                flat[kind] += count
            if block == "snow_block":
                snow_blocks += count
    steep_bare = steep["rock"] + steep["soil"]
    require(steep_bare > 0 and sum(flat.values()) > 0, "worldgen: no steep or flat ground in the surface statistics")
    rock = steep["rock"] / steep_bare
    require(
        rock >= limits["surfaceSteepRockMin"],
        f"worldgen: rock on {rock:.3f} of the non-snow ground steeper than {SURFACE_STEEP_SLOPE}, "
        f"below {limits['surfaceSteepRockMin']}",
    )
    soil = steep["soil"] / sum(steep.values())
    require(
        soil <= limits["surfaceSteepSoilMax"],
        f"worldgen: soil on {soil:.3f} of the ground steeper than {SURFACE_STEEP_SLOPE}, "
        f"above {limits['surfaceSteepSoilMax']}",
    )
    flat_rock = flat["rock"] / sum(flat.values())
    require(
        flat_rock <= limits["surfaceFlatRockMax"],
        f"worldgen: rock on {flat_rock:.3f} of the ground flatter than {SURFACE_FLAT_SLOPE}, "
        f"above {limits['surfaceFlatRockMax']}",
    )
    snow = snow_blocks / land
    require(
        limits["surfaceSnowMin"] <= snow <= limits["surfaceSnowMax"],
        f"worldgen: snow blocks on {snow:.3f} of the land, outside "
        f"{limits['surfaceSnowMin']}..{limits['surfaceSnowMax']}",
    )
    biomes = {biome["name"]: biome for biome in report["biomes"]}
    unlifted = [biome for biome in biomes.values() if biome["snowMountain"] <= 0]
    lowland = sum(biome["lowland"] for biome in unlifted)
    lowland_snow = sum(biome["lowlandSnow"] for biome in unlifted)
    require(lowland > 0, "worldgen: no warm lowland in the surface statistics")
    require(
        lowland_snow <= limits["surfaceLowlandSnowMax"] * lowland,
        f"worldgen: snow on {lowland_snow / lowland:.4f} of the lowland warmer than "
        f"{SURFACE_LOWLAND_TEMPERATURE}, above {limits['surfaceLowlandSnowMax']}",
    )
    flat_ground = sum(biome["flat"] for biome in biomes.values())
    pavement = sum(
        biome["flatStone"] for name, biome in biomes.items() if name not in SURFACE_STONE_BIOMES
    )
    require(
        pavement <= limits["surfacePavementMax"] * flat_ground,
        f"worldgen: stone on {pavement / flat_ground:.4f} of the ground flatter than "
        f"{SURFACE_FLAT_SLOPE} outside the stone biomes, above {limits['surfacePavementMax']}",
    )
    peaks = [biomes[name] for name in SURFACE_PEAK_BIOMES if name in biomes]
    gentle = sum(biome["land"] - biome["steep"] for biome in peaks)
    gentle_snow = sum(biome["gentleSnow"] for biome in peaks)
    require(gentle > 0, "worldgen: no cold mountain biome in the surface statistics")
    require(
        gentle_snow >= limits["surfacePeakSnowMin"] * gentle,
        f"worldgen: snow on {gentle_snow / gentle:.3f} of the gentle ground of the cold mountain "
        f"biomes, below {limits['surfacePeakSnowMin']}",
    )
    for name, biome in biomes.items():
        ground = biome["land"] - biome["steep"]
        require(
            biome["snowMountain"] <= 0
            or ground == 0
            or biome["gentleSnow"] >= limits["surfaceLiftedSnowMin"] * ground,
            f"worldgen: snow on {biome['gentleSnow'] / max(ground, 1):.3f} of the gentle ground of {name}, "
            f"below {limits['surfaceLiftedSnowMin']}",
        )
    for name in limits["surfacePatchBiomes"]:
        biome = biomes.get(name)
        require(
            biome is None or biome["patch"] > 0,
            f"worldgen: {name} shows no patch block on {biome['land'] if biome else 0} land columns",
        )
    if "forestDenseCover" in limits:
        verify_forest(report, biomes, limits)
    if "floraZoneTolerance" in limits:
        verify_flora(biomes, limits)
    if "reefMinColumns" in limits:
        verify_reef(out_dir, limits)


def verify_reef(out_dir: Path, limits: dict[str, Any]) -> None:
    report = load_json(out_dir / "reef_reef.json")
    columns = report["columns"]
    require(
        columns >= limits["reefMinColumns"],
        f"worldgen: {columns} reef floor columns, expected at least {limits['reefMinColumns']}",
    )
    floor = report["floor"]
    coral = {name: count for name, count in floor.items() if name.endswith("coral_block")}
    require(len(coral) > 0, "worldgen: no coral block on the reef floor")
    widest = max(coral, key=coral.get)
    require(
        coral[widest] / columns <= limits["reefCoralMaxShare"],
        f"worldgen: {widest} covers {coral[widest] / columns:.3f} of the reef floor, "
        f"above {limits['reefCoralMaxShare']}",
    )
    low, high = limits["reefSandShare"]
    sand = floor.get("Sand", 0) / columns
    require(low <= sand <= high, f"worldgen: sand on {sand:.3f} of the reef floor, outside [{low}, {high}]")
    low, high = limits["reefRunP50"]
    run = report["coralRun"]["p50"]
    require(low <= run <= high, f"worldgen: coral floor runs p50 {run} blocks, outside [{low}, {high}]")
    plants = report["plants"]
    low, high = limits["reefPlantShare"]
    share = plants["columns"] / columns
    require(low <= share <= high, f"worldgen: plants on {share:.3f} of the reef floor, outside [{low}, {high}]")
    require(plants["shallow"] == 0, f"worldgen: {plants['shallow']} reef plant(s) under less than 2 blocks of water")
    require(report["airPockets"] == 0, f"worldgen: {report['airPockets']} air cell(s) beside a submerged block")


FLORA_ZONES = ("any", "clearing", "edge", "forest")


def verify_flora(biomes: dict[str, Any], limits: dict[str, Any]) -> None:
    tolerance = limits["floraZoneTolerance"]
    checked = 0
    for name, biome in biomes.items():
        require(biome["floraRock"] == 0, f"worldgen: {biome['floraRock']} flora block(s) on rock in {name}")
        require(biome["floraSnow"] == 0, f"worldgen: {biome['floraSnow']} flora block(s) on snow in {name}")
        for zone, entry in zip(FLORA_ZONES, biome["zones"]):
            if entry["target"] <= 0 or entry["eligible"] < limits["floraZoneMinEligible"]:
                continue
            checked += 1
            ratio = entry["flora"] / entry["eligible"] / entry["target"]
            require(
                abs(ratio - 1.0) <= tolerance,
                f"worldgen: flora on {ratio:.2f} of the target share in the {zone} zone of {name}, "
                f"beyond {tolerance}",
            )
    require(checked > 0, "worldgen: no ground cover zone large enough to check")


def forest_share(biomes: dict[str, Any], names: tuple[str, ...], part: str, whole: str) -> tuple[float, int]:
    total = sum(biomes[name][whole] for name in names if name in biomes)
    return sum(biomes[name][part] for name in names if name in biomes) / max(total, 1), total


def verify_forest(report: dict[str, Any], biomes: dict[str, Any], limits: dict[str, Any]) -> None:
    for label, names, key in (
        ("dense forest", FOREST_DENSE_BIOMES, "forestDenseCover"),
        ("open forest", FOREST_OPEN_BIOMES, "forestOpenCover"),
    ):
        low, high = limits[key]
        cover, land = forest_share(biomes, names, "covered", "land")
        require(land > 0, f"worldgen: no {label} biome in the surface statistics")
        require(
            low <= cover <= high,
            f"worldgen: canopy over {cover:.3f} of the {label} biomes' land, outside {low}..{high}",
        )
    clearing, _ = forest_share(biomes, FOREST_DENSE_BIOMES, "clearing", "land")
    require(
        clearing >= limits["forestClearingMin"],
        f"worldgen: clearings on {clearing:.3f} of the dense forest land, below {limits['forestClearingMin']}",
    )
    # Together: the sample holds a few foliage wavelengths of each at most, so
    # one biome alone may sit in a single patch or clearing.
    low, high = limits["forestWoodlotCover"]
    cover, land = forest_share(biomes, FOREST_WOODLOT_BIOMES, "covered", "land")
    require(
        land == 0 or low <= cover <= high,
        f"worldgen: canopy over {cover:.3f} of Plains and Savanna, outside {low}..{high}",
    )
    meadow, _ = forest_share(biomes, ("Meadow",), "covered", "land")
    require(
        meadow <= limits["forestMeadowCoverMax"],
        f"worldgen: canopy over {meadow:.3f} of Meadow, above {limits['forestMeadowCoverMax']}",
    )
    cliffs = [band for band in report["slope"] if band["lo"] >= SURFACE_STEEP_SLOPE - 1e-6]
    cliff_land = sum(sum(band["blocks"].values()) for band in cliffs)
    cliff_cover = sum(band["covered"] for band in cliffs) / max(cliff_land, 1)
    require(
        cliff_cover <= limits["forestCliffCoverMax"],
        f"worldgen: canopy over {cliff_cover:.3f} of the ground steeper than {SURFACE_STEEP_SLOPE}, "
        f"above {limits['forestCliffCoverMax']}",
    )
    steep_anchors = sum(biome["anchorSteep"] for biome in biomes.values())
    require(steep_anchors == 0, f"worldgen: {steep_anchors} tree(s) anchored above their biome's treeMaxSlope")
    mountain = sum(biome["anchorMountain"] for biome in biomes.values())
    mountain_snow = sum(biome["anchorMountainSnow"] for biome in biomes.values())
    require(
        mountain_snow <= limits["forestMountainSnowMax"] * max(mountain, 1),
        f"worldgen: {mountain_snow} of {mountain} trees at mountainness 0.3 and above stand on snow, "
        f"above {limits['forestMountainSnowMax']}",
    )


def verify_worldgen(out_dir: Path, _run_log: str, render_distance: int) -> None:
    for suffix in ("height", "biome"):
        assert_png(out_dir / f"spawn_{suffix}.png", WORLDGEN_PREVIEW_SIZE, WORLDGEN_PREVIEW_SIZE)
    assert_png(out_dir / "spawn_slice.png", WORLDGEN_PREVIEW_SIZE, WORLDGEN_SLICE_HEIGHT)

    stats = load_json(out_dir / "spawn_worldgen.json")
    version = stats.get("generatorVersion")
    limits = WORLDGEN_THRESHOLDS.get(version)
    require(limits is not None, f"worldgen: no thresholds recorded for generator version {version}")
    require(stats["bedrockFloorComplete"] is True, "worldgen: a slice column has no bedrock at Y=-516")
    require(
        stats["solidAboveCeiling"] == 0,
        f"worldgen: {stats['solidAboveCeiling']} non-air blocks at or above the generation ceiling",
    )
    require(
        stats["surfaceMin"] >= OVERWORLD_MIN_Y,
        f"worldgen: surface reaches {stats['surfaceMin']}, below the overworld floor {OVERWORLD_MIN_Y}",
    )
    require(
        stats["surfaceMax"] < stats["generationCeiling"],
        f"worldgen: surface reaches {stats['surfaceMax']}, at or above the ceiling",
    )
    require(
        any(band["fraction"] > 0.0 for band in stats["caveOpenByBand"]),
        "worldgen: no cave space opens in any Y band of the slice",
    )
    require(stats["lavaBlocks"] > 0, "worldgen: the slice holds no lava")
    require(stats["caveWaterBlocks"] > 0, "worldgen: the slice holds no flooded cave water")
    require(stats["deepslateBlocks"] > 0, "worldgen: the slice holds no deepslate")
    ore_kinds = [name for name, count in stats["oreBlocks"].items() if count > 0]
    require(
        len(ore_kinds) >= ORE_MIN_KINDS,
        f"worldgen: the slice holds {len(ore_kinds)} ore kinds ({', '.join(ore_kinds)}), expected at least {ORE_MIN_KINDS}",
    )
    require(stats["structureBlocks"] > 0, "worldgen: no structure block was placed in the slice cubes")
    require(stats["floraBlocks"] > 0, "worldgen: no flora block was placed in the slice cubes")

    assert_png(out_dir / "world_biomes.png", BIOME_MAP_SIDE, BIOME_MAP_SIDE)
    coverage = load_json(out_dir / "world_biomes.json")
    require(
        coverage["distinctBiomes"] >= limits["biomeMinDistinct"],
        f"worldgen: biome map shows {coverage['distinctBiomes']} biomes, expected at least {limits['biomeMinDistinct']}",
    )
    largest = max(coverage["biomes"], key=lambda biome: biome["landFraction"])
    require(
        largest["landFraction"] <= limits["biomeMaxLandShare"],
        f"worldgen: {largest['name']} covers {largest['landFraction']:.3f} of the land, above {limits['biomeMaxLandShare']}",
    )
    require(
        coverage["oceanWetFraction"] >= limits["biomeMinFamilyMatch"],
        f"worldgen: only {coverage['oceanWetFraction']:.3f} of ocean-biome cells lie below sea level",
    )
    require(
        coverage["peakHighFraction"] >= limits["biomeMinFamilyMatch"],
        f"worldgen: only {coverage['peakHighFraction']:.3f} of peak-biome cells lie above sea level + 64",
    )
    land_share = {biome["name"]: biome["landFraction"] for biome in coverage["biomes"]}
    if "snowLandShareMax" in limits:
        snow = sum(land_share.get(name, 0.0) for name in SNOW_BIOMES)
        require(
            snow <= limits["snowLandShareMax"],
            f"worldgen: snow-covered biomes hold {snow:.3f} of the land, above {limits['snowLandShareMax']}",
        )
    if "forestLandShareMin" in limits:
        forest = sum(land_share.get(name, 0.0) for name in FOREST_BIOMES)
        require(
            forest >= limits["forestLandShareMin"],
            f"worldgen: forest biomes hold {forest:.3f} of the land, below {limits['forestLandShareMin']}",
        )
    modifiers = {modifier["biome"]: modifier for modifier in coverage["modifiers"]}
    for biome in limits["modifierBiomes"]:
        modifier = modifiers.get(biome)
        require(modifier is not None, f"worldgen: no landform modifier for {biome}")
        require(
            modifier["positiveFraction"] > 0.0 and modifier["fullFraction"] > 0.0,
            f"worldgen: the {biome} landform never reaches full weight on the biome map",
        )
        require(
            modifier["biomeAgreement"] >= limits["modifierMinAgreement"],
            f"worldgen: only {modifier['biomeAgreement']:.3f} of full-weight {biome} landform cells are {biome}",
        )

    if "surfaceSteepRockMin" in limits:
        verify_surface(out_dir, limits)

    state = load_json(out_dir / "worldgen.json")
    classes = state["worldgen"]["cubeClasses"]
    for cube_class in ("air", "solid", "mixed"):
        require(
            classes[cube_class] > 0,
            f"worldgen.json: expected some {cube_class.upper()} cubes, got {classes[cube_class]}",
        )
    # The spawn region holds no submerged cube at small render distances, so
    # WATER is only required to be reported; --test-worldgen exercises it on a
    # searched deep-sea column.
    require(
        isinstance(classes.get("water"), int) and classes["water"] >= 0,
        f"worldgen.json: expected a WATER cube count, got {classes.get('water')}",
    )
    cache = state["worldgen"]["columnCache"]
    require(cache["hits"] > 0, "worldgen.json: the column cache recorded no hits")


# Upper bound on translucent vertices over open ocean (ocean_down.json), per
# generator version and render distance. Recorded as the calibrated count: a
# lower value (better merging) passes, a higher one means translucent faces
# stopped merging.
EXPECTED_TRANSLUCENT_VERTICES_MAX: dict[int, dict[int, int]] = {
    # Version 13 (climate v2): the shelf's ocean biomes and water tints
    # follow the new sea temperature bands, and its translucent surface
    # merges into fewer quads than version 12's 6016 / 12084 / 39940.
    # Version 14 (lake shores): the shelf is open ocean, as version 13.
    # Version 15 (climate share tuning) measures the same counts.
    # Version 16 blends water tints over 5 x 5 biome cells, which moves where
    # the shelf's translucent quads split: 2900 / 7376 / 38920.
    # Version 17 (surface rules) leaves the open-ocean shelf as version 16.
    # Version 18 (forests) measures the same 2900 / 7376 / 38920.
    # Version 19 (signature trees, ground cover) measures the same counts.
    # Version 20 (coral reefs): submerged cells mesh as water, so the shelf
    # measures the same counts.
    20: {
        # Calibrated over the continental shelf of translucent.mgs (water about
        # 50 deep, coast about 1k blocks away). R=8 and R=16 keep the small
        # slack the version 6 ceilings had for quads at the cylinder's outer
        # edge that depend on eviction order after the /tp; a real loss of
        # translucent merging multiplies the count.
        # Nominal 2900.
        8: 2964,
        # Nominal 7376.
        16: 7440,
        # Exact.
        32: 38920,
    },
}


def verify_translucent(out_dir: Path, _run_log: str, render_distance: int) -> None:
    pngs = {
        name: assert_png(out_dir / f"{name}.png")
        for name in ("ocean_down", "ocean_shallow", "ocean_wireframe", "glass_water")
    }
    require(
        pngs["ocean_down"] != pngs["ocean_wireframe"],
        "translucent: ocean_down.png and ocean_wireframe.png are byte-identical",
    )

    for name in ("ocean_down", "glass_water"):
        state = load_json(out_dir / f"{name}.json")
        assert_settled_chunks(state, f"{name}.json", render_distance)
        translucent = state["meshVertices"]["translucent"]
        require(translucent > 0, f"{name}.json: expected meshVertices.translucent > 0, got {translucent}")
        if name == "ocean_down":
            ceiling = lookup_versioned(
                EXPECTED_TRANSLUCENT_VERTICES_MAX, state, render_distance, "translucent vertex ceiling"
            )
            require(
                translucent <= ceiling,
                f"{name}.json: meshVertices.translucent {translucent} exceeds the recorded ceiling {ceiling}",
            )

    # A missing reset of the level-1 tint layers shows in far more sections
    # at this pose than at spawn (see translucent.mgs).
    assert_lod_tint_reuse(out_dir, "translucent")

    under_water = load_json(out_dir / "under_water.json")["render"]["medium"]
    require(under_water["eyeInWater"] is True, "under_water.json: the eye is not in water")
    require(
        under_water["distance"] > 0 and max(under_water["color"]) > 0,
        f"under_water.json: expected a view distance and a colour, got {under_water}",
    )
    # The pick ray starts inside water here and must not stop at it.
    aimed = load_json(out_dir / "under_water.json")["targetBlock"]
    require(aimed.get("blockName") != "Water", f"under_water.json: the water itself is targeted: {aimed}")
    surfaced = load_json(out_dir / "surfaced.json")["render"]["medium"]
    require(surfaced["eyeInWater"] is False, "surfaced.json: the eye is still in water")

    placed = load_json(out_dir / "glass_placed.json")["targetBlock"]
    require(
        placed.get("blockId") == GLASS_BLOCK_ID and placed["position"]["y"] == 1,
        f"glass_placed.json: expected the last column's glass above the water, got {placed}",
    )


DEEP_POSES = (("deep_60", -60.0), ("deep_120", -120.0), ("deep_500", -500.0))


def verify_deep(out_dir: Path, _run_log: str, render_distance: int) -> None:
    for name, y in DEEP_POSES:
        assert_png(out_dir / f"{name}.png")
        state = load_json(out_dir / f"{name}.json")
        assert_vec3(state["player"]["position"], 0.0, y, 0.0, f"{name}.json player.position")
        assert_settled_chunks(state, f"{name}.json", render_distance)
        require("loadWindow" in state, f"{name}.json: missing loadWindow")


# Poses of scripts/occlusion.mgs, each captured with occlusion on and off.
OCCLUSION_POSES = ("surface", "sky", "hillside", "cave_80", "cave_150", "buried")
OCCLUSION_CAVE_POSES = ("cave_80", "cave_150")
# The buried camera sees out through back faces, so occlusion must stand down.
# So must every frame whose sight lines reach the open sky above the loaded
# columns: from there nearly every loaded surface is in view, and the frame is
# cheaper with frustum culling alone. Which surface poses reach the sky depends
# on how far the band-only columns start, so it is recorded per render
# distance; at others only the buried and cave poses are checked.
OCCLUSION_FALLBACK_POSES: dict[int, tuple[str, ...]] = {
    8: ("buried",),
    16: ("surface", "hillside", "buried"),
    32: ("surface", "sky", "hillside", "buried"),
}
OCCLUSION_SKY_POSES = ("surface", "sky", "hillside")
# A chunk occlusion removes can show through a rasterisation crack between two
# nearer quads (a T-junction of greedy faces); those few isolated pixels are the
# only difference occlusion is allowed to make.
OCCLUSION_MAX_CRACK_PIXELS = 16


def verify_occlusion(out_dir: Path, _run_log: str, render_distance: int) -> None:
    for pose in OCCLUSION_POSES:
        on_png = out_dir / f"{pose}_on.png"
        off_png = out_dir / f"{pose}_off.png"
        assert_png(on_png)
        assert_png(off_png)
        diff = differing_pixels(on_png, off_png)
        differing = set(diff)
        clustered = [
            (x, y) for x, y in diff
            if {(x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)} & differing
        ]
        require(
            len(diff) <= OCCLUSION_MAX_CRACK_PIXELS and not clustered,
            f"occlusion {pose}: on/off screenshots differ in {len(diff)} pixels "
            f"({len(clustered)} adjacent to another); first {diff[:5]}",
        )

        on = load_json(out_dir / f"{pose}_on.json")
        off = load_json(out_dir / f"{pose}_off.json")
        for label, state in ((f"{pose}_on.json", on), (f"{pose}_off.json", off)):
            assert_settled_chunks(state, label, render_distance)
        on_chunks = on["chunks"]
        off_chunks = off["chunks"]
        require(on_chunks.get("occlusion") is True, f"{pose}_on.json: expected chunks.occlusion == true")
        require(off_chunks.get("occlusion") is False, f"{pose}_off.json: expected chunks.occlusion == false")
        require(off_chunks.get("occluded") == 0, f"{pose}_off.json: expected chunks.occluded == 0")
        require(
            on_chunks["cull"]["visible"] == off_chunks["cull"]["visible"],
            f"occlusion {pose}: cull.visible differs on/off "
            f"({on_chunks['cull']['visible']} vs {off_chunks['cull']['visible']})",
        )
        require(
            on_chunks["rendered"] <= off_chunks["rendered"],
            f"occlusion {pose}: rendered rose with occlusion on "
            f"({on_chunks['rendered']} vs {off_chunks['rendered']})",
        )

        fallback = on_chunks["cull"].get("occlusionFallback")
        recorded = OCCLUSION_FALLBACK_POSES.get(render_distance)
        if recorded is not None or pose not in OCCLUSION_SKY_POSES:
            expect_fallback = pose in (recorded or ("buried",))
            require(
                fallback is expect_fallback,
                f"{pose}_on.json: expected occlusionFallback == {expect_fallback}, got {fallback}",
            )
        if pose in OCCLUSION_CAVE_POSES:
            require(
                on_chunks["occluded"] > 0,
                f"{pose}_on.json: expected chunks.occluded > 0 inside a cave, got {on_chunks['occluded']}",
            )


Verifier = Callable[[Path, str, int], None]

# (name, script, verifier, minimum --script-timeout in seconds)
SCENARIOS: tuple[tuple[str, str, Verifier, int], ...] = (
    ("smoke", "scripts/smoke.mgs", verify_smoke, 0),
    ("spawn_overview", "scripts/spawn_overview.mgs", verify_spawn_overview, 0),
    ("lod_edge", "scripts/lod_edge.mgs", verify_lod_edge, 0),
    ("loaded", "scripts/loaded.mgs", verify_loaded, 0),
    ("interact", "scripts/interact.mgs", verify_interact, 0),
    ("inventory", "scripts/inventory.mgs", verify_inventory, 0),
    ("worldgen", "scripts/worldgen.mgs", verify_worldgen, 0),
    ("translucent", "scripts/translucent.mgs", verify_translucent, 300),
    ("deep", "scripts/deep.mgs", verify_deep, 600),
    ("occlusion", "scripts/occlusion.mgs", verify_occlusion, 600),
)


def find_default_binary(repo_root: Path) -> Path:
    candidates = (
        repo_root / "build" / "Itaoca.exe",
        repo_root / "build" / "Itaoca",
        repo_root / "dist" / "Itaoca-linux-x86_64" / "Itaoca",
        repo_root / "dist" / "Itaoca-windows-x86_64" / "Itaoca.exe",
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(
        "could not locate Itaoca binary; pass --binary <path> or build the project first"
    )


def find_server_binary(client_binary: Path, repo_root: Path) -> Path:
    sibling_names = ("ItaocaServer.exe", "ItaocaServer")
    for name in sibling_names:
        sibling = client_binary.parent / name
        if sibling.is_file():
            return sibling
    candidates = (
        repo_root / "build" / "ItaocaServer.exe",
        repo_root / "build" / "ItaocaServer",
        repo_root / "dist" / "Itaoca-linux-x86_64" / "ItaocaServer",
        repo_root / "dist" / "Itaoca-windows-x86_64" / "ItaocaServer.exe",
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(
        "could not locate ItaocaServer binary; build the project first"
    )


def run_headless_server_scenario(
    server_binary: Path,
    repo_root: Path,
    out_root: Path,
    timeout_seconds: int,
    render_distance_arg: int | None,
) -> float:
    out_dir = out_root / "headless_server"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    cmd = [
        str(server_binary.resolve()),
        "--ticks",
        "100",
        "--seed",
        EXPECTED_SEED,
        "--read-only",
        *render_distance_flag(render_distance_arg),
    ]
    render_distance = effective_render_distance(render_distance_arg)

    start = time.monotonic()
    completed = subprocess.run(
        cmd,
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        timeout=timeout_seconds,
        check=False,
    )
    elapsed = time.monotonic() - start

    combined_log = (completed.stdout or "") + (completed.stderr or "")
    (out_dir / "server.log").write_text(combined_log, encoding="utf-8")

    if completed.returncode != 0:
        sys.stderr.write(f"\n--- headless_server output ---\n{combined_log}\n")
        raise RegressionFailure(
            f"headless_server exited with code {completed.returncode} (expected 0)"
        )

    spawn_match = re.search(r"SERVER: spawn column \((-?\d+), (-?\d+)\) surface (-?\d+)", combined_log)
    require(spawn_match is not None, "headless_server: missing 'SERVER: spawn column' line in server.log")
    spawn_x, spawn_z, spawn_surface = (int(value) for value in spawn_match.groups())
    volume_match = re.search(r"SERVER: summary .* active=(\d+) volume=(\d+) ", combined_log)
    require(volume_match is not None, "headless_server: missing 'active=... volume=...' in the summary")
    active, volume = (int(value) for value in volume_match.groups())
    columns = disc_columns(render_distance)
    require(
        active == volume and columns <= volume <= MAX_ACTIVE_CHUNKS,
        f"headless_server: expected active == volume within [{columns}, {MAX_ACTIVE_CHUNKS}], got {active} and {volume}",
    )
    expected_summary = (
        f"SERVER: summary ticks=100 seed={EXPECTED_SEED} settled=true "
        f"active={active} volume={active} generated={active} "
        f"generating=0 meshing=0 pos=({spawn_x:.1f}, {spawn_surface + 0.5:.1f}, {spawn_z:.1f}) "
        f"vel=(0.0, 0.0, 0.0) grounded=true"
    )
    require(
        expected_summary in combined_log,
        f"headless_server: missing expected summary '{expected_summary}' in server.log",
    )
    return elapsed


def run_server_selftest(
    server_binary: Path,
    repo_root: Path,
    out_root: Path,
    timeout_seconds: int,
    name: str,
    flag: str,
    marker: str,
) -> float:
    """Runs ItaocaServer with a self-test flag and checks its log."""
    out_dir = out_root / name
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    cmd = [str(server_binary.resolve()), flag, "--seed", EXPECTED_SEED, "--read-only"]

    start = time.monotonic()
    completed = subprocess.run(
        cmd,
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        timeout=timeout_seconds,
        check=False,
    )
    elapsed = time.monotonic() - start

    combined_log = (completed.stdout or "") + (completed.stderr or "")
    (out_dir / "server.log").write_text(combined_log, encoding="utf-8")

    if completed.returncode != 0:
        sys.stderr.write(f"\n--- {name} output ---\n{combined_log}\n")
        raise RegressionFailure(f"{name} exited with code {completed.returncode} (expected 0)")

    require(f"{marker}: FAIL" not in combined_log, f"{name}: a check reported FAIL")
    require(f"{marker}: PASS" in combined_log, f"{name}: missing '{marker}: PASS' in server.log")
    check_selftest_log(flag, name, combined_log)
    return elapsed


def check_selftest_log(flag: str, name: str, log: str) -> None:
    """What the log of a passing self-test must show besides its PASS line.
    run_gates.py applies this to its own self-test runs as well."""
    if flag == "--test-protocol":
        passed_checks = log.count("PROTOCOL_TEST: ok ")
        require(
            passed_checks == EXPECTED_PROTOCOL_CHECKS,
            f"{name}: expected {EXPECTED_PROTOCOL_CHECKS} passing checks, got {passed_checks}",
        )
    elif flag == "--test-worldgen":
        require(
            "WORLDGEN_TEST: ok every class exercised" in log,
            f"{name}: the class-coverage check did not run",
        )
    elif flag == "--test-load-volumes":
        require(
            f"WORLD: load volumes valid for chunk Y -40..70, R {MIN_RENDER_DISTANCE}..{MAX_RENDER_DISTANCE}"
            in log,
            f"{name}: missing 'WORLD: load volumes valid' over the full sweep",
        )


def run_server_protocol_scenario(
    server_binary: Path,
    repo_root: Path,
    out_root: Path,
    timeout_seconds: int,
) -> float:
    return run_server_selftest(
        server_binary, repo_root, out_root, timeout_seconds,
        "server_protocol", "--test-protocol", "PROTOCOL_TEST",
    )


def run_server_worldgen_scenario(
    server_binary: Path,
    repo_root: Path,
    out_root: Path,
    timeout_seconds: int,
) -> float:
    return run_server_selftest(
        server_binary, repo_root, out_root, timeout_seconds,
        "server_worldgen", "--test-worldgen", "WORLDGEN_TEST",
    )


def run_server_load_volumes_scenario(
    server_binary: Path,
    repo_root: Path,
    out_root: Path,
    timeout_seconds: int,
) -> float:
    """The chunk load volume check, once per suite instead of at every client exit."""
    return run_server_selftest(
        server_binary, repo_root, out_root, timeout_seconds,
        "server_load_volumes", "--test-load-volumes", "LOAD_VOLUME_TEST",
    )


def add_window_arguments(parser: argparse.ArgumentParser) -> None:
    """--hidden and --monitor, forwarded to Itaoca so a run does not take the
    screen or keyboard focus away from whoever is using the machine."""
    placement = parser.add_mutually_exclusive_group()
    placement.add_argument(
        "--hidden",
        action="store_true",
        help="Run Itaoca with an invisible, unfocused window (screenshots are unaffected).",
    )
    placement.add_argument(
        "--monitor",
        type=int,
        default=None,
        metavar="N",
        help="Open Itaoca's window on monitor N (1-based) without taking keyboard focus.",
    )


def window_flags(args: argparse.Namespace) -> list[str]:
    if args.hidden:
        return ["--hidden"]
    if args.monitor is not None:
        return ["--monitor", str(args.monitor)]
    return []


def run_scenario(
    binary: Path,
    repo_root: Path,
    out_root: Path,
    name: str,
    script_rel: str,
    verifier: Verifier,
    timeout_seconds: int,
    render_distance_arg: int | None,
    gl_tier: int | None = None,
    gl_max: str | None = None,
    window_flags: list[str] | None = None,
    lod_gen: str | None = None,
) -> float:
    out_dir = out_root / name
    if out_dir.exists():
        shutil.rmtree(out_dir)

    script_path = repo_root / script_rel
    cmd = [
        str(binary.resolve()),
        "--script",
        str(script_path.resolve()),
        "--script-out",
        str(out_dir.resolve()),
        "--script-timeout",
        str(timeout_seconds),
        *render_distance_flag(render_distance_arg),
        *(["--gl-tier", str(gl_tier)] if gl_tier is not None else []),
        *(["--gl-max", gl_max] if gl_max is not None else []),
        *(["--lod-gen", lod_gen] if lod_gen is not None else []),
        *(window_flags or []),
    ]

    start = time.monotonic()
    completed = subprocess.run(
        cmd,
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        timeout=timeout_seconds + 30,
        check=False,
    )
    elapsed = time.monotonic() - start

    run_log_path = out_dir / "run.log"
    run_log = run_log_path.read_text(encoding="utf-8") if run_log_path.is_file() else ""

    if completed.returncode != 0:
        sys.stderr.write(f"\n--- {name} stdout ---\n{completed.stdout}\n")
        sys.stderr.write(f"--- {name} stderr ---\n{completed.stderr}\n")
        sys.stderr.write(f"--- {name} run.log ---\n{run_log}\n")
        raise RegressionFailure(
            f"scenario '{name}' exited with code {completed.returncode} (expected 0)"
        )

    require(
        "face visibility self-test passed" in completed.stderr,
        f"{name}: the engine log does not report a passing face visibility self-test",
    )
    require(run_log_path.is_file(), f"{name}: missing {run_log_path}")
    require("OK: " in run_log, f"{name}: run.log did not record an 'OK:' completion line")
    require("exit 0 " in run_log, f"{name}: run.log did not record 'exit 0'")

    verifier(out_dir, run_log, effective_render_distance(render_distance_arg))
    return elapsed


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--binary",
        type=Path,
        default=None,
        help="Path to the compiled Itaoca executable (auto-detected if omitted).",
    )
    parser.add_argument(
        "--out-root",
        type=Path,
        default=repo_root / "automation_out",
        help="Root directory for per-scenario output folders.",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=180,
        help="Per-script timeout in seconds passed to --script-timeout.",
    )
    parser.add_argument(
        "--render-distance",
        type=int,
        default=None,
        help=(
            f"Render distance in [{MIN_RENDER_DISTANCE}, {MAX_RENDER_DISTANCE}] forwarded to Itaoca and "
            f"ItaocaServer. Omit to check the engine default ({DEFAULT_RENDER_DISTANCE})."
        ),
    )
    golden = parser.add_mutually_exclusive_group()
    golden.add_argument(
        "--golden-capture",
        type=Path,
        default=None,
        metavar="DIR",
        help=(
            "Store every scenario's screenshots as the golden suite under DIR/r<render-distance>/, "
            "classifying images that differ between reference runs as unstable."
        ),
    )
    golden.add_argument(
        "--golden",
        type=Path,
        default=None,
        metavar="DIR",
        help="Compare every scenario's screenshots against the golden suite under DIR/r<render-distance>/.",
    )
    parser.add_argument(
        "--golden-runs",
        type=int,
        default=5,
        help="Reference runs per scenario during --golden-capture (at least 2).",
    )
    parser.add_argument(
        "--gl-tier",
        type=int,
        choices=(0, 1, 2),
        default=None,
        help="Render tier cap forwarded to Itaoca as --gl-tier. Omit to let the engine choose.",
    )
    parser.add_argument(
        "--gl-max",
        choices=("3.3", "4.3"),
        default=None,
        help="OpenGL version cap forwarded to Itaoca as --gl-max (applied before --gl-tier).",
    )
    parser.add_argument(
        "--skip",
        action="append",
        choices=[scenario[0] for scenario in SCENARIOS],
        default=[],
        metavar="SCENARIO",
        help=(
            "Scripted scenario to leave out; may be given more than once. --golden and "
            "--golden-capture always leave out lod_edge, which needs the synthetic LOD they turn off."
        ),
    )
    parser.add_argument(
        "--only",
        action="append",
        choices=[scenario[0] for scenario in SCENARIOS],
        default=[],
        metavar="SCENARIO",
        help="Scripted scenario to run, leaving out all others; may be given more than once.",
    )
    parser.add_argument(
        "--skip-server",
        action="store_true",
        help=(
            "Leave out the server self-tests (protocol, worldgen, load volumes), for a caller that "
            "has just run them; headless_server still runs."
        ),
    )
    parser.add_argument(
        "--lod-gen",
        choices=("on", "off"),
        default=None,
        help=(
            "Synthetic LOD terrain, forwarded to Itaoca as --lod-gen. Defaults to off with "
            "--golden/--golden-capture (the golden suites hold only LOD built from real chunks) "
            "and to the engine's default otherwise."
        ),
    )
    add_window_arguments(parser)
    args = parser.parse_args()

    if args.golden_runs < 2:
        parser.error(f"--golden-runs must be at least 2, got {args.golden_runs}")

    if args.render_distance is not None and not (
        MIN_RENDER_DISTANCE <= args.render_distance <= MAX_RENDER_DISTANCE
    ):
        parser.error(
            f"--render-distance must be in [{MIN_RENDER_DISTANCE}, {MAX_RENDER_DISTANCE}], "
            f"got {args.render_distance}"
        )

    try:
        self_check_loader_mirror()
    except RegressionFailure as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1

    try:
        binary = args.binary.resolve() if args.binary else find_default_binary(repo_root)
        server_binary = find_server_binary(binary, repo_root)
    except FileNotFoundError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1

    if not binary.is_file():
        print(f"[FAIL] binary not found: {binary}", file=sys.stderr)
        return 1

    out_root = args.out_root.resolve()
    out_root.mkdir(parents=True, exist_ok=True)

    render_distance = effective_render_distance(args.render_distance)
    lod_gen = args.lod_gen
    if lod_gen is None and (args.golden is not None or args.golden_capture is not None):
        lod_gen = "off"
    skipped_scenarios = dict.fromkeys(args.skip, "--skip")
    if args.golden is not None or args.golden_capture is not None:
        skipped_scenarios.setdefault("lod_edge", "no synthetic LOD in golden runs")
    if args.gl_max == "3.3":
        global lod_available
        lod_available = False
        skipped_scenarios.setdefault("lod_edge", "no LOD at OpenGL 3.3")
    if args.only:
        for scenario in SCENARIOS:
            if scenario[0] not in args.only:
                skipped_scenarios.setdefault(scenario[0], "not in --only")
    print(f"Running regression suite with binary: {binary}")
    print(
        f"Render distance {render_distance} "
        f"({'forwarded' if args.render_distance is not None else 'engine default'}); "
        f"loader mirror self-check passed"
    )
    golden_capture: GoldenCapture | None = None
    golden_compare: GoldenComparison | None = None
    try:
        if args.golden_capture is not None:
            golden_capture = GoldenCapture(
                args.golden_capture.resolve(), render_distance, binary, args.golden_runs
            )
            print(f"Capturing golden suite into {golden_capture.dir} ({args.golden_runs} runs per scenario)")
        elif args.golden is not None:
            golden_compare = GoldenComparison(args.golden.resolve(), render_distance)
            print(f"Comparing against golden suite {golden_compare.dir}")
    except RegressionFailure as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1
    if args.gl_tier is not None:
        print(f"Render tier capped at {args.gl_tier}")
    if args.gl_max is not None:
        print(f"OpenGL version capped at {args.gl_max}")
    if window_flags(args):
        print(f"Window: {' '.join(window_flags(args))}")
    total_start = time.monotonic()

    sys.stdout.write(f"  -> {'headless_server':<16} ({server_binary.name} --ticks 100) ... ")
    sys.stdout.flush()
    try:
        server_elapsed = run_headless_server_scenario(
            server_binary=server_binary,
            repo_root=repo_root,
            out_root=out_root,
            timeout_seconds=args.timeout,
            render_distance_arg=args.render_distance,
        )
        print(f"PASS ({server_elapsed:.2f}s)")
    except Exception as exc:  # noqa: BLE001
        print("FAIL")
        print(f"[FAIL] headless_server: {exc}", file=sys.stderr)
        return 1

    server_selftests = (
        ("server_protocol", "--test-protocol", run_server_protocol_scenario),
        ("server_worldgen", "--test-worldgen", run_server_worldgen_scenario),
        ("server_load_volumes", "--test-load-volumes", run_server_load_volumes_scenario),
    )
    for name, flag, run_selftest in server_selftests:
        sys.stdout.write(f"  -> {name:<16} ({server_binary.name} {flag}) ... ")
        sys.stdout.flush()
        if args.skip_server:
            print("SKIPPED (--skip-server)")
            continue
        try:
            selftest_elapsed = run_selftest(
                server_binary=server_binary,
                repo_root=repo_root,
                out_root=out_root,
                timeout_seconds=args.timeout,
            )
            print(f"PASS ({selftest_elapsed:.2f}s)")
        except Exception as exc:  # noqa: BLE001
            print("FAIL")
            print(f"[FAIL] {name}: {exc}", file=sys.stderr)
            return 1

    for name, script_rel, verifier, min_timeout in SCENARIOS:
        sys.stdout.write(f"  -> {name:<16} ({script_rel}) ... ")
        sys.stdout.flush()
        if name in skipped_scenarios:
            print(f"SKIPPED ({skipped_scenarios[name]})")
            continue
        try:
            elapsed = run_scenario(
                binary=binary,
                repo_root=repo_root,
                out_root=out_root,
                name=name,
                script_rel=script_rel,
                verifier=verifier,
                timeout_seconds=max(args.timeout, min_timeout),
                render_distance_arg=args.render_distance,
                gl_tier=args.gl_tier,
                gl_max=args.gl_max,
                window_flags=window_flags(args),
                lod_gen=lod_gen,
            )
            note = ""
            if golden_capture is not None:
                run_dirs = [out_root / name]
                for run in range(1, args.golden_runs):
                    rerun_root = out_root / "_golden_runs" / f"run{run}"
                    # The engine creates only the leaf output directory.
                    rerun_root.mkdir(parents=True, exist_ok=True)
                    elapsed += run_scenario(
                        binary=binary,
                        repo_root=repo_root,
                        out_root=rerun_root,
                        name=name,
                        script_rel=script_rel,
                        verifier=verifier,
                        timeout_seconds=max(args.timeout, min_timeout),
                        render_distance_arg=args.render_distance,
                        gl_tier=args.gl_tier,
                        gl_max=args.gl_max,
                        window_flags=window_flags(args),
                        lod_gen=lod_gen,
                    )
                    run_dirs.append(rerun_root / name)
                images, variants, unstable = golden_capture.record(name, run_dirs)
                note = f", golden {images} captured, {variants} extra meshing variants, {unstable} unstable"
            elif golden_compare is not None:
                images, matched, fallback = golden_compare.compare(name, out_root / name)
                note = f", golden {images} identical ({matched} by meshing variant, {fallback} fallback)"
            print(f"PASS ({elapsed:.2f}s{note})")
        except Exception as exc:  # noqa: BLE001
            print("FAIL")
            print(f"[FAIL] {name}: {exc}", file=sys.stderr)
            return 1

    if golden_capture is not None:
        manifest_path = golden_capture.write()
        print(f"Golden manifest written to {manifest_path}")

    total_elapsed = time.monotonic() - total_start
    skip_count = len(skipped_scenarios) + (len(server_selftests) if args.skip_server else 0)
    skipped = f", {skip_count} skipped" if skip_count else ""
    # One more than the listed ones: headless_server.
    print(
        f"All {len(SCENARIOS) + len(server_selftests) + 1 - skip_count} regression scenarios passed "
        f"in {total_elapsed:.2f}s{skipped}."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
