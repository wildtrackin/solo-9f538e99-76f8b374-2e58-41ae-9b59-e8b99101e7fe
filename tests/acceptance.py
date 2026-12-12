#!/usr/bin/env python3
"""End-to-end acceptance check for the hammer-rig HTTP service.

Starts the service (unless --url is given), walks the two reference scenarios
from the spec, checks the accept/reject policy, and runs the concurrency
consistency check.  Exits non-zero on the first broken expectation.

Usage:
  python3 tests/acceptance.py [--url URL] [--bin PATH]
  python3 tests/acceptance.py             # builds + starts build/hammer-service
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


class Client:
    def __init__(self, base):
        self.base = base.rstrip("/")

    def _call(self, method, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            raw = e.read()
            try:
                return e.code, json.loads(raw)
            except json.JSONDecodeError:
                return e.code, raw.decode(errors="replace")

    def get(self, path):
        return self._call("GET", path)

    def post(self, path, body):
        return self._call("POST", path, body)

    def patch(self, path, body):
        return self._call("PATCH", path, body)


def expect(cond, msg):
    if not cond:
        print("FAIL:", msg)
        raise SystemExit(1)
    print("ok:", msg)


def close(a, b, tol):
    return abs(a - b) <= tol


def find_port(exe):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_ready(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(
                "http://127.0.0.1:%d/healthz" % port, timeout=1
            ) as r:
                if r.status == 200:
                    return True
        except Exception:  # noqa: BLE001 - retry until timeout
            time.sleep(0.05)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url")
    ap.add_argument("--bin", default=os.path.join(ROOT, "build", "hammer-service"))
    ap.add_argument("--keep-server", action="store_true")
    args = ap.parse_args()

    proc = None
    if args.url:
        base = args.url
    else:
        if not os.path.exists(args.bin):
            subprocess.check_call(["make", "-C", ROOT, "service"], stdout=sys.stderr)
        port = find_port(args.bin)
        env = dict(os.environ, PORT=str(port))
        log = tempfile.NamedTemporaryFile(prefix="hammer-svc-", suffix=".log", delete=False)
        proc = subprocess.Popen([args.bin], env=env, stdout=log, stderr=log)
        base = "http://127.0.0.1:%d" % port
        expect(wait_ready(port), "service becomes healthy on port %d" % port)

    c = Client(base)

    # --- reference scenario 1: both hammers at 1 m/s -> no miss, adopted.
    st, body = c.post(
        "/score",
        {
            "period_ms": 202,
            "strikes": [
                {"time_ms": 0, "speed_mps": 1.0},
                {"time_ms": 102, "speed_mps": 1.0},
            ],
        },
    )
    expect(st == 200, "submit period-202 score returns 200")
    expect(body["adopted"], "clean score is adopted")
    expect(body["analysis"]["missed_count"] == 0, "clean score reports no miss")
    cv = [s["contact_velocity_mps"] for s in body["analysis"]["strikes"]]
    expect(close(cv[0], 0.9048, 5e-5), "strike 0 contact velocity is 0.9048 (got %.6f)" % cv[0])
    expect(close(cv[1], -0.8014, 5e-5), "strike 1 contact velocity is -0.8014 (got %.6f)" % cv[1])
    rev_before = body["revision"]

    # --- read back the current score
    st, cur = c.get("/score")
    expect(st == 200, "GET /score returns 200")
    expect(cur["score"]["period_ms"] == 202 and len(cur["score"]["strikes"]) == 2,
           "readback returns the current score")
    expect(cur["revision"] == rev_before, "readback revision matches")

    # --- change the last hammer to 1.5 m/s -> first hammer misses -> keep score
    st, body = c.post(
        "/score",
        {
            "period_ms": 202,
            "strikes": [
                {"time_ms": 0, "speed_mps": 1.0},
                {"time_ms": 102, "speed_mps": 1.5},
            ],
        },
    )
    expect(st == 200, "submitting the 1.5 m/s last hammer returns 200")
    expect(not body["adopted"], "score with a miss is rejected")
    expect(body["analysis"]["missed_count"] == 1, "candidate reports exactly one miss")
    cv = [s["contact_velocity_mps"] for s in body["analysis"]["strikes"]]
    expect(close(cv[0], 1.3573, 5e-5), "missed-strike velocity is 1.3573 (got %.6f)" % cv[0])
    expect(close(cv[1], -1.0877, 5e-5), "last-strike velocity is -1.0877 (got %.6f)" % cv[1])
    expect(body["analysis"]["strikes"][0]["missed"], "strike 0 is flagged as missing")
    expect(not body["analysis"]["strikes"][1]["missed"], "strike 1 connects")
    expect(body["score"]["strikes"][1]["speed_mps"] == 1.0,
           "the original score is kept")
    expect(body["revision"] == rev_before, "revision does not advance on rejection")

    # --- single-hammer speed change via the dedicated endpoint
    st, body = c.patch("/score/strikes/1/speed", {"speed_mps": 1.5})
    expect(st == 200, "PATCH last-hammer speed returns 200")
    expect(not body["adopted"] and body["analysis"]["missed_count"] == 1,
           "PATCH that would miss is rejected")
    st, body = c.patch("/score/strikes/0/speed", {"speed_mps": 1.05})
    expect(st == 200 and body["adopted"], "PATCH to a safe speed is adopted")
    st, cur = c.get("/score")
    expect(cur["score"]["strikes"][0]["speed_mps"] == 1.05,
           "adopted speed change is visible in the readback")

    # --- validation
    for bad, why in [
        ({"period_ms": 99, "strikes": [{"time_ms": 0, "speed_mps": 1}]}, "period < 100"),
        ({"period_ms": 501, "strikes": [{"time_ms": 0, "speed_mps": 1}]}, "period > 500"),
        ({"period_ms": 100, "strikes": []}, "empty strike list"),
        ({"period_ms": 100, "strikes": [{"time_ms": 0, "speed_mps": 0.05}]}, "speed < 0.1"),
        ({"period_ms": 100, "strikes": [{"time_ms": 0, "speed_mps": 2.5}]}, "speed > 2"),
        ({"period_ms": 100, "strikes": [{"time_ms": 100, "speed_mps": 1}]}, "time == period"),
        (
            {"period_ms": 100,
             "strikes": [{"time_ms": 1, "speed_mps": 1}, {"time_ms": 1, "speed_mps": 1.2}]},
            "duplicate strike times",
        ),
        ({"period_ms": 100, "strikes": [{"time_ms": 0.5, "speed_mps": 1}]}, "fractional time"),
        ({"period_ms": 100, "strikes": [{"time_ms": 0, "speed_mps": 1.0}] * 9}, "9 strikes"),
    ]:
        st, body = c.post("/score", bad)
        expect(st == 400, "rejects %s with 400" % why)

    # Re-establish a known good score after the validation probes.
    c.post(
        "/score",
        {
            "period_ms": 202,
            "strikes": [
                {"time_ms": 0, "speed_mps": 1.0},
                {"time_ms": 102, "speed_mps": 1.0},
            ],
        },
    )

    # --- concurrency consistency
    subprocess.check_call(
        [
            sys.executable,
            "-I",
            os.path.join(HERE, "concurrency_check.py"),
            "--url",
            base,
            "--workers",
            "24",
            "--rounds",
            "8",
        ]
    )
    print("ok: concurrent replies admit a serial order and match the final score")

    if proc is not None and not args.keep_server:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    print("acceptance: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
