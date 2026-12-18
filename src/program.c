/* fh.c */

#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "program.h"
#include "pool.h"
#include "fh.h"
#include "net/net_funcs.h"

mt19937_state *mt19937_generator;
vec_void_t *fh_programs_vector;
bool fh_dump_doc;
bool fh_running;
bool fh_is_packed;
bool fh_started_pack;
char *fh_main_file_packed;
mtar_t fh_tar;
mtar_header_t fh_tar_header;
vec_void_t fh_dynamic_libraries;

void fh_init(void) {
    fh_programs_vector = malloc(sizeof(vec_void_t));
    vec_init(fh_programs_vector);
    fh_is_packed = false;
    fh_main_file_packed = "main.fh";
    fh_started_pack = false;

    vec_init(&fh_dynamic_libraries);

    bcrypt_init();

    mt19937_generator = malloc(sizeof(mt19937_state));
    mt19937_seed(mt19937_generator, time(NULL));
}

void fh_deinit(struct fh_program *prog) {
    free(mt19937_generator);

    if (fh_is_packed) {
        mtar_close(&fh_tar);
    }

    for (int i = 0; i < fh_dynamic_libraries.length; i++) {
        void *handle = fh_dynamic_libraries.data[i];
#ifdef FH_OS_UNIX
        dlclose(handle);
#elif defined(FH_OS_WINDOWS)
        FreeLibrary(handle);
#endif
    }
    vec_deinit(&fh_dynamic_libraries);

    if (fh_programs_vector) {
        for (size_t i = 0; i < fh_programs_vector->length; i++) {
            struct fh_program *p = fh_programs_vector->data[i];
            if (p && p != prog) {
                fh_free_program(p);
            }
        }
        vec_deinit(fh_programs_vector);
        free(fh_programs_vector);
        fh_programs_vector = NULL;
    }

    if (prog) {
        fh_free_program(prog);
    }
}

struct fh_program *fh_new_program(void) {
    struct fh_program *prog = malloc(sizeof(struct fh_program));
    if (!prog)
        return NULL;

    map_init(&prog->global_funcs_map);
    map_init(&prog->global_vars_map);
    map_init(&prog->c_funcs_map);

    vec_init(&prog->c_roots);
    vec_init(&prog->pinned_objs);
    prog->c_obj_methods = NULL;
    prog->net_enabled = true;
    prog->gc_survivor_bytes = 0;
    prog->gc_live_bytes = 0;
    prog->gc_collect_at = 1000000;
    prog->gc_isPaused = false;
    prog->gc_running = false;
    prog->std_namespaces_claimed = 0;
    prog->alive_objects = 0;
    prog->objects = NULL;
    for (int i = 0; i < FH_NUM_POOL_CLASSES; i++)
        prog->small_pool[i] = NULL;
    prog->null_value.type = FH_VAL_NULL;
    prog->globals_init = NULL;
    prog->last_error_msg[0] = '\0';
    fh_init_symtab(&prog->src_file_names);
    named_c_func_stack_init(&prog->c_funcs);

    fh_init_vm(&prog->vm, prog);
    fh_init_parser(&prog->parser, prog);
    fh_init_compiler(&prog->compiler, prog);

    if (fh_add_c_funcs(prog, fh_std_c_funcs, fh_std_c_funcs_len) < 0)
        goto err;

    // From here on the program owns heap objects; tear it down in full.
    if (fh_add_std_namespaces(prog) < 0 || fh_net_init_methods(prog) < 0) {
        fh_free_program(prog);
        return NULL;
    }

    fh_running = true;
    return prog;

err:
    map_deinit(&prog->global_funcs_map);
    map_deinit(&prog->global_vars_map);
    map_deinit(&prog->c_funcs_map);
    fh_destroy_symtab(&prog->src_file_names);
    named_c_func_stack_free(&prog->c_funcs);
    vec_deinit(&prog->c_roots);
    vec_deinit(&prog->pinned_objs);

