/* fh_run_pack() called from C, as a host calls it. CLove runs config.fh from
 * a pack with no function to call, then main.fh's main() from the same pack,
 * into the same program:
 *
 *   ret = fh_run_pack(prog, false, pack, "config.fh", NULL, argv, argc, false);
 *   if (ret == 0)
 *       fh_config(prog);
 *   ret = fh_run_pack(prog, false, pack, "main.fh", "main", argv, argc, true);
 *
 * Regressions pinned here:
 *  - with no function to call, the status came from an uninitialised
 *    struct fh_value, so `ret == 0` could be false and fh_config() skipped;
 *  - each call opened the pack again and never closed the one before, so
 *    every call but the last leaked a FILE;
 *  - a chunk that failed to compile with a function declared twice left
 *    everything the compiler had made pinned, never to be collected, in a
 *    program the host goes on using;
 *  - and left its functions and global variables declared: a function whose
 *    code was never compiled could be called, and crashed the host, and the
 *    corrected chunk could not be compiled again; and a std namespace that
 *    one of them was named after was gone;
 *  - a chunk whose global initializer failed when it ran made every chunk
 *    compiled after it run it again, and fail with its error;
 *  - functions nested more than 512 deep left the compiler with dangling
 *    pointers.
 *
 * An uninitialised read is only seen where it finds what fill_stack() left.
 * fh_run_string()'s always does. fh_run_pack()'s, in call_script_main(), does
 * where that is inlined, as in a release build; otherwise its frame is where
 * fh_compile_pack()'s just was, and holds whatever that left.
 *
 *   make test-embed          builds and runs it, with fh's own objects
 *   tests/embed/run_pack [PACK]
 *
 * Prints "ok" and exits with 0 when all is well. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/fh.h"
#include "../../src/fh_internal.h"
#include "../../src/program.h"

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#define CHECK_FDS 1
#endif

#define DEFAULT_PACK "tests/embed/run_pack.fhpack"

/* What main.fh's main() returns; any status but 0 will do. */
#define MAIN_STATUS 42
#define STRINGIFY(x) #x
#define TO_STRING(x) STRINGIFY(x)

/* How many 64-bit words of stack fill_stack() fills. */
#define DIRTY_WORDS 8192

/* Functions nested this deep, more than the 512 the compiler's array of the
 * functions it compiles held before it grew, and the value the innermost
 * returns. */
#define NESTED_FUNCS 520
#define NESTED_VALUE 7

/* math.sqrt(16) */
#define SQRT_OF_16 4.0

static const char *const pack_files[][2] = {
    {"config.fh", "fn window_title() {\n"
                  "    return \"embedded\";\n"
                  "}\n"},
    {"main.fh", "fn main(args) {\n"
                "    assert(window_title() == \"embedded\", \"config.fh is not there\");\n"
                "    assert(args[0] == \"main.fh\", \"args[0] is \" + args[0]);\n"
                "    return " TO_STRING(MAIN_STATUS) ";\n}\n"},
};

static int failures = 0;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static int write_pack(const char *path) {
    mtar_t tar;
    if (mtar_open(&tar, path, "w") != MTAR_ESUCCESS)
        return -1;
    int err = MTAR_ESUCCESS;
    for (size_t i = 0; i < sizeof(pack_files) / sizeof(pack_files[0]) && !err; i++) {
        const unsigned size = (unsigned)strlen(pack_files[i][1]);
        err = mtar_write_file_header(&tar, pack_files[i][0], size);
        if (!err)
            err = mtar_write_data(&tar, pack_files[i][1], size);
    }
    if (!err)
        err = mtar_finalize(&tar);
    mtar_close(&tar);
    return err ? -1 : 0;
}

/* Fills the stack below the caller with 64-bit words that read as an integer
 * struct fh_value at any 8-byte boundary: data.i and type are both
 * FH_VAL_INTEGER, which is not 0. An uninitialised struct fh_value in the
 * frame of a function called next is then that integer, unless something was
 * written there in between, and the status of a run with no function to call
 * comes out 3 instead of 0. Called through dirty_stack, so that it is not
 * inlined: its words would be in the caller's frame then, above the next
 * call's. */
static void fill_stack(void) {
    volatile uint64_t words[DIRTY_WORDS];
    for (int i = 0; i < DIRTY_WORDS; i++)
        words[i] = FH_VAL_INTEGER;
}

static void (*volatile dirty_stack)(void) = fill_stack;

