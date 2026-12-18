/* Fault injection: fails one allocation of the parser's, or the compiler's,
 * so that the error paths only out of memory reaches run, one by one.
 *
 * `make test-oom` links this with the objects fh is built from and
 *
 *   -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc
 *   -Wl,--wrap=fh_parse,--wrap=fh_parse_function_body,--wrap=fh_compile
 *
 * so that every call in them to malloc() comes here first, and so does
 * program.c's call to the parser and the compiler. GNU ld's --wrap is not on
 * macOS or Windows: the test runs on Linux, as the CI sanitizer jobs do.
 *
 *   FH_OOM_FAIL_AT=N   fail the Nth allocation, counting from 1
 *   FH_OOM_IN=compile  count the compiler's; the parser's otherwise
 *
 * Only allocation N fails; those after it succeed again. When the parse (or
 * compile) ends before it, this prints OOM_NOT_REACHED on stderr: every
 * allocation has been failed once by then. See tests/oom/run.sh. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/parser.h"
#include "../../src/compiler.h"

#define OOM_NOT_REACHED "oom: allocation not reached"

void *__real_malloc(size_t size);
void *__real_calloc(size_t n, size_t size);
void *__real_realloc(void *ptr, size_t size);
int __real_fh_parse(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in);
int __real_fh_parse_function_body(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in,
                                  const char *name);
int __real_fh_compile(struct fh_compiler *c, struct fh_ast *ast);

void *__wrap_malloc(size_t size);
void *__wrap_calloc(size_t n, size_t size);
void *__wrap_realloc(void *ptr, size_t size);
int __wrap_fh_parse(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in);
int __wrap_fh_parse_function_body(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in,
                                  const char *name);
int __wrap_fh_compile(struct fh_compiler *c, struct fh_ast *ast);

/* The allocation to fail; 0 for none. */
static long fail_at = -1;
/* The allocations counted so far. */
static long count;
/* Whether the phase that is counted is under way. */
static int counting;

/* Whether to fail this allocation, and set errno as malloc() does then. */
static int fails(void) {
    if (!counting || ++count != fail_at)
        return 0;
    errno = ENOMEM;
    return 1;
}

void *__wrap_malloc(size_t size) {
    return fails() ? NULL : __real_malloc(size);
}

void *__wrap_calloc(size_t n, size_t size) {
    return fails() ? NULL : __real_calloc(n, size);
}

void *__wrap_realloc(void *ptr, size_t size) {
    return fails() ? NULL : __real_realloc(ptr, size);
}

/* Starts counting, if phase is the one FH_OOM_IN names. */
static void enter(const char *phase) {
    if (fail_at < 0) {
        const char *n = getenv("FH_OOM_FAIL_AT");
        fail_at = n ? strtol(n, NULL, 10) : 0;
    }
    const char *in = getenv("FH_OOM_IN");
    counting = strcmp(in ? in : "parse", phase) == 0;
}

static int leave(int ret) {
    if (counting && count < fail_at)
        fprintf(stderr, "%s\n", OOM_NOT_REACHED);
    counting = 0;
    return ret;
}

int __wrap_fh_parse(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in) {
    enter("parse");
    return leave(__real_fh_parse(p, ast, in));
}

int __wrap_fh_parse_function_body(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in,
                                  const char *name) {
    enter("parse");
    return leave(__real_fh_parse_function_body(p, ast, in, name));
}

int __wrap_fh_compile(struct fh_compiler *c, struct fh_ast *ast) {
    enter("compile");
    return leave(__real_fh_compile(c, ast));
}
