"""Small in-memory checks for the offline Metal report. No game or disc required."""
import unittest

from metal_report import frame_summary, log_summary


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

    def test_pending_compare_intervals(self):
        result = log_summary([
            "[upload] pending compare (verify): 10 probes, 8 matches, 2048 bytes matched, 1 disagreements",
            "[upload] pending compare (verify): 3 probes, 1 matches, 512 bytes matched, 0 disagreements",
        ])
        self.assertEqual(result, dict(compare_probes=13, compare_matches=9, compare_matched_bytes=2560,
                                      compare_disagreements=1))
        active = log_summary(["[upload] pending compare (active): 3 probes, 1 matches, 512 bytes matched, 0 disagreements"])
        self.assertEqual(active["compare_matches"], 1)
        self.assertNotIn("compare_disagreements", active)

    def test_interval_sums_and_cumulative_times(self):
        result = log_summary([
            "[upload] whole 10 (8 KB) partial 2 (1 KB) skipped 4",
            "[upload] whole 8 (5 KB) partial 0 (0 KB) skipped 3",
            "[upload] block lists: 8 reused of 11 deferred",
            "[rhi] metal: 3 redundant allocation clears avoided in this interval",
            "[rhi] metal: 1 redundant allocation clears avoided in this interval",
            "[rhi] metal per frame: 80 draws, 3.0 passes, 1.0 suspended, 6.0 KB uploaded; 12 ms compiling shaders so far",
            "[rhi] metal per frame: 70 draws, 4.0 passes, 2.0 suspended, 5.0 KB uploaded; 14 ms compiling shaders so far",
            "[host-spike] t=1.000 work 19.0 ms (cpu 2.0): events+tick 1.0",
            "[host-spike] t=2.000 work 16.0 ms (cpu 9.0): events+tick 2.0",
        ])
        self.assertEqual(result["skipped_transfers"], 7)
        self.assertEqual(result["whole_transfers"], 18)
        self.assertEqual(result["allocation_clears_avoided"], 4)
        self.assertEqual(result["block_lists_reused"], 8)
        self.assertEqual(result["block_lists_requested"], 11)
        self.assertEqual(result["cumulative_library_ms"], 14)
        self.assertEqual(result["max_interval_draws_per_frame"], 80)
        self.assertEqual(result["cpu_at_largest_spike_ms"], 2)


if __name__ == "__main__":
    unittest.main()
