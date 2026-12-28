#!/usr/bin/env python3
"""Benchmark each booking strategy. Needs `docker compose up -d --build` first."""
import argparse
import csv
import json
import statistics
import subprocess
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
API = "http://localhost:8080"
STRATEGIES = ["NAIVE", "PESSIMISTIC", "OPTIMISTIC", "REDIS"]
FIELDS = ["strategy", "rep", "booked", "oversold", "sold_out", "contended", "errors",
          "rps", "p50_ms", "p95_ms", "p99_ms"]


def call(path, body=None):
    data = json.dumps(body).encode() if body else None
    req = urllib.request.Request(API + path, data, {"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=30) as res:
        return json.load(res)


def wait_for_app():
    for _ in range(60):
        try:
            call("/health")
            return
        except OSError:
            time.sleep(1)
    raise SystemExit("app is not healthy at " + API)


def sale(strategy, rep, vus, capacity):
    event = call("/events", {"name": "bench", "capacity": capacity, "strategy": strategy})["id"]
    proc = subprocess.run(
        ["docker", "compose", "run", "--rm", "-T", "-e", f"VUS={vus}", "-e", f"EVENT_ID={event}",
         "k6", "run", "--quiet", "/bench/flash-sale.js"],
        cwd=ROOT, capture_output=True, text=True)
    line = next((l for l in proc.stdout.splitlines() if l.startswith("RESULT ")), None)
    if proc.returncode or line is None:
        raise SystemExit(f"k6 failed ({proc.returncode}):\n{proc.stdout[-2000:]}\n{proc.stderr[-2000:]}")
    m = json.loads(line.removeprefix("RESULT "))
    count = lambda name: int(m.get(f"out_{name}", {}).get("count", 0))
    answered = count("BOOKED") + count("SOLD_OUT") + count("CONTENDED") + count("ERROR")
    if answered != vus:
        raise SystemExit(f"expected {vus} outcomes, k6 recorded {answered}")
    seconds = (m["finished"]["max"] - m["started"]["min"]) / 1000
    report = call(f"/events/{event}")  # booked/oversold come from the database, not from k6
    return {
        "strategy": strategy, "rep": rep, "booked": report["booked"], "oversold": report["oversold"],
        "sold_out": count("SOLD_OUT"), "contended": count("CONTENDED"), "errors": count("ERROR"),
        "rps": round(vus / seconds), "p50_ms": round(m["latency"]["med"]),
        "p95_ms": round(m["latency"]["p(95)"]), "p99_ms": round(m["latency"]["p(99)"]),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--vus", type=int, default=10_000)
    p.add_argument("--capacity", type=int, default=500)
    p.add_argument("--reps", type=int, default=5)
    p.add_argument("--out", type=Path, default=ROOT / "bench" / "results.csv")
    a = p.parse_args()

    wait_for_app()
    for _ in range(2):  # warm caches and connection pools; discarded
        for s in STRATEGIES:
            sale(s, 0, a.vus, a.capacity)

    rows = []
    for rep in range(a.reps):
        k = rep % len(STRATEGIES)  # rotate so no strategy always runs first
        for s in STRATEGIES[k:] + STRATEGIES[:k]:
            rows.append(sale(s, rep + 1, a.vus, a.capacity))
            print(rows[-1], flush=True)

    with a.out.open("w", newline="") as f:
        w = csv.DictWriter(f, FIELDS)
        w.writeheader()
        w.writerows(rows)

    cols = FIELDS[2:]
    print(f"\nMedian of {a.reps} runs, {a.vus} users, {a.capacity} tickets\n")
    print("| strategy | " + " | ".join(cols) + " |")
    print("|---" * (len(cols) + 1) + "|")
    for s in STRATEGIES:
        mine = [r for r in rows if r["strategy"] == s]
        print(f"| {s} | " + " | ".join(f"{statistics.median(r[c] for r in mine):g}" for c in cols) + " |")


if __name__ == "__main__":
    main()
