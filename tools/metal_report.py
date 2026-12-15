#!/usr/bin/env python3
"""Summarize an existing LCS CSV and optional Metal log as JSON. Never starts the game.

    python3 tools/metal_report.py build/phase0/native.csv --log build/run/phase0-native.log --from 10 --to 30

The time filter applies to CSV samples and traced host-frame starts on the game clock.
Printed interval totals always describe the whole log.
"""
import argparse
import json
import math
import re
from collections import Counter
from pathlib import Path

import perf_report


def distribution(values):
    values = sorted(values)
    result = {"samples": len(values)}
    if values:
        result.update({f"p{q}": perf_report.pct(values, q / 100) for q in (50, 95, 99)})
        result["max"] = values[-1]
    return result


def frame_summary(rows):
    if not rows:
        raise ValueError("no complete samples in range")
    frames = sorted(r["frame_ms"] for r in rows)
    elapsed = math.fsum(frames)
    if elapsed <= 0 or frames[0] < 0 or not math.isfinite(elapsed):
        raise ValueError("invalid frame durations")
    if any(b["t_s"] < a["t_s"] for a, b in zip(rows, rows[1:])):
        raise ValueError("timestamps decreased, check for concatenated runs")
    result = {
        "samples": len(rows), "first_s": rows[0]["t_s"], "last_s": rows[-1]["t_s"],
        "fps": 1000 * len(rows) / elapsed,
        "frame_ms": {f"p{q}": perf_report.pct(frames, q / 100) for q in (50, 95, 99)},
        "max_frame_ms": frames[-1],
        "over_16_67_ms": sum(ms > 16.67 for ms in frames),
        "mean_per_sample": {},
    }
    warnings = perf_report.stage_warnings(rows)
    if warnings:
        result["timing_warnings"] = warnings
    for key in (*perf_report.PHASES, *perf_report.STAGES, "draws", "tex_uploads",
                "tex_decode_us", "tex_create_us", "gs_vu1"):
        values = [r[key] for r in rows if key in r]
        if values and key not in warnings:
            result["mean_per_sample"][key] = math.fsum(values) / len(values)
    timing = {}
    for key in (*perf_report.PHASES, *perf_report.STAGES, "gl_ms", "host_ms", "host_max_ms"):
        values = [r[key] for r in rows if key in r and (not key.startswith(("host_", "gl_")) or r.get("host_fps", 0) > 0)]
        if values and key not in warnings:
            timing[key] = distribution(values)
    if timing:
        result["timing_ms"] = timing
    if "underruns" in rows[0]:
        result["underruns"] = sum(int(r["underruns"]) for r in rows)
    if any("host_fps" in r for r in rows):
        # An individual game interval can legitimately contain no host frame.
        gap = longest = 0
        for row in rows:
            gap = gap + row["frame_ms"] if row.get("host_fps") == 0 else 0
            longest = max(longest, gap)
        result["longest_zero_host_fps_samples_ms"] = longest
    return result


TARGET = re.compile(r"\[gs-hw\] target fbp (\d+): \d+x\d+ PS2 pixels, (\d+)x(\d+) texels .*?, (\d+) samples\)")
METAL = re.compile(r"\[rhi\] metal per frame: (\d+) draws, ([\d.]+) passes, ([\d.]+) suspended, "
                   r"([\d.]+) KB uploaded; ([\d.]+) ms compiling "
                   r"(?:shaders so far|libraries, ([\d.]+) ms creating pipelines so far)")