/* The lowest free file descriptor, or -1 where there are none to count. */
static int lowest_free_fd(void) {
#ifdef CHECK_FDS
    const int fd = open("/dev/null", O_RDONLY);
    if (fd >= 0)
        close(fd);
    return fd;
#else
    return -1;
#endif
}

static void run_pack_twice(const char *pack) {
    struct fh_program *prog = fh_new_program();
    check(prog != NULL, "fh_new_program()");
    if (!prog)
        return;
    static char one[] = "one";
    char *args[] = {one};

    dirty_stack();
    int ret = fh_run_pack(prog, false, pack, "config.fh", NULL, args, 1, false);
    if (ret != 0)
        printf("config.fh: status %d, %s\n", ret, ret < 0 ? fh_get_error(prog) : "");
    check(ret == 0, "config.fh with no function to call returns 0");

    ret = fh_run_pack(prog, false, pack, "main.fh", "main", args, 1, true);
    if (ret != MAIN_STATUS)
        printf("main.fh: status %d, %s\n", ret, ret < 0 ? fh_get_error(prog) : "");
    check(ret == MAIN_STATUS, "main.fh returns main()'s status");

    fh_deinit(prog);
}

/* fh_run_string() had the same uninitialised status. */
static void run_string_without_main(void) {
    struct fh_program *prog = fh_new_program();
    check(prog != NULL, "fh_new_program()");
    if (!prog)
        return;
    dirty_stack();
    const int ret = fh_run_string(prog, false, "let x = 1;", NULL);
    if (ret != 0)
        printf("fh_run_string(): status %d, %s\n", ret, ret < 0 ? fh_get_error(prog) : "");
    check(ret == 0, "fh_run_string() with no function to call returns 0");
    fh_deinit(prog);
}

/* Compiles code into prog, as a chunk of its own. */
static int compile_string(struct fh_program *prog, const char *code) {
    struct fh_input *in = fh_open_input_string(code);
    check(in != NULL, "fh_open_input_string()");
    return in ? fh_compile_input(prog, in) : -1;
}

/* fh_compile() pins what it makes until the program can reach it, and puts
 * the pins back as they were when it is done. A function declared twice
 * returned before that. And what the chunk declared before it failed stayed
 * in the program: f, with no code, which fh_call_function() ran and crashed
 * on, and x, which made the corrected chunk fail, "global variable 'x'
 * already exists". */
static void failed_compile_undeclares(void) {
    struct fh_program *prog = fh_new_program();
    check(prog != NULL, "fh_new_program()");
    if (!prog)
        return;
    const int pinned = fh_get_pin_state(prog);
    check(compile_string(prog, "let x = 1;\nfn f() { return [1, 2]; }\nfn f() {}\n") < 0,
          "a function declared twice does not compile");
    check(fh_get_pin_state(prog) == pinned, "a chunk that fails to compile leaves no pins");
    check(!fh_function_exists(prog, "f"), "a chunk that fails to compile leaves no function");
    check(fh_get_global_var(prog, "x") == NULL, "nor a global variable");

    check(compile_string(prog, "fn a() { return zz; }\n") < 0, "an unknown variable");
    check(!fh_function_exists(prog, "a"), "a function that fails to compile is not there");
    check(compile_string(prog, "fn b() { return a(); }\n") < 0,
          "and a function that calls it does not compile");

    check(compile_string(prog, "let x = 1;\nfn f() { return [1, x]; }\n") == 0,
          "the corrected chunk compiles");
    struct fh_value ret = fh_new_null();
    check(fh_call_function(prog, "f", NULL, 0, &ret) == 0, "and its function runs");

    // A global named after a std namespace takes the name from it; and gave
    // it back to nothing when its chunk failed.
    check(compile_string(prog, "let math = 1;\nlet math = 2;\n") < 0, "math declared twice");
    check(compile_string(prog, "fn m() { return math.sqrt(16); }\n") == 0,
          "math is the namespace again");
    check(fh_call_function(prog, "m", NULL, 0, &ret) == 0 && fh_is_float(&ret) &&
              fh_get_float(&ret) == SQRT_OF_16,
          "and math.sqrt() is in it");
    fh_deinit(prog);
}

/* <globals>, which runs a chunk's initializers, was left in the program when
 * it failed, and every later chunk ran it again: in CLove, a config.fh whose
 * initializer failed made main.fh fail with its error. */
