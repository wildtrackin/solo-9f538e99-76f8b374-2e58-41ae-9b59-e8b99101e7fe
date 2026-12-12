#!/usr/bin/env python3
"""Concurrency consistency check for the hammer rig HTTP service.

Fires many concurrent speed changes at the service.  Every response carries a
strictly increasing `sequence` plus the full score that was current after the
request was applied.  A serial order exists iff:

  * sequences are unique and, when sorted, increase by exactly one from the
    pre-test value;
  * replaying the responses in sequence order reproduces the final score read
    back from GET /score;
  * every revision increment corresponds to an `adopted: true` response, and
    every non-adopted response leaves the score unchanged relative to the
    previous applied score in the serial order.

Usage: python3 tests/concurrency_check.py [--url URL] [--workers N] [--rounds R]
"""
import argparse
import json
import queue
import sys
import threading
import urllib.request


def request(url, method="GET", body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(url, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.loads(r.read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--workers", type=int, default=24)
    ap.add_argument("--rounds", type=int, default=6)
    args = ap.parse_args()

    base = args.url.rstrip("/")

    # Establish a known score.
    setup = request(
        base + "/score",
        "PUT",
        {
            "period_ms": 202,
            "strikes": [
                {"time_ms": 0, "speed_mps": 1.0},
                {"time_ms": 102, "speed_mps": 1.0},
            ],
        },
    )
    start_seq = setup["sequence"]

    results = queue.Queue()
    errors = queue.Queue()

    def worker(wid):
        try:
            for r in range(args.rounds):
                idx = (wid + r) % 2
                speed = 0.1 + ((wid * 37 + r * 11) % 190) / 100.0
                resp = request(
                    base + "/score/strikes/%d/speed" % idx,
                    "PATCH",
                    {"speed_mps": round(speed, 2)},
                )
                results.put(resp)
        except Exception as e:  # noqa: BLE001 - report and fail the check
            errors.put("%s" % e)

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(args.workers)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    if not errors.empty():
        print("request failures:", list(errors.queue))
        return 1

    responses = []
    while not results.empty():
        responses.append(results.get())

    expected = args.workers * args.rounds
    if len(responses) != expected:
        print("got %d responses, expected %d" % (len(responses), expected))
        return 1

    seqs = [r["sequence"] for r in responses]
    if len(set(seqs)) != len(seqs):
        print("duplicate sequence numbers")
        return 1
    seqs_sorted = sorted(seqs)
    if seqs_sorted != list(range(start_seq + 1, start_seq + 1 + expected)):
        print("sequence numbers are not contiguous:", seqs_sorted[:5], "...")
        return 1

    ordered = sorted(responses, key=lambda r: r["sequence"])

    # Replay: the "score" field of each response is the state after its own
    # mutation; it must equal the "candidate" when adopted and the previous
    # state when not.
    prev = setup["score"]
    revisions = [setup["revision"]]
    for resp in ordered:
        if resp["adopted"]:
            if resp["score"] != resp["candidate"]:
                print("adopted response does not expose its candidate")
                return 1
            if resp["current_analysis"]["missed_count"] != 0:
                print("adopted a score with misses")
                return 1
        else:
            if resp["score"] != prev:
                print("rejected response changed the score")
                return 1
            if resp["analysis"]["missed_count"] == 0:
                print("rejected a score with no misses")
                return 1
        prev = resp["score"]
        revisions.append(resp["revision"])
    if revisions != sorted(revisions):
        print("revisions are not monotone")
        return 1
    if revisions[-1] - revisions[0] != sum(1 for r in ordered if r["adopted"]):
        print("revision count does not match adopted responses")
        return 1

    final = request(base + "/score")
    if final["score"] != prev:
        print("final score does not match the serial replay")
        print("  replay:", prev)
        print("  server:", final["score"])
        return 1
    if final["revision"] != revisions[-1]:
        print("final revision mismatch")
        return 1
    if final["analysis"]["missed_count"] != 0:
        print("final adopted score has misses")
        return 1

    print(
        "concurrency ok: %d requests, sequences %d..%d, %d adopted, final revision %d"
        % (
            expected,
            seqs_sorted[0],
            seqs_sorted[-1],
            sum(1 for r in ordered if r["adopted"]),
            final["revision"],
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
