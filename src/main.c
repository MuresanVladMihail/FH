/* main.c */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include "fh.h"
#include "program.h"

/* What a script's main() returns is the exit status, as with C's exit(): a
 * number, of which a POSIX parent only sees the low 8 bits. Only those are
 * kept, on every system, because a negative result from fh_run_*() means that
 * the script failed. Anything that is not a number, or is a float too big for
 * an int, is 0. */
#define EXIT_STATUS_MASK 0xff

static int script_exit_status(const struct fh_value *ret) {
    int64_t status = 0;
    if (fh_is_integer(ret))
        status = fh_get_integer(ret);
    else if (fh_is_float(ret) && fabs(fh_get_float(ret)) <= INT_MAX)
        status = (int64_t)fh_get_float(ret);
    return (int)(status & EXIT_STATUS_MASK);
}

/* fh_run_string() compiles the string as the body of main(). The header has a
 * line of its own, numbered 0, so the code starts at line 1, column 1, and an
 * error in it is reported where it is in the string. The footer's ';' ends a
 * last statement written without one, and the newline before it ends a
 * comment on the code's last line. */
#define RUN_STRING_HEADER "fn main(){\n"
#define RUN_STRING_FOOTER "\n;}"

int fh_run_string(struct fh_program *prog, bool dump_bytecode, const char *string, const char *main_function_name) {
    const size_t size = strlen(RUN_STRING_HEADER) + strlen(string) + strlen(RUN_STRING_FOOTER) + 1;
    char *code = malloc(size);
    if (!code)
        return fh_set_error(prog, "out of memory for string");
    snprintf(code, size, "%s%s%s", RUN_STRING_HEADER, string, RUN_STRING_FOOTER);

    struct fh_input *in = fh_open_input_string(code);
    free(code);
    if (!in)
        return fh_set_error(prog, "out of memory for string input");
    fh_set_input_first_line(in, 0);

    if (fh_compile_input(prog, in) < 0)
        return -1;

    if (dump_bytecode)
        fh_dump_bytecode(prog);

    struct fh_value script_ret = fh_new_null();
    if (main_function_name != NULL && fh_call_function(prog, main_function_name, NULL, 0, &script_ret) < 0)
        return -1;

    return script_exit_status(&script_ret);
}

/* Calls main_function_name, unless it is NULL, with an array of the file name
 * and args. Returns the exit status, or -1 if the call failed. */
static int call_script_main(struct fh_program *prog, const char *filename,
                            const char *main_function_name, char **args, int n_args) {
    struct fh_value script_args = fh_new_array(prog);
    if (fh_is_null(&script_args))
        return -1;
    struct fh_value *items = fh_grow_array(prog, &script_args, n_args + 1);
    if (!items)
        return -1;
    items[0] = fh_new_string(prog, filename);
    for (int i = 0; i < n_args; i++)
        items[i + 1] = fh_new_string(prog, args[i]);

    struct fh_value script_ret = fh_new_null();
    if (main_function_name != NULL &&
        fh_call_function(prog, main_function_name, &script_args, 1, &script_ret) < 0)
        return -1;

    return script_exit_status(&script_ret);
}

/* Opens the pack that fh_open_input_pack() reads from, closing the one an
 * earlier call opened: a host can run two files from a pack, as CLove runs
 * config.fh and then main.fh. */
static int open_pack(struct fh_program *prog, const char *pack_path) {
    if (fh_is_packed) {
        mtar_close(&fh_tar);
        fh_is_packed = false;
    }
    if (mtar_open(&fh_tar, pack_path, "r") != MTAR_ESUCCESS)
        return fh_set_error(prog, "can't open pack '%s'", pack_path);
    fh_is_packed = true;
    return 0;
}

int fh_run_pack(struct fh_program *prog, bool dump_bytecode, const char *pack_path,
                const char *filename, const char *main_function_name, char **args, int n_args,
                bool is_mandatory) {
    if (open_pack(prog, pack_path) < 0)
        return -1;

    if (fh_compile_pack(prog, filename, is_mandatory) < 0)
        return -1;

    if (dump_bytecode)
        fh_dump_bytecode(prog);

    return call_script_main(prog, filename, main_function_name, args, n_args);
}

int fh_run_script_file(struct fh_program *prog, bool dump_bytecode, const char *filename,
                       const char *main_function_name, char **args, int n_args, bool is_mandatory) {
    if (fh_compile_file(prog, filename, is_mandatory) < 0)
        return -1;

    if (dump_bytecode)
        fh_dump_bytecode(prog);

    return call_script_main(prog, filename, main_function_name, args, n_args);
}