SPIKE = re.compile(r"\[host-spike\].*? work ([\d.]+) ms \(cpu ([\d.]+)\)")
UPLOAD = re.compile(r"\[upload\] whole (\d+) .*?partial (\d+) .*?skipped (\d+)")
BINDS = re.compile(r"\[upload\] texture binds: .*?, (\d+) looked up \((\d+) found cached\)")
AUDIO = re.compile(r"\[audio\] .*?dropped (\d+)")
CLEARS = re.compile(r"\[rhi\] metal: (\d+) redundant allocation clears avoided in this interval")
RESOLVE_CLEARS = re.compile(r"\[rhi\] metal: (\d+) resolve allocation clears avoided in this interval")
BLOCKS = re.compile(r"\[upload\] block lists: (\d+) reused of (\d+) deferred")
RECTS = re.compile(r"\[upload\] pending rectangles: (\d+) reused, (\d+) checked, (\d+) mismatches")
COMPARE = re.compile(r"\[upload\] pending compare \((?:verify|active)\): (\d+) probes, (\d+) matches, (\d+) bytes matched")
VERIFY = re.compile(r"\[upload\] pending compare \(verify\): .*?, (\d+) disagreements")
PROBED = re.compile(r"\[upload\] pending compare \((?:verify|active)\): .*?, (\d+) bytes probed")
PENDING_SKIP = re.compile(r"\[pending-skip\] would skip (\d+) identical, (\d+) differ")
BINDINGS = re.compile(r"\[metal-bindings\] pipeline=(\d+)/(\d+) vertex=(\d+)/(\d+) constants=(\d+)/(\d+) "
                      r"textures=(\d+)/(\d+) samplers=(\d+)/(\d+)")
SPINS = re.compile(r"\[gs-spin\] (producer|consumer|drain) attempts=(\d+) spin_ready=(\d+) lock_ready=(\d+) sleeps=(\d+)")
TARGET_POOLS = re.compile(r"\[gs-target\] pools color_bytes=(\d+) depth_bytes=(\d+) resolve_bytes=(\d+) spare_bytes=(\d+) "
                          r"spares=(\d+) color_allocations=(\d+) spare_reuses=(\d+) spare_evictions=(\d+)")

TRACE_PREFIX = "[metal-trace] "
HOST_TIMES = ("semaphore_ns", "command_ns", "drawable_ns", "readback_ns", "commit_ns", "library_ns", "pipeline_ns")
HOST_COUNTS = ("buffers", "dropped", "command_failures", "libraries", "pipeline_misses", "pipeline_failures",
               "readbacks", "resolves", "resolve_copies", "suspensions")
HOST_FIELDS = ("id", "start_ns", "game_epoch_ns", "close_ns", "sample_mask", *HOST_COUNTS, *HOST_TIMES)
VIEWS = {"drawable", "offscreen", "no_drawable", "shutdown"}
BUFFER_STATUSES = {"ok", "missing_time", "failed", "no_buffer"}


def read_trace(lines):
    frames, buffers = {}, {}
    malformed = 0
    for line in lines:
        _, prefix, record = line.partition(TRACE_PREFIX)
        if not prefix:
            continue
        try:
            if not line.endswith("\n"):
                raise ValueError("incomplete record")
            kind, *pairs = record.split()
            fields = dict(pair.split("=", 1) for pair in pairs)
            if len(fields) != len(pairs):
                raise ValueError("duplicate field")
            if kind == "frame":
                frame = {key: int(fields[key]) for key in HOST_FIELDS}
                if "resolve_clears_avoided" in fields:
                    frame["resolve_clears_avoided"] = int(fields["resolve_clears_avoided"])
                frame["view"] = fields["view"]
                serial = frame["id"]
                if (serial < 1 or serial in frames or frame["view"] not in VIEWS
                        or any(frame[key] < 0 for key in HOST_FIELDS)
                        or frame["start_ns"] > frame["close_ns"] or frame["dropped"] > frame["buffers"]):
                    raise ValueError("invalid frame record")
                frames[serial] = frame
            elif kind == "buffer":
                serial, ordinal = int(fields["frame"]), int(fields["ordinal"])
                status = fields["status"]
                start, end = float(fields["start"]), float(fields["end"])
                if (min(serial, ordinal) < 1 or ordinal in buffers.get(serial, {})
                        or status not in BUFFER_STATUSES or fields["kind"] not in {"present", "split", "shutdown"}
                        or (status == "ok" and not (math.isfinite(start) and math.isfinite(end) and 0 < start <= end))):
                    raise ValueError("invalid buffer record")
                buffers.setdefault(serial, {})[ordinal] = (status, start, end, fields["kind"])
            else:
                raise ValueError("unknown record kind")
        except (KeyError, ValueError):
            malformed += 1
    return frames, buffers, malformed


