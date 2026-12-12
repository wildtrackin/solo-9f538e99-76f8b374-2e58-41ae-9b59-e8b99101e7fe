#!/usr/bin/env python3
"""Independent pure-Python cross-check of the two reference scenarios.

This deliberately does not share code with the C++ solver: it builds the modal
coefficients from a brute-force Simpson quadrature of the triangular weight and
marching the modal state period by period.

Usage: python3 tests/reference_values.py [--modes N] [--cycles K]
"""
import argparse
import math
import sys

C = 200.0          # wave speed, m/s
L = 1.0            # string length, m
GAMMA = 1.0        # damping/2 (u_tt + 2 u_t = c^2 u_xx)
LO, PEAK, HI = 0.15, 0.20, 0.25


def weight(x):
    if x < LO or x > HI:
        return 0.0
    return (x - LO) / (PEAK - LO) if x <= PEAK else (HI - x) / (HI - PEAK)


def build(modes, quadrature=4000):
    """Return (readout C_n, impulse B_n, damped frequency omega_n)."""
    area = 0.5 * (HI - LO)          # integral of unit triangle
    sq = 2.0 * (HI - LO) / 3.0      # integral of squared triangle
    readout, impulse, omega = [], [], []
    for n in range(1, modes + 1):
        s = 0.0
        for q in range(quadrature + 1):
            x = LO + (HI - LO) * q / quadrature
            wq = 1.0 if q in (0, quadrature) else (4.0 if q % 2 else 2.0)
            s += wq * weight(x) * math.sin(n * math.pi * x)
        s *= (HI - LO) / quadrature / 3.0
        readout.append(math.sqrt(2.0) * s / area)
        impulse.append(math.sqrt(2.0) * s)
        w0 = n * math.pi * C / L
        omega.append(math.sqrt(w0 * w0 - GAMMA * GAMMA))
    gain = sum(r * b for r, b in zip(readout, impulse))
    impulse = [b / gain for b in impulse]
    return readout, impulse, omega


def march(strikes, period_ms, modes, cycles):
    readout, impulse, omega = build(modes)
    q = [0.0] * modes
    v = [0.0] * modes
    T = period_ms / 1000.0

    def advance(dt):
        if dt <= 0:
            return
        e = math.exp(-GAMMA * dt)
        for i in range(modes):
            w = omega[i]
            c, s = math.cos(w * dt), math.sin(w * dt)
            a = q[i]
            b = (v[i] + GAMMA * a) / w
            q[i] = e * (a * c + b * s)
            v[i] = e * ((b * w - GAMMA * a) * c - (a * w + GAMMA * b) * s)

    prev = None
    for _ in range(cycles):
        cur = []
        t = 0.0
        for tm, speed in strikes:
            advance(tm / 1000.0 - t)
            t = tm / 1000.0
            cv = sum(readout[i] * v[i] for i in range(modes))
            cur.append(cv)
            if speed > cv:
                d = speed - cv
                for i in range(modes):
                    v[i] += d * impulse[i]
        advance(T - t)
        if prev is not None and max(abs(a - b) for a, b in zip(cur, prev)) < 1e-14:
            return cur
        prev = cur
    return prev


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--modes", type=int, default=1024)
    ap.add_argument("--cycles", type=int, default=400)
    args = ap.parse_args()

    s1 = march([(0, 1.0), (102, 1.0)], 202, args.modes, args.cycles)
    s2 = march([(0, 1.0), (102, 1.5)], 202, args.modes, args.cycles)
    print("scenario 1 (both 1.0 m/s):  %.6f, %.6f  (expect 0.9048, -0.8014)" % tuple(s1))
    print("scenario 2 (last 1.5 m/s):  %.6f, %.6f  (expect 1.3573, -1.0877)" % tuple(s2))

    ok = (
        abs(s1[0] - 0.9048) <= 5e-5
        and abs(s1[1] + 0.8014) <= 5e-5
        and abs(s2[0] - 1.3573) <= 5e-5
        and abs(s2[1] + 1.0877) <= 5e-5
    )
    print("reference values:", "match" if ok else "MISMATCH")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