#ifdef FH_USE_MAIN_FUNC
static void print_usage(char *progname) {
    printf("USAGE: %s [options] [filename [args...]]\n", progname);
    printf("       %s [options] -p PATH [MAIN_FILE [args...]]\n", progname);
    printf("\n");
    printf("options:\n");
    printf("\n");
    printf("  -e STRING               execute STRING\n");
    printf("  -d                      dump bytecode before execution\n");
    printf("  -p PATH [MAIN_FILE]     run MAIN_FILE (main.fh) from the .fhpack PATH\n");
    printf("  -o                      dump all documentation before execution\n");
    printf("  -l                      load dynamic library\n");
    printf("  -v                      prints the version\n");
    printf("  -h                      display this help\n");
    printf("\n");
    printf("Version: %s\n", FH_VERSION);
    printf("Contact: muresanvladmihail@gmail.com\n");
}

/* What the command line asks for. */
struct cli_options {
    const char *execute_code;
    const char *filename;
    const char *pack_path;
    char **args;
    int n_args;
    bool dump_bytecode;
};

/* The option parsers return this to go on; anything else is the status to
 * exit with. */
#define CLI_CONTINUE (-1)

/* The arguments from argv[first] on go to the script's main(). */
static void take_script_args(struct cli_options *opt, int argc, char **argv, int first) {
    opt->args = argv + first;
    opt->n_args = argc - first;
}

/* The value of the option argv[*i]: the next argument. */
static int option_argument(int argc, char **argv, int *i, const char **value) {
    if (*i + 1 >= argc) {
        printf("%s: option '%s' requires an argument\n", argv[0], argv[*i]);
        return 1;
    }
    *i += 1;
    *value = argv[*i];
    return CLI_CONTINUE;
}

/* -p PATH [MAIN_FILE [args...]]. Like a script's file name, it ends the
 * options: what follows is the file to run from the pack, main.fh if none is
 * given, and then the script's arguments. */
static int pack_option(struct cli_options *opt, int argc, char **argv, int i) {
    if (option_argument(argc, argv, &i, &opt->pack_path) != CLI_CONTINUE)
        return 1;
    if (i + 1 < argc) {
        i += 1;
        fh_main_file_packed = argv[i];
    }
    take_script_args(opt, argc, argv, i + 1);
    return CLI_CONTINUE;
}

static int library_option(struct fh_program *prog, int argc, char **argv, int *i) {
    const char *path = NULL;
    if (option_argument(argc, argv, i, &path) != CLI_CONTINUE)
        return 1;
    return fh_load_dynamic_library(path, prog) ? CLI_CONTINUE : 1;
}

/* The option argv[*i], other than -p. */
static int parse_option(struct fh_program *prog, struct cli_options *opt, int argc, char **argv,
                        int *i) {
    switch (argv[*i][1]) {
    case 'h':
        print_usage(argv[0]);
        return 0;
    case 'v':
        printf("%s\n", FH_VERSION);
        return 0;
    case 'd':
        opt->dump_bytecode = true;
        return CLI_CONTINUE;
    case 'o':
        fh_dump_doc = true;
        return CLI_CONTINUE;
    case 'e':
        return option_argument(argc, argv, i, &opt->execute_code);
    case 'l':
        return library_option(prog, argc, argv, i);
    default:
        printf("%s: unknown option '%s'\n", argv[0], argv[*i]);
        return 1;
    }
}

/* The options, up to the script's file name or -p, which end them. */
static int parse_options(struct fh_program *prog, struct cli_options *opt, int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            opt->filename = argv[i];
            take_script_args(opt, argc, argv, i + 1);
            return CLI_CONTINUE;
        }
        if (argv[i][1] == 'p')
            return pack_option(opt, argc, argv, i);
        const int status = parse_option(prog, opt, argc, argv, &i);
        if (status != CLI_CONTINUE)
            return status;
    }
    return CLI_CONTINUE;
}

static int run(struct fh_program *prog, const struct cli_options *opt) {
    if (opt->execute_code)
        return fh_run_string(prog, opt->dump_bytecode, opt->execute_code, "main");
    if (opt->pack_path)
        return fh_run_pack(prog, opt->dump_bytecode, opt->pack_path, fh_main_file_packed, "main",
                           opt->args, opt->n_args, true);
    return fh_run_script_file(prog, opt->dump_bytecode, opt->filename, "main", opt->args,
                              opt->n_args, true);
}

int main(int argc, char **argv) {
    fh_init();

    struct fh_program *prog = fh_new_program();
    if (!prog) {
        printf("ERROR: out of memory for program\n");
        return 1;
    }

    struct cli_options opt = {.execute_code = NULL};
    int status = parse_options(prog, &opt, argc, argv);
    if (status == CLI_CONTINUE && !opt.execute_code && !opt.filename && !opt.pack_path) {
        print_usage(argv[0]);
        status = 0;
    }
    if (status == CLI_CONTINUE) {
        status = run(prog, &opt);
        if (status < 0) {
            printf("ERROR: %s\n", fh_get_error(prog));
            status = 1;
        }
    }

    fh_deinit(prog);
    return status;
}
#endif
