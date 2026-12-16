#!/usr/bin/env python3
"""Summarize an existing LCS CSV and optional Metal log as JSON. Never starts the game.

    python3 tools/metal_report.py build/phase0/native.csv --log build/run/phase0-native.log --from 10 --to 30

The time filter applies to CSV samples, Metal summary samples and traced host starts on the game clock.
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
        "over_20_ms": sum(ms > 20 for ms in frames),
        "over_33_33_ms": sum(ms > 33.33 for ms in frames),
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
                      r"textures=(\d+)/(\d+) samplers=(\d+)/(\d+)"
                      r"(?: scissor=(\d+)/(\d+) skipped=(\d+) cpu_ns=(\d+))?")
SPINS = re.compile(r"\[gs-spin\] (producer|consumer|drain) attempts=(\d+) spin_ready=(\d+) lock_ready=(\d+) sleeps=(\d+)")
TARGET_POOLS = re.compile(r"\[gs-target\] pools color_bytes=(\d+) depth_bytes=(\d+) resolve_bytes=(\d+) spare_bytes=(\d+) "
                          r"spares=(\d+) color_allocations=(\d+) spare_reuses=(\d+) spare_evictions=(\d+)")
TARGET_EFFECTS = re.compile(r"\[gs-target\] effects seconds=(\d+\.\d+) history_copies=(\d+) history_largest=(\d+)x(\d+) "
                            r"history_copy_bytes=(\d+) frame_copy_bytes=(\d+) history_retained_bytes=(\d+) "
                            r"trails_surface_bytes=(\d+) trails_writeback_bytes=(\d+)(?:\r?\n)?$")
METAL_RINGS = re.compile(r"\[rhi\] metal rings retained_bytes=(\d+) idle_oversize_bytes=(\d+) peak_frame_used_bytes=(\d+) "
                         r"allocations=(\d+) allocated_bytes=(\d+)(?:\r?\n)?$")
DIRECT_STREAM = re.compile(r"\[rhi\] metal direct stream: shadow_bytes_avoided=(\d+)")
LAYOUT = re.compile(r"\[upload-layout\] builds=(\d+) hits=(\d+) evictions=(\d+) bytes=(\d+) total_us=(\d+) "
                    r"build_us=(\d+) verified=(\d+) mismatches=(\d+) jobs=(\d+)")
TEXTURE_JOBS = re.compile(r"\[texture-jobs\] inline=(\d+) waits=(\d+) wait_us=(\d+) retries=(\d+)")
TEXTURE_CACHE = re.compile(r"\[texture-cache\] textures=(\d+) nominal_bytes=(\d+) evictions=(\d+) recent_recreates=(\d+)")
BATCH = re.compile(r"\[native-batch\] stage=(record|execute) world=(\d+) other=(\d+) runs=(\d+) longest=(\d+) "
                   r"possible_saved=(\d+) same_mesh=(\d+) different_mesh=(\d+) barrier=(\d+) kind=(\d+) "
                   r"ineligible=(\d+) state=(\d+) transform=(\d+)")

TRACE_PREFIX = "[metal-trace] "
HOST_TIMES = ("semaphore_ns", "command_ns", "drawable_ns", "readback_ns", "commit_ns", "library_ns", "pipeline_ns")
HOST_COUNTS = ("buffers", "dropped", "command_failures", "libraries", "pipeline_misses", "pipeline_failures",
               "readbacks", "resolves", "resolve_copies", "suspensions")
HOST_FIELDS = ("id", "start_ns", "game_epoch_ns", "close_ns", "sample_mask", *HOST_COUNTS, *HOST_TIMES)
VIEWS = {"drawable", "offscreen", "no_drawable", "shutdown"}
BUFFER_STATUSES = {"ok", "missing_time", "failed", "no_buffer"}

SUMMARY_PREFIX = "[metal-summary] "
THERMAL_STATES = ("nominal", "fair", "serious", "critical")
THERMAL_EVENT = re.compile(r"\[metal-thermal\] state=(nominal|fair|serious|critical) policy=(nominal|fair|serious|critical) "
                           r"now_ns=(\d+) game_epoch_ns=(\d+)")
SUMMARY_GS = re.compile(r"gs scale=(\d+) native=([01]) msaa_requested=([1248]) anisotropy=(\d+) trails_blur=([01])")
SUMMARY_SAMPLE = re.compile(
    r"sample now_ns=(\d+) game_epoch_ns=(\d+) thermal=(nominal|fair|serious|critical|unknown) cpu_ns=(\d+|-1) "
    r"allocated_bytes=(\d+) recommended_bytes=(\d+) view=(drawable|no_drawable|offscreen) surface=(\d+)x(\d+) "
    r"vsync=([01]|-1) sample_mask=(\d+)(?: low_power=([01]) policy=(off|nominal|fair|serious|critical))?")


def metal_summary(lines, start=None, end=None):
    gs_settings, samples, transitions, policies = [], [], [], []
    policy_events = []
    malformed = resets = cpu_resets = 0
    last = None
    for line in lines:
        event = THERMAL_EVENT.search(line)
        if event:
            state, policy = event.groups()[:2]
            now, epoch = map(int, event.groups()[2:])
            t = (now - epoch) / 1e9 if epoch else None
            if ((start is None and end is None) or
                    (t is not None and (start is None or t >= start) and (end is None or t <= end))):
                policy_events.append(dict(t_s=t, thermal=state, policy=policy))
            continue
        _, prefix, record = line.partition(SUMMARY_PREFIX)
        if not prefix:
            continue
        if line.endswith("\n"):
            gs = SUMMARY_GS.fullmatch(record.rstrip())
            if gs:
                scale, native, msaa, aniso, blur = map(int, gs.groups())
                gs_settings.append(dict(scale=scale, native=bool(native), msaa_requested=msaa, anisotropy=aniso,
                                        trails_blur=bool(blur)))
                continue
            match = SUMMARY_SAMPLE.fullmatch(record.rstrip())
        else:
            match = None
        if not match:
            malformed += 1
            last = None
            continue

        now, epoch, thermal, cpu, allocated, recommended, view, width, height, vsync, mask, low_power, policy = match.groups()
        now, epoch, cpu, allocated, recommended, width, height, vsync, mask = map(
            int, (now, epoch, cpu, allocated, recommended, width, height, vsync, mask))
        if now <= 0 or epoch > now or mask > 15:
            malformed += 1
            last = None
            continue

        t = (now - epoch) / 1e9 if epoch else None
        selected = ((start is None and end is None) or
                    (t is not None and (start is None or t >= start) and (end is None or t <= end)))
        state = None if thermal == "unknown" else thermal
        cpu_rate = None
        if last:
            prev_now, prev_epoch, prev_state, prev_cpu, prev_selected = last
            if now <= prev_now or (prev_epoch and epoch != prev_epoch):
                resets += 1
            elif selected and prev_selected:
                if state and prev_state and state != prev_state:
                    transitions.append(dict(t_s=t, previous=prev_state, current=state))
                if prev_cpu >= 0 and cpu >= 0:
                    if cpu < prev_cpu:
                        cpu_resets += 1
                    else:
                        cpu_rate = (cpu - prev_cpu) / (now - prev_now)
        last = now, epoch, state, cpu, selected
        if selected:
            samples.append(dict(t_s=t, thermal=state, cpu_s_per_wall_s=cpu_rate, allocated_bytes=allocated,
                                recommended_bytes=recommended or None, view=view, surface=[width, height] if width and height else None,
                                vsync=bool(vsync) if vsync >= 0 else None,
                                render_samples=[n for n in (1, 2, 4, 8) if mask & n] or None))
            if low_power is not None:
                samples[-1].update(low_power=bool(int(low_power)), thermal_policy=policy)
                if not policies or policies[-1]["policy"] != policy:
                    policies.append(dict(t_s=t, policy=policy))

    return {
        "gs_settings": gs_settings,
        "window": {
            "samples": samples,
            "thermal_transitions": transitions,
            "thermal_policy_samples": policies,
            "thermal_policy_events": policy_events,
            "peak_sampled_thermal": max((s["thermal"] for s in samples if s["thermal"]), key=THERMAL_STATES.index, default=None),
            "peak_sampled_allocated_bytes": max((s["allocated_bytes"] for s in samples), default=None),
            "peak_sampled_recommended_bytes": max((s["recommended_bytes"] for s in samples if s["recommended_bytes"]), default=None),
            "peak_cpu_s_per_wall_s": max((s["cpu_s_per_wall_s"] for s in samples if s["cpu_s_per_wall_s"] is not None), default=None),
            "cpu_counter_resets": cpu_resets,
        },
        "whole_summary_integrity": {"clock_resets": resets, "malformed_records": malformed},
    }


def read_trace(lines):
    frames, buffers, presentations = {}, {}, {}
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
                if "presentation" in fields:
                    frame.update(presentation=fields["presentation"], content=int(fields["content"]),
                                 metal_draws=int(fields["metal_draws"]), semaphore_from=fields["semaphore_from"])
                    if (frame["presentation"] not in {"requested", "queue_full", "not_requested"}
                            or (frame["presentation"] != "not_requested" and frame["view"] != "drawable")
                            or min(frame["content"], frame["metal_draws"]) < 0
                            or frame["semaphore_from"] not in {"none", "begin", "upload", "window", "other"}):
                        raise ValueError("invalid presentation fields")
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
            elif kind == "presented":
                serial, time = int(fields["frame"]), float(fields["time"])
                if serial < 1 or serial in presentations or not math.isfinite(time) or (time < 0 and time != -1):
                    raise ValueError("invalid drawable callback")
                presentations[serial] = time
            else:
                raise ValueError("unknown record kind")
        except (KeyError, ValueError):
            malformed += 1
    return frames, buffers, presentations, malformed


def presentation_summary(frames, callbacks):
    outcomes = Counter()
    displayed = []
    for frame in frames:
        if frame["presentation"] != "requested":
            outcomes[frame["view"] if frame["presentation"] == "not_requested" else "queue_full"] += 1
            continue
        t = callbacks.get(frame["id"])
        if t is None:
            outcomes["missing_callback"] += 1
        elif t == 0:
            outcomes["zero_time"] += 1
        elif t < 0:
            outcomes["invalid_time"] += 1
        else:
            outcomes["displayed"] += 1
            displayed.append((t, frame["id"], frame["content"], frame["metal_draws"]))
    displayed.sort()
    gaps = [(b[0] - a[0]) * 1000 for a, b in zip(displayed, displayed[1:])]
    return dict(outcomes=outcomes,
                repeated_content=sum(a[2] != 0 and a[2] == b[2] for a, b in zip(displayed, displayed[1:])),
                content_unknown=sum(f[2] == 0 for f in displayed),
                draws_per_displayed_frame=distribution(f[3] for f in displayed),
                interval_ms=distribution(gaps), intervals_over_20_ms=sum(ms > 20 for ms in gaps),
                intervals_over_33_33_ms=sum(ms > 33.33 for ms in gaps))


def trace_summary(lines, start=None, end=None):
    frames, buffers, presentations, malformed = read_trace(lines)
    if not (frames or buffers or presentations or malformed):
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
    result = {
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
    with_presentations = [f for f in selected if "presentation" in f]
    if with_presentations:
        result["window"]["presentation"] = presentation_summary(with_presentations, presentations)
        result["window"]["semaphore_wait_ms_by_stage"] = {
            stage: distribution(f["semaphore_ns"] / 1e6 for f in with_presentations if f["semaphore_from"] == stage)
            for stage in sorted({f["semaphore_from"] for f in with_presentations} - {"none"})}
        result["whole_trace_integrity"]["unexpected_drawable_callbacks"] = sum(
            frames.get(serial, {}).get("presentation") != "requested" for serial in presentations)
    return result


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
        m = TARGET_EFFECTS.search(line)
        if m:
            seconds = float(m[1])
            copies, width, height, history, visible, retained, trails, writeback = map(int, m.groups()[1:])
            effects = out.setdefault("target_effects", {})
            for name, value in (("reported_s", seconds), ("history_copies", copies), ("history_copy_bytes", history),
                                ("frame_copy_bytes", visible), ("trails_writeback_bytes", writeback)):
                effects[name] = effects.get(name, 0) + value
            for name, value in (("peak_history_retained_bytes", retained), ("peak_trails_surface_bytes", trails)):
                effects[name] = max(effects.get(name, 0), value)
            old_width, old_height = effects.get("largest_history_copy", (0, 0))
            if width * height > old_width * old_height:
                effects["largest_history_copy"] = [width, height]
        m = METAL_RINGS.search(line)
        if m:
            rings = out.setdefault("metal_upload_rings", {})
            for name, value in zip(("peak_retained_bytes", "peak_idle_oversize_bytes", "peak_frame_used_bytes"), m.groups()[:3]):
                rings[name] = max(rings.get(name, 0), int(value))
            for name, value in zip(("allocation_count", "allocated_bytes"), m.groups()[3:]):
                rings[name] = rings.get(name, 0) + int(value)
        m = BINDINGS.search(line)
        if m:
            counts = out.setdefault("metal_bindings", {})
            pairs = zip(m.groups()[:12:2], m.groups()[1:12:2])
            for name, (identical, requested) in zip(("pipeline", "vertex", "constants", "textures", "samplers", "scissor"), pairs):
                if identical is None:
                    continue
                binding = counts.setdefault(name, dict(identical=0, requested=0))
                binding["identical"] += int(identical)
                binding["requested"] += int(requested)
            if m[13] is not None:
                counts["skipped_metal_calls"] = counts.get("skipped_metal_calls", 0) + int(m[13])
                counts["prepare_draw_cpu_ns"] = counts.get("prepare_draw_cpu_ns", 0) + int(m[14])
        m = LAYOUT.search(line)
        if m:
            stats = out.setdefault("upload_layouts", {})
            names = ("builds", "hits", "evictions", "peak_bytes", "total_us", "build_us", "verified", "mismatches", "jobs")
            for name, value in zip(names, map(int, m.groups())):
                stats[name] = max(stats.get(name, 0), value) if name == "peak_bytes" else stats.get(name, 0) + value
        m = TEXTURE_JOBS.search(line)
        if m:
            stats = out.setdefault("texture_jobs", {})
            for name, value in zip(("inline", "waits", "wait_us", "retries"), map(int, m.groups())):
                stats[name] = stats.get(name, 0) + value
        m = TEXTURE_CACHE.search(line)
        if m:
            stats = out.setdefault("texture_cache", {})
            count, size, evictions, recreates = map(int, m.groups())
            stats["peak_textures"] = max(stats.get("peak_textures", 0), count)
            stats["peak_nominal_bytes"] = max(stats.get("peak_nominal_bytes", 0), size)
            stats["evictions"] = stats.get("evictions", 0) + evictions
            stats["recent_recreates"] = stats.get("recent_recreates", 0) + recreates
        m = BATCH.search(line)
        if m:
            stats = out.setdefault("native_batch", {}).setdefault(m[1], {})
            names = ("world", "other", "runs", "longest", "possible_saved", "same_mesh", "different_mesh",
                     "barrier", "kind", "ineligible", "state", "transform")
            for name, value in zip(names, map(int, m.groups()[1:])):
                stats[name] = max(stats.get(name, 0), value) if name == "longest" else stats.get(name, 0) + value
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
                               (RESOLVE_CLEARS, ("resolve_allocation_clears_avoided",)),
                               (DIRECT_STREAM, ("shadow_bytes_avoided",))):
            m = pattern.search(line)
            if m:
                for name, value in zip(names, m.groups()):
                    out[name] = out.get(name, 0) + int(value)
    if targets:
        out["largest_observed_color_target_by_fbp"] = targets
    if "compare_probes" in out:
        out["compare_failed_probes"] = out["compare_probes"] - out["compare_matches"]
    effects = out.get("target_effects")
    if effects and effects["reported_s"] > 0:
        for field in ("history_copy_bytes", "frame_copy_bytes", "trails_writeback_bytes"):
            effects[f"{field}_per_s"] = effects[field] / effects["reported_s"]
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
                log.seek(0)
                result["metal_summary"] = metal_summary(log, args.start, args.end)
        print(json.dumps(result, indent=2, allow_nan=False))
    except (OSError, ValueError, KeyError) as exc:
        parser.error(f"cannot summarize recording ({exc})")


if __name__ == "__main__":
    main()
