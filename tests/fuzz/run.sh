#!/bin/bash
# Build and run the libFuzzer harnesses with AddressSanitizer + UndefinedBehaviorSanitizer.
#   tests/fuzz/run.sh [seconds per target, default 60]
# Needs clang with libFuzzer: runs in the canxl-ci docker image when clang is not installed.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SECS=${1:-60}
if ! command -v clang >/dev/null || ! echo 'int LLVMFuzzerTestOneInput(const char*d,long n){return 0;}' \
        | clang -x c -fsanitize=fuzzer -o /dev/null - 2>/dev/null; then
    docker image inspect canxl-ci:latest >/dev/null 2>&1 || \
        docker build -q -f "$ROOT/docker/Dockerfile.ci" -t canxl-ci:latest "$ROOT/docker"
    exec docker run --rm -u "$(id -u):$(id -g)" -v "$ROOT:$ROOT" -w "$ROOT" canxl-ci:latest tests/fuzz/run.sh "$SECS"
fi
OUT=$ROOT/build/fuzz
mkdir -p "$OUT"
python3 "$ROOT/tests/fuzz/make_corpus.py" "$OUT/seeds" >/dev/null
CF=(-g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -I"$ROOT/include")
SRC=("$ROOT/lib/canxl.c" "$ROOT/lib/dlt.c")
declare -A SEEDS=([fuzz_wire]=wire [fuzz_vbus]=vbus)
rc=0
printf '%-18s %12s %10s %8s %s\n' target execs exec/s cov result
for t in fuzz_wire fuzz_vbus; do
    clang "${CF[@]}" -o "$OUT/$t" "$ROOT/tests/fuzz/$t.c" "${SRC[@]}" -lpthread
    mkdir -p "$OUT/corpus/$t"
    cp -n "$OUT/seeds/${SEEDS[$t]}"/* "$OUT/corpus/$t/" 2>/dev/null || true
    log=$OUT/$t.log
    if (cd "$OUT" && "./$t" -max_total_time="$SECS" -print_final_stats=1 -max_len=8192 "corpus/$t" >"$log" 2>&1); then
        res=ok
    else
        res=CRASH; rc=1
    fi
    execs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$log")
    rate=$(sed -n 's/^stat::average_exec_per_sec: *//p' "$log")
    cov=$(grep -oE 'cov: [0-9]+' "$log" | tail -1 | cut -d' ' -f2)
    printf '%-18s %12s %10s %8s %s\n' "$t" "${execs:-?}" "${rate:-?}" "${cov:-?}" "$res"
    [ "$res" = ok ] || tail -40 "$log"
done
exit $rc
