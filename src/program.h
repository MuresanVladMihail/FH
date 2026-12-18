/* program.h */

#ifndef PROGRAM_H_FILE
#define PROGRAM_H_FILE

#include "fh.h"
#include "ast.h"
#include "bytecode.h"
#include "vm.h"
#include "parser.h"
#include "compiler.h"
#include "value.h"

#include "map/map.h"
#include "vec/vec.h"

#ifdef FH_OS_UNIX
#include <dlfcn.h> /* used for dlopen */
#elif defined(FH_OS_WINDOWS)
#include <windows.h>
#endif

struct named_c_func {
    const char *name;
    fh_c_func func;
};

DECLARE_STACK(named_c_func_stack, struct named_c_func);
DECLARE_STACK(p_closure_stack, struct fh_closure *);
DECLARE_STACK(p_object_stack, union fh_object *);

// Free-list pool for small allocations (GC objects and map entry arrays).
// Size classes: 64, 128, 256, 512 bytes. Freed blocks are kept in per-class
// linked lists (next pointer stored in the block itself) and reused by
// fh_pool_alloc instead of hitting malloc.
#define FH_NUM_POOL_CLASSES 4

// The kinds of objects the net_* functions make; see src/net/net_funcs.c.
enum fh_net_kind {
    FH_NET_KIND_SESSION,
    FH_NET_KIND_PACKET,
    FH_NET_KIND_SCHEMA,
    FH_NET_KIND_HISTORY,
    FH_NET_KINDS
};

/* An error message, and the traceback fh_get_error() renders after it. */
#define FH_ERROR_MSG_SIZE 2048

struct fh_program {
    char last_error_msg[FH_ERROR_MSG_SIZE];
    size_t gc_survivor_bytes; // live object bytes immediately after the last sweep
    size_t gc_live_bytes;     // object allocations, including inline string and closure data
    size_t gc_collect_at;    // minimum bytes between collections (user-settable)
    bool gc_isPaused;
    bool gc_running;         // guards against a collection inside a collection
    unsigned std_namespaces_claimed; // std namespaces a script declared over
    int alive_objects;
    struct fh_value null_value;
    struct fh_parser parser;
    struct fh_compiler compiler;
    struct fh_symtab src_file_names;
    struct named_c_func_stack c_funcs;
    struct fh_vm vm; // GC roots (VM stack)
    vec_void_t pinned_objs; // GC roots managed via the pin state
    vec_t(union fh_object *) c_roots; // temporary roots owned by active C calls
    union fh_object *objects; // all created objects
    void *small_pool[FH_NUM_POOL_CLASSES]; // free lists for small allocations
    map_t(struct fh_closure*) global_funcs_map;
    map_t(struct fh_value*) global_vars_map;  // GC roots (global variables)

    /* The compiled `<globals>` function of a chunk that has been compiled but
     * whose global initializers have not run yet. fh_compile_input() runs it
     * and clears this; it is a GC root while it is set. */
    struct fh_closure *globals_init;         // GC root

    map_void_t c_funcs_map;
    /* Optional host hook. Called once on construction, never per method call. */
    struct fh_map *(*c_obj_methods)(struct fh_program *, int, void *);

    // Networking: see fh_set_net_enabled(). The method maps of its objects are
    // pinned at startup, like vm.char_cache.
    bool net_enabled;
    struct fh_map *net_methods[FH_NET_KINDS];
};

void *fh_load_dynamic_library(const char *path, struct fh_program *prog);

/* fh_compile_input(), but all of in is the body of a function called name,
 * with no parameters; with a NULL name, it is fh_compile_input(). */
int fh_compile_function_body(struct fh_program *prog, struct fh_input *in, const char *name);

#endif /* PROGRAM_H_FILE */
