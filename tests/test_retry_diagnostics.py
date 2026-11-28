from pathlib import Path
import json
import sys
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from retry_diagnostics import LiveLatencySegments, RetryDiagnostics


class RetryDiagnosticsTest(unittest.TestCase):
    def test_only_fixed_numeric_events_survive(self):
        diagnostic = RetryDiagnostics()
        diagnostic.feed(b'private passage\nRTRY 12 1 0\nRTRY 13 99 0\nRTRY 14 22 -1\n')
        self.assertEqual(list(diagnostic.events), [{'atMs': 12, 'reason': 1, 'start': 0},
                                                  {'atMs': 14, 'reason': 22, 'start': -1}])
        self.assertNotIn('private', json.dumps(list(diagnostic.events)))

    def test_fragmentation_and_event_memory_are_bounded(self):
        diagnostic = RetryDiagnostics()
        diagnostic.feed(b'RTRY 1 ')
        diagnostic.feed(b'2 0\n')
        for number in range(100):
            diagnostic.feed(f'RTRY {number} 3 -1\n'.encode())
        self.assertEqual(len(diagnostic.events), 64)
        diagnostic.feed(b'x' * 20000)
        self.assertEqual(diagnostic.pending, b'')

    def test_native_write_and_confirmation_have_a_bounded_numeric_range(self):
        diagnostic = RetryDiagnostics()
        diagnostic.feed(b'RTRY 12 23 -1\nRTRY 13 33 -1\nRTRY 14 53 0\n'
                        b'RTRY 15 54 -1\nRTRY 16 60 -1\nRTRY 17 46 private\n')
        self.assertEqual([event['reason'] for event in diagnostic.events], [23, 33, 53, 54])

    def test_live_latency_segments_match_only_one_decision_inside_the_edit(self):
        diagnostic = RetryDiagnostics()
        diagnostic.feed(b'RTRY 900 1 0\nRTRY 1020 1 0\nRTRY 1030 18 0\nRTRY 1080 1 0\n')
        segments = LiveLatencySegments()
        segments.observe(1000400, 1060500, diagnostic.events)
        segments.observe(2000000, 2060000, diagnostic.events)
        diagnostic.feed(b'RTRY 1021 1 0\n')
        segments.observe(1000400, 1060500, diagnostic.events)
        report = segments.report()
        self.assertEqual(report['samples'], 3)
        self.assertEqual(report['matched'], 1)
        self.assertEqual(report['slowMatched'], 1)
        self.assertEqual(report['beforeDecisionP95Ms'], 20.6)
        self.assertEqual(report['afterDecisionP95Ms'], 40.5)
        self.assertEqual(report['slowBeforeDecisionMedianMs'], 20.6)
        self.assertEqual(report['slowAfterDecisionMedianMs'], 40.5)

    def test_live_latency_attributes_a_complete_native_read(self):
        diagnostic = RetryDiagnostics()
        diagnostic.feed(b'RTRY 998 55 0\nRTRY 1000 56 0\nRTRY 1001 57 0\n'
                        b'RTRY 1013 58 0\nRTRY 1014 59 0\nRTRY 1016 1 0\n')
        segments = LiveLatencySegments()
        segments.observe(1000000, 1030000, diagnostic.events)
        report = segments.report()
        self.assertEqual(report['stageMatches'], 1)
        self.assertEqual(report['stageP95Ms'], {
            'metadata': 2, 'policy': 1, 'textAndPolicy': 12,
            'wordBoundary': 1, 'dictionaryAndDecision': 2,
        })


if __name__ == '__main__':
    unittest.main()
