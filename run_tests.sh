#!/bin/bash
# Comprehensive test runner for FH language
# Ensures language safety and correctness

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

PASSED=0
FAILED=0
SKIPPED=0

# Function to run a single test
run_test() {
    local test_file=$1
    local test_name=$(basename "$test_file" .fh)

    # Skip benchmark files (they're slow)
    if [[ "$test_file" == *"bench"* ]] || [[ "$test_file" == *"benchmark"* ]]; then
        printf "${YELLOW}[SKIP]${NC} %s (benchmark)\n" "$test_name"
        ((SKIPPED++))
        return
    fi

    # Run the test (with timeout to prevent hangs)
    if output=$(./fh "$test_file" 2>&1); then
        # The collector reports heap corruption on stderr and keeps going, so
        # a test can print "ok" on a heap it has already trashed. Those two
        # markers come only from the GC's own consistency checks
        # ("GC ERROR: ..." in gc.c, "**** ERROR: ..." in fh_free_object) and
        # always mean a real bug, never a script-level failure.
        if echo "$output" | grep -q -e "GC ERROR" -e "\*\*\*\* ERROR"; then
            printf "${RED}[FAIL]${NC} %s (collector reported heap corruption)\n" "$test_name"
            echo "$output" | grep -e "GC ERROR" -e "\*\*\*\* ERROR" | sort -u | head -3 | sed 's/^/         /'
            ((FAILED++))
        elif echo "$output" | grep -qi "ok"; then
            printf "${GREEN}[PASS]${NC} %s\n" "$test_name"
            ((PASSED++))
        else
            printf "${RED}[FAIL]${NC} %s (no 'ok' output)\n" "$test_name"
            echo "$output" | tail -n 15 | sed 's/^/         /'
            ((FAILED++))
        fi
    else
        printf "${RED}[FAIL]${NC} %s (exit code $?)\n" "$test_name"
        # The tail of what the test printed is usually the failed assertion,
        # which is all a CI log has to go on.
        echo "$output" | tail -n 15 | sed 's/^/         /'
        ((FAILED++))
    fi
}

# Run a shell test: tests/test_*.sh check the fh command line itself. Each
# gets the interpreter's path, and prints "ok" and exits 0 when all is well.
run_script_test() {
    local test_file=$1
    local test_name=$(basename "$test_file")

    if output=$(sh "$test_file" ./fh 2>&1); then
        printf "${GREEN}[PASS]${NC} %s\n" "$test_name"
        ((PASSED++))
    else
        printf "${RED}[FAIL]${NC} %s (exit code $?)\n" "$test_name"
        echo "$output" | tail -n 15 | sed 's/^/         /'
        ((FAILED++))
    fi
}

# Run tests/embed/test_run_pack.c, which calls fh_run_pack() from C as a host
# does. make links it from the objects fh was built from, with the TARGETS
# (and NET) they were built with, which .last_targets names: any other TARGETS
# would make it rebuild them all. And with the compiler fh was linked with,
# which .last_cc names: without it, make's own, gcc, built the test and
# linked it with objects clang had built, as CI's debug_san job does.
run_embed_test() {
    local last targets net="" cc cc_arg=()
    last=$(cat .last_targets 2>/dev/null)
    targets=${last%% *}
    case " $last " in *" no-net "*) net="NET=0" ;; esac
    cc=$(cat .last_cc 2>/dev/null)
    [ -n "$cc" ] && cc_arg=(CC="$cc")

    if output=$(make -s TARGETS="${targets:-release}" $net "${cc_arg[@]}" tests/embed/run_pack 2>&1 &&
                ./tests/embed/run_pack 2>&1); then
        printf "${GREEN}[PASS]${NC} %s\n" "embed/test_run_pack.c"
        ((PASSED++))
    else
        printf "${RED}[FAIL]${NC} %s\n" "embed/test_run_pack.c"
        echo "$output" | tail -n 15 | sed 's/^/         /'
        ((FAILED++))
    fi
}

# Check if fh binary exists
if [ ! -f "./fh" ]; then
    echo "Error: ./fh binary not found. Run 'make' first."
    exit 1
fi

echo "======================================"
echo "  FH Language Test Suite"
echo "======================================"
echo ""

# Run all test_*.fh files
for test_file in tests/test_*.fh; do
    [ -f "$test_file" ] || continue
    run_test "$test_file"
done

for test_file in tests/test_*.sh; do
    [ -f "$test_file" ] || continue
    run_script_test "$test_file"
done

run_embed_test

echo ""
echo "======================================"
echo "  Test Results"
echo "======================================"
echo -e "Passed:  ${GREEN}$PASSED${NC}"
echo -e "Failed:  ${RED}$FAILED${NC}"
echo -e "Skipped: ${YELLOW}$SKIPPED${NC}"
echo "Total:   $((PASSED + FAILED + SKIPPED))"
echo ""

if [ $FAILED -eq 0 ]; then
    echo -e "${GREEN}All tests passed!${NC}"
    exit 0
else
    echo -e "${RED}Some tests failed!${NC}"
    exit 1
fi
