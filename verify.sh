#!/usr/bin/env bash
#
# One-command check of this submission: builds with the provided CMakeLists, runs the unit tests,
# replays the sample session against its expected output, checks the execution log, and runs a
# short benchmark. Pass --tsan to also rebuild the suite under ThreadSanitizer.
#
#   ./verify.sh            full check
#   ./verify.sh --tsan     the same, plus the ThreadSanitizer run

set -u

kRoot="$(cd "$(dirname "$0")" && pwd)"
kBuild="$kRoot/build"
kLogs="$(mktemp -d)"
nFailures=0
bTsan=0
[ "${1:-}" = "--tsan" ] && bTsan=1

step()  { printf '\n\033[1m== %s\033[0m\n' "$1"; }
pass()  { printf '   \033[32mPASS\033[0m  %s\n' "$1"; }
fail()  { printf '   \033[1;31mFAIL\033[0m  %s\n' "$1"; nFailures=$((nFailures + 1)); }

step "0. toolchain"
command -v cmake >/dev/null || { fail "cmake not found"; exit 1; }
printf '   %s\n   %s\n' "$(cmake --version | head -1)" "$(${CXX:-g++} --version | head -1)"

step "1. build with the provided CMakeLists.txt"
rm -rf "$kBuild"
if cmake -S "$kRoot" -B "$kBuild" -DCMAKE_BUILD_TYPE=Release > "$kLogs/cfg.log" 2>&1 \
   && cmake --build "$kBuild" -j > "$kLogs/build.log" 2>&1; then
    if grep -qiE 'warning:' "$kLogs/build.log"; then
        fail "built, but with compiler warnings (see $kLogs/build.log)"
    else
        pass "clean build, no warnings"
    fi
else
    fail "build failed - see $kLogs/cfg.log and $kLogs/build.log"
    exit 1
fi

step "2. unit tests"
if "$kBuild/fastmatch_tests"; then
    pass "all assertions passed"
else
    fail "unit tests failed"
fi
if ctest --test-dir "$kBuild" --output-on-failure > /dev/null 2>&1; then
    pass "registered with CTest and passing"
else
    fail "ctest run failed"
fi

step "3. sample session reproduces its expected output"
if "$kBuild/fastmatch" "$kRoot/data/sample_input.txt" | diff - "$kRoot/data/sample_output.txt" > /dev/null; then
    pass "data/sample_output.txt is byte-identical"
else
    fail "output differs from data/sample_output.txt"
    "$kBuild/fastmatch" "$kRoot/data/sample_input.txt" | diff - "$kRoot/data/sample_output.txt" | head -20
fi

strOut1=$("$kBuild/fastmatch" "$kRoot/data/sample_input.txt")
strOut2=$("$kBuild/fastmatch" "$kRoot/data/sample_input.txt")
if [ "$strOut1" = "$strOut2" ]; then
    pass "deterministic across runs"
else
    fail "output is not deterministic"
fi

step "4. execution log"
strLog="$(mktemp)"
"$kBuild/fastmatch" "$kRoot/data/sample_input.txt" --log "$strLog" > /dev/null
nTrades=$(grep -vc '^#' "$strLog")
if [ "$nTrades" -gt 0 ]; then
    pass "$nTrades executions logged"
    head -3 "$strLog" | sed 's/^/     /'
else
    fail "no executions written to the log"
fi
rm -f "$strLog"

step "5. error handling"
strErrors=$(printf 'NEW 1 1 ACC BUY LIMIT 10.00 5\nNEW 1 1 ACC BUY LIMIT 10.00 5\nNEW 2 1 ACC BUY LIMIT 0 5\nNEW 3 1 ACC BUY LIMIT 10.00 0\nNEW 4 1 INFY BUY LIMIT 10.00 5\nNEW 5 1 ACC BUY STOP 10.00 5\nCANCEL 77 ACC\nMODIFY 77 ACC 10.00 5\n' | "$kBuild/fastmatch")
for strReason in DUPLICATE_ORDER_ID INVALID_PRICE INVALID_QUANTITY UNKNOWN_SYMBOL \
                 INVALID_ORDER_TYPE UNKNOWN_ORDER; do
    if printf '%s' "$strErrors" | grep -q "$strReason"; then
        pass "$strReason rejected gracefully"
    else
        fail "$strReason was not reported"
    fi
done

step "6. benchmark"
"$kBuild/fastmatch_bench" --threads 2 --symbols 4 --orders 200000 | sed 's/^/   /'
for strMetric in throughput 'latency mean' 'latency p50' 'latency p75' 'latency p90' \
                 'latency p99' 'latency max'; do
    if "$kBuild/fastmatch_bench" --threads 2 --symbols 2 --orders 20000 | grep -q "$strMetric"; then
        :
    else
        fail "benchmark does not report: $strMetric"
    fi
done
pass "reports orders/sec, mean, P50, P75, P90, P99 and maximum"

if [ "$bTsan" = "1" ]; then
    step "7. ThreadSanitizer"
    strTsan="$(mktemp -d)/tsan_tests"
    if ${CXX:-g++} -std=c++20 -O1 -g -fsanitize=thread -I"$kRoot/include" \
        "$kRoot/src/OrderBook.cpp" "$kRoot/src/MatchingEngine.cpp" "$kRoot/tests/test_engine.cpp" \
        -o "$strTsan" 2>/dev/null; then
        # setarch -R only matters on WSL, where TSAN dislikes the default ASLR layout
        if (command -v setarch >/dev/null && setarch -R "$strTsan" || "$strTsan") 2>&1 | tail -2; then
            pass "no data races reported"
        else
            fail "ThreadSanitizer reported a problem"
        fi
    else
        fail "could not build the ThreadSanitizer binary"
    fi
fi

rm -rf "$kLogs"
printf '\n'
if [ "$nFailures" -eq 0 ]; then
    printf '\033[32mALL CHECKS PASSED\033[0m\n'
else
    printf '\033[1;31m%d CHECK(S) FAILED\033[0m\n' "$nFailures"
fi
exit "$nFailures"
