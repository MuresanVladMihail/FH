#!/bin/sh
# The fh command line itself: -e, -p and the exit status.
#
#   sh tests/test_cli.sh [FH]          FH is the interpreter, ./fh by default
#
# run_tests.sh, run_tests_release.sh and `make test-suite` run every
# tests/test_*.sh this way, after the tests/test_*.fh scripts. It needs a
# POSIX shell and fh, nothing else, so it runs the same on Linux, macOS and
# MSYS2. On Windows fh writes \r\n, and MSYS2 turns an argument that starts
# with / into a Windows path, so no -e code below starts with one.

fh=${1:-./fh}
dir=$(dirname "$0")
failed=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

# run COMMAND...: $out is everything COMMAND printed, on either stream, and
# $status is its exit status.
run() {
    out=$("$@" 2>&1)
    status=$?
    out=$(printf '%s' "$out" | tr -d '\r')
}

fail() {
    failed=$((failed + 1))
    printf 'FAIL: %s\n  got status %s and:\n%s\n' "$1" "$status" "$out"
}

# The collector reports heap corruption and carries on; run_tests.sh fails a
# .fh test on these markers, and so does this.
corrupt() {
    case $out in
        *"GC ERROR"* | *"**** ERROR"*) return 0 ;;
    esac
    return 1
}

# expect NAME STATUS OUTPUT: the last command exited with STATUS and printed
# OUTPUT, exactly, apart from trailing newlines.
expect() {
    if corrupt || [ "$status" != "$2" ] || [ "$out" != "$3" ]; then
        fail "$1: expected status $2 and \"$3\""
    fi
}

# expect_text NAME STATUS TEXT: the last command exited with STATUS and
# printed TEXT somewhere.
expect_text() {
    case $out in
        *"$3"*) if ! corrupt && [ "$status" = "$2" ]; then return; fi ;;
    esac
    fail "$1: expected status $2 and \"$3\""
}

# expect_error NAME TEXT: the last command failed, with status 1, and printed
# TEXT somewhere.
expect_error() {
    expect_text "$1" 1 "$2"
}

# --- fh -e STRING runs STRING as the body of main() ---

run "$fh" -e 'print("x\n");'
expect "-e" 0 "x"

run "$fh" -e 'print("no semicolon\n")'
expect "-e without a final semicolon" 0 "no semicolon"

run "$fh" -e 'let a = 1; let b = 2; printf("%d\n", a + b);'
expect "-e with several statements" 0 "3"

run "$fh" -e 'print("one\n");
print("two\n");'
expect "-e over two lines" 0 "$(printf 'one\ntwo')"

run "$fh" -e 'for (let i = 0; i < 3; i++) { printf("%d", i); } print("\n");'
expect "-e with a block" 0 "012"

run "$fh" -e 'print("before the comment\n"); # print("not this\n");'
expect "-e ending in a comment" 0 "before the comment"

# Both kinds of quote, and no backslash before a '"': Windows has its own
# rules for those on a command line.
run "$fh" -e "print('say \"hi\"\n'); print(\"it's\n\");"
expect "-e with both kinds of quote" 0 "$(printf 'say "hi"\nit'"'"'s')"

# An error is reported where it is in the string, not in the function fh
# wraps it in: line 1, column 9 is the ';'.
run "$fh" -e 'let x = ;'
expect_error "-e with a syntax error" "(string):1:9: unexpected ';'"

run "$fh" -e 'print(1);
let = 2;'
expect_error "-e with a syntax error on line 2" "(string):2:5: expected variable name"

run "$fh" -e 'print("before\n"); error("boom");'
expect_error "-e with an error at run time" "(string):1:20: error: boom"
expect_error "-e runs the code up to the error" "before"

run "$fh" -e 'let a = 1; let b = 0;
print(a % b);'
expect_error "-e with an operator error on line 2" "(string):2:9: error: division by zero"

# The string is the body of main(), and nothing else. Wrapped in
# "fn main() {...}" as text, a '}' in it ended main(): `}` was reported at
# (string):2:1, a line the string does not have, and `} fn f() {` declared
# another function and ran without an error. Code that ends too early is
# reported at its end, not on a line after it.
run "$fh" -e '}'
expect_error "-e with a '}' that would end main()" "(string):1:1: unexpected '}'"

