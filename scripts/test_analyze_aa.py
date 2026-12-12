import unittest

from analyze_aa import summarize


class TraceTests(unittest.TestCase):
    def test_per_path_nearest_rank_and_per_sample_totals(self):
        samples = [
            f"[123] [INF] [AA] one+strip us stage={20-i} wait=7 tail={i} "
            f"display+cleanup=8 free={100+i} max={60-i}\n"
            for i in range(1, 21)
        ]
        samples.append("[AA] two us stage=1 wait=2 tail=3 display+cleanup=4 free=5 max=6")
        rows, skipped = summarize(reversed(samples))
        self.assertEqual(skipped, 0)
        self.assertEqual(rows[0], ["one+strip", 20, 9, 18, 7, 7, 10, 19, 8, 8, 35, 35, 101, 40])
        self.assertEqual(rows[1], ["two", 1, 1, 1, 2, 2, 3, 3, 4, 4, 10, 10, 5, 6])

    def test_truncated_trace_is_counted_and_unrelated_logs_are_ignored(self):
        self.assertEqual(summarize(["[INF] boot", "[AA] paired-strips us stage=1"]), ([], 1))


if __name__ == "__main__":
    unittest.main()
