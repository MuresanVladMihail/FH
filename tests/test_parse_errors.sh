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

# good OUTPUT CODE: fh -e CODE runs, and prints OUTPUT.
good() {
    run "$2"
    check "$2" 0 "$1"
}

# good_deep OUTPUT CODE: as good, with a stack of 1 MB, the size of a Windows
# main thread's, where the shell can set it. Nested as deep as the parser
# takes, a program must compile in that, sanitizers or not. Inlined into
# compile_expr(), the 40 KB matrix of the "did you mean" suggestions made 99
# nested functions need 3.4 MB under ASan, and a chain of 197 '+' 7.3 MB.
good_deep() {
    out=$( (ulimit -s 1024 2>/dev/null; "$fh" -e "$2") 2>&1)
    finish
    check "$2" 0 "$1"
}

# good_file OUTPUT CODE: CODE as a script file runs, and prints OUTPUT.
good_file() {
    run_file "$2"
    check "$2" 0 "$1"
}

# repeat N TEXT: TEXT, N times over, in $r.
repeat() {
    r=""
    piece=$2
    n=$1
    while [ "$n" -gt 0 ]; do
        if [ $((n % 2)) = 1 ]; then
            r="$r$piece"
        fi
        piece="$piece$piece"
        n=$((n / 2))
    done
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

# --- fn: parameters, docstring and body ---

# Each of these used to leave the default values parsed so far behind, and
# the function too once it was made.
bad "1:20: non-default parameter follows default parameter" 'let f = fn(a = 1, b) {};'
bad "1:19: expected name" 'let f = fn(a = 1, 2) {};'
bad "1:23: unexpected ')'" 'let f = fn(a = 1, b = ) {};'
bad "1:19: invalid character: '@'" 'let f = fn(a = 1, @'
bad "1:19: invalid character: '@'" 'let f = fn(a = 1) @'
bad "1:20: Expected string after ':'" 'let f = fn(a = 1): 5 {};'
bad "1:20: invalid character: '@'" 'let f = fn(a = 1): @'
bad "1:26: invalid character: '@'" 'let f = fn(a = 1): "doc" @'
bad "1:25: expected variable name" 'let f = fn(a = 1) { let = 2; };'
bad "1:27: expected variable name" 'let f = fn(): "doc" { let = 2; };'
bad "1:21: expected '{'" 'let f = fn(): "doc" (a) {};'
bad "1:18: expected '(' or operator" 'let f = fn(a = 1 b) {};'
bad "1:17: expected ')' or ','" 'let f = fn(a, a b) {};'
bad "1:12: invalid character: '@'" 'let f = fn(@'

# 65 parameters, each with a default, one per line: the 65th is on line 66.
params=""
i=0
while [ "$i" -le 64 ]; do
    params="$params
p$i = $i,"
    i=$((i + 1))
done
bad "66:1: too many parameters" "let f = fn($params) {};"

# Without its parentheses, a function must have a docstring. Anything else in
# their place was dropped: the first ran, its body the inner block.
bad "1:12: expected '('" 'let f = fn {{ print("ran\n"); }; f();'
bad "1:12: expected '('" 'let f = fn { print(1); };'
bad "1:4: expected '('" 'fn f() {}'

# The docstring of a function in an expression used to be left behind.
good "7" 'let f = fn(): "seven" { return 7; }; print(f());'
good "8" 'let f = fn: "no parentheses" { return 8; }; print(f());'

# A function in an expression took the ';' that ended the statement for its
# body, and the parse failed at whatever came after it. It needs its braces.
# A named function may still have a ';' for no body.
bad "1:13: expected '{'" 'let f = fn();'
bad "1:18: expected '{'" 'let f = fn(): "d";  print(f());'
bad "1:18: expected '{'" 'let f = fn(a = 1);'
good_file "true" 'fn nothing();
fn main() { print(nothing() == null); }'

# --- repeat, if, while, for, blocks and return ---

# repeat's test was left unset when its body failed, and freeing the
# statement freed whatever malloc() had left there; a missing until or '('
# left the statement and its body behind.
bad "1:12: expected variable name" 'repeat let = 1;'
bad "1:8: invalid character: '@'" 'repeat @'
bad "1:11: invalid character: '@'" 'repeat {} @'
bad "1:12: expected 'until'" 'repeat { } x'
bad "1:18: expected '('" 'repeat { } until x;'
bad "1:18: invalid character: '@'" 'repeat {} until (@'
bad "1:21: unexpected ';'" 'repeat {} until (true'


bad "1:11: unexpected '<end-of-file>'" 'if (true) {'
bad "1:22: unexpected '<end-of-file>'" 'if (true) { print(1); '
bad "1:10: unexpected '{'" 'if (true {}'
bad "1:4: expected '('" 'if true {}'
bad "1:5: invalid character: '@'" 'if (@'
bad "1:14: invalid character: '@'" 'if (true) {} @'
bad "1:19: expected '('" 'if (true) {} elif {}'
bad "1:32: expected variable name" 'if (true) {} elif (true) { let = 1; }'
bad "1:25: expected variable name" 'if (true) {} else { let = 1; }'
bad "1:21: invalid character: '@'" 'if (true) {} else { @'
# 33 elifs, one per line: the 33rd is on line 34.
elifs=""
i=0
while [ "$i" -le 32 ]; do
    elifs="$elifs
elif (false) {}"
    i=$((i + 1))
done
bad "34:1: Cannot parse more than 32 elifs statements" "if (false) {}$elifs"
bad "1:7: expected '('" 'while true {}'
bad "1:11: unexpected ';'" 'while (true'
bad "1:18: expected variable name" 'while (true) let = 1;'
bad "1:14: invalid character: '@'" 'while (true) @'
bad "1:23: unexpected '{'" 'for (let i = 0; i < 3 {}'
bad "1:7: unexpected ';'" 'for (;;'
bad "1:10: unexpected ';'" 'for (;; {}'
bad "1:10: expected variable name" 'for (let = 1;;) {}'
bad "1:17: invalid character: '@'" 'for (let i = 0; @'
bad "1:31: expected variable name" 'for (let i = 0; i < 3;) { let = 1; }'
bad "1:7: expected variable name" '{ let = 1; }'
bad "1:12: unexpected '<end-of-file>'" '{ let a = 1;'
bad "1:3: invalid character: '@'" '{ @'
bad "1:10: expected '(' or operator" 'return 1 2;'
bad "1:8: invalid character: '@'" 'return @'
bad "1:7: invalid character: '@'" 'break @'
bad "1:10: invalid character: '@'" 'continue @'

# --- expressions ---

bad "1:7: missing ',)'" 'print(1'
bad "1:9: expected '(' or operator" 'print(1 2);'
bad "1:9: unexpected ')'" 'print(1,);'
bad "1:10: invalid character: '@'" 'print(1, @'
bad "1:14: missing ',]'" 'let a = [1, 2;'
bad "1:12: expected '(' or operator" 'let a = [1 2];'
bad "1:10: missing ',]'" 'let a = [let];'
bad "1:13: invalid character: '@'" 'let a = [1, @'
bad "1:17: unexpected '}'" 'let m = {1: 2, 3};'
bad "1:12: expected '(' or operator" 'let m = {1 2};'
bad "1:13: missing ',}'" 'let m = {1: 2'
bad "1:13: unexpected '}'" 'let m = {1: };'
bad "1:13: invalid character: '@'" 'let m = {1: @'
bad '1:9: unterminated ${...} in string interpolation' 'let s = "${";'
bad '1:9: unterminated ${...} in string interpolation' 'let s = "a${x";'
bad '1:9: empty expression in ${...}' 'let s = "${}";'
bad '1:20: empty expression in ${...}' 'let x = 1; let s = "${x}${ }";'
bad "1:11: bad escape sequence" 'let s = "\q";'
bad "1:9: unterminated string" 'let s = "unterminated'
bad "1:1: invalid character: '@'" '@'
bad "1:2: expected name" 'a.'
bad "1:15: expected name" 'let a = {}; a.;'
bad "1:15: invalid character: '@'" 'let a = {}; a.@'
bad "1:1: unexpected '.'" '.a'
bad "1:15: expected a method name after ':'" 'let a = {}; a:;'
bad "1:16: expected '(' -- ':' is only for calling a method, use '.' to read a field" 'let a = {}; a:b;'
bad "1:17: missing ',)'" 'let a = {}; a:b(;'
bad "1:16: expected '[' after '?.'" 'let a = {}; a?.b;'
bad "1:18: unexpected ';'" 'let a = {}; a?.[1;'
bad "1:17: unexpected ';'" 'let a = [1]; a[1;'
bad "1:2: postfix ++ expects a modifiable l-value" '1++;'
bad "1:16: postfix ++ expects a modifiable l-value" 'let x = 1; x++ ++;'
bad "1:1: syntax error" '-'
bad "1:3: syntax error" '1 +'
bad "1:15: unexpected ';'" 'let a = (1 + 2;'
bad "1:9: unexpected ')'" 'let a = );'
bad "1:12: unexpected '*'" 'let a = 1 +* 2;'
bad "1:11: expected '(' or operator" 'let a = 1 2;'
bad "1:11: unexpected 'let'" 'let x = 1 let y = 2;'
bad "1:11: expected '(' or operator" 'let a = 1 fn() {};'
bad "1:1: unexpected 'include'" 'include "x.fh";'

# --- nesting ---

# Each level of nesting is a level of recursion in the parser, the compiler
# and fh_free_expr(), and a program nested deep enough overflowed the C stack,
# under ASan in a few hundred: 200,000 '(' crashed the parser, 300 nested
# functions and a chain of 2,000 '+' the compiler. Past FH_MAX_NESTING, 200
# levels, it is an error now. A parenthesis, a block, a statement in another,
# a function body and an operator in a chain are a level each. Windows takes
# a command line of 32,767 characters at most: the code for fh -e is shorter.
repeat 10000 '('
open=$r
repeat 10000 ')'
bad "1:207: nesting too deep" "let x = ${open}1$r;"
repeat 197 '('
open=$r
repeat 197 ')'
good_deep "1" "let x = ${open}1$r; print(x);"
repeat 5000 ' + 1'
bad "1:807: nesting too deep" "let x = 1$r;"
repeat 197 ' + 1'
good_deep "198" "let x = 1$r; print(x);"
repeat 10000 '!'
bad "1:9809: nesting too deep" "let x = ${r}true;"
repeat 5000 '[0]'
bad "1:634: nesting too deep" "let a = [0]; append(a, a); let x = a$r;"
repeat 10000 '()'
bad "1:37: nesting too deep" "let f = fn() { return f; }; let x = f$r;"
repeat 1000 '${a}'
bad "1:20: nesting too deep" "let a = 1; let s = \"$r\";"
repeat 1000 '{ '
open=$r
repeat 1000 ' }'
bad "1:401: nesting too deep" "$open$r"
repeat 197 '{ '
open=$r
repeat 197 ' }'
good_deep "1" "$open print(1); $r"
repeat 1000 'if (true) '
bad "1:1994: nesting too deep" "${r}print(1);"
repeat 98 'if (true) { '
open=$r
repeat 98 ' }'
good_deep "1" "${open}print(1);$r"

# Functions in functions. The compiler held pointers into the array of the
# functions it was compiling, which moved when it grew past 512 of them:
# tests/embed/test_run_pack.c compiles 520, which the parser no longer
# makes. 99 is the most it does: each is a body and an expression.
repeat 520 'fn() { return '
open=$r
repeat 520 '; }'
bad "1:1402: nesting too deep" "let f = ${open}1$r;"
repeat 100 'fn() { return '
open=$r
repeat 100 '; }'
bad "1:1413: nesting too deep" "let x = 7; let f = ${open}x$r;"
repeat 99 'fn() { return '
open=$r
repeat 99 '; }'
close=$r
repeat 99 '()'
good_deep "7" "let x = 7; let f = ${open}x$close; print(f$r);"

# In a file, and through eval(), whose caller goes on.
repeat 10000 '('
open=$r
repeat 10000 ')'
bad_file "1:208: nesting too deep" "let x = ${open}1$r;"
run_file "fn main() {
    let r = pcall(eval, \"fn f() { return ${open}1$r; }\", \"f\");
    assert(!r.ok, \"eval() of a program nested too deep\");
    print(\"still running\\n\");
}"
check "eval() of a program nested too deep" 0 "still running"

# --- a file: functions, global variables and includes ---

# The global used to be left behind when the tokenizer failed after 'let'.
bad_file "1:5: invalid character: '@'" 'let @'
bad_file "1:5: expected variable name" 'let = 1;'
bad_file "1:6: expected '='" 'let x;'
bad_file "1:7: invalid character: '@'" 'let x @'
bad_file "1:9: unexpected ';'" 'let x = ;'
bad_file "2:0: unexpected '<end-of-file>'" 'let x = 1'
bad_file "1:17: non-default parameter follows default parameter" 'fn main(a = 1, b) {}'
bad_file "1:22: expected variable name" 'fn main(a = 1) { let = 1; }'
bad_file "1:24: expected variable name" 'fn main(): "doc" { let = 1; }'
bad_file "1:29: expected '('" 'fn main() { repeat {} until x; }'
bad_file "1:4: expected function name" 'fn () {}'
bad_file "1:4: invalid character: '@'" 'fn @'
bad_file "1:10: expected name" 'fn main( {}'
bad_file "2:0: unexpected '<end-of-file>'" 'fn main() {'
bad_file "1:25: unexpected '}'" 'fn main() { print(1); } }'
bad_file "1:1: unexpected '}'" '}'
bad_file "1:1: unexpected 'print'" 'print(1);'
bad_file "1:9: can't open file 'missing.fh'" 'include "missing.fh";'
bad_file "1:9: expected string" 'include 5;'
bad_file "1:9: invalid character: '@'" 'include @'
bad_file "2:0: expected string" 'include'

# The compiler freed the docstring of a function it declared, and the AST
# never did: a function after the error used to leave its docstring behind.
bad_file "2:4: function 'a' already exists" 'fn a() {}
fn a() {}
fn b(): "doc" {}
fn main() {}'
bad_file "2:1: global variable 'x' already exists" 'let x = 1;
let x = 2;
fn b(): "doc" {}
fn main() {}'

# A file that included itself opened the next copy of itself until no file
# descriptor was left: with as many as Docker allows, for more than 90
# seconds. Files that include each other did the same.
bad_file "1:9: include nested too deep" 'include "bad.fh"'
printf 'include "pong.fh"\n' >"$tmp/ping.fh"
printf 'include "ping.fh"\n' >"$tmp/pong.fh"
run_file 'include "ping.fh"'
check "files that include each other" 1 "ping.fh:1:9: include nested too deep"

# An error in an included file is reported there.
printf 'fn f(a = 1, b) {}\n' >"$tmp/inc.fh"
run_file 'include "inc.fh";
fn main() {}'
check "an error in an included file" 1 "inc.fh:1:14: non-default parameter follows default parameter"

# eval() parses a file too, and a program that catches the error goes on:
# whatever a failed parse leaves behind piles up.
run_file 'fn main() {
    let sources = ["let @", "fn f(a = 1, b) {}", "fn f() { repeat {} until x; }",
                   "fn a() {} fn a() {} fn b(): \"doc\" {}", "fn f(): \"doc\" { let = 1; }"];
    for (let i = 0; i < len(sources); i++) {
        let r = pcall(eval, sources[i], "f");
        assert(!r.ok, sources[i]);
    }
    print("still running\n");
}'
check "eval() of programs that do not parse" 0 "still running"

if [ "$failed" -ne 0 ]; then
    echo "$failed check(s) failed"
    exit 1
fi
echo "ok"
