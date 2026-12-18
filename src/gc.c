/* gc.c */

#include <stdio.h>

#include "fh_internal.h"
#include "program.h"

//#define COUNT_MEM_USAGE
//#define DEBUG_GC

#ifdef DEBUG_GC
#define debug_log(x)    printf(x)
#define debug_log1(x,y) printf(x,y)
#else
#define debug_log(x)
#define debug_log1(x,y)
#define debug_obj(x, y)
#endif

struct fh_gc_state {
    union fh_object *container_list;
#ifdef COUNT_MEM_USAGE
    size_t used;
    size_t released;
#endif
};

#ifdef DEBUG_GC
/* NOTE: we can't access any objects referenced by the object being
 * dumped, as they might already be free */
static void debug_obj(const char *prefix, union fh_object *obj) {
    printf("%s object %p of type %d", prefix, (void *) obj, obj->header.type);
    switch (obj->header.type) {
        case FH_VAL_STRING:
            printf(" (string) ");
            fh_dump_string(GET_OBJ_STRING_DATA(obj));
            printf("\n");
            break;
        case FH_VAL_UPVAL:
            printf(" (upval)\n");
            break;
        case FH_VAL_CLOSURE:
            printf(" (closure)\n");
            break;
        case FH_VAL_FUNC_DEF:
            printf(" (func def)\n");
            break;
        case FH_VAL_ARRAY:
            printf(" (array of len %d)\n", GET_OBJ_ARRAY(obj)->len);
            break;
        case FH_VAL_MAP:
            printf(" (map of len %d, cap %d)\n", GET_OBJ_MAP(obj)->len, GET_OBJ_MAP(obj)->cap);
            break;
        default:
            printf(" (UNEXPECTED TYPE)\n");
    }
}
#endif

#ifdef COUNT_MEM_USAGE
static inline size_t obj_size(union fh_object *obj) {
    switch (obj->header.type) {
        case FH_VAL_STRING:
            return sizeof(struct fh_string) + GET_OBJ_STRING(obj)->size;
        case FH_VAL_CLOSURE:
            return sizeof(struct fh_closure) + sizeof(struct fh_upval *) * GET_OBJ_CLOSURE(obj)->n_upvals;
        case FH_VAL_UPVAL:
            return sizeof(struct fh_upval);
        case FH_VAL_ARRAY:
            return sizeof(struct fh_array) + sizeof(struct fh_value) * GET_OBJ_ARRAY(obj)->cap;
        case FH_VAL_MAP:
            return sizeof(struct fh_map) + sizeof(struct fh_map_entry) * GET_OBJ_MAP(obj)->cap;
        case FH_VAL_FUNC_DEF: {
            struct fh_func_def *f = GET_OBJ_FUNC_DEF(obj);
            return (sizeof(struct fh_func_def)
                    + f->code_src_loc_size
                    + f->code_size * sizeof(uint32_t)
                    + f->n_consts * sizeof(struct fh_value)
                    + f->n_upvals * sizeof(struct fh_upval_def));
        }
        default:
            return 0;
    }
}
#define count_used(gc, obj)     do { (gc)->used     += obj_size((obj)); } while (0)
#define count_released(gc, obj) do { (gc)->released += obj_size((obj)); } while (0)
#else
#define count_used(gc, obj)     (void)0
#define count_released(gc, obj) (void)0
#endif

static void sweep(struct fh_gc_state *gc, struct fh_program *prog) {
    debug_log("***** sweeping\n");
    union fh_object **objs = &prog->objects;
    union fh_object *cur;

    while ((cur = *objs) != NULL) {
        if (cur->header.gc_bits & (GC_BIT_MARK | GC_BIT_PIN)) {
            objs = &cur->header.next;

            GC_CLEAR_BIT(cur, GC_BIT_MARK);

            count_used(gc, cur);
        } else {
            // free
            *objs = cur->header.next;
            count_released(gc, cur);
            fh_free_object(prog, cur);
        }
    }
}


