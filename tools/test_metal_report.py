"""Small in-memory checks for the offline Metal report. No game or disc required."""
import unittest
from io import StringIO
from unittest.mock import patch

import perf_report
from metal_report import HOST_COUNTS, HOST_TIMES, frame_summary, log_summary, metal_summary, trace_summary


def host_frame(serial, start_ns, **extra):
    values = dict.fromkeys((*HOST_COUNTS, *HOST_TIMES), 0)
    values.update(id=serial, start_ns=start_ns, close_ns=start_ns + 5000000, game_epoch_ns=1000000000,
                  view="drawable", sample_mask=5, buffers=1)
    values.update(extra)
    return "[metal-trace] frame " + " ".join(f"{key}={value}" for key, value in values.items()) + "\n"


def buffer(serial, ordinal=1, status="ok", start=20.0, end=20.002, kind="present"):
    return (f"[metal-trace] buffer frame={serial} ordinal={ordinal} kind={kind} status={status} "
            f"start={start} end={end}\n")


def summary_sample(now_s, **extra):
    values = dict(now_ns=now_s * 10**9, game_epoch_ns=10**9, thermal="nominal", cpu_ns=now_s * 10**9,
                  allocated_bytes=250, recommended_bytes=500, view="drawable", surface="1920x1080", vsync=1, sample_mask=1)
    values.update(extra)
    return "[metal-summary] sample " + " ".join(f"{key}={value}" for key, value in values.items()) + "\n"