    fh_destroy_compiler(&prog->compiler);
    fh_destroy_parser(&prog->parser);
    free(prog);
    return NULL;
}

void fh_free_program(struct fh_program *prog) {
    prog->gc_isPaused = false;
    fh_destroy_char_cache(&prog->vm);

    fh_destroy_symtab(&prog->src_file_names);
    named_c_func_stack_free(&prog->c_funcs);

    fh_collect_garbage(prog);
    fh_free_program_objects(prog);

    fh_destroy_vm(&prog->vm);
    fh_destroy_compiler(&prog->compiler);
    fh_destroy_parser(&prog->parser);

    // Free global variable values
    map_iter_t iter = map_iter(&prog->global_vars_map);
    const char *key;
    while ((key = map_next(&prog->global_vars_map, &iter))) {
        struct fh_value **pval = map_get(&prog->global_vars_map, key);
        if (pval && *pval) {
            free(*pval);
        }
    }

    map_deinit(&prog->global_funcs_map);
    map_deinit(&prog->global_vars_map);
    map_deinit(&prog->c_funcs_map);
    vec_deinit(&prog->c_roots);
    vec_deinit(&prog->pinned_objs);

    fh_pool_drain(prog);
    free(prog);
}

const char *fh_get_error(struct fh_program *prog) {
    char tmp[2048];  // Larger buffer for stacktrace
    int offset = 0;

    // First, print the error message with location
    if (prog->vm.last_error_addr >= 0) {
        struct fh_src_loc *loc = &prog->vm.last_error_loc;
        offset += snprintf(tmp + offset, sizeof(tmp) - offset,
                          "%s:%d:%d: error: %s\n",
                          fh_get_symbol_name(&prog->src_file_names, loc->file_id),
                          loc->line, loc->col, prog->last_error_msg);
    } else {
        offset += snprintf(tmp + offset, sizeof(tmp) - offset,
                          "error: %s\n", prog->last_error_msg);
    }

    // Then print the stacktrace
    int frame_count = call_frame_stack_size(&prog->vm.call_stack);
    if (frame_count > 0) {
        offset += snprintf(tmp + offset, sizeof(tmp) - offset,
                          "\nTraceback (most recent call last):\n");

        // Print frames from bottom to top (oldest to newest)
        for (int frame_index = 0; frame_index < frame_count; frame_index++) {
            struct fh_vm_call_frame *frame = call_frame_stack_item(&prog->vm.call_stack, frame_index);
            if (!frame) continue;

            if (frame->closure) {
                struct fh_func_def *func_def = frame->closure->func_def;
                const char *func_name = "?";
                if (func_def->name) {
                    func_name = GET_OBJ_STRING_DATA(func_def->name);
                }

                // Determine location to show:
                // - For the topmost frame: show where the error occurred
                // - For other frames: show where the NEXT frame was called from
                struct fh_src_loc show_loc;

                if (frame_index == frame_count - 1) {
                    // Last frame (where error occurred) - show error location
                    if (prog->vm.last_error_addr >= 0) {
                        show_loc = prog->vm.last_error_loc;
                    } else {
                        int32_t addr = prog->vm.pc - func_def->code;
                        show_loc = fh_get_addr_src_loc(func_def, addr);
                    }
                } else {
                    // Not the last frame - show where we called the next function
                    struct fh_vm_call_frame *next_frame = call_frame_stack_item(&prog->vm.call_stack, frame_index + 1);
                    if (next_frame && next_frame->ret_addr && next_frame->closure) {
                        // ret_addr points to instruction AFTER call, subtract 1 to get call instruction
                        int32_t call_addr = (next_frame->ret_addr - 1) - func_def->code;
                        if (call_addr >= 0) {
                            show_loc = fh_get_addr_src_loc(func_def, call_addr);
                        } else {
                            show_loc = func_def->code_creation_loc;
                        }
                    } else {
                        // No ret_addr or next frame info - use function definition
                        show_loc = func_def->code_creation_loc;
                    }
                }

                offset += snprintf(tmp + offset, sizeof(tmp) - offset,
                                  "  File \"%s\", line %d, in %s\n",
                                  fh_get_symbol_name(&prog->src_file_names, show_loc.file_id),
                                  show_loc.line,
                                  func_name);
            } else {
                // C function call frame
                offset += snprintf(tmp + offset, sizeof(tmp) - offset,
                                  "  <C function>\n");
            }

            if (offset >= sizeof(tmp) - 100) break;  // Prevent overflow
        }
    }

    // Copy to prog->last_error_msg
    size_t copy_size = (offset < sizeof(prog->last_error_msg) - 1)
                      ? offset
                      : sizeof(prog->last_error_msg) - 1;
    memcpy(prog->last_error_msg, tmp, copy_size);
    prog->last_error_msg[copy_size] = '\0';
    return prog->last_error_msg;
}