void fh_free_program_objects(struct fh_program *prog) {
    debug_log("***** FREEING ALL OBJECTS\n");
    union fh_object *o = prog->objects;
    while (o) {
        union fh_object *next = o->header.next;
        debug_obj("-> FREEING", o);
        fh_free_object(prog, o);
        o = next;
    }
}

#define MARK_VALUE(gc, v) do { \
if (VAL_IS_OBJECT(v)) MARK_OBJECT((gc), (union fh_object *)((v)->data.obj)); \
} while (0)
#define MARK_OBJECT(gc, o) do { \
union fh_object *_o = (union fh_object *)(o); \
if (!GC_HAS_BIT(_o, GC_BIT_MARK)) \
mark_object((gc), _o); \
} while (0)

static void mark_object(struct fh_gc_state *gc, union fh_object *obj) {
    debug_obj("-> marking", obj);

    GC_SET_BIT(obj, GC_BIT_MARK);
    switch (obj->header.type) {
        case FH_VAL_STRING:
            return;

        case FH_VAL_CLOSURE:
            GET_OBJ_CLOSURE(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_UPVAL:
            GET_OBJ_UPVAL(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_FUNC_DEF:
            GET_OBJ_FUNC_DEF(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_ARRAY:
            GET_OBJ_ARRAY(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_MAP:
            GET_OBJ_MAP(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_C_OBJ:
            GET_OBJ_C_OBJ(obj)->gc_next_container = gc->container_list;
            gc->container_list = obj;
            return;

        case FH_VAL_NULL:
        case FH_VAL_BOOL:
        case FH_VAL_FLOAT:
        case FH_VAL_INTEGER:
        case FH_VAL_C_FUNC:
            fprintf(stderr, "GC ERROR: marking non-object type %d\n", obj->header.type);
            return;
    }

    fprintf(stderr, "GC ERROR: marking invalid object type %d\n", obj->header.type);
}

static void mark_func_def_children(struct fh_gc_state *gc, struct fh_func_def *func_def) {
    if (func_def->name)
        MARK_OBJECT(gc, func_def->name);
    if (func_def->doc_string)
        MARK_OBJECT(gc, func_def->doc_string);
    for (size_t i = 0; i < func_def->n_consts; i++)
        MARK_VALUE(gc, &func_def->consts[i]);
}

static void mark_closure_children(struct fh_gc_state *gc, struct fh_closure *closure) {
    MARK_OBJECT(gc, closure->func_def);
    if (closure->doc_string) {
        MARK_OBJECT(gc, closure->doc_string);
    }
    for (size_t i = 0; i < closure->n_upvals; i++)
        MARK_OBJECT(gc, closure->upvals[i]);
}

static void mark_upval_children(struct fh_gc_state *gc, struct fh_upval *upval) {
    MARK_VALUE(gc, upval->val);

    /* `data` is a union: `next` (the open-upvalue chain) while the upvalue is
     * open, `storage` (the value itself) once it has been closed. Following
     * `next` unconditionally reinterpreted a closed upvalue's *value* as a
     * pointer -- for a number or a bool that is the type tag, so the collector
     * dereferenced 0xa and died. Any counter-style closure whose frame had
     * returned crashed the next collection. */
    if (upval->val != &upval->data.storage && upval->data.next != NULL) {
        MARK_OBJECT(gc, upval->data.next);
    }
}

static void mark_array_children(struct fh_gc_state *gc, struct fh_array *arr) {
    for (uint32_t i = 0; i < arr->len; i++) {
        MARK_VALUE(gc, &arr->items[i]);
    }
}

static void mark_map_children(struct fh_gc_state *gc, struct fh_map *map) {
    if (map->proto)
        MARK_OBJECT(gc, map->proto);
    for (uint32_t i = 0; i < map->cap; i++) {
        if (map->entries[i].key.type != FH_VAL_NULL) {
            MARK_VALUE(gc, &map->entries[i].key);
            MARK_VALUE(gc, &map->entries[i].val);
        }
    }
}

static void mark_container_children(struct fh_gc_state *gc) {
    while (gc->container_list) {
        //printf("%d\n",gc->container_list->header.type);
        switch (gc->container_list->header.type) {
            case FH_VAL_CLOSURE: {
                struct fh_closure *c = GET_OBJ_CLOSURE(gc->container_list);
                gc->container_list = c->gc_next_container;

                mark_closure_children(gc, c);
            }
                continue;

            case FH_VAL_UPVAL: {
                struct fh_upval *uv = GET_OBJ_UPVAL(gc->container_list);
                gc->container_list = uv->gc_next_container;
                mark_upval_children(gc, uv);
            }
                continue;

            case FH_VAL_FUNC_DEF: {
                struct fh_func_def *f = GET_OBJ_FUNC_DEF(gc->container_list);
                gc->container_list = f->gc_next_container;
                mark_func_def_children(gc, f);
            }
                continue;

            case FH_VAL_ARRAY: {
                struct fh_array *a = GET_OBJ_ARRAY(gc->container_list);
                gc->container_list = a->gc_next_container;
                mark_array_children(gc, a);
            }
                continue;

            case FH_VAL_MAP: {
                struct fh_map *m = GET_OBJ_MAP(gc->container_list);
                gc->container_list = m->gc_next_container;
                mark_map_children(gc, m);
            }
                continue;

            case FH_VAL_C_OBJ: {
                struct fh_c_obj *o = GET_OBJ_C_OBJ(gc->container_list);
                gc->container_list = o->gc_next_container;
                if (o->methods) MARK_OBJECT(gc, o->methods);
                MARK_VALUE(gc, &o->retained);
                continue;
            }

            case FH_VAL_NULL:
            case FH_VAL_BOOL:
            case FH_VAL_FLOAT:
            case FH_VAL_INTEGER:
            case FH_VAL_C_FUNC:
            case FH_VAL_STRING:
                fprintf(stderr, "GC ERROR: found non-container object (type %d)\n", gc->container_list->header.type);
                continue;
        }

        fprintf(stderr, "GC ERROR: found on invalid object of type %d\n", gc->container_list->header.type);
    }
}

#ifdef FH_GC_DEBUG
/* Root verification, compiled in only by `make TARGETS=gcdebug`.
 *
 * A dangling root is the collector's worst failure mode: nothing goes wrong
 * at the moment the mistake is made, and the crash arrives later, in
 * unrelated code, only when the heap happens to be laid out badly. That
 * makes such a bug flaky to reproduce and nearly impossible to pin a test
 * on -- the stack-bound bug this pass was written for reported corruption
 * on roughly one release run in five.
 *
 * This walks every root before marking and checks that the object it names
 * is still on prog->objects, turning that into a deterministic, labelled
 * report on stderr. It is O(roots * objects) and belongs nowhere near a
 * release build.
 */
static bool gc_dbg_owns(const struct fh_program *prog, const union fh_object *o) {
    for (const union fh_object *cur = prog->objects; cur; cur = cur->header.next)
        if (cur == o) return true;
    return false;
}

static bool gc_dbg_is_live(const struct fh_program *prog, const union fh_object *o) {
    if (gc_dbg_owns(prog, o))
        return true;

    /* eval() runs its code in a separate fh_program and hands the result
     * back across, so a perfectly live value here can be owned by another
     * program's heap. Those programs are kept alive for the process's
     * lifetime in fh_programs_vector, so an object in one of them is not
     * dangling -- just not ours. */
    if (fh_programs_vector) {
        for (size_t i = 0; i < fh_programs_vector->length; i++) {
            const struct fh_program *other = fh_programs_vector->data[i];
            if (other && other != prog && gc_dbg_owns(other, o))
                return true;
        }
    }
    return false;
}

static void gc_dbg_check(const struct fh_program *prog, const struct fh_value *v,
                         const char *where, int idx) {
    if (!v || !VAL_IS_OBJECT(v))
        return;
    if (!gc_dbg_is_live(prog, (union fh_object *) v->data.obj))
        fprintf(stderr, "GC ERROR: dangling root %s[%d] -> %p (value type %d)\n",
                where, idx, (void *) v->data.obj, (int) v->type);
}

static void gc_dbg_verify_roots(struct fh_program *prog) {
    const char *key;

    map_iter_t var_iter = map_iter(&prog->global_vars_map);
    while ((key = map_next(&prog->global_vars_map, &var_iter)))
        gc_dbg_check(prog, *(struct fh_value **) map_get(&prog->global_vars_map, key),
                     "global_var", 0);

    map_iter_t fn_iter = map_iter(&prog->global_funcs_map);
    while ((key = map_next(&prog->global_funcs_map, &fn_iter))) {
        struct fh_closure *c = *(struct fh_closure **) map_get(&prog->global_funcs_map, key);
        if (c && !gc_dbg_is_live(prog, (union fh_object *) c))
            fprintf(stderr, "GC ERROR: dangling root global_func '%s' -> %p\n", key, (void *) c);
    }

    if (prog->globals_init && !gc_dbg_is_live(prog, (union fh_object *) prog->globals_init))
        fprintf(stderr, "GC ERROR: dangling root globals_init -> %p\n", (void *) prog->globals_init);

    int bound = 0;
    for (int i = call_frame_stack_size(&prog->vm.call_stack) - 1; i >= 0; --i) {
        const struct fh_vm_call_frame *f = call_frame_stack_item(&prog->vm.call_stack, i);
        if (!f) continue;
        if (f->stack_top > bound) bound = f->stack_top;
        if (f->closure && !gc_dbg_is_live(prog, (union fh_object *) f->closure))
            fprintf(stderr, "GC ERROR: dangling root frame[%d].closure -> %p\n",
                    i, (void *) f->closure);
    }
    for (int i = 0; i < bound; i++)
        gc_dbg_check(prog, &prog->vm.stack[i], "vm_stack", i);

    for (size_t i = 0; i < prog->pinned_objs.length; i++) {
        if (!gc_dbg_is_live(prog, (union fh_object *) prog->pinned_objs.data[i]))
            fprintf(stderr, "GC ERROR: dangling root pinned[%d] -> %p\n",
                    (int) i, prog->pinned_objs.data[i]);
    }

    for (size_t i = 0; i < prog->c_roots.length; i++) {
        if (!gc_dbg_is_live(prog, prog->c_roots.data[i]))
            fprintf(stderr, "GC ERROR: dangling root c_roots[%d] -> %p\n",
                    (int) i, (void *) prog->c_roots.data[i]);
    }

    for (const struct fh_upval *uv = prog->vm.open_upvals; uv; uv = uv->data.next) {
        if (!gc_dbg_is_live(prog, (const union fh_object *) uv)) {
            fprintf(stderr, "GC ERROR: dangling root open_upval -> %p\n", (const void *) uv);
            break;
        }
        gc_dbg_check(prog, uv->val, "open_upval", 0);
    }

    for (int i = 0; i < 256; i++)
        gc_dbg_check(prog, &prog->vm.char_cache[i], "char_cache", i);
}
#endif /* FH_GC_DEBUG */

static void mark_roots(struct fh_gc_state *gc, struct fh_program *prog) {
    // mark global functions
    debug_log("***** marking global functions\n");

    const char *key;
    struct fh_closure **pc = NULL;
    map_iter_t iter = map_iter(&prog->global_funcs_map);
    while ((key = map_next(&prog->global_funcs_map, &iter))) {
        pc = (struct fh_closure **) map_get(&prog->global_funcs_map, key);
        MARK_OBJECT(gc, *pc);
    }

    // mark global variables
    debug_log("***** marking global variables\n");
    map_iter_t var_iter = map_iter(&prog->global_vars_map);
    while ((key = map_next(&prog->global_vars_map, &var_iter))) {
        struct fh_value **pv = (struct fh_value **) map_get(&prog->global_vars_map, key);
        MARK_VALUE(gc, *pv);
    }

    // mark stack
    //
    // The bound is the *highest* stack_top of any live frame, not the top
    // frame's. A frame's stack_top is not monotonic with depth: a C-call
    // frame's is base + n_args, which for a no-argument builtin sits below
    // every register its caller is still using. Marking only to the top
    // frame's bound therefore freed the caller's live locals whenever a
    // collection happened while a C function was running -- and since
    // fh_make_object() is what triggers a collection, that is any builtin
    // that allocates. The stale slots left behind then crashed the *next*
    // mark, walking objects that had already been swept.
    //
    // Every slot below this bound belongs to some live frame's register
    // window (a callee's window always starts inside its caller's, so the
    // windows leave no gaps), and prepare_call() initialises every window it
    // opens -- so nothing below the bound is uninitialised memory.
    int stack_size = 0;
    for (int i = call_frame_stack_size(&prog->vm.call_stack) - 1; i >= 0; --i) {
        const struct fh_vm_call_frame *f = call_frame_stack_item(&prog->vm.call_stack, i);
        if (f && f->stack_top > stack_size)
            stack_size = f->stack_top;
    }
    if (stack_size > 0) {
        const struct fh_value *stack = prog->vm.stack;
        debug_log1("***** marking %d stack values\n", stack_size);
        for (int i = 0; i < stack_size; i++)
            MARK_VALUE(gc, &stack[i]);
    }

    // mark the pending global initializer, if a chunk has been compiled but
    // not yet run: nothing else references it until it is called
    if (prog->globals_init)
        MARK_OBJECT(gc, prog->globals_init);

    // mark the closure of every live call frame. A closure being *executed*
    // is normally reachable anyway -- a called function sits in the caller's
    // register, and a named one is in global_funcs_map -- but
    // fh_call_vm_function() puts its closure in the frame and nowhere else,
    // so a caller holding no other reference to it (as running <globals>
    // does) would otherwise have the running function's own constants
    // collected under it.
    debug_log("***** marking call frame closures\n");
    for (int i = call_frame_stack_size(&prog->vm.call_stack) - 1; i >= 0; --i) {
        const struct fh_vm_call_frame *f = call_frame_stack_item(&prog->vm.call_stack, i);
        if (f && f->closure)
            MARK_OBJECT(gc, f->closure);
    }

    // mark open upvals
    debug_log("***** marking first open upval\n");
    if (prog->vm.open_upvals)
        MARK_OBJECT(gc, prog->vm.open_upvals);

    // mark pinned values
    debug_log1("***** marking %zu pinned values\n", prog->pinned_objs.length);
    for (size_t i = 0; i < prog->pinned_objs.length; i++) {
        MARK_OBJECT(gc, (union fh_object*)prog->pinned_objs.data[i]);
    }

    debug_log1("***** marking %zu C roots\n", prog->c_roots.length);
    for (size_t i = 0; i < prog->c_roots.length; i++) {
        MARK_OBJECT(gc, prog->c_roots.data[i]);
    }
}

static void mark(struct fh_gc_state *gc, struct fh_program *prog) {
#ifdef FH_GC_DEBUG
    gc_dbg_verify_roots(prog);
#endif
    mark_roots(gc, prog);

    debug_log("***** marking container children\n");
    mark_container_children(gc);
}

void fh_collect_garbage(struct fh_program *prog) {
    if (prog->gc_isPaused) {
        return;
    }

    /* Sweeping a c_obj runs the host's free callback, which is arbitrary C
     * code; if it ever allocates, fh_make_object() can ask for a collection
     * while this one is still walking prog->objects. Re-entering here would
     * sweep a half-marked heap. Refuse instead -- that allocation simply
     * goes to malloc, and the next one collects. */
    if (prog->gc_running) {
        return;
    }
    prog->gc_running = true;

    struct fh_gc_state gc = {
        .container_list = NULL,
    };

    debug_log("== STARTING GC ==================\n");
    mark(&gc, prog);
    sweep(&gc, prog);
    prog->gc_survivor_bytes = prog->gc_live_bytes;
    debug_log("== GC DONE ======================\n");

    prog->gc_running = false;

#ifdef COUNT_MEM_USAGE
    printf("gc used:     %zu\n", gc.used);
    printf("gc released: %zu\n", gc.released);
#endif
}
