"""Use synthetic counters so CLI tests do not need a game, GPU or desktop."""

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest

from tools import analyze


def sample(game=True, **changes):
    return dict({
        "schema": 1, "build_code": 28000, "phase": "game" if game else "menu",
        "join_status": "loaded" if game else "unknown", "game_loaded": game,
        "interval_ms": 1000, "user_ms": 480, "system_ms": 20, "rss_mib": 230,
        "presents": 100, "p50_ms": 9, "p95_ms": 14, "p99_ms": 15, "max_ms": 16,
        "involuntary_cs": 6, "buffer_mismatches": 0, "frame_overflow": 0,
        "render_width": 1280, "render_height": 720, "first_present_ms": 908.25,
        "stages": {"poll": {"count": 128, "timed_count": 2, "ns": 100, "max_ns": 60, "units": 1}},
    }, **changes)


def timing(gaps_us, overflow=(), **changes):
    retained = sorted(gaps_us, reverse=True)
    gaps = retained + list(overflow)
    n = len(retained)
    return sample(presents=len(gaps), frame_count=n, frame_overflow=len(overflow),
                  p50_ms=retained[n // 2] / 1000 if n else None,
                  p95_ms=retained[n // 20] / 1000 if n else None,
                  p99_ms=retained[n // 100] / 1000 if n else None,
                  max_ms=max(gaps) / 1000 if gaps else None,
                  frame_tail_1pct_us=sum(retained[:(n + 99) // 100]),
                  frames_over_60hz=sum(us > 16_667 for us in gaps),
                  frames_over_100ms=sum(us > 100_000 for us in gaps), **changes)


class Analysis(unittest.TestCase):
    def setUp(self):
        files = tempfile.TemporaryDirectory()
        self.addCleanup(files.cleanup)
        self.root = Path(files.name)

    def save(self, name, *rows):
        path = self.root / name
        path.write_text("".join(json.dumps(r) + "\n" for r in rows))
        return path

    def output(self, *names):
        stream = io.StringIO()
        with redirect_stdout(stream):
            analyze.main([str(self.root), *map(str, names)])
        return stream.getvalue()

    def test_gameplay_rss_excludes_menu_join_and_unavailable_samples(self):
        a = self.save("a.jsonl", sample(False, rss_mib=2000), sample(rss_mib=1800),
                      sample(rss_mib=800), sample(rss_mib=None), sample(rss_mib=820),
                      sample(rss_mib=1100, stages={"shutdown": {"count": 1, "ns": 1, "max_ns": 1, "units": 0}}))
        b = self.save("b.jsonl", sample(), sample(rss_mib=729))
        self.assertEqual(analyze.read(a).rss, 2000)
        self.assertEqual(analyze.read(a).median_rss, 810)
        self.assertIn("810.0 MiB median over 2 samples", self.output(a))
        self.assertRegex(self.output(a, b), r"Game RSS MiB.*-10\.0%")
        row = sample()
        del row["rss_mib"]
        old = self.save("old.jsonl", sample(), row, sample(rss_mib=None))
        self.assertNotIn("Gameplay RSS", self.output(old))
        self.assertNotIn("Game RSS MiB", self.output(old, a))

    def test_gameplay_rss_components_share_a_sample_window(self):
        row = sample(rss_anon_mib=180, rss_file_mib=50, rss_shmem_mib=0)
        path = self.save("split.jsonl", sample(), row, dict(row, rss_anon_mib=200, rss_mib=250))
        self.assertEqual(analyze.read(path).median_rss_parts, (190, 50, 0))
        self.assertIn("190.0 MiB anonymous   50.0 MiB file-backed   0.0 MiB shared memory", self.output(path))
        partial = self.save("partial.jsonl", sample(), row, dict(row, rss_file_mib=None))
        self.assertIsNone(analyze.read(partial).median_rss_parts)
        self.assertNotIn("MiB anonymous", self.output(partial))
        with self.assertRaises(ValueError):
            analyze.read(self.save("bad.jsonl", sample(), dict(row, rss_anon_mib=-1)))

    def test_process_high_water_is_distinct_from_sampled_peaks(self):
        menu = sample(False, rss_mib=1800, peak_rss_mib=2100)
        shutdown = sample(rss_mib=None, peak_rss_mib=2500,
                          stages={"shutdown": {"count": 1, "ns": 1, "max_ns": 1, "units": 0}})
        a = self.save("1.jsonl", menu, sample(), sample(rss_mib=900, peak_rss_mib=2100), shutdown)
        b = self.save("2.jsonl", sample(), sample(rss_mib=810, peak_rss_mib=2000))
        output = self.output(a, b)
        self.assertIn("Peak RSS 1,800.0 MiB sampled", output)
        self.assertIn("Process high-water RSS   2,500.0 MiB", output)
        self.assertIn("900.0 MiB sampled peak", output)
        self.assertRegex(output, r"Game peak MiB.*-10\.0%")
        self.assertRegex(output, r"Process peak MiB.*-20\.0%")
        old = self.save("old.jsonl", sample(), sample(peak_rss_mib=None))
        self.assertNotIn("Process high-water", self.output(old))
        self.assertNotIn("Process peak MiB", self.output(old, b))

    def test_median_of_checkpoint_lows_uses_mean_of_longest_gaps(self):
        first = timing([1_000] * 99 + [20_000])
        second = timing([2_000] * 99 + [4_000, 6_000])
        third = timing([1_000] * 198 + [10_000] * 3)
        join = timing([900_000], stages={"join": {"count": 1, "ns": 1, "max_ns": 1, "units": 0}})
        path = self.save("1.jsonl", timing([800_000]), first, second, join, third)
        run = analyze.read(path)
        self.assertEqual(run.lows, [50, 200, 100])
        self.assertEqual(run.median_low, 100)
        self.assertEqual(run.typical("p99_ms"), 4)
        self.assertEqual(run.over_100ms, 0)
        other = self.save("2.jsonl", sample(), timing([1_000] * 198 + [3_000, 7_000]))
        output = self.output(path, other)
        self.assertIn("1% low   100.0 FPS median over 3 checkpoints   50.0 FPS worst checkpoint", output)
        self.assertIn("a single gap", output)
        self.assertRegex(output, r"Median 1% low FPS.*\+100\.0%")

    def test_gap_rate_counts_overflow_and_time_without_presents(self):
        burst = timing([1_000] * 99 + [100_000], overflow=[100_001, 150_000])
        path = self.save("1.jsonl", sample(), burst, timing([], interval_ms=2500),
                         timing([2_700_000], interval_ms=1500))
        run = analyze.read(path)
        self.assertEqual(run.lows[0], 10)
        self.assertEqual(len(run.lows), 2)
        self.assertEqual(run.over_100ms, 3)
        self.assertEqual(run.long_gaps_per_minute, 36)
        clean = self.save("2.jsonl", sample(), timing([10_000] * 100))
        output = self.output(path, clean)
        self.assertIn("2 frames omitted from percentiles and 1% lows", output)
        self.assertIn("Completed gaps over 100 ms   3 in 5.00 s measured   (36.00/min)", output)
        self.assertIn("without presents total 2.50 s", output)
        self.assertRegex(output, r">100 ms gaps/min.*-100\.0%")
        self.assertNotIn("Median 1% low FPS", output)
        self.assertNotIn("Median p99 ms", output)
        self.assertNotIn("Median p99 ms", self.output(clean, path))
        self.assertIn("Median p99 ms", self.output(clean, clean))
        self.assertIn("Median interval percentiles", output)
        line = next(s for s in self.output(clean, path).splitlines() if s.startswith(">100 ms gaps/min"))
        self.assertTrue(line.endswith("0.000 →    36.000"))

    def test_older_empty_and_partial_rows_do_not_imply_a_zero_tail(self):
        older = self.save("1.jsonl", sample(), sample(max_ms=1500))
        empty = self.save("2.jsonl", sample(), timing([]))
        for path in (older, empty):
            self.assertNotIn("1% low", self.output(path))
            self.assertNotIn("Completed gaps over 100 ms", self.output(path))
        measured = timing([1_000, 110_000])
        mixed = self.save("3.jsonl", sample(), measured, sample())
        full = self.save("4.jsonl", sample(), measured)
        output = self.output(mixed, full)
        self.assertIn("Some checkpoints lack 1% low data", output)
        self.assertIn("Some checkpoints lack counts of gaps over 100 ms", output)
        self.assertIn("1 in 1.00 s measured", self.output(mixed))
        self.assertNotIn("Median 1% low FPS", output)
        self.assertNotIn(">100 ms gaps/min", output)

    def test_inconsistent_timing_and_memory_counters(self):
        row = timing([1_000] * 101)
        for bad in (dict(row, frame_tail_1pct_us=1), dict(row, frame_tail_1pct_us=2**33),
                    dict(row, frame_tail_1pct_us=-1), dict(row, frame_count=1.5),
                    dict(row, frames_over_100ms=True), dict(row, frames_over_100ms=1),
                    dict(row, frames_over_100ms=102, frames_over_60hz=102),
                    dict(row, peak_rss_mib=-1), dict(timing([]), frame_tail_1pct_us=1)):
            with self.subTest(row=bad), self.assertRaises(ValueError):
                analyze.read(self.save("1.jsonl", sample(), bad))

    def test_weighted_throughput_excludes_loading_and_incomplete_transitions(self):
        file = self.save("99.jsonl", sample(False, presents=3000), sample(presents=1900),
                         sample(), sample(interval_ms=2000, presents=100, p99_ms=30),
                         sample(False), sample(presents=5000))
        result = analyze.read(file)
        self.assertEqual(result.frames, 200)
        self.assertAlmostEqual(result.fps, 200/3)
        self.assertAlmostEqual(result.cores, 1/3)
        self.assertEqual(result.typical("p99_ms"), 22.5)
        self.assertEqual(result.work["poll"].timed, 4)
        self.assertEqual(result.work["poll"].calls, 256)
        self.assertIn("Sampled rows", self.output(file))
        self.assertNotIn("Main thread", self.output(file))

    def test_process_cpu_per_frame_uses_all_gameplay_cpu_and_successful_presents(self):
        # Some presents lack measured gaps. A pause still consumes process
        # CPU, and parallel work can exceed the duration of a checkpoint.
        first = sample(interval_ms=500, presents=100, frame_count=75, user_ms=950, system_ms=50)
        pause = timing([], interval_ms=2000, user_ms=60, system_ms=40)
        last = sample(interval_ms=1500, presents=300, frame_count=295, frame_overflow=2,
                      user_ms=2400, system_ms=500)
        join = sample(user_ms=5000, stages={"join": {"count": 1, "ns": 1, "max_ns": 1, "units": 0}})
        path = self.save("1.jsonl", sample(False), sample(), first, pause, join, last, sample(False))
        run = analyze.read(path)
        self.assertEqual(run.cpu, 4000)
        self.assertEqual(run.cpu_ms_per_frame, 10)
        output = self.output(path)
        self.assertIn("Gameplay CPU   4.000 s across all threads (3.410 s user, 0.590 s system)", output)
        self.assertIn("10.000 CPU ms/frame", output)
        self.assertIn("without presents total 2.00 s (50.0% of gameplay)", output)
        self.assertIn("and account for 0.100 s of gameplay CPU", output)
        other = self.save("2.jsonl", sample(), sample())
        self.assertRegex(self.output(path, other), r"CPU ms/frame +10\.000 → +5\.000 +-50\.0%")

    def test_cpu_per_frame_distinguishes_no_frames_from_measured_zero_cpu(self):
        empty = self.save("1.jsonl", sample(), timing([], user_ms=230, system_ms=20))
        zero = self.save("2.jsonl", sample(), sample(user_ms=0, system_ms=0))
        self.assertIn("Gameplay CPU   0.250 s", self.output(empty))
        self.assertIsNone(analyze.read(empty).cpu_ms_per_frame)
        self.assertNotIn("CPU ms/frame", self.output(empty))
        self.assertIn("0.000 CPU ms/frame", self.output(zero))
        self.assertNotRegex(self.output(empty, zero), r"(?m)^CPU ms/frame")

    def test_unfinished_pause_includes_partial_checkpoint_but_not_shutdown_or_rejoin(self):
        last = timing([10_000] * 100, interval_ms=1750, present_age_ms=750)
        pause = timing([], interval_ms=1043.504, present_age_ms=1793.504)
        stage = {"count": 1, "ns": 1, "max_ns": 1, "units": 0}
        for end in ([], [sample(stages={"shutdown": stage}, presents=0)],
                    [sample(stages={"join": stage}, presents=0), timing([])]):
            with self.subTest(end=end):
                path = self.save("1.jsonl", sample(), last, pause, *end)
                run = analyze.read(path)
                self.assertEqual(run.worst, 10)
                self.assertEqual(run.over_100ms, 0)
                self.assertIn("At least 1,793.504 ms without a present", self.output(path))
        resumed = self.save("2.jsonl", sample(), last, pause, timing([1_800_000], present_age_ms=100))
        self.assertEqual(analyze.read(resumed).over_100ms, 1)
        self.assertNotIn("At least", self.output(resumed))

    def test_unfinished_pause_cannot_include_time_outside_gameplay(self):
        stale = timing([], present_age_ms=4000)
        path = self.save("1.jsonl", stale, timing([], interval_ms=250, present_age_ms=4250))
        self.assertIn("At least 250.000 ms without a present", self.output(path))
        legacy = self.save("2.jsonl", sample(), sample(), timing([], interval_ms=350))
        self.assertIn("At least 350.000 ms without a present", self.output(legacy))
        partial = self.save("3.jsonl", sample(), sample(present_age_ms=110))
        self.assertIn("At least 110.000 ms without a present", self.output(partial))

    def test_comparison_flags_unfinished_pause_longer_than_completed_gaps(self):
        first = self.save("1.jsonl", sample(), sample(present_age_ms=16.0001))
        paused = self.save("2.jsonl", sample(), sample(present_age_ms=30))
        comparison = self.output(first, paused).split("Change from first to second")[1]
        self.assertNotIn("First run", comparison)
        self.assertIn("Second run   Gap statistics omit an unfinished pause of at least 30.000 ms.", comparison)

    def test_inconsistent_cpu_cost_denominator_or_present_age(self):
        for bad in (sample(presents=0.5), sample(present_age_ms=-1), sample(present_age_ms=1001)):
            with self.subTest(row=bad), self.assertRaises(ValueError):
                analyze.read(self.save("1.jsonl", sample(), bad))

    def test_budget_counts_include_overflow_and_exclude_join(self):
        row = sample(fps_target=2000, frame_count=96, frame_overflow=4,
                     frames_over_target=64, frames_over_60hz=1)
        path = self.save("1.jsonl", row, row, row)
        self.assertIn("200 intervals   128 over the 2000 FPS budget   2 over 16.67 ms", self.output(path))
        path = self.save("2.jsonl", row, dict(row, frames_over_target=101))
        with self.assertRaises(ValueError):
            analyze.read(path)

    def test_budget_share_weights_by_interval_count(self):
        row = sample(fps_target=2000, frame_count=10, frames_over_target=10, frames_over_60hz=0)
        longer = dict(row, frame_count=80, frame_overflow=10, frames_over_target=30)
        run = self.save("1.jsonl", row, row, longer)
        output = self.output(run, run)
        self.assertIn("Within budget   60 of 100 intervals (60.0000%)", output)
        self.assertNotIn("Median p99 ms", output)
        untargeted = dict(row, fps_target=0, frames_over_target=None)
        self.assertNotIn("Within budget", self.output(self.save("2.jsonl", untargeted, untargeted)))

    def test_budget_durations_are_per_interval_and_include_overflow(self):
        # At 500 µs, [400, 500] save 100 µs and [750, 1500] exceed by
        # 1250 µs in total. Only the last 500 µs are beyond two budgets.
        row = sample(fps_target=2000, frame_count=2, frame_overflow=0,
                     frames_over_target=0, frames_over_60hz=0,
                     frame_excess_us=0, frame_spare_us=100, frame_excess_twice_us=0)
        late = dict(row, frame_count=1, frame_overflow=1, frames_over_target=2,
                    frame_excess_us=1250, frame_spare_us=0, frame_excess_twice_us=500)
        output = self.output(self.save("1.jsonl", late, row, late))
        self.assertIn("Mean excess 312.50 µs", output)
        self.assertIn("125.00 µs beyond twice the budget", output)
        self.assertIn("Mean spare time 25.00 µs", output)
        old = {k: v for k, v in row.items() if k not in
               ("frame_excess_us", "frame_spare_us", "frame_excess_twice_us")}
        self.assertNotIn("beyond twice", self.output(self.save("2.jsonl", row, old, late)))
        for bad in (dict(late, frame_excess_twice_us=1251), dict(late, frame_spare_us=1),
                    dict(row, frame_excess_us=1), dict(row, frame_spare_us=-1)):
            with self.assertRaises(ValueError):
                analyze.read(self.save("3.jsonl", row, bad))

    def test_fast_rejoin_excludes_only_the_interval_with_the_join(self):
        join = {"count": 1, "ns": 90000000, "max_ns": 90000000, "units": 0}
        file = self.save("1.jsonl", sample(), sample(),
                         sample(presents=8210, join_duration_ms=90, stages={"join": join}),
                         sample())
        result = analyze.read(file)
        self.assertEqual(result.total["join"].calls, 1)
        self.assertEqual(result.join, 90)
        self.assertEqual(result.frames, 200)
        self.assertEqual(result.fps, 100)

    def test_shutdown_excludes_teardown_but_keeps_gameplay_stalls(self):
        stopped = {"count": 1, "ns": 90000000, "max_ns": 90000000, "units": 0}
        running = {"count": 0, "ns": 0, "max_ns": 0, "units": 0}
        stalled = sample(presents=0, stages={"shutdown": running})
        shutdown = sample(presents=0, interval_ms=90, stages={"shutdown": stopped})
        short = self.save("1.jsonl", sample(), shutdown)
        self.assertIn("No complete gameplay", self.output(short))
        longer = self.save("2.jsonl", sample(), sample(), stalled, shutdown)
        result = analyze.read(longer)
        self.assertEqual(result.total["shutdown"].calls, 1)
        self.assertEqual(result.work["shutdown"].calls, 0)
        self.assertEqual(result.wall, 2000)
        self.assertEqual(result.fps, 50)

    def test_present_budget_compares_timed_calls_in_loaded_intervals_only(self):
        def interval(count, timed, elapsed):
            row = {"count": count, "timed_count": timed, "ns": elapsed, "max_ns": elapsed, "units": 0}
            return sample(fps_target=2000, stages={"present": row})

        start = interval(1, 1, 99_000_000)
        first = self.save("1.jsonl", start, interval(2, 1, 1_000_000), interval(3, 3, 2_000_000))
        second = self.save("2.jsonl", start, interval(10, 10, 200_000))
        result = self.output(first, second)
        self.assertIn("Mean present call 0.750 ms (150.0% of the requested frame budget)", result)
        self.assertIn("Mean present call 0.020 ms (4.0% of the requested frame budget)", result)
        self.assertIn("Present ms", result)
        missing = self.save("3.jsonl", start, interval(2, 0, 0))
        self.assertNotIn("Mean present call", self.output(missing))
        self.assertNotIn("Present ms", self.output(second, missing))

    def test_machine_load_uses_measured_intervals_including_stalls(self):
        busy = sample(machine_busy_ms=4000)
        stalled = sample(presents=0, interval_ms=2000, machine_busy_ms=17000)
        full = self.save("1.jsonl", sample(machine_busy_ms=100), busy, stalled)
        self.assertEqual(analyze.read(full).machine_cores, 7)
        self.assertIn("Whole machine   7.00 busy CPU cores including Stain   3.00 s measured",
                      self.output(full))
        partial = self.save("2.jsonl", sample(), busy, sample(machine_busy_ms=None), sample())
        self.assertEqual(analyze.read(partial).machine_cores, 4)
        self.assertNotIn("Machine cores", self.output(partial, full))
        old = self.save("3.jsonl", sample(), sample())
        self.assertNotIn("Whole machine", self.output(old))
        zero = self.save("4.jsonl", sample(), sample(machine_busy_ms=0))
        line = next(s for s in self.output(zero, full).splitlines() if s.startswith("Machine cores"))
        self.assertEqual(line.split(), ["Machine", "cores", "0.000", "→", "7.000"])

    def test_main_thread_cpu_uses_only_measured_gameplay_time(self):
        file = self.save("1.jsonl", sample(ui_user_ms=900, ui_system_ms=50),
                         sample(ui_user_ms=180, ui_system_ms=20),
                         sample(interval_ms=2000, ui_user_ms=90, ui_system_ms=10),
                         sample(ui_user_ms=None, ui_system_ms=50),
                         sample(ui_user_ms=80), sample())
        result = analyze.read(file)
        self.assertAlmostEqual(result.ui_cores, 0.1)
        self.assertAlmostEqual(result.cores, 2.5/6)
        self.assertIn("Main thread   0.100 CPU cores   3.00 s measured", self.output(file))
        self.assertNotIn("Main CPU cores", self.output(file, file))

    def test_main_thread_cpu_per_present_requires_matching_coverage(self):
        first = sample(presents=200, ui_user_ms=3, ui_system_ms=1)
        stalled = sample(presents=0, ui_user_ms=2, ui_system_ms=1)
        last = sample(presents=600, ui_user_ms=11, ui_system_ms=2)
        run = self.save("1.jsonl", sample(), first, stalled, last)
        self.assertIn("25.00 µs CPU per present", self.output(run))
        partial = self.save("2.jsonl", sample(), first, dict(stalled, ui_user_ms=None), last)
        self.assertNotIn("CPU per present", self.output(partial))
        self.assertNotIn("CPU per present", self.output(self.save("3.jsonl", sample(), stalled)))
        zero = dict(first, ui_user_ms=0, ui_system_ms=0)
        self.assertIn("0.00 µs CPU per present", self.output(self.save("4.jsonl", sample(), zero)))

    def test_main_thread_comparison_includes_measured_zero(self):
        first = self.save("1.jsonl", sample(), sample(ui_user_ms=0, ui_system_ms=0))
        last = self.save("2.jsonl", sample(), sample(ui_user_ms=120, ui_system_ms=5))
        line = next(s for s in self.output(first, last).splitlines() if s.startswith("Main CPU cores"))
        self.assertEqual(line.split(), ["Main", "CPU", "cores", "0.000", "→", "0.125"])

    def test_backend_uses_only_recognized_observations(self):
        first = self.save("1.jsonl", sample(), sample(display_backend="wayland"))
        second = self.save("2.jsonl", sample(display_backend="x11"), sample(display_backend="x11"))
        self.assertIn("Display   Wayland", self.output(first))
        self.assertIn("Display   X11", self.output(second))
        self.assertIn("Display backends differ", self.output(first, second))
        self.assertNotIn("Display backends differ", self.output(first, first))
        for value in (None, False, [], {}, "unknown", "xwayland", "untrusted"):
            path = self.save("3.jsonl", sample(display_backend=value), sample())
            self.assertNotIn("Display   ", self.output(path))

    def test_worst_frame_timestamp_tracks_the_first_gameplay_maximum(self):
        menu = sample(False, max_ms=6000, max_frame_end_ms=7000)
        first = sample(max_ms=1300, max_frame_end_ms=9321)
        tie = sample(max_ms=1300, max_frame_end_ms=11000)
        run = self.save("1.jsonl", menu, sample(), first, tie, sample())
        self.assertIn("Longest frame ended 9.321 s", self.output(run))
        older = self.save("2.jsonl", sample(), first, sample(max_ms=1500))
        self.assertNotIn("Longest frame ended", self.output(older))

    def test_presenter_scheduling_uses_recognized_gameplay_samples(self):
        menu = sample(False, present_policy="batch", present_priority=0)
        rt = sample(present_policy="fifo", present_priority=99)
        normal = sample(present_policy="other", present_priority=0)
        a = self.save("a.jsonl", menu, normal, rt, rt)
        b = self.save("b.jsonl", normal, normal)
        self.assertEqual(analyze.read(a).schedules, {("fifo", 99): 2})
        self.assertIn("SCHED_FIFO 99 × 2", self.output(a))
        self.assertIn("different scheduling policies", self.output(a, b))
        self.assertNotIn("different scheduling policies", self.output(b, b))
        for policy, priority in [("unknown", 0), ("fifo", 0), ("rr", 100), ("other", 2),
                                 ("rr", True), ("rr", "2"), ([], 0), (None, None)]:
            c = self.save("c.jsonl", normal, sample(present_policy=policy, present_priority=priority))
            self.assertNotIn("Presenter scheduling", self.output(c))
            self.assertNotIn("different scheduling policies", self.output(a, c))

    def test_presentations_by_graphics_api_are_gameplay_only(self):
        menu = sample(False, egl_presents=100)
        vk = sample(vulkan_presents=100, egl_presents=0)
        egl = sample(vulkan_presents=0, egl_presents=100)
        first = self.save("1.jsonl", menu, egl, vk, vk)
        mixed = self.save("2.jsonl", menu, vk, egl, sample(vulkan_presents=23, egl_presents=77))
        old = self.save("3.jsonl", sample(), sample())
        self.assertEqual(analyze.read(first).presenters, {"Vulkan": 200})
        self.assertIn("Game presents   EGL 177   Vulkan 23", self.output(mixed))
        self.assertNotIn("Game presents", self.output(old))
        self.assertNotIn("Graphics APIs differ", self.output(first, first))
        self.assertIn("Graphics APIs differ", self.output(first, mixed))
        self.assertIn("Graphics APIs differ", self.output(old, first))
        invalid = self.save("4.jsonl", vk, dict(vk, egl_presents=1))
        with self.assertRaises(ValueError):
            analyze.read(invalid)

    def test_main_schedule_includes_pauses_and_presenter_role_is_independent(self):
        main = sample(ui_policy="other", ui_priority=0, ui_involuntary_cs=1,
                      present_policy="other", present_priority=0, present_on_ui=True)
        worker = dict(main, present_on_ui=False, ui_involuntary_cs=None)
        pause = dict(main, interval_ms=2000, presents=0, ui_involuntary_cs=2)
        run = self.save("1.jsonl", main, main, worker, pause)
        text = self.output(run)
        self.assertIn("Presenter thread samples   Main 1   Other 1", text)
        self.assertIn("Presenter scheduling samples   SCHED_OTHER 0 × 2", text)
        self.assertIn("Main thread scheduling samples   SCHED_OTHER 0 × 3", text)
        self.assertIn("Main thread involuntary switches   1.0/s   3.00 s measured", text)
        rt = self.save("2.jsonl", main, sample(ui_policy="rr", ui_priority=4, ui_involuntary_cs=0))
        self.assertIn("Main thread scheduling samples   SCHED_RR 4 × 1", self.output(rt))
        self.assertIn("Main thread involuntary switches   0.0/s", self.output(rt))
        self.assertIn("Main threads used different scheduling", self.output(run, rt))
        self.assertNotIn("Main threads used different scheduling", self.output(run, run))

    def test_main_scheduling_ignores_missing_or_unrecognized_samples(self):
        path = self.save("1.jsonl", sample(), sample(),
                         sample(ui_policy="fifo", ui_priority=True, present_on_ui=0),
                         sample(ui_policy="unknown", ui_priority=0, present_on_ui=None))
        text = self.output(path)
        self.assertNotIn("Main thread scheduling samples", text)
        self.assertNotIn("Presenter thread samples", text)
        self.assertNotIn("Main thread involuntary switches", text)
        for invalid in (-1, False, 1.5):
            with self.assertRaises(ValueError):
                analyze.read(self.save("2.jsonl", sample(), sample(ui_involuntary_cs=invalid)))

    def test_missing_or_duplicate_checkpoints_cannot_hide_idle_time(self):
        start = sample(elapsed_ms=1250.001, total_frames=350)
        stall = sample(elapsed_ms=2250, total_frames=350, presents=0)
        resume = sample(elapsed_ms=3250.001, total_frames=450)
        full = self.save("1.jsonl", start, stall, resume)
        self.assertEqual(analyze.read(full).fps, 50)
        for rows in ((start, resume), (start, stall, stall, resume),
                     (start, stall, dict(resume, total_frames=451))):
            with self.subTest(rows=rows), self.assertRaisesRegex(ValueError, "nonconsecutive"):
                analyze.read(self.save("2.jsonl", *rows))

    def test_launch_settings_cannot_relabel_earlier_counts(self):
        row = sample(fps_target=2000, requested_scale_pct=100,
                     frame_count=100, frames_over_target=80, frames_over_60hz=0)
        for change in ({"fps_target": 60}, {"fps_target": 0, "frames_over_target": None},
                       {"requested_scale_pct": 75}, {"build_code": 28001}):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "within one profile"):
                analyze.read(self.save("1.jsonl", row, row, dict(row, **change)))

    def test_comparison_warns_about_scale_and_incomplete_metadata(self):
        row = sample(fps_target=2000, requested_scale_pct=100,
                     display_backend="wayland", vulkan_presents=100)
        baseline = self.save("1.jsonl", row, row)
        for change, warning in (({"requested_scale_pct": 75}, "Requested scales differ"),
                                ({"vulkan_presents": 90}, "Graphics APIs differ"),
                                ({"display_backend": None}, "Display backends differ"),
                                ({"render_width": 0, "render_height": 0}, "Workloads may differ"),
                                ({"build_code": None}, "Workloads may differ")):
            with self.subTest(change=change):
                other = dict(row, **change)
                path = self.save("2.jsonl", other, other)
                self.assertIn(warning, self.output(baseline, path))
                self.assertNotIn(warning, self.output(baseline, baseline))
        legacy = self.save("3.jsonl", sample(), sample())
        warnings = self.output(legacy, legacy)
        for text in ("Frame targets differ", "Requested scales differ", "Graphics APIs differ",
                     "Display backends differ", "Window dimensions or applied scales differ"):
            self.assertIn(text, warnings)

    def test_resize_between_same_size_samples(self):
        resized = sample(stages={"display_resize": {"count": 2, "ns": 10, "max_ns": 6, "units": 0}})
        self.assertIn("Sizes are snapshots", self.output(self.save("1.jsonl", sample(), resized)))
        self.assertNotIn("Sizes are snapshots", self.output(self.save("2.jsonl", resized, sample())))

    def test_gpu_measurement_requires_both_value_and_known_source(self):
        file = self.save("1.jsonl", sample(), sample(gpu_busy_pct=98),
                         sample(gpu_busy_pct=99, gpu_busy_source=None),
                         sample(gpu_busy_pct=100, gpu_busy_source="unknown"),
                         sample(gpu_busy_source="sysfs_device"),
                         sample(gpu_busy_pct=0, gpu_busy_source="drm_client"),
                         sample(gpu_busy_pct=44, gpu_busy_source="sysfs_device"))
        self.assertEqual(analyze.read(file).gpu, {"process": [0], "whole device": [44]})

    def test_window_geometry_disambiguates_equal_targets(self):
        row = sample(logical_width=1280, logical_height=720, output_width=1600, output_height=900,
                     requested_scale_pct=80, applied_scale_pct=80)
        native = dict(row, output_width=1280, output_height=720, applied_scale_pct=100)
        scaled = self.save("1.jsonl", native, row, row)
        fallback = self.save("2.jsonl", row, native)
        self.assertIn("1280×720 SDL units   1600×900 base pixels   80% applied scale", self.output(scaled))
        self.assertNotIn("differs from the launch request", self.output(scaled))
        self.assertIn("differs from the launch request", self.output(fallback))
        self.assertIn("Window dimensions or applied scales differ", self.output(scaled, fallback))
        self.assertNotIn("Window dimensions or applied scales differ", self.output(scaled, scaled))
        self.assertEqual(analyze.read(scaled).sizes, analyze.read(fallback).sizes)

    def test_partial_or_changed_geometry_does_not_claim_one_size(self):
        row = sample(logical_width=1280, logical_height=720, output_width=1600, output_height=900,
                     requested_scale_pct=80, applied_scale_pct=80)
        for change in ({"logical_width": 1279}, {"logical_width": 0}, {"applied_scale_pct": None},
                       {"applied_scale_pct": 110}, {"output_height": []}, {"output_width": True}):
            with self.subTest(change=change):
                mixed = self.save("1.jsonl", row, row, dict(row, **change))
                self.assertNotIn("SDL units", self.output(mixed))
                self.assertIn("some checkpoints", self.output(mixed))
        legacy = self.save("2.jsonl", sample(), sample())
        self.assertNotIn("SDL units", self.output(legacy))

    def test_latest_ignores_symlinks_and_partial_last_write(self):
        self.save("9.jsonl", sample(False))
        latest = self.save("10.jsonl", sample(False), sample(), sample())
        (self.root/"11.jsonl").symlink_to(latest)
        self.assertEqual(analyze.latest(self.root), latest)
        with latest.open("ab") as stream:
            stream.write(b'{"elapsed_ms":')
        self.assertIn("100.0 FPS", self.output())

    def test_open_stream_uses_same_validation_and_does_not_close_the_input(self):
        first = timing([1_000], elapsed_ms=1000)
        last = timing([110_000], elapsed_ms=2000)
        path = self.save("1.jsonl", first, last)
        stream = io.BytesIO(path.read_bytes() + b'{"elapsed_ms":')
        self.assertEqual(analyze.read_stream(stream), analyze.read(path))
        self.assertFalse(stream.closed)
        with self.assertRaisesRegex(ValueError, "nonconsecutive"):
            analyze.read_stream(io.BytesIO(path.read_bytes() * 2))
        with self.assertRaisesRegex(ValueError, "oversized"):
            analyze.read_stream(io.BytesIO(b"x" * 65537))

    def test_no_performance_claims_for_menus_or_failed_joins(self):
        self.save("1.jsonl", sample(False), sample(join_duration_ms=40),
                  sample(join_status="failed", join_duration_ms=95))
        self.assertIn("No complete gameplay", self.output())
        self.assertIn("Loaded join 40.0 ms", self.output())
        self.assertNotIn(" FPS", self.output())

    def test_invalid_and_empty_profiles(self):
        with self.assertRaises(SystemExit):
            self.output()
        for row in (sample(schema=2), sample(interval_ms=-1), sample(interval_ms=0),
                    sample(False, interval_ms=0), sample(ui_user_ms=-1, ui_system_ms=1),
                    sample(machine_busy_ms=-1), sample(p99_ms=float("nan")), {}):
            with self.assertRaises(SystemExit):
                self.output(self.save("1.jsonl", sample(), row))

    def test_comparison_warns_about_workload_and_sample_loss(self):
        first = self.save("1.jsonl", sample(), sample())
        last = self.save("2.jsonl", sample(), sample(
            presents=120, gpu_busy_pct=65, gpu_busy_source="nvml_device",
            render_width=640, render_height=360, buffer_mismatches=3, frame_overflow=7))
        result = self.output(first, last)
        for value in ("+20.0%", "Workloads may differ", "3 buffer size", "7 frames omitted", "whole device"):
            self.assertIn(value, result)