class MetalReportTest(unittest.TestCase):
    def test_frame_intervals(self):
        rows = [dict(t_s=i, frame_ms=ms, host_fps=fps, underruns=1, worker_ms=i)
                for i, (ms, fps) in enumerate([(5, 60), (20, 0), (15, 0), (10, 60)])]
        result = frame_summary(rows)
        self.assertEqual(result["fps"], 80)
        self.assertEqual(result["frame_ms"], dict(p50=15, p95=20, p99=20))
        self.assertEqual(result["longest_zero_host_fps_samples_ms"], 35)
        self.assertEqual(result["underruns"], 4)
        self.assertEqual(result["mean_per_sample"], dict(worker_ms=1.5))

    def test_batch_includes_time_before_recording(self):
        rows = [dict(t_s=130, frame_ms=16.7, gs_ms=0, worker_ms=16),
                dict(t_s=131, frame_ms=16.7, gs_ms=123026.328, worker_ms=17)]
        result = frame_summary(rows)
        self.assertIn("123026.328", result["timing_warnings"]["gs_ms"])
        self.assertEqual(result["mean_per_sample"], dict(worker_ms=16.5))
        self.assertEqual(result["samples"], 2)

    def test_cross_frame_batch_and_queues(self):
        rows = [dict(t_s=i, frame_ms=16, gs_ms=32 * i, worker_gs_wait_ms=6, frame_queue_ms=10)
                for i in range(2)]
        result = frame_summary(rows)
        self.assertNotIn("timing_warnings", result)
        self.assertEqual(result["mean_per_sample"], dict(gs_ms=16, worker_gs_wait_ms=6, frame_queue_ms=10))

    def test_invalid_window(self):
        for rows in ([], [dict(frame_ms=0)], [dict(frame_ms=-1)],
                     [dict(frame_ms=1, t_s=2), dict(frame_ms=1, t_s=1)]):
            with self.assertRaises(ValueError):
                frame_summary(rows)

    def test_old_csv_with_partial_tail(self):
        csv = StringIO("t_s,frame_ms,vblanks,host_fps,gl_ms\n1,16.667,1,60,2.6\n2,16.667,1,0,0.0\n3,16.667,1,60,2")
        with patch("builtins.open", return_value=csv):
            result = frame_summary(perf_report.load("old.csv", None, None))
        self.assertEqual(result["samples"], 2)
        self.assertEqual(result["timing_ms"]["gl_ms"]["samples"], 1)
        self.assertEqual(result["longest_zero_host_fps_samples_ms"], 16.667)

    def test_complete_split_frame_out_of_order(self):
        summary = trace_summary([
            buffer(2), buffer(1, 2, start=20.004, end=20.007),
            host_frame(1, 2000000000, buffers=2, resolve_clears_avoided=1), host_frame(2, 2020000000, view="offscreen"),
            buffer(1, 1, kind="split"),
        ])["window"]
        self.assertEqual(summary["views"], dict(drawable=1, offscreen=1))
        self.assertEqual(summary["effective_sample_counts"], [1, 4])
        self.assertEqual(summary["gpu_frame_sum_ms"]["samples"], 2)
        self.assertAlmostEqual(summary["gpu_frame_sum_ms"]["max"], 5.0)
        self.assertAlmostEqual(summary["gpu_frame_span_ms"]["max"], 7.0)
        self.assertEqual(summary["host_gaps_over_16_67_ms"], 1)
        self.assertEqual(summary["resolve_allocation_clears_avoided"], 1)

    def test_displayed_callbacks_and_coverage(self):
        common = dict(presentation="requested", content=4, metal_draws=100, semaphore_from="upload", semaphore_ns=900000)
        lines = [host_frame(i, 2000000000 + i * 16_000_000, **common) for i in range(1, 6)]
        lines.extend([
            host_frame(6, 2100000000, **(common | dict(presentation="queue_full"))),
            host_frame(7, 2120000000, **(common | dict(view="offscreen", presentation="not_requested"))),
            "[metal-trace] presented frame=4 time=20.050\n",
            "[metal-trace] presented frame=1 time=20.000\n",
            "[metal-trace] presented frame=2 time=0.000\n",
            "[metal-trace] presented frame=5 time=-1.000\n",
            "[metal-trace] presented frame=7 time=20.060\n",
            "[metal-trace] presented frame=4 time=20.051\n",
        ])
        report = trace_summary(lines)
        present = report["window"]["presentation"]
        self.assertEqual(present["outcomes"], dict(displayed=2, zero_time=1, invalid_time=1,
                                                  missing_callback=1, queue_full=1, offscreen=1))
        self.assertEqual(present["repeated_content"], 1)
        self.assertEqual(present["intervals_over_33_33_ms"], 1)
        self.assertEqual(present["draws_per_displayed_frame"]["p50"], 100)
        self.assertEqual(report["window"]["semaphore_wait_ms_by_stage"]["upload"]["samples"], 7)
        self.assertEqual(report["whole_trace_integrity"]["unexpected_drawable_callbacks"], 1)
        self.assertEqual(report["whole_trace_integrity"]["malformed_or_duplicate_records"], 1)
        self.assertNotIn("presentation", trace_summary([host_frame(1, 2000000000)])["window"])

    def test_power_and_fallback_samples(self):
        report = metal_summary([summary_sample(1), summary_sample(6, low_power=1, policy="serious"),
                                summary_sample(11, low_power=0, policy="fair"),
                                "[metal-thermal] state=critical policy=critical now_ns=3000000000 game_epoch_ns=1000000000\n"])["window"]
        self.assertNotIn("low_power", report["samples"][0])
        self.assertTrue(report["samples"][1]["low_power"])
        self.assertFalse(report["samples"][2]["low_power"])
        self.assertEqual(report["thermal_policy_samples"], [dict(t_s=5.0, policy="serious"), dict(t_s=10.0, policy="fair")])
        self.assertEqual(report["thermal_policy_events"], [dict(t_s=2.0, thermal="critical", policy="critical")])

    def test_short_truncated_trace_keeps_unknown_gpu_times_visible(self):
        report = trace_summary([
            host_frame(1, 2000000000, buffers=6, dropped=1), buffer(1, 2, status="missing_time"),
            buffer(1, 3, status="failed"), buffer(1, 4, status="no_buffer"), buffer(1, 5), buffer(2, kind="split"),
            "[metal-trace] frame id=2",
        ])
        result = report["window"]
        self.assertEqual(result["gpu_frame_sum_ms"]["samples"], 0)
        self.assertEqual(result["gpu_buffer_ms"]["samples"], 1)
        self.assertEqual(result["buffer_outcomes"], dict(ok=1, failed=1, missing_time=1, no_buffer=1, unreported=1))
        self.assertEqual(result["operations"]["dropped"], 1)
        self.assertEqual(report["whole_trace_integrity"]["buffers_without_frame_record"], 1)
        self.assertEqual(report["whole_trace_integrity"]["malformed_or_duplicate_records"], 1)

    def test_host_window_uses_host_start_and_game_epoch(self):
        lines = [host_frame(1, 900000000, game_epoch_ns=0), host_frame(2, 2000000000),
                 host_frame(3, 13000000000), buffer(3), buffer(2)]
        whole = trace_summary(lines)
        self.assertEqual(whole["window"]["host_start_gap_ms"]["max"], 11000)
        window = trace_summary(lines, 1, 2)
        self.assertEqual(window["window"]["host_frames"], 1)
        self.assertEqual(window["window"]["gpu_buffer_ms"]["samples"], 1)
        self.assertEqual(window["window"]["host_start_gap_ms"]["samples"], 0)
        self.assertEqual(window["whole_trace_integrity"]["frames"], 3)

    def test_metal_summary_window_and_observed_peaks(self):
        lines = [
            "[metal-summary] gs scale=2 native=0 msaa_requested=4 anisotropy=0 trails_blur=1\n",
            summary_sample(1, game_epoch_ns=0, allocated_bytes=900),
            summary_sample(6), summary_sample(11, thermal="fair", allocated_bytes=350, cpu_ns=16 * 10**9, sample_mask=3),
            summary_sample(16, thermal="serious", allocated_bytes=800),
        ]
        report = metal_summary(lines, 5, 10)
        self.assertEqual(report["gs_settings"], [dict(scale=2, native=False, msaa_requested=4, anisotropy=0, trails_blur=True)])
        window = report["window"]
        first, second = window["samples"]
        self.assertIsNone(first["cpu_s_per_wall_s"])
        self.assertEqual(second["cpu_s_per_wall_s"], 2)
        self.assertEqual(second["surface"], [1920, 1080])
        self.assertEqual(second["render_samples"], [1, 2])
        self.assertEqual(window["thermal_transitions"], [dict(t_s=10, previous="nominal", current="fair")])
        self.assertEqual(window["peak_sampled_thermal"], "fair")
        self.assertEqual(window["peak_sampled_allocated_bytes"], 350)
        self.assertEqual(window["peak_sampled_recommended_bytes"], 500)

    def test_metal_summary_unknowns_resets_and_truncated_tail(self):
        report = metal_summary([
            summary_sample(1, thermal="unknown", game_epoch_ns=0, cpu_ns=-1, recommended_bytes=0,
                           view="no_drawable", surface="0x0", sample_mask=0, vsync=-1),
            summary_sample(6), summary_sample(11, cpu_ns=2), summary_sample(16, cpu_ns=5 * 10**9),
            summary_sample(21, game_epoch_ns=2 * 10**9, thermal="fair"),
            summary_sample(4, game_epoch_ns=3 * 10**9, thermal="critical"),
            summary_sample(9).rstrip("\n"),
        ])
        window = report["window"]
        for key in ("t_s", "thermal", "cpu_s_per_wall_s", "recommended_bytes", "surface", "render_samples", "vsync"):
            self.assertIsNone(window["samples"][0][key])
        self.assertEqual(len(window["samples"]), 6)
        self.assertEqual(window["cpu_counter_resets"], 1)
        self.assertEqual(window["thermal_transitions"], [])
        self.assertEqual(window["peak_sampled_thermal"], "critical")
        self.assertEqual(report["whole_summary_integrity"], dict(clock_resets=2, malformed_records=1))
        missing = metal_summary([])["window"]
        self.assertEqual(missing["samples"], [])
        self.assertIsNone(missing["peak_sampled_thermal"])
        self.assertIsNone(missing["peak_cpu_s_per_wall_s"])

    def test_target_peak_includes_samples_without_summing_snapshots(self):
        result = log_summary([
            "[gs-hw] target fbp 0: 640x448 PS2 pixels, 640x448 texels (scale 1.00 x 1.00, 4 samples)",
            "[gs-hw] target fbp 0: 640x448 PS2 pixels, 960x672 texels (scale 1.50 x 1.50, 1 samples)",
        ])
        peak = result["largest_observed_color_target_by_fbp"]["0"]
        self.assertEqual(peak["rgba8_bytes"], 640 * 448 * 16)
        self.assertNotIn("audio_dropped_frames", result)
        self.assertNotIn("allocation_clears_avoided", result)

    def test_pending_rectangles_distinguish_reuse_from_verification(self):
        result = log_summary([
            "[upload] pending rectangles: 8 reused, 0 checked, 0 mismatches",
            "[upload] pending rectangles: 0 reused, 7 checked, 1 mismatches",
            "[upload] pending rectangles: 0 reused, 6 checked, 0 mismatches",
        ])
        self.assertEqual(result, dict(pending_rects_reused=8, pending_rects_checked=13, pending_rect_mismatches=1))

    def test_target_pool_snapshots_and_churn(self):
        result = log_summary([
            "[gs-target] pools color_bytes=32 depth_bytes=64 resolve_bytes=8 spare_bytes=0 spares=0 "
            "color_allocations=2 spare_reuses=0 spare_evictions=0",
            "[gs-target] pools color_bytes=16 depth_bytes=128 resolve_bytes=0 spare_bytes=32 spares=2 "
            "color_allocations=1 spare_reuses=4 spare_evictions=3",
        ])["target_pools"]
        self.assertEqual(result["snapshots"], 2)
        self.assertEqual(result["peak_snapshot"], dict(color_bytes=32, depth_bytes=128, resolve_bytes=8, spare_bytes=32, spares=2))
        self.assertEqual(result["interval_totals"], dict(color_allocations=3, spare_reuses=4, spare_evictions=3))

    def test_effect_payload_rates_and_ring_churn(self):
        result = log_summary([
            "[gs-target] effects seconds=5.000000 history_copies=2 history_largest=20x10 history_copy_bytes=1600 "
            "frame_copy_bytes=320 history_retained_bytes=1600 trails_surface_bytes=100 trails_writeback_bytes=120\n",
            "[gs-target] effects seconds=5.000000 history_copies=1 history_largest=10x10 history_copy_bytes=400 "
            "frame_copy_bytes=160 history_retained_bytes=400 trails_surface_bytes=200 trails_writeback_bytes=240\n",
            "[rhi] metal rings retained_bytes=100 idle_oversize_bytes=50 peak_frame_used_bytes=20 allocations=2 allocated_bytes=100\n",
            "[rhi] metal rings retained_bytes=180 idle_oversize_bytes=0 peak_frame_used_bytes=130 allocations=1 allocated_bytes=80\n",
        ])
        effects = result["target_effects"]
        self.assertEqual(effects["history_copies"], 3)
        self.assertEqual(effects["largest_history_copy"], [20, 10])
        self.assertEqual(effects["history_copy_bytes_per_s"], 200)
        self.assertEqual(effects["frame_copy_bytes_per_s"], 48)
        self.assertEqual(effects["trails_writeback_bytes_per_s"], 36)
        self.assertEqual(effects["peak_history_retained_bytes"], 1600)
        self.assertEqual(effects["peak_trails_surface_bytes"], 200)
        self.assertEqual(result["metal_upload_rings"], dict(peak_retained_bytes=180, peak_idle_oversize_bytes=50,
                                                           peak_frame_used_bytes=130, allocation_count=3, allocated_bytes=180))

    def test_pending_compare_intervals(self):
        result = log_summary([
            "[upload] pending compare (verify): 10 probes, 8 matches, 2048 bytes matched, 1 disagreements",
            "[upload] pending compare (verify): 3 probes, 1 matches, 512 bytes matched, 0 disagreements, 1536 bytes probed",
        ])
        self.assertEqual(result, dict(compare_probes=13, compare_matches=9, compare_matched_bytes=2560,
                                      compare_disagreements=1, compare_failed_probes=4, compare_bytes_probed=1536))
        active = log_summary(["[upload] pending compare (active): 3 probes, 1 matches, 512 bytes matched, 0 disagreements"])
        self.assertEqual(active["compare_matches"], 1)
        self.assertNotIn("compare_disagreements", active)

    def test_metal_bindings_and_pending_skip_cumulative_checks(self):
        result = log_summary([
            "[metal-bindings] pipeline=0/3 vertex=2/22 constants=0/22 textures=18/22 samplers=21/22 (identical/requested)",
            "[metal-bindings] pipeline=1/4 vertex=4/21 constants=2/21 textures=10/21 samplers=12/21 (identical/requested)",
            "[pending-skip] would skip 40 identical, 0 differ",
            "[pending-skip] would skip 60 identical, 1 differ",
        ])
        self.assertEqual(result["metal_bindings"]["textures"], dict(identical=28, requested=43))
        self.assertEqual(result["metal_bindings"]["pipeline"], dict(identical=1, requested=7))
        self.assertEqual(result["pending_skip_identical"], 60)
        self.assertEqual(result["pending_skip_differ"], 1)

    def test_candidate_work_counters(self):
        result = log_summary([
            "[metal-bindings] pipeline=2/4 vertex=0/1 constants=2/2 textures=1/1 samplers=1/1 scissor=1/2 skipped=7 cpu_ns=80",
            "[rhi] metal direct stream: shadow_bytes_avoided=8192",
            "[upload-layout] builds=1 hits=4 evictions=0 bytes=8192 total_us=30 build_us=10 verified=4 mismatches=0 jobs=0",
            "[upload-layout] builds=0 hits=2 evictions=1 bytes=4096 total_us=10 build_us=0 verified=2 mismatches=0 jobs=2",
            "[texture-jobs] inline=1 waits=2 wait_us=30 retries=0",
            "[native-batch] stage=execute world=10 other=2 runs=1 longest=4 possible_saved=3 same_mesh=1 different_mesh=2 "
            "barrier=2 kind=1 ineligible=2 state=2 transform=2",
        ])
        self.assertEqual(result["metal_bindings"]["skipped_metal_calls"], 7)
        self.assertEqual(result["metal_bindings"]["prepare_draw_cpu_ns"], 80)
        self.assertEqual(result["shadow_bytes_avoided"], 8192)
        self.assertEqual(result["upload_layouts"]["hits"], 6)
        self.assertEqual(result["upload_layouts"]["peak_bytes"], 8192)
        self.assertEqual(result["texture_jobs"]["wait_us"], 30)
        self.assertEqual(result["native_batch"]["execute"]["possible_saved"], 3)

    def test_spin_outcomes_by_role(self):
        result = log_summary([
            "[gs-spin] producer attempts=3 spin_ready=1 lock_ready=0 sleeps=2",
            "[gs-spin] producer attempts=6 spin_ready=1 lock_ready=2 sleeps=3",
            "[gs-spin] consumer attempts=2 spin_ready=1 lock_ready=1 sleeps=0",
            "[gs-spin] drain attempts=4 spin_ready=1 lock_ready=2 sleeps=1",
        ])["gs_spins"]
        self.assertEqual(result["producer"], dict(attempts=9, spin_ready=2, lock_ready=2, sleeps=5))
        self.assertEqual(result["consumer"]["sleeps"], 0)
        self.assertEqual(result["drain"]["attempts"], 4)

    def test_interval_sums_and_cumulative_times(self):
        result = log_summary([
            "[upload] whole 10 (8 KB) partial 2 (1 KB) skipped 4",
            "[upload] whole 8 (5 KB) partial 0 (0 KB) skipped 3",
            "[upload] block lists: 8 reused of 11 deferred",
            "[rhi] metal: 3 redundant allocation clears avoided in this interval",
            "[rhi] metal: 1 redundant allocation clears avoided in this interval",
            "[rhi] metal: 2 resolve allocation clears avoided in this interval",
            "[rhi] metal per frame: 80 draws, 3.0 passes, 1.0 suspended, 6.0 KB uploaded; 12 ms compiling shaders so far",
            "[rhi] metal per frame: 70 draws, 4.0 passes, 2.0 suspended, 5.0 KB uploaded; 14 ms compiling shaders so far",
            "[rhi] metal per frame: 65 draws, 3.0 passes, 1.0 suspended, 5.0 KB uploaded; 8 ms compiling libraries, 7 ms creating pipelines so far",
            "[host-spike] t=1.000 work 19.0 ms (cpu 2.0): events+tick 1.0",
            "[host-spike] t=2.000 work 16.0 ms (cpu 9.0): events+tick 2.0",
        ])
        self.assertEqual(result["skipped_transfers"], 7)
        self.assertEqual(result["whole_transfers"], 18)
        self.assertEqual(result["allocation_clears_avoided"], 4)
        self.assertEqual(result["resolve_allocation_clears_avoided"], 2)
        self.assertEqual(result["block_lists_reused"], 8)
        self.assertEqual(result["block_lists_requested"], 11)
        self.assertEqual(result["legacy_combined_library_pipeline_ms"], 14)
        self.assertEqual(result["cumulative_library_ms"], 8)
        self.assertEqual(result["cumulative_pipeline_ms"], 7)
        self.assertEqual(result["max_interval_draws_per_frame"], 80)
        self.assertEqual(result["cpu_at_largest_spike_ms"], 2)


if __name__ == "__main__":
    unittest.main()
