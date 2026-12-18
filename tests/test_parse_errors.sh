#!/bin/sh
# Programs that must not parse. Each one fails with its own error, at its
# own place, and nothing else goes wrong on the way: no leak, no bad free,
# and no error set and then parsed past, as if the program were fine.
#
#   sh tests/test_parse_errors.sh [FH]          FH is the interpreter, ./fh by default
#
# Built with ASan on Linux (TARGETS=debug_san, asan or gcdebug), fh runs
# under LeakSanitizer, which looks for leaks at exit: an error path that
# returns without freeing what it built makes fh print a report and exit
# with another status, and the check fails. The CI sanitizer jobs run the
# suite that way. Without LeakSanitizer (macOS, a release build), this still
# checks every error and where it is reported.
#
# tests/test_parse_error_paths.fh cuts one program at every character and
# compiles each piece with eval(), which parses a whole file. This file
# names each error instead, and runs most through fh -e, which parses the
# body of main(): where a parse that goes on after an error shows.
#
# run_tests.sh, run_tests_release.sh and `make test-suite` run it with the
# other tests/test_*.sh. Like tests/test_cli.sh it needs a POSIX shell and
# fh, and no code below starts with a '/', which MSYS2 would make a path.

fh=${1:-./fh}
failed=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

# finish: $out is what the last run printed, on either stream.
finish() {
    status=$?
    out=$(printf '%s' "$out" | tr -d '\r')
}

# run CODE: fh -e CODE, which parses CODE as the body of main().
run() {
    out=$("$fh" -e "$1" 2>&1)
    finish
}

# run_file CODE: CODE as a script file, which is parsed as a whole file:
# functions, global variables and includes.
run_file() {
    printf '%s\n' "$1" >"$tmp/bad.fh"
    out=$("$fh" "$tmp/bad.fh" 2>&1)
    finish
}

# check CODE STATUS TEXT: the last run exited with STATUS and printed TEXT,
# and no sanitizer, collector or parser reported anything wrong inside fh.
check() {
    case $out in
        *Sanitizer* | *"runtime error"* | *"GC ERROR"* | *"**** ERROR"*) ;;
        *"can't unget token"* | *"invalid pin state"*) ;;
        *"$3"*) [ "$status" = "$2" ] && return ;;
    esac
    failed=$((failed + 1))
    printf 'FAIL: %s\n  expected status %s and "%s", got status %s and:\n%s\n' \
        "$1" "$2" "$3" "$status" "$out"
}

# bad TEXT CODE: fh -e CODE fails with "(string):TEXT".
bad() {
    run "$2"
    check "$2" 1 "(string):$1"
}

# bad_file TEXT CODE: CODE as a script file fails with "bad.fh:TEXT".
bad_file() {
    run_file "$2"
    check "$2" 1 "bad.fh:$1"
}

# --- let ---

# The let statement was left behind, 312 bytes, when its name was missing:
# CLove's LeakSanitizer found it in tests/test_cli.sh.
bad "1:5: expected variable name" 'let = 2;'
bad "2:5: expected variable name" 'print(1);
let = 2;'
bad "1:9: expected variable name" '{ { let 5 = 2; } }'
bad "1:7: expected '=' or ';'" 'let x 5;'
bad "1:9: unexpected ';'" 'let x = ;'
bad "1:5: invalid character: '@'" 'let @'
bad "1:7: invalid character: '@'" 'let x @'

# --- break, continue and a stray elif ---

# The missing ';' was reported, and the parse went on without it, dropping
# the token in its place: the first two ran, as `break; (i);` and
# `continue; (i);`, and exited with 0.
bad "1:49: expected ';'" 'for (let i = 0; i < 3; i++) { if (i == 1) break print(i); }'
bad "1:52: expected ';'" 'for (let i = 0; i < 3; i++) { if (i == 1) continue print(i); }'
bad "1:22: expected ';'" 'while (true) { break }'
bad "1:25: expected ';'" 'while (true) { continue }'
bad "1:22: expected ';'" 'while (true) { break 1; }'
# Reported as "unexpected 'elif'": the elif's own error was set, then lost.
bad "1:1: 'elif' without a previous 'if'" 'elif (true) {}'
bad "1:16: 'elif' without a previous 'if'" 'if (true) {} ; elif (true) {}'

if [ "$failed" -ne 0 ]; then
    echo "$failed check(s) failed"
    exit 1
fi
echo "ok"
