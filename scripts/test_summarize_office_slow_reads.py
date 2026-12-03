import json
import unittest

from summarize_office_slow_reads import EVENTS, samples


def event(i, pid=11, **data):
    return json.dumps(dict(component="content-agent", pid=pid, session=42, event=EVENTS[i],
                           data=dict(sample=1, **data)))


class SamplesTest(unittest.TestCase):
    def test_reordered_duplicates_and_append_only_phase_ids(self):
        phases = event(1, walk=1100, parse=1200, reply=9950)
        tail = event(2, parts_done=5200, extracted=9900, child_cpu_us=600)
        result, = samples([tail, phases, event(0, elapsed_us=10000, last_stage=14,
                                                path="private", error=0), phases, tail])
        self.assertEqual(result["missing_events"], [])
        self.assertEqual(result["last_stage"], "extracted")
        self.assertEqual(result["longest_measured_interval"],
                         {"from": "parts_done", "to": "extracted", "us": 4700})
        self.assertNotIn("private", str(result))

    def test_truncated_warm_timeout_and_distinct_hosts(self):
        results = list(samples([event(1, parse=0, walk=0, enumerator=250, main=0),
                                event(0, cold=0, error=1460, last_stage=7, stage_age_us=30000000),
                                event(1, pid=12, package=100, partset=250), '{"event":"document_office_']))
        timeout, partial = results
        self.assertEqual(timeout["last_stage"], "enumerator")
        self.assertEqual(timeout["stage_age_us"], 30000000)
        self.assertIsNone(timeout["longest_measured_interval"])
        self.assertEqual(timeout["missing_events"], [EVENTS[2]])
        self.assertEqual(partial["pid"], 12)
        self.assertNotIn("error", partial)

    def test_no_invented_time_across_missing_parts_done(self):
        result, = samples([event(1, parse=500, reply=15500), event(2, system_sampled=0,
                                                                      system_busy_permille=0)])
        self.assertIsNone(result["longest_measured_interval"])
        self.assertNotIn("system_busy_permille", result)


if __name__ == "__main__":
    unittest.main()
