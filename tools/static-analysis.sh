#!/bin/bash
# Static analysis + sanitizers for the C code (runs in the canxl-ci docker image if needed):
#   1. cppcheck (warning, performance, portability) on all C sources
#   2. gcc -fanalyzer on the portable sources
#   3. unit tests built with clang AddressSanitizer + UndefinedBehaviorSanitizer
# The QNX-only files are checked with __QNXNTO__ defined but without the SDP headers.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v cppcheck >/dev/null || ! command -v clang >/dev/null; then
    docker image inspect canxl-ci:latest >/dev/null 2>&1 || \
        docker build -q -f "$ROOT/docker/Dockerfile.ci" -t canxl-ci:latest "$ROOT/docker"
    exec docker run --rm -u "$(id -u):$(id -g)" -v "$ROOT:$ROOT" -w "$ROOT" canxl-ci:latest tools/static-analysis.sh
fi
cd "$ROOT"
rc=0
echo "== cppcheck $(cppcheck --version | cut -d' ' -f2)"
if cppcheck --quiet --error-exitcode=1 --enable=warning,performance,portability --inline-suppr \
        --std=c11 -Iinclude -Iqnx/dev-canxl \
        --suppress=missingIncludeSystem --suppress=unknownMacro \
        lib qnx tests/unit_tests.c tests/fuzz 2>&1; then
    echo "cppcheck: no findings"
else
    rc=1
fi

echo "== gcc $(gcc -dumpfullversion) -fanalyzer (portable sources)"
mkdir -p build/analyzer
out=""
for f in lib/canxl.c lib/dlt.c; do
    out+=$(gcc -fanalyzer -O1 -std=gnu11 -Wall -Wextra -Iinclude -c "$f" -o build/analyzer/x.o 2>&1 || true)
done
if [ -n "$out" ]; then echo "$out"; rc=1; else echo "gcc -fanalyzer: no findings"; fi

echo "== unit tests with ASan + UBSan (clang $(clang -dumpversion))"
clang -g -O1 -std=gnu11 -fsanitize=address,undefined -fno-sanitize-recover=all -Iinclude \
    -o build/analyzer/unit_tests_asan tests/unit_tests.c lib/canxl.c lib/dlt.c -lpthread
build/analyzer/unit_tests_asan || rc=1
exit $rc
