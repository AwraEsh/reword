"""Whitelist numeric retry events; discard every other byte from test stderr."""
from collections import Counter, deque
import math
import re


class RetryDiagnostics:
    def __init__(self):
        self.pending = b''
        self.events = deque(maxlen=64)

    def feed(self, block):
        self.pending += block
        while b'\n' in self.pending:
            line, self.pending = self.pending.split(b'\n', 1)
            match = re.fullmatch(rb'RTRY ([0-9]{1,20}) ([0-9]{1,2}) (-?[0-9]{1,10})', line)
            if match:
                at, reason, start = map(int, match.groups())
                if at < 2**63 and 1 <= reason <= 59 and -1 <= start <= 200000:
                    self.events.append({'atMs': at, 'reason': reason, 'start': start})
        if len(self.pending) > 16384:
            self.pending = b''


class LiveLatencySegments:
    """Attribute a fixture edit to a unique service decision on the monotonic clock."""

    def __init__(self):
        self.samples = self.matched = self.slow_matched = 0
        self.before, self.after = Counter(), Counter()
        self.slow_before, self.slow_after = Counter(), Counter()
        self.stages = {
            'metadata': Counter(), 'policy': Counter(), 'textAndPolicy': Counter(),
            'wordBoundary': Counter(), 'dictionaryAndDecision': Counter(),
        }
        self.stage_matches = 0

    def observe(self, boundary_us, observed_us, events):
        self.samples += 1
        decisions = [event['atMs'] for event in events if event['reason'] == 1 and
                     boundary_us // 1000 <= event['atMs'] <= observed_us // 1000]
        if len(decisions) != 1:
            return
        self.matched += 1
        decision_us = decisions[0] * 1000
        # The service timestamp is truncated to milliseconds. Bound each
        # segment using the end or the start of that millisecond respectively.
        before = (min(observed_us, decision_us + 999) - boundary_us + 99) // 100
        after = (observed_us - max(boundary_us, decision_us) + 99) // 100
        self.before[before] += 1
        self.after[after] += 1
        if observed_us - boundary_us >= 50000:
            self.slow_matched += 1
            self.slow_before[before] += 1
            self.slow_after[after] += 1
        self._observe_stages(events, decisions[0])

    def _observe_stages(self, events, decision_ms):
        stages = []
        for event in events:
            if event['reason'] == 1 and event['atMs'] == decision_ms:
                break
            if 55 <= event['reason'] <= 59:
                stages.append(event)
        stages = stages[-5:]
        if [event['reason'] for event in stages] != list(range(55, 60)):
            return
        times = [event['atMs'] for event in stages] + [decision_ms]
        if times != sorted(times) or decision_ms - times[0] > 10000:
            return
        self.stage_matches += 1
        for histogram, start, end in zip(self.stages.values(), times, times[1:]):
            histogram[(end - start) * 10] += 1

    @staticmethod
    def _percentile(bins, samples, fraction):
        remaining = math.ceil(samples * fraction)
        for value, count in sorted(bins.items()):
            remaining -= count
            if remaining <= 0:
                return value / 10
        return None

    def report(self):
        return {
            'samples': self.samples, 'matched': self.matched, 'slowMatched': self.slow_matched,
            'beforeDecisionP95Ms': self._percentile(self.before, self.matched, .95),
            'afterDecisionP95Ms': self._percentile(self.after, self.matched, .95),
            'slowBeforeDecisionMedianMs': self._percentile(self.slow_before, self.slow_matched, .5),
            'slowAfterDecisionMedianMs': self._percentile(self.slow_after, self.slow_matched, .5),
            'stageMatches': self.stage_matches,
            'stageP95Ms': {name: self._percentile(bins, self.stage_matches, .95)
                           for name, bins in self.stages.items()},
        }