int fh_set_error(struct fh_program *prog, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(prog->last_error_msg, sizeof(prog->last_error_msg), fmt, ap);
    va_end(ap);
    prog->vm.last_error_addr = -1;
    fh_running = false;
    return -1;
}

int fh_set_verror(struct fh_program *prog, const char *fmt, va_list ap) {
    vsnprintf(prog->last_error_msg, sizeof(prog->last_error_msg), fmt, ap);
    prog->vm.last_error_addr = -1;
    return -1;
}

int64_t fh_as_i64(struct fh_program *prog, const struct fh_value *v, const char *fn) {
    if (v->type == FH_VAL_INTEGER) return v->data.i;
    if (v->type == FH_VAL_FLOAT) {
        const double d = v->data.num;
        if (!isfinite(d) || d < (double) INT64_MIN || d > (double) INT64_MAX) {
            return fh_set_error(prog, "%s: number out of int64 range", fn);
        }
        return (int64_t) d;
    }
    return fh_set_error(prog, "%s: expected number/integer", fn);
}

int fh_get_pin_state(struct fh_program *prog) {
    // return p_object_stack_size(&prog->pinned_objs);
    return prog->pinned_objs.length;
}

void fh_restore_pin_state(struct fh_program *prog, int state) {
    /* if (state > p_object_stack_size(&prog->pinned_objs)) {
        fprintf(stderr, "ERROR: invalid pin state\n");
        return;
    }
    p_object_stack_set_size(&prog->pinned_objs, state);
	*/
    if (state > prog->pinned_objs.length) {
        fprintf(stderr, "ERROR: invalid pin state\n");
        return;
    }
    prog->pinned_objs.length = state;
}

/* The name map holds a 1-based *index* into prog->c_funcs, not a pointer into
 * it. That stack is one contiguous array which is realloc'd as it grows, so
 * every pointer handed out before a growth dangled afterwards. It held
 * together only while realloc happened to extend in place -- and because the
 * stack grows in chunks of 512, only an embedder that registers more than 512
 * functions ever crossed a boundary. CLove registers around 680, and after the
 * move even error() resolved as "unknown variable or function". */
int fh_add_c_func(struct fh_program *prog, const char *name, fh_c_func func) {
    void **cfn = map_get(&prog->c_funcs_map, name);
    if (cfn) {
        fprintf(stderr, "Error: duplicating C function '%s'!\n", name);
        return -1;
    }
    struct named_c_func *cf = named_c_func_stack_push(&prog->c_funcs, NULL);
    if (!cf)
        return fh_set_error(prog, "out of memory");
    cf->name = name;
    cf->func = func;

    const intptr_t index = named_c_func_stack_size(&prog->c_funcs);  /* 1-based */
    map_set(&prog->c_funcs_map, name, (void *) index);
    return 0;
}

int fh_add_c_funcs(struct fh_program *prog, const struct fh_named_c_func *funcs, int n_funcs) {
    for (int i = 0; i < n_funcs; i++)
        if (fh_add_c_func(prog, funcs[i].name, funcs[i].func) < 0)
            return -1;
    return 0;
}

