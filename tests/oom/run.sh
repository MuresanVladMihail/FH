#!/bin/sh
# Out of memory in the parser, and then in the compiler, at every allocation
# they make. tests/oom/oom.c fails one, the Nth, for every N in turn, while fh
# reads program.fh, a file that includes another, and body.fh through fh -e.
# Every run must stop with status 1 and "out of memory", and nothing else may
# go wrong: no sanitizer report, which under ASan includes a leak, no "runtime
# error" from UBSan, no program run with a statement missing, and no hang. One
# did hang: a statement left out of a while loop's body made it endless. The
# compiler may also do without an allocation, as the peephole optimizer does,
# and run the program as if none had failed.
#
#   sh tests/oom/run.sh FH_OOM [parse|compile]
#
# FH_OOM is fh linked with oom.c; `make test-oom` builds it, after fh, and runs
# this for the parser and then the compiler. The CI sanitizer jobs run it on
# Linux, where GNU ld's --wrap is.

fh=$1
phase=${2:-parse}
dir=$(dirname "$0")
failed=0
# A run takes well under a second; one that takes this long hangs.
seconds=20
# No program here makes this many allocations: a sweep that gets this far
# never stops.
max_runs=20000
not_reached="oom: allocation not reached"

fail() {
    failed=$((failed + 1))
    printf 'FAIL: %s, allocation %s: %s, status %s:\n%s\n' "$name" "$n" "$1" "$status" "$out"
}

# sweep NAME OUTPUT ARGS...: fh ARGS, with each allocation failed in turn; it
# prints OUTPUT when none is.
sweep() {
    name=$1
    want=$2
    shift 2
    n=1
    done_without=0
    while [ "$n" -le "$max_runs" ]; do
        out=$(FH_OOM_IN=$phase FH_OOM_FAIL_AT=$n timeout "$seconds" "$fh" "$@" 2>&1)
        status=$?
        case $out in
            *Sanitizer* | *"runtime error"* | *"GC ERROR"* | *"**** ERROR"* | *"can't unget"*)
                fail "something went wrong inside fh" ;;
            *"$not_reached"*)
                if [ "$n" = 1 ]; then
                    fail "no allocation was counted: is it linked with --wrap?"
                elif [ "$status" != 0 ] || [ "${out#*"$want"}" = "$out" ]; then
                    fail "without a failure, it did not print \"$want\""
                fi
                echo "$name: $((n - 1)) allocations failed in turn, $done_without done without"
                return ;;
            *"out of memory"*)
                [ "$status" = 1 ] || fail "out of memory, with status $status" ;;
            *)
                if [ "$status" = 124 ]; then
                    fail "no end after $seconds seconds"
                elif [ "$phase" = compile ] && [ "$status" = 0 ] && [ "$out" = "$want" ]; then
                    done_without=$((done_without + 1))
                else
                    fail "expected \"out of memory\""
                fi ;;
        esac
        n=$((n + 1))
    done
    fail "still allocating after $max_runs runs"
}

sweep "$phase, a file" "done 4242" "$dir/program.fh"
sweep "$phase, fh -e" "done 49" -e "$(cat "$dir/body.fh")"

if [ "$failed" -ne 0 ]; then
    echo "$failed run(s) failed"
    exit 1
fi
echo "ok"
