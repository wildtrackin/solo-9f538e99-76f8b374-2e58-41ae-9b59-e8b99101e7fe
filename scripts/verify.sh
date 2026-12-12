#!/usr/bin/env bash
# Reproduce every acceptance claim in one shot.
#
#   scripts/verify.sh [--out DIR]
#
# Writes:
#   DIR/bench.json        resolution/memory bench numbers (machine readable)
#   DIR/verification.txt  full transcript of this run
#
# Default DIR is $SOLO_CHECK_OUTPUT_DIR when set, else evidence/.
set -u -o pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${SOLO_CHECK_OUTPUT_DIR:-$ROOT/evidence}"
if [ "${1:-}" = "--out" ] && [ -n "${2:-}" ]; then OUT="$2"; fi
mkdir -p "$OUT"

PORT="${PORT:-$((20000 + RANDOM % 20000))}"
LOG="$(mktemp -t hammer-svc.XXXXXX.log)"
trap 'rm -f "$LOG"' EXIT

cd "$ROOT"
{
  echo "== build =="
  make -j"$(nproc)" all build/hammer-tests
  echo
  echo "== solver unit + cross-validation tests =="
  ./build/hammer-tests
  echo
  echo "== independent Python reference check (no shared code) =="
  python3 -I tests/reference_values.py --modes 256 --cycles 200
  echo
} 2>&1 | tee "$OUT/verification.txt"

{
  echo "== resolution bench (coarse 256 / fine 2048 / reference 8192) =="
  ./build/hammer-bench --cases 41 --json --out "$OUT/bench.json" >/dev/null
  ./build/hammer-bench --cases 41 | head -2
  echo
  echo "-- bench gate (machine readable summary) --"
  python3 -I - "$OUT/bench.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
keys = ("coarse", "fine", "reference", "cases", "worst_coarse_abs_err",
        "worst_fine_abs_err", "fine_within_1e-3", "peak_rss_kib",
        "mem_within_16MiB", "miss_flags_agree")
print(json.dumps({k: d[k] for k in keys}, indent=2))
PY
  echo
} 2>&1 | tee -a "$OUT/verification.txt"

PORT="$PORT" ./build/hammer-service >"$LOG" 2>&1 &
SVC=$!
trap 'kill "$SVC" 2>/dev/null; rm -f "$LOG"' EXIT
for _ in $(seq 1 100); do
  if curl -fsS "http://127.0.0.1:$PORT/healthz" >/dev/null 2>&1; then break; fi
  sleep 0.05
done

{
  echo "== end-to-end acceptance (API semantics, reject/keep, readback) =="
  python3 -I tests/acceptance.py --url "http://127.0.0.1:$PORT"
  echo
  echo "== service resident memory =="
  grep -E 'VmHWM|VmRSS' /proc/"$SVC"/status || true
  echo
} 2>&1 | tee -a "$OUT/verification.txt"

kill "$SVC" 2>/dev/null
trap 'rm -f "$LOG"' EXIT
echo "verification written to $OUT/verification.txt and $OUT/bench.json"