def trace_summary(lines, start=None, end=None):
    frames, buffers, malformed = read_trace(lines)
    if not (frames or buffers or malformed):
        return {}
    epochs = {f["game_epoch_ns"] for f in frames.values()} - {0}
    if len(epochs) > 1:
        raise ValueError("multiple game-clock origins in Metal trace")
    selected = []
    for _, frame in sorted(frames.items()):
        if start is not None or end is not None:
            if not frame["game_epoch_ns"]:
                continue
            t = (frame["start_ns"] - frame["game_epoch_ns"]) / 1e9
            if (start is not None and t < start) or (end is not None and t > end):
                continue
        selected.append(frame)

    gpu_ms, gpu_span_ms, host_gaps_ms, host_work_ms, buffer_ms = [], [], [], [], []
    outcomes = Counter()
    for f in selected:
        items = {n: b for n, b in buffers.get(f["id"], {}).items() if n <= f["buffers"]}
        outcomes.update(b[0] for b in items.values())
        outcomes["unreported"] += max(0, f["buffers"] - f["dropped"] - len(items))
        valid = [(a, b) for status, a, b, _ in items.values() if status == "ok"]
        durations = [(b - a) * 1000 for a, b in valid]
        buffer_ms.extend(durations)
        if durations and len(valid) == f["buffers"]:
            gpu_ms.append(math.fsum(durations))
            gpu_span_ms.append((max(b for _, b in valid) - min(a for a, _ in valid)) * 1000)
        if f["start_ns"]:
            host_work_ms.append((f["close_ns"] - f["start_ns"]) / 1e6)
    for a, b in zip(selected, selected[1:]):
        if b["id"] == a["id"] + 1 and 0 < a["start_ns"] <= b["start_ns"]:
            host_gaps_ms.append((b["start_ns"] - a["start_ns"]) / 1e6)
    return {
        "window": {
            "host_frames": len(selected),
            "views": dict(Counter(f["view"] for f in selected)),
            "operations": {key: sum(f[key] for f in selected) for key in HOST_COUNTS},
            "resolve_allocation_clears_avoided": sum(f.get("resolve_clears_avoided", 0) for f in selected),
            "effective_sample_counts": sorted({1 << bit for f in selected for bit in range(f["sample_mask"].bit_length())
                                                if f["sample_mask"] & (1 << bit)}),
            "buffer_outcomes": dict(outcomes),
            "gpu_buffer_ms": distribution(buffer_ms),
            "gpu_frame_sum_ms": distribution(gpu_ms),
            "gpu_frame_span_ms": distribution(gpu_span_ms),
            "host_work_ms": distribution(host_work_ms),
            "host_start_gap_ms": distribution(host_gaps_ms),
            "host_gaps_over_16_67_ms": sum(ms > 16.67 for ms in host_gaps_ms),
            "host_operation_ms": {key.removesuffix("_ns"): distribution(f[key] / 1e6 for f in selected)
                                  for key in HOST_TIMES},
        },
        "whole_trace_integrity": {
            "frames": len(frames),
            "frames_with_game_clock_origin": sum(bool(f["game_epoch_ns"]) for f in frames.values()),
            "buffers_without_frame_record": sum(len(b) for serial, b in buffers.items() if serial not in frames),
            "buffers_outside_declared_range": sum(n > frames[serial]["buffers"] for serial in frames
                                                  for n in buffers.get(serial, {})),
            "malformed_or_duplicate_records": malformed,
        },
    }