static void failed_initializer_runs_once(void) {
    struct fh_program *prog = fh_new_program();
    check(prog != NULL, "fh_new_program()");
    if (!prog)
        return;
    check(compile_string(prog, "let x = 1 + {};\n") < 0, "an initializer that fails");
    check(compile_string(prog, "fn g() { return 1; }\n") == 0,
          "a chunk after it, with no global variables, compiles");
    check(compile_string(prog, "fn h() { return 2; }\n") == 0, "and so does the next");
    fh_deinit(prog);
}

/* A function, with no parameters, that returns value. */
static struct fh_p_expr *returning(struct fh_ast *ast, struct fh_src_loc loc,
                                   struct fh_p_expr *value) {
    struct fh_p_stmt *ret = fh_new_stmt(ast, loc, STMT_RETURN, 0);
    struct fh_p_expr *func = fh_new_expr(ast, loc, EXPR_FUNC, 0);
    if (ret)
        ret->data.ret.val = value;
    if (func)
        vec_init(&func->data.func.body.stmt_vector);
    if (ret && func && vec_push(&func->data.func.body.stmt_vector, ret) == 0)
        return func;
    free(func);
    if (ret)
        fh_free_stmt(ret);
    else
        fh_free_expr(value);
    return NULL;
}

/* fn nested() { return fn() { return ... { return NESTED_VALUE; } ... }; },
 * NESTED_FUNCS functions in all, nested() the outermost, or NULL out of
 * memory. */
static struct fh_p_named_func *nested_funcs(struct fh_ast *ast, struct fh_src_loc loc) {
    struct fh_p_expr *value = fh_new_expr(ast, loc, EXPR_INTEGER, 0);
    if (value)
        value->data.i = NESTED_VALUE;
    for (int i = 0; i < NESTED_FUNCS && value; i++)
        value = returning(ast, loc, value);
    struct fh_p_named_func *f = value ? fh_new_named_func(ast, loc) : NULL;
    if (f) {
        f->name = fh_add_symbol(&ast->symtab, "nested");
        f->func = value;
    } else if (value) {
        fh_free_expr(value);
    }
    return f;
}

/* The compiler kept pointers into the array of the functions it was
 * compiling, the one in progress and each one's parent, and the array moved
 * when it grew, past 512 nested functions: ASan reported a use after free,
 * and a release build "INTERNAL COMPILER ERROR: lost block info". The parser
 * stops at 200 levels of nesting, so this builds the functions itself. */
static void deeply_nested_funcs(void) {
    struct fh_program *prog = fh_new_program();
    struct fh_ast *ast = prog ? fh_new_ast(&prog->src_file_names) : NULL;
    check(ast != NULL, "fh_new_ast()");
    if (!ast) {
        if (prog)
            fh_deinit(prog);
        return;
    }
    const struct fh_src_loc loc = fh_make_src_loc(fh_add_ast_file_name(ast, "nested"), 1, 1);
    struct fh_p_named_func *f = nested_funcs(ast, loc);
    check(f != NULL && vec_push(ast->func_vector, f) == 0, "functions nested by hand");
    const int compiled = fh_compile(&prog->compiler, ast);
    if (compiled < 0)
        printf("%s\n", fh_get_error(prog));
    check(compiled == 0, "functions nested 520 deep compile");
    fh_free_ast(ast);

    struct fh_value ret = fh_new_null();
    int status = compiled == 0 ? fh_call_function(prog, "nested", NULL, 0, &ret) : -1;
    for (int i = 1; status == 0 && i < NESTED_FUNCS; i++)
        status = fh_is_closure(&ret)
                     ? fh_call_vm_function(&prog->vm, GET_VAL_CLOSURE(&ret), NULL, 0, &ret)
                     : -1;
    check(status == 0 && fh_is_integer(&ret) && fh_get_integer(&ret) == NESTED_VALUE,
          "and the innermost returns its value");
    fh_deinit(prog);
}

int main(int argc, char **argv) {
    const char *pack = argc > 1 ? argv[1] : DEFAULT_PACK;
    if (write_pack(pack) < 0) {
        printf("FAIL: can't write %s\n", pack);
        return 1;
    }

    const int fd_before = lowest_free_fd();
    fh_init();
    run_pack_twice(pack);
    /* fh_deinit() closed the pack it had open; any other one is leaked */
    check(lowest_free_fd() == fd_before, "no file descriptor left open");

    fh_init();
    run_string_without_main();

    fh_init();
    failed_compile_undeclares();

    fh_init();
    failed_initializer_runs_once();

    fh_init();
    deeply_nested_funcs();

    remove(pack);
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