const char *fh_get_c_func_name(struct fh_program *prog, fh_c_func func) {
    stack_foreach(struct named_c_func, *, c_func, &prog->c_funcs) {
        if (c_func->func == func)
            return c_func->name;
    }
    return NULL;
}

fh_c_func fh_get_c_func_by_name(struct fh_program *prog, const char *name) {
    void **slot = map_get(&prog->c_funcs_map, name);
    if (!slot)
        return NULL;

    const int index = (int) (intptr_t) *slot;   /* 1-based, see fh_add_c_func() */
    const struct named_c_func *cf = named_c_func_stack_item(&prog->c_funcs, index - 1);
    return cf ? cf->func : NULL;
}

int fh_add_global_func(struct fh_program *prog, struct fh_closure *closure) {
    struct fh_closure **val = (struct fh_closure **) map_get(&prog->global_funcs_map,
                                                             GET_OBJ_STRING_DATA(closure->func_def->name));
    if (val && closure->func_def->name != NULL) {
        *val = closure;
        return 0;
    }
    map_set(&prog->global_funcs_map, GET_OBJ_STRING_DATA(closure->func_def->name), closure);
    return 0;
}

int fh_get_num_global_funcs(struct fh_program *prog) {
    int len = 0;

    map_iter_t iter = map_iter(&prog->global_funcs_map);
    while ((/*key = */map_next(&prog->global_funcs_map, &iter))) {
        len++;
    }
    return len;
}

struct fh_closure *fh_get_global_func_by_index(struct fh_program *prog,
                                               int index) {
    int len = 0;
    const char *key;

    struct fh_closure **pc = NULL;
    map_iter_t iter = map_iter(&prog->global_funcs_map);
    while ((key = map_next(&prog->global_funcs_map, &iter))) {
        if (len == index) {
            pc = (struct fh_closure **) map_get(&prog->global_funcs_map, key);
            break;
        }
        len++;
    }
    return *pc;
}

struct fh_closure *fh_get_global_func_by_name(struct fh_program *prog, const char *name) {
    struct fh_closure **slot = map_get(&prog->global_funcs_map, name);
    return (slot && *slot) ? *slot : NULL;
}

// Global variables implementation
int fh_add_global_var(struct fh_program *prog, const char *name, struct fh_value *val) {
    // Allocate memory for the value
    struct fh_value *stored_val = malloc(sizeof(struct fh_value));
    if (!stored_val) {
        return -1;
    }
    *stored_val = *val;

    // Check if variable already exists
    struct fh_value **existing = map_get(&prog->global_vars_map, name);
    if (existing) {
        // Free old value and replace
        free(*existing);
        *existing = stored_val;
    } else {
        // Add new entry
        map_set(&prog->global_vars_map, name, stored_val);
    }
    return 0;
}

struct fh_value *fh_get_global_var(struct fh_program *prog, const char *name) {
    struct fh_value **slot = map_get(&prog->global_vars_map, name);
    return (slot && *slot) ? *slot : NULL;
}

int fh_set_global_var(struct fh_program *prog, const char *name, struct fh_value *val) {
    struct fh_value *stored_val = fh_get_global_var(prog, name);
    if (!stored_val) {
        // Variable doesn't exist, create it
        return fh_add_global_var(prog, name, val);
    }
    // Update existing value
    *stored_val = *val;
    return 0;
}

