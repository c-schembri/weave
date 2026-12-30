"""Synthetic qualification of the comparison evidence handling."""
import json
import unittest

from matrix import schedule
from report import read_report, summarize


def evidence(batch=False, variant=None):
    masks = {1: [1], 2: [1, 4]}
    paired = variant is not None and variant != "wide"
    streaming = (variant or "").startswith("stream-")
    workload = (variant or "").removeprefix("stream-")
    size = 32
    if workload in ("tcp64k", "tls64k"):
        size = 65536
    elif workload in ("tcp1m", "tls1m"):
        size = 1048576
    elif workload in ("tcp4m", "tls4m"):
        size = 4194304
    rows = [dict(before_pair=paired, crossed=streaming, server_masks=masks, unavailable=[4, 8, 16, 32],
                 client_mask=0xF00, repetitions=5, smoke=False, batch=batch, variant=variant)]
    for rep, version, count, peer in schedule(masks, 5, batch, variant):
        role = variant or ("batch" if batch else "server" if count else "client")
        warmup, iterations = (32, 512) if batch else (128, 1024) if count else (512, 4096)
        lanes = 16 if count else 1
        if size >= 1048576:
            warmup, iterations, lanes = 16, 128, 1
        elif variant:
            warmup, iterations, lanes = (32, 256, 64) if count else (128, 1024, 1)
        rate = 120 if peer == "current" else 100
        rows.append(dict(repetition=rep, role=role, peer=peer, http=version, server_cores=count or 1,
                         lanes=lanes, width=16 if batch else 1, warmup=warmup,
                         size=size, tls=workload.startswith("tls"), streaming=streaming,
                         iterations=iterations, req_s=rate, p50_us=10, p99_us=30))
    return rows


class Comparison(unittest.TestCase):
    def test_complete(self):
        for batch in (False, True):
            rows = evidence(batch)
            items = list(summarize(read_report(map(json.dumps, rows))))
            self.assertEqual(len(items), 5 if batch else 23)
            for item in items:
                delta = 0 if item["peer"] == "current" else 20
                self.assertEqual(item["current_vs_peer_pct"], delta)
                self.assertEqual(item["paired_range_pct"], [delta, delta])

    def test_extended(self):
        for variant in ("wide", "tcp32", "tls32", "tls64k", "tcp64k", "tcp1m", "tls1m", "tcp4m", "tls4m",
                        "stream-tcp1m", "stream-tls1m", "stream-tcp4m", "stream-tls4m"):
            rows = evidence(variant=variant)
            self.assertEqual(len(read_report(map(json.dumps, rows))), 14 if variant.startswith("stream-") else 12)
            for field in ("tls", "streaming", "size", "lanes", "warmup", "iterations"):
                original = rows[1][field]
                rows[1][field] = not original if isinstance(original, bool) else original * 2
                with self.assertRaises(ValueError):
                    read_report(map(json.dumps, rows))
                rows[1][field] = original

    def test_crossed_streaming(self):
        rows = evidence(variant="stream-tls4m")
        for row in rows[1:]:
            if row["peer"] == "current_on_before":
                row["req_s"] = 60 if row["repetition"] == 3 else 150
            elif row["peer"] == "before":
                row["req_s"] = 80
        items = {item["peer"]: item for item in summarize(read_report(map(json.dumps, rows)))
                 if item["http"] == 2}
        client = items["current_on_before"]
        self.assertEqual(client["mib_s"], [600, 240, 600])
        self.assertEqual(client["vs_before_pair_pct"], 50)
        self.assertEqual(client["vs_before_pair_range_pct"], [-40, 50])
        self.assertEqual(client["current_vs_peer_pct"], -20)
        self.assertEqual(items["before"]["vs_before_pair_pct"], -20)
        self.assertEqual(items["before"]["current_vs_peer_pct"], 50)
        self.assertNotIn("vs_before_pair_pct", items["curl"])

    def test_missing_crossed_endpoint(self):
        for variant in ("stream-tcp1m", "stream-tls4m"):
            rows = evidence(variant=variant)
            incomplete = [row for row in rows if row.get("peer") != "current_on_before"]
            with self.assertRaises(ValueError):
                read_report(map(json.dumps, incomplete))
            # Only the 1 MiB workload has earlier three-combination evidence.
            incomplete[0].pop("crossed")
            if variant == "stream-tcp1m":
                self.assertEqual(len(read_report(map(json.dumps, incomplete))), 12)
            else:
                with self.assertRaises(ValueError):
                    read_report(map(json.dumps, incomplete))
        for variant in (None, "wide", "tls1m"):
            rows = evidence(variant=variant)
            rows[0]["crossed"] = True
            with self.assertRaises(ValueError):
                read_report(map(json.dumps, rows))

    def test_payload_throughput(self):
        for variant, factor in (("tls64k", 1 / 16), ("tcp1m", 1), ("tls4m", 4)):
            rows = evidence(variant=variant)
            rows[1]["req_s"] = 32
            items = list(summarize(read_report(map(json.dumps, rows))))
            for item in items:
                self.assertEqual(item["mib_s"], [rate * factor for rate in item["req_s"]])
            self.assertEqual(min(item["mib_s"][1] for item in items), 32 * factor)

    def test_original_pair(self):
        rows = evidence(variant="tcp64k")
        unpaired = [row for row in rows if row.get("peer") != "before_pair"]
        with self.assertRaises(ValueError):
            read_report(map(json.dumps, unpaired))
        # Older reports have only the fixed-server baseline.
        unpaired[0].pop("before_pair")
        self.assertEqual(len(read_report(map(json.dumps, unpaired))), 10)
        unpaired[0]["variant"] = "tcp1m"
        with self.assertRaises(ValueError):
            read_report(map(json.dumps, unpaired))

    def test_invalid(self):
        for change in ({"error": "timeout"}, {"width": 1}, {"req_s": 0}, {"p99_us": 2},
                       {"iterations": 256}, {"p50_us": float("nan")}):
            rows = evidence(True)
            rows[1].update(change)
            with self.assertRaises(ValueError):
                read_report(map(json.dumps, rows))
        rows = evidence()
        for invalid in (rows[:-1], rows + [rows[-1]]):
            with self.assertRaises(ValueError):
                read_report(map(json.dumps, invalid))
        rows[0]["client_mask"] = 15
        with self.assertRaises(ValueError):
            read_report(map(json.dumps, rows))

    def test_outlier(self):
        rows = evidence()
        rows[1]["req_s"] = 1
        items = summarize(read_report(map(json.dumps, rows)))
        self.assertEqual(min(item["req_s"][1] for item in items), 1)


if __name__ == "__main__":
    unittest.main()