def log_summary(lines):
    """Report observed maxima or sums of printed intervals. Missing counters stay absent."""
    out = {}
    targets = {}
    for line in lines:
        m = TARGET.search(line)
        if m:
            fbp, width, height, samples = map(int, m.groups())
            size = width * height * samples * 4  # makeTarget uses RGBA8 for color
            key = str(fbp)
            if key not in targets or size > targets[key]["rgba8_bytes"]:
                targets[key] = dict(width=width, height=height, samples=samples, rgba8_bytes=size)
        m = METAL.search(line)
        if m:
            for name, value in zip(("max_interval_draws_per_frame", "max_interval_passes_per_frame",
                                    "max_interval_suspensions_per_frame", "max_interval_upload_KiB_per_frame"), m.groups()[:4]):
                out[name] = max(out.get(name, 0), float(value))
            library_or_combined, pipeline = m.groups()[4:]
            name = "cumulative_library_ms" if pipeline is not None else "legacy_combined_library_pipeline_ms"
            out[name] = max(out.get(name, 0), float(library_or_combined))
            if pipeline is not None:
                out["cumulative_pipeline_ms"] = max(out.get("cumulative_pipeline_ms", 0), float(pipeline))
        m = SPIKE.search(line)
        if m:
            wall, cpu = map(float, m.groups())
            if wall > out.get("largest_host_spike_ms", 0):
                out.update(largest_host_spike_ms=wall, cpu_at_largest_spike_ms=cpu)
        m = TARGET_POOLS.search(line)
        if m:
            pools = out.setdefault("target_pools", {})
            peak = pools.setdefault("peak_snapshot", {})
            totals = pools.setdefault("interval_totals", {})
            for name, value in zip(("color_bytes", "depth_bytes", "resolve_bytes", "spare_bytes", "spares"), m.groups()[:5]):
                peak[name] = max(peak.get(name, 0), int(value))
            for name, value in zip(("color_allocations", "spare_reuses", "spare_evictions"), m.groups()[5:]):
                totals[name] = totals.get(name, 0) + int(value)
            pools["snapshots"] = pools.get("snapshots", 0) + 1
        m = BINDINGS.search(line)
        if m:
            counts = out.setdefault("metal_bindings", {})
            pairs = zip(m.groups()[::2], m.groups()[1::2])
            for name, (identical, requested) in zip(("pipeline", "vertex", "constants", "textures", "samplers"), pairs):
                binding = counts.setdefault(name, dict(identical=0, requested=0))
                binding["identical"] += int(identical)
                binding["requested"] += int(requested)
        m = PENDING_SKIP.search(line)
        if m:
            for name, value in zip(("pending_skip_identical", "pending_skip_differ"), m.groups()):
                out[name] = max(out.get(name, 0), int(value))
        m = SPINS.search(line)
        if m:
            role, *values = m.groups()
            counts = out.setdefault("gs_spins", {}).setdefault(role, {})
            for name, value in zip(("attempts", "spin_ready", "lock_ready", "sleeps"), values):
                counts[name] = counts.get(name, 0) + int(value)
        for pattern, names in ((UPLOAD, ("whole_transfers", "partial_transfers", "skipped_transfers")),
                               (BLOCKS, ("block_lists_reused", "block_lists_requested")),
                               (RECTS, ("pending_rects_reused", "pending_rects_checked", "pending_rect_mismatches")),
                               (COMPARE, ("compare_probes", "compare_matches", "compare_matched_bytes")),
                               (VERIFY, ("compare_disagreements",)),
                               (PROBED, ("compare_bytes_probed",)),
                               (BINDS, ("texture_lookups", "texture_hits")),
                               (AUDIO, ("audio_dropped_frames",)), (CLEARS, ("allocation_clears_avoided",)),
                               (RESOLVE_CLEARS, ("resolve_allocation_clears_avoided",))):
            m = pattern.search(line)
            if m:
                for name, value in zip(names, m.groups()):
                    out[name] = out.get(name, 0) + int(value)
    if targets:
        out["largest_observed_color_target_by_fbp"] = targets
    if "compare_probes" in out:
        out["compare_failed_probes"] = out["compare_probes"] - out["compare_matches"]
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("csv", type=Path)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--from", dest="start", type=float)
    parser.add_argument("--to", dest="end", type=float)
    args = parser.parse_args()
    try:
        rows = perf_report.load(args.csv, args.start, args.end)
        result = {"csv_window": frame_summary(rows)}
        if args.log:
            with args.log.open(encoding="utf-8", errors="replace") as log:
                result["whole_log_only"] = log_summary(log)
                log.seek(0)
                trace = trace_summary(log, args.start, args.end)
                if trace:
                    result["metal_trace"] = trace
        print(json.dumps(result, indent=2, allow_nan=False))
    except (OSError, ValueError, KeyError) as exc:
        parser.error(f"cannot summarize recording ({exc})")


if __name__ == "__main__":
    main()