run "$fh" -e '} fn f() { print("f\n"); '
expect_error "-e that would declare another function" "(string):1:1: unexpected '}'"

run "$fh" -e 'print(1'
expect_error "-e that ends inside a call" "(string):1:7: missing ',)'"

run "$fh" -e 'print(1);
print(2'
expect_error "-e that ends inside a call on line 2" "(string):2:7: missing ',)'"

run "$fh" -e 'if (true) {'
expect_error "-e that ends inside a block" "(string):1:11: unexpected '<end-of-file>'"

run "$fh" -e ''
expect "-e with no code" 0 ""

run "$fh" -e
expect_error "-e without its argument" "option '-e' requires an argument"

# --- what main() returns is the exit status, as with C's exit() ---

run "$fh" -e 'return 3;'
expect "an integer from main()" 3 ""

run "$fh" -e 'return 2.5;'
expect "a float from main()" 2 ""

# The low 8 bits, as a POSIX parent would see them anyway; and no "ERROR:",
# which is what a negative result from fh_run_*() used to mean.
run "$fh" -e 'return -1;'
expect "-1 from main()" 255 ""

run "$fh" -e 'return "done";'
expect "a string from main()" 0 ""

printf 'fn main(args) {\n    return len(args) + 40;\n}\n' > "$tmp/status.fh"
run "$fh" "$tmp/status.fh" one two
expect "main() of a script file" 43 ""

# --- fh -p PACK [MAIN_FILE [args...]] runs a file from a .fhpack ---

pack="$tmp/game.fhpack"
run "$fh" "$dir/cli/make_pack.fh" "$pack"
expect "making the pack" 0 ""

# main.fh by default, which includes lib/greet.fh from the pack. Its main()
# gets the file's name, as a script gets its own.
run "$fh" -p "$pack"
expect "-p" 0 "hello from main.fh"

run "$fh" -p "$pack" tool.fh one two
expect "-p with a main file and arguments" 7 "hello from tool.fh one two"

run "$fh" -d -p "$pack"
expect_text "-p after another option" 0 "hello from main.fh"

run "$fh" -p "$pack" fails.fh
expect_error "-p running a file that fails" "fails.fh:3:14: error: division by zero"

run "$fh" -p "$pack" missing.fh
expect_error "-p with a file the pack does not have" "can't open 'missing.fh' from pack"

# An include is relative to the file that has it, "../" included, as it is
# on disk. game/../lib/greet.fh was looked for as it is, and never found.
run "$fh" -p "$pack" game/start.fh one
expect "-p with an include through .." 0 "hello from game/start.fh one"

run "$fh" -p "$pack" ./game/../tool.fh
expect "-p with ./ and .. in the main file's name" 7 "hello from ./game/../tool.fh"

# `tar -cf game.fhpack .` stores every file as ./main.fh and so on. -p found
# none of them unless the name was given with the ./ in front.
dotted="$tmp/dotted.fhpack"
run "$fh" "$dir/cli/make_pack.fh" "$dotted" ./
expect "making a pack whose names start with ./" 0 ""

run "$fh" -p "$dotted"
expect "-p with ./ names" 0 "hello from main.fh"

run "$fh" -p "$dotted" ./tool.fh two
expect "-p with ./ names, naming one as stored" 7 "hello from ./tool.fh two"

run "$fh" -p "$dotted" game/start.fh
expect "-p with ./ names and an include through .." 0 "hello from game/start.fh"

run "$fh" -p "$dotted" fails.fh
expect_error "-p with ./ names, an error names the file" "fails.fh:3:14: error: division by zero"

run "$fh" -p "$pack" ../main.fh
expect_error "-p with a name above the pack" "can't open '../main.fh' from pack"

run "$fh" -p "$tmp/missing.fhpack"
expect_error "-p with no such pack" "can't open pack"

run "$fh" -p
expect_error "-p without its argument" "option '-p' requires an argument"

if [ "$failed" -ne 0 ]; then
    echo "$failed check(s) failed"
    exit 1
fi
echo "ok"
