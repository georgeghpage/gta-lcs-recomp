#!/usr/bin/env python3
"""Summarize an existing LCS CSV and optional Metal log as JSON. Never starts the game.

    python3 tools/metal_report.py build/phase0/native.csv --log build/run/phase0-native.log --from 10 --to 30

The time filter applies only to CSV rows. Metal log intervals lack a common timestamp.
"""
import argparse
import json
import math
import re
from pathlib import Path

import perf_report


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
        "mean_per_sample": {k: perf_report.mean(rows, k) for k in (
            *perf_report.PHASES, *perf_report.STAGES, "draws", "tex_uploads",
            "tex_decode_us", "tex_create_us", "gs_vu1") if k in rows[0]},
    }
    warnings = perf_report.stage_warnings(rows)
    if warnings:
        result["timing_warnings"] = warnings
        for key in warnings:
            del result["mean_per_sample"][key]
    if "underruns" in rows[0]:
        result["underruns"] = sum(int(r["underruns"]) for r in rows)
    if "host_fps" in rows[0]:
        # An individual game interval can legitimately contain no host frame.
        gap = longest = 0
        for row in rows:
            gap = gap + row["frame_ms"] if row["host_fps"] == 0 else 0
            longest = max(longest, gap)
        result["longest_zero_host_fps_samples_ms"] = longest
    return result


TARGET = re.compile(r"\[gs-hw\] target fbp (\d+): \d+x\d+ PS2 pixels, (\d+)x(\d+) texels .*?, (\d+) samples\)")
METAL = re.compile(r"\[rhi\] metal per frame: (\d+) draws, ([\d.]+) passes, ([\d.]+) suspended, "
                   r"([\d.]+) KB uploaded; ([\d.]+) ms compiling shaders so far")
SPIKE = re.compile(r"\[host-spike\].*? work ([\d.]+) ms \(cpu ([\d.]+)\)")
UPLOAD = re.compile(r"\[upload\] whole (\d+) .*?partial (\d+) .*?skipped (\d+)")
BINDS = re.compile(r"\[upload\] texture binds: .*?, (\d+) looked up \((\d+) found cached\)")
AUDIO = re.compile(r"\[audio\] .*?dropped (\d+)")
CLEARS = re.compile(r"\[rhi\] metal: (\d+) redundant allocation clears avoided in this interval")
BLOCKS = re.compile(r"\[upload\] block lists: (\d+) reused of (\d+) deferred")
RECTS = re.compile(r"\[upload\] pending rectangles: (\d+) reused, (\d+) checked, (\d+) mismatches")
COMPARE = re.compile(r"\[upload\] pending compare \((?:verify|active)\): (\d+) probes, (\d+) matches, (\d+) bytes matched")
VERIFY = re.compile(r"\[upload\] pending compare \(verify\): .*?, (\d+) disagreements")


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
                                    "max_interval_suspensions_per_frame", "max_interval_upload_KiB_per_frame",
                                    "cumulative_library_ms"), m.groups()):
                out[name] = max(out.get(name, 0), float(value))
        m = SPIKE.search(line)
        if m:
            wall, cpu = map(float, m.groups())
            if wall > out.get("largest_host_spike_ms", 0):
                out.update(largest_host_spike_ms=wall, cpu_at_largest_spike_ms=cpu)
        for pattern, names in ((UPLOAD, ("whole_transfers", "partial_transfers", "skipped_transfers")),
                               (BLOCKS, ("block_lists_reused", "block_lists_requested")),
                               (RECTS, ("pending_rects_reused", "pending_rects_checked", "pending_rect_mismatches")),
                               (COMPARE, ("compare_probes", "compare_matches", "compare_matched_bytes")),
                               (VERIFY, ("compare_disagreements",)),
                               (BINDS, ("texture_lookups", "texture_hits")),
                               (AUDIO, ("audio_dropped_frames",)), (CLEARS, ("allocation_clears_avoided",))):
            m = pattern.search(line)
            if m:
                for name, value in zip(names, m.groups()):
                    out[name] = out.get(name, 0) + int(value)
    if targets:
        out["largest_observed_color_target_by_fbp"] = targets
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
        print(json.dumps(result, indent=2, allow_nan=False))
    except (OSError, ValueError, KeyError) as exc:
        parser.error(f"cannot summarize recording ({exc})")


if __name__ == "__main__":
    main()
