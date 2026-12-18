![Alt text](tools/logo.png "FH")

# FH

FH is a small, fast scripting language for embedding in native applications,
especially game engines. Scripts compile to bytecode and run on a
register-based virtual machine with a garbage collector. The interpreter is
C99 with no external runtime dependencies. FH is the default scripting
language of [CLove](https://github.com/MuresanVladMihail/CLove).

```
let Ship = {
    "move": fn(self, dt) { self.x = self.x + self.speed * dt; return self; },
    "describe": fn(self) { let name = self.name; return "${name} at x=" + self.x; },
};

fn new_ship(name, speed = 2.5) {
    return setproto({"name": name, "x": 0, "speed": speed}, Ship);
}

fn main() {
    let fleet = [new_ship("Kestrel"), new_ship("Pike", 4)];
    for (let i = 0; i < len(fleet); i++) {
        fleet[i]:move(2);
    }
    sort(fleet, fn(a, b) { return a.x > b.x; });
    printf("%s\n", fleet[0]:describe());           # Pike at x=8

    let save = json.parse(json.stringify({"best": fleet[0].name}));
    printf("%s\n", string.upper(save.best));       # PIKE

    let r = pcall(json.parse, "{ not json");
    if (!r.ok) {
        print("bad save file, using defaults\n");
    }
}
```

## Made with FH

[CLove](https://github.com/MuresanVladMihail/CLove), a 2D and 3D game framework
in C, uses FH as its default scripting language. Its level editor,
[`opt/packages/editor`](https://github.com/MuresanVladMihail/CLove/tree/master/opt/packages/editor),
is written in FH: about 9,300 lines in 31 files, with a hierarchy, an
inspector, undo/redo, tile painting, navigation routes, Box2D bodies and JSON
scenes. A game can switch it on over the level it is running.

<p align="center">
  <a href="https://github.com/MuresanVladMihail/CLove/tree/master/opt/examples/fh/editor"><img src="https://raw.githubusercontent.com/MuresanVladMihail/CLove/master/opt/data/example_editor.png" width="100%" alt="CLove's 2D level editor, written in FH"></a>
</p>
<p align="center">
  <a href="https://github.com/MuresanVladMihail/CLove/tree/master/opt/examples/fh/particles"><img src="https://raw.githubusercontent.com/MuresanVladMihail/CLove/master/opt/data/example_particles.png" width="49%" alt="A particle system, driven from FH"></a>
  <a href="https://github.com/MuresanVladMihail/CLove/tree/master/opt/examples/fh/physics"><img src="https://raw.githubusercontent.com/MuresanVladMihail/CLove/master/opt/data/example_physics.png" width="49%" alt="Box2D physics, driven from FH"></a>
</p>
<p align="center"><sub>The editor, particles and physics examples from <a href="https://github.com/MuresanVladMihail/CLove/tree/master/opt/examples/fh">CLove's FH examples</a>.</sub></p>

## Getting Started

### Download

Each release has prebuilt `fh` binaries on the
[Releases page](https://github.com/MuresanVladMihail/FH/releases), for Linux
amd64 (glibc and musl) and macOS (Intel and Apple Silicon). There is none for
Windows yet. The current release is 1.0.rc6, a pre-release from October 2026.
It is older than `main`, though `main` still calls itself 1.0.rc6. The release
has no networking and no dotted names such as `json.parse`, so the example
above needs a build from source.

### Build

FH is a single C99 codebase with no external runtime dependencies. From the
repo root:

```text
$ make -j2
```

This produces the `fh` interpreter binary in the repo root. See `make check`
(valgrind), `make TARGETS=debug` and `make TARGETS=asan` for other build
modes, and `CLAUDE.md` for the full list of build/test commands.

FH needs GCC or Clang, because the VM uses computed goto. CI builds it and runs
the tests on Linux (glibc and musl), macOS (Intel and Apple Silicon) and
Windows (MSYS2 UCRT64, with the same `make` and `./run_tests.sh`). It also
cross-builds `fh.exe` from Linux with `make CC=x86_64-w64-mingw32-gcc`, and
compiles every source for iOS and the iOS Simulator; neither of those is run.
On iOS, `os_command()` runs nothing and returns `false`.

### Run a script

```text
$ ./fh tests/mandelbrot.fh
```

Arguments after the file name go to the script: `main(args)` gets them in an
array that starts with the file name. If `main()` returns a number, that is
the exit status, as with C's `exit()`.

```text
$ ./fh -e 'print("hello\n");'                   # the string is the body of main()
$ (cd game && tar -cf ../game.fhpack .)         # pack the files in game/
$ ./fh -p game.fhpack                           # run main.fh from a .fhpack
$ ./fh -p game.fhpack tool.fh one two           # run tool.fh, with two arguments
```

A `.fhpack` is a tar of `.fh` files; an `include` in one of them reads the
file from the pack too, relative to the file that has it, as on disk. `-d`
dumps the bytecode, `-o` prints the docstrings of the script's functions, `-v`
prints the version, and `-h` lists the options. Options go before `-p`, as
before a file name. In 1.0.rc6, `-e` and `-p` do
not work, and an integer from `main()` exits with 0.

### Test

```text
$ ./run_tests.sh                               # every tests/test_*.fh and test_*.sh,
                                               # and tests/embed/test_run_pack.c
$ ./run_tests                                  # the same programs under ASan and UBSan
$ make test-gc                                 # the focused collector suite
$ make TARGETS=gcdebug && ./run_tests.sh       # ASan plus a GC root verifier
$ make fuzz-net                                # damaged packets, under ASan and UBSan
```

### Embedding FH

FH's whole purpose is to be dropped into a host C/C++ application as a
scripting layer. The public embedding API is [`src/fh.h`](src/fh.h); the
typical pattern is:

```text
fh_init();                                        // once, process-wide
struct fh_program *prog = fh_new_program();
fh_add_c_func(prog, "my_host_func", my_host_func); // expose host functions to scripts
fh_compile_file(prog, "script.fh", true);          // compile a script into prog
struct fh_value ret;
fh_call_function(prog, "main", NULL, 0, &ret);      // call a script function
fh_deinit(prog);                                    // frees prog and what fh_init() made
```

`fh_add_c_func`/`fh_add_c_funcs` register C callbacks the script can call.
`fh_compile_file`/`fh_compile_input` compile a file, or an input such as
`fh_open_input_string()`, into a `fh_program`, and run its global
initializers. `fh_call_function` invokes a named script function,
passing/returning `struct fh_value`s. `fh_run_pack()` opens a `.fhpack`
archive, compiles a file from it and calls `main`. See `src/main.c` for a
complete, real usage of this sequence (it's how the `fh` CLI itself runs
scripts).

Strings, arrays and maps that a C function creates with `fh_new_string`,
`fh_new_array` or `fh_new_map` stay reachable until that function returns. To
keep one longer, store it where the collector sees it (a global, or a map the
script holds) or pin it. `CLAUDE.md` describes the collector's roots in
detail.

A script can open UDP ports with the `net_*` functions. A host program that
does not want that builds with `-DFH_NO_NET` (`make NET=0`), or calls
`fh_set_net_enabled(prog, false)`. One that does, and has a frame loop, calls
`fh_net_service()` once per frame. `src/fh.h` says more.

## The Language at a Glance

- **Values:** `null`, booleans, integers and floats (separate types), strings,
  arrays, maps, closures, C functions and C objects.
- **Variables:** `let` declares a local, or a global at the top level. A
  global's initializer is ordinary code that runs when the file loads.
- **Functions:** default parameters, `: "docstrings"`, and closures that
  capture variables.
- **Objects:** either a closure that returns a map of functions, or a
  prototype set with `setproto()` and called with `obj:method()`.
- **Syntax extras:** string interpolation of a variable (`"${name}"`; only a
  name, not `${a.b}` or `${f()}`) and optional chaining (`m?.["key"]`).
- **Errors:** `error()` and `assert()` raise them, and `pcall()` catches
  them. An uncaught error prints a full traceback.
- **Multiple files:** `include "file.fh"` splices another file in, and
  `fh -p` (or a host, with `fh_run_pack()`) runs a `.fhpack` archive, a tar
  of `.fh` files.

The full reference is [`docs/doc.mkd`](docs/doc.mkd).

## Standard Library

FH's built-in functions (`string_*`, `math_*`, `io_*`, `os_*`, `json_*`,
`net_*`, plus core helpers like `len`, `append`, `has`, `type`, `assert`,
`error`, `pcall`, `sort`, and GC controls) are documented with parameters,
return values and examples in [`docs/doc.mkd`](docs/doc.mkd). The library
includes:
- regular expressions;
- reading and writing tar archives;
- bcrypt and MD5;
- an mt19937 random generator;
- JSON parsing and pretty-printing;
- networking for games with a few friends (`net_*`): sessions over UDP,
  packets packed to the bit, and lists sent as changes only. See section 2.10
  of `docs/doc.mkd` and `examples/net/dots.fh`.

The prefixed families can also be written with a dot: `math.sin(x)`,
`string.split(s, ",")`, `io.tar.open(path)`, `json.parse(text)`, `net.host(options)`. Both
spellings call the same function. See "Namespaces" in `docs/doc.mkd`.

## Docker Build

You can build and test `fh` using Docker (Alpine or Debian) without installing local dependencies.

```bash
# Build and test on Alpine (musl)
./build_docker.sh alpine build
./build_docker.sh alpine test

# Build and test on Debian (glibc)
./build_docker.sh debian build
./build_docker.sh debian test
```

## Implementation Notes

- **Virtual machine:** register-based, with computed-goto dispatch.
- **Compiler:** a bytecode compiler with type hints. When it knows the types,
  it emits integer- or float-specific instructions.
- **Garbage collector:** mark-and-sweep. It collects once the heap has grown
  by at least `gc_frequency()` bytes, and by as much as survived the last
  sweep. Small objects come from a pool allocator.
- **Size:** about 20k lines of C, 3k of them networking, plus the vendored
  ENet, cJSON, regex, tar, crypto, map and vector code.
- **Dependencies:** none at run time. On Windows the networking links
  `ws2_32` and `winmm`, which are part of the system.

## Error Reporting

FH provides detailed error messages with full stacktraces:

- **Error location**: File, line, and column number where the error occurred:
  the operator itself for an operator's error, such as a division by zero,
  and the function's name for an error raised in a call.
- **Call stack**: Complete traceback showing the call chain from entry point
  to error. One too long to print whole, from deep recursion say, keeps the
  frames nearest the error and says how many came before them.
- **Function names**: Each frame shows which function was executing
- **Call sites**: Line numbers show where each function was called from,
  including through a C function that calls back into the script, such as
  `sort()` with a comparator or `pcall()`

For this `file.fh`:
```
fn average(numbers) {
    assert(len(numbers) > 0, "no numbers");
    let sum = 0;
    for (let i = 0; i < len(numbers); i++) { sum = sum + numbers[i]; }
    return sum / len(numbers);
}

fn report(scores) { return "average: " + average(scores); }

fn main() { print(report([]) + "\n"); }
```

FH prints:
```
ERROR: file.fh:2:5: error: assert() failed: no numbers (cond=bool false)

Traceback (most recent call last):
  File "file.fh", line 10, in main
  File "file.fh", line 8, in report
  File "file.fh", line 2, in average
```

## Example Code

### Closures

```
fn make_counter(num) {
    return {
        "next" : fn() {
            num = num + 1;
        },

        "read" : fn() {
            return num;
        },
    };
}

fn main() {
    let c1 = make_counter(0);
    let c2 = make_counter(10);
    c1.next();
    c2.next();
    printf("%d, %d\n", c1.read(), c2.read());    # prints 1, 11

    c1.next();
    if (c1.read() == 2 && c2.read() == 11) {
        printf("ok!\n");
    } else {
        error("this should not happen");
    }
}
```

A closure returning a map of functions is how FH does objects: the locals it
captures are private state, each call makes an independent instance, and the
methods need no `self`. Section 1.12 of [`docs/doc.mkd`](docs/doc.mkd) covers
the pattern and how to give each object its own file.

In the current source, two bugs break this pattern, with wrong values and no
error. Closures made in one function with the same code but different captured
variables, such as `fn() { return x; }` and `fn() { return y; }`, are compiled
into one, so both read `x`. A closure made in a `for` loop body does not keep
the variables declared in that body: it reads the next round's values, and
after the loop, whatever has taken their place. The pull request
[FH #29](https://github.com/MuresanVladMihail/FH/pull/29), not merged yet,
fixes both.

### Mandelbrot Set

```
# check point c = (cx, cy) in the complex plane
fn calc_point(cx, cy, max_iter)
{
    # start at the critical point z = (x, y) = 0
    let x = 0;
    let y = 0;

    let i = 0;
    while (i < max_iter) {
        # calculate next iteration: z = z^2 + c
        let t = x*x - y*y + cx;
        y = 2*x*y + cy;
        x = t;

        # stop if |z| > 2
        if (x*x + y*y > 4)
            break;
        i = i + 1;
    }
    return i;
}

fn mandelbrot(x1, y1, x2, y2, size_x, size_y, max_iter)
{
    let step_x = (x2-x1) / (size_x-1);
    let step_y = (y2-y1) / (size_y-1);

    let y = y1;
    while (y <= y2) {
        let x = x1;
        while (x <= x2) {
            let n = calc_point(x, y, max_iter);
            if (n == max_iter)
                printf(".");         # in Mandelbrot set
            else
                printf("%d", n%10);  # outside
            x = x + step_x;
        }
        y = y + step_y;
        printf("\n");
    }
}

fn main()
{
  mandelbrot(-2, -2, 2, 2, 150, 50, 1500);
}
```

### Fibonacci

```
fn fib(n)
{
    if (n >= 2) {
        return fib (n - 1) + fib (n - 2);
    }
    else {
        return n;
    }
}

fn main() {
    printf("%d\n", fib(35));
}
```

## Editor Support

Editor integrations live under `tools/`. [`tools/README.md`](tools/README.md)
says what each one supports and how to install it:

- **VS Code and Cursor** -- `tools/VSCode/extensions/gwl.fh-0.1.0`
  (highlighting, completions and hover documentation, including
  `math.sin`-style names)
- **Sublime Text** -- `tools/Sublime/FH` (the same, plus a build system and
  symbol list)
- **JetBrains IDEs** -- import the VS Code extension as a TextMate bundle
  (highlighting)
- **Vim** -- `tools/vim` (highlighting)

The built-in lists and documentation in all of them are generated by
`python3 tools/gen_editor_support.py`.

## License

Copyright (c) 2019-2026 Mureşan Vlad Mihail

Contact Info <muresanvladmihail@gmail.com>

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. Shall you use this software
   in a product, an acknowledgment and the contact info(if there is any)
   of the author(s) must be placed in the product documentation.
2. This notice may not be removed or altered from any source distribution.

THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE, TITLE AND NON-INFRINGEMENT.
IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR ANYONE DISTRIBUTING THE SOFTWARE BE LIABLE FOR ANY DAMAGES OR OTHER
LIABILITY, WHETHER IN CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## Third-party code

FH contains [ENet](https://github.com/zpl-c/enet) (`src/enet/`, MIT licence,
Copyright (c) 2002-2016 Lee Salzman, 2017-2022 Vladyslav Hrytsenko and Dominik
Madarász), [microtar](https://github.com/rxi/microtar) (`src/tar/`, MIT),
[cJSON](https://github.com/DaveGamble/cJSON) (`src/cJSON.c`, MIT), rxi's map
and vec (`src/map/`, `src/vec/`, MIT) and Solar Designer's bcrypt
(`src/crypto/bcrypt.c`, public domain). ENet, microtar, map and vec have their
notice in a `LICENSE` file in their directory, and cJSON at the top of
`src/cJSON.c`. The Mersenne Twister in `src/crypto/` is taken from NumPy, and
`src/crypto/md5.c` says it is derived from the RSA Data Security, Inc. MD5
Message-Digest Algorithm; neither names a licence. A program that ships FH has
to include the notices of its MIT parts (cJSON, microtar, map and vec), and
with networking also ENet's, `src/enet/LICENSE`.

## Contributors

- Ricardo Massaro
- Bitpuffin
- Endre Szabo