int fh_compile_input(struct fh_program *prog, struct fh_input *in) {
    struct fh_ast *ast = fh_new_ast(&prog->src_file_names);
    if (!ast) {
        fh_close_input(in);
        fh_set_error(prog, "out of memory for AST");
        return -1;
    }
    if (fh_parse(&prog->parser, ast, in) < 0) {
        // fh_parse() has already taken ownership of `in` via the parser's
        // tokenizer chain (see new_input() in parser.c), which will close
        // it when the parser is reset/destroyed. Closing it again here
        // would be a double free.
        fh_free_ast(ast);
        return -1;
    }

    // fh_dump_ast(ast);

    if (fh_compile(&prog->compiler, ast) < 0) {
        fh_free_ast(ast);
        return -1;
    }

    fh_free_ast(ast);

    /* Run the chunk's global initializers now, so every global holds its
     * value before anything in the chunk can be called.
     *
     * The slot is cleared *after* the call, not before: while <globals> runs,
     * this is the only thing referencing it, and an initializer that
     * allocates enough to trigger a collection would otherwise have its own
     * closure -- and the constants its bytecode reads -- swept out from under
     * it. On failure the call frames are left standing, which is what
     * fh_get_error() renders the traceback from. */
    if (prog->globals_init) {
        const int r = fh_call_vm_function(&prog->vm, prog->globals_init, NULL, 0, NULL);
        if (r < 0)
            return -1;
        prog->globals_init = NULL;
    }

    return 0;
}

int fh_compile_pack(struct fh_program *prog, const char *path, bool is_mandatory) {
    struct fh_input *in = fh_open_input_pack(path);
    if (!in) {
        if (is_mandatory) {
            fh_set_error(prog, "can't open '%s' from pack", path);
        } else {
            fprintf(stderr, "warning: can't open '%s' from pack\n", path);
        }
        return -1;
    }
    return fh_compile_input(prog, in);
}

int fh_compile_file(struct fh_program *prog, const char *filename, bool is_mandatory) {
    struct fh_input *in = fh_open_input_file(filename);
    if (!in) {
        if (is_mandatory) {
            fh_set_error(prog, "can't open '%s'", filename);
        } else {
            fprintf(stderr, "warning: can't open '%s'\n", filename);
        }
        return -1;
    }
    return fh_compile_input(prog, in);
}

bool fh_function_exists(struct fh_program *prog, const char *func_name) {
    return fh_get_global_func_by_name(prog, func_name) != NULL;
}

int fh_call_function(struct fh_program *prog, const char *func_name,
                     struct fh_value *args, int n_args, struct fh_value *ret) {
    struct fh_closure *closure = fh_get_global_func_by_name(prog, func_name);
    if (!closure)
        return fh_set_error(prog, "function '%s' doesn't exist", func_name);
    return fh_call_vm_function(&prog->vm, closure, args, n_args, ret);
}

void *fh_load_dynamic_library(const char *path, struct fh_program *prog) {
    int (*fh_register_library)(struct fh_program *);
    void *handle;

#ifdef FH_OS_UNIX
    // RTLD_LAZY: If specified, Linux is not concerned about unresolved symbols until they are referenced.
    // RTLD_NOW: All unresolved symbols resolved when dlopen() is called.
    handle = dlopen(path, RTLD_LAZY);
    if (!handle) {
        printf("ERROR: %s\n", dlerror());
        return NULL;
    }
    dlerror(); /* Clear any existing error */

    *(void **) (&fh_register_library) = dlsym(handle, "fh_register_library");
    if (!fh_register_library) {
        printf("Error loading 'fh_register_library' function from custom library. %s\n", dlerror());
        return NULL;
    }

    if (fh_register_library(prog) < 0) {
        printf("ERROR: Couldn't load library %s functions", path);
        return NULL;
    }
    vec_push(&fh_dynamic_libraries, handle);
#elif defined(FH_OS_WINDOWS)
    handle = LoadLibrary(path);
    if (!handle) {
        fprintf(stderr, "Failed to load: %s\n", path);
        return NULL;
    }
    *(void **) (&fh_register_library) = GetProcAddress(handle, "fh_register_library");
    if (!fh_register_library) {
        printf("ERROR: Couldn't load 'fh_register_library' function from custom library: %s\n", path);
        return NULL;
    }
    if (fh_register_library(prog) < 0) {
        printf("ERROR: Couldn't load library %s functions", path);
        return NULL;
    }
    vec_push(&fh_dynamic_libraries, handle);
#else
    perror("ERROR: Couldn't compile function 'fh_load_dynamic_library' on this OS, OS unsupported");
    exit(1);
    return NULL;
#endif
    return handle;
}

