#!/usr/bin/env bash
# Rebuild from scratch and regenerate every measured output in docs/.
# Writes to $OUT (default: repro_out/) so a run on a busy machine never overwrites
# the committed numbers by accident. Compare, then copy over docs/ deliberately.
#
#   scripts/reproduce.sh            # Release build, tests, benchmarks, calibration, session checks
#   SANITIZERS=1 scripts/reproduce.sh   # also the TSan and ASan/UBSan runs (slow)
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${OUT:-repro_out}
JOBS=${JOBS:-$(( $(nproc) / 2 > 0 ? $(nproc) / 2 : 1 ))}
mkdir -p "$OUT"
stamp() { echo "Captured on: $(uname -sr), $(g++ --version | head -1), $(nproc) logical cores, $(date -u +%Y-%m-%dT%H:%MZ)"; }

cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build-release -j"$JOBS"
B=build-release

{ stamp; for t in structures_test "matching_test 1000000" "concurrent_test 400000 4 3" queue_fill_model_test session_protocol_test; do
    echo; echo "=============== $t ==============="; ./$B/$t; done; } | tee "$OUT/test_output.txt"
{ stamp; echo "Command: ./matching_bench 1000000"; echo; ./$B/matching_bench 1000000; } | tee "$OUT/benchmark_output.txt"
{ stamp; ./$B/run_fill_calibration 20 300000; } | tee "$OUT/fill_calibration_output.txt"
caps=$(mktemp -d)
./$B/exchange_sim_bench replay 100 400 "$caps" | tee "$OUT/session_replay_output.txt"
./$B/exchange_sim_bench defects 30 200 40 | tee "$OUT/session_defects_output.txt"
./$B/exchange_sim_bench reconnect | tee "$OUT/session_reconnect_output.txt"
rm -rf "$caps"

if [[ "${SANITIZERS:-0}" == 1 ]]; then
  # TSan needs a shadow-memory layout that high ASLR entropy breaks (WSL2, newer kernels).
  RUN="setarch $(uname -m) -R"
  cmake -S . -B build-tsan -DENABLE_TSAN=ON -DBUILD_RACE_DEMO=ON >/dev/null && cmake --build build-tsan -j"$JOBS"
  { for t in structures_test "matching_test 200000" "concurrent_test 120000 4 3" queue_fill_model_test session_protocol_test; do
      echo "=============== $t ==============="; $RUN ./build-tsan/$t; done; } 2>&1 | tee "$OUT/tsan_clean_run.txt"
  cmake -S . -B build-asan -DENABLE_ASAN=ON >/dev/null && cmake --build build-asan -j"$JOBS"
  { for t in structures_test "matching_test 200000" "concurrent_test 120000 4 3" queue_fill_model_test session_protocol_test; do
      echo "=============== $t ==============="; ./build-asan/$t; done; } 2>&1 | tee "$OUT/asan_ubsan_clean_run.txt"
fi
echo "done: outputs in $OUT/"
