/* compiler.c */
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>

#include "compiler.h"
#include "stack.h"
#include "ast.h"
#include "bytecode.h"
#include "program.h"

/* The longest name a "did you mean" suggestion is looked for with, and how
 * many edits away from the name it may be. */
#define SUGGEST_MAX_NAME_LEN 100
#define SUGGEST_MAX_DISTANCE 2

/*
 * The edit distance between s1 and s2, or INT_MAX when either is longer than
 * SUGGEST_MAX_NAME_LEN or there is no memory. It keeps one row, on the heap.
 * Its 101 x 101 matrix on the stack was inlined through compile_var() into
 * compile_expr(), and so was in the frame of every expression being compiled:
 * 40 KB a level of nesting, and a few hundred levels overflowed the stack.
 */
static int levenshtein_distance(const char *s1, const char *s2) {
    const size_t len1 = strlen(s1);
    const size_t len2 = strlen(s2);
    if (len1 > SUGGEST_MAX_NAME_LEN || len2 > SUGGEST_MAX_NAME_LEN)
        return INT_MAX;
    int *row = malloc((len2 + 1) * sizeof(int));
    if (!row)
        return INT_MAX;
    for (size_t j = 0; j <= len2; j++)
        row[j] = (int)j;
    for (size_t i = 1; i <= len1; i++) {
        int diagonal = row[0]; // the distance of s1[..i-1] and s2[..j-1]
        row[0] = (int)i;
        for (size_t j = 1; j <= len2; j++) {
            const int above = row[j];
            const int substitute = diagonal + (s1[i - 1] != s2[j - 1]);
            const int remove = above + 1;
            const int insert = row[j - 1] + 1;
            const int edit = remove < insert ? remove : insert;
            row[j] = substitute < edit ? substitute : edit;
            diagonal = above;
        }
    }
    const int distance = row[len2];
    free(row);
    return distance;
}

#define TMP_VARIABLE     ((fh_symbol_id)-1)
// With 9-bit RK (0..511) and reserved rk==MAX_FUNC_REGS (256),
// constants are rk 257..511 => 255 slots => indices 0..254
#define MAX_FUNC_CONSTS  (512 - (MAX_FUNC_REGS + 1))  /* 255 */
// The constants an RK operand can name are only the first MAX_FUNC_CONSTS.
// The pool itself may hold as many as LDC's 18-bit index reaches; the rest
// are loaded into a register first (rk_from_const()).
#define MAX_FUNC_POOL_CONSTS ((int)GET_INSTR_RU(UINT32_MAX) + 1)

#define RK_IS_REG(i)        ((i) < MAX_FUNC_REGS)
#define RK_IS_CONST(i)      ((i) >= (MAX_FUNC_REGS + 1))
#define RK_CONST_INDEX(i)   ((i) - (MAX_FUNC_REGS + 1))
#define RK_FROM_CONST(k)    ((k) + (MAX_FUNC_REGS + 1))


#define LOAD_REG_OR_CONST(i) (RK_IS_REG(i) ? &reg_base[(i)] : &const_base[RK_CONST_INDEX(i)])
#define LOAD_REG(i) (&reg_base[(i)])
#define LOAD_CONST(i) (&const_base[RK_CONST_INDEX(i)])

static void pop_func_info(struct fh_compiler *c);

static int compile_expr_to_reg(struct fh_compiler *c, struct fh_p_expr *expr, int dest_reg);

static int compile_block(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_block *block,
                         enum compiler_block_type block_type, int loop_start_addr);

static int compile_stmt(struct fh_compiler *c, struct fh_p_stmt *stmt);

static int compile_expr(struct fh_compiler *c, struct fh_p_expr *expr);

static int compile_func(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_func *func,
                        struct fh_func_def *func_def, struct func_info *parent);

static int compile_bin_op(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_bin_op *expr);

static int compile_test_bin_op(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_bin_op *bin_op,
                               bool invert_test);

static int compile_load_lvalue_to_reg(struct fh_compiler *c, struct fh_p_expr *lv, int dst_reg);

static int compile_store_reg_to_lvalue(struct fh_compiler *c, struct fh_p_expr *lv, int src_rk);

static int compile_postfix_incdec_to_reg(struct fh_compiler *c, struct fh_p_expr_postfix *pf, int dest_reg);

static struct fh_p_expr *incr_by_one_target(struct fh_p_expr *incr);

static int match_fused_counter_loop(struct fh_compiler *c, struct fh_src_loc loc,
                                    struct fh_p_expr *test, struct fh_p_expr *incr,
                                    int *var_reg_out, int *limit_rk_out);

static int emit_fused_backedge(struct fh_compiler *c, struct fh_src_loc loc,
                               int var_reg, int limit_rk, int body_start_addr);

static uint8_t hint_of_const(struct fh_value *v) {
    if (!v) return H_UNKNOWN;
    if (v->type == FH_VAL_INTEGER) return H_INT;
    if (v->type == FH_VAL_FLOAT) return H_FLOAT;
    return H_UNKNOWN;
}

static uint8_t hint_of_rk(struct fh_compiler *c, struct func_info *fi, const int rk) {
    if (RK_IS_REG(rk)) {
        const struct reg_info *ri = reg_stack_item(&fi->regs, rk);
        return ri ? ri->hint : H_UNKNOWN;
    }
    // const
    struct fh_value *cv = value_stack_item(&fi->consts, RK_CONST_INDEX(rk));
    return hint_of_const(cv);
}

static void set_reg_hint(struct func_info *fi, const int reg, const uint8_t h) {
    struct reg_info *ri = reg_stack_item(&fi->regs, reg);
    if (ri) ri->hint = h;
}

static bool is_numeric_hint(uint8_t h) {
    return h == H_INT || h == H_FLOAT;
}

static uint8_t numeric_result_hint(uint8_t hl, uint8_t hr) {
    // If either is float -> float
    if (hl == H_FLOAT || hr == H_FLOAT) return H_FLOAT;
    // If both int -> int
    if (hl == H_INT && hr == H_INT) return H_INT;
    // Otherwise unknown (mixed/unknown)
    return H_UNKNOWN;
}

static bool hint_is_known(const uint8_t h) {
    return h == H_INT || h == H_FLOAT;
}

/* True when rk is a constant float: a literal, so certainly not an integer.
 * A register's hint is not proof of its type (it comes from the last
 * assignment in the source text, not from every path that reaches here), so
 * a compile-time type error may only rest on a constant. */
static bool rk_is_float_const(struct func_info *fi, const int rk) {
    if (!RK_IS_CONST(rk))
        return false;
    const struct fh_value *v = value_stack_item(&fi->consts, RK_CONST_INDEX(rk));
    return v && v->type == FH_VAL_FLOAT;
}

static int require_int_operands_if_known(struct fh_compiler *c, struct fh_src_loc loc,
                                         const char *op_name, struct func_info *fi,
                                         const int left_rk, const int right_rk) {
    // A float constant on either side is an error now; anything else is
    // checked by the VM when it runs.
    if (rk_is_float_const(fi, left_rk) || rk_is_float_const(fi, right_rk)) {
        return fh_compiler_error(c, loc, "'%s' expects integers", op_name);
    }
    return 0;
}

void fh_init_compiler(struct fh_compiler *c, struct fh_program *prog) {
    c->prog = prog;
    c->ast = NULL;
    func_info_stack_init(&c->funcs);
}

static void reset_compiler(struct fh_compiler *c) {
    c->ast = NULL;
    while (func_info_stack_size(&c->funcs) > 0)
        pop_func_info(c);
}

void fh_destroy_compiler(struct fh_compiler *c) {
    if (!c) {
        return;
    }
    reset_compiler(c);
    func_info_stack_free(&c->funcs);
}

static struct func_info *new_func_info(struct fh_compiler *c, struct fh_src_loc loc,
                                       struct func_info *parent) {
    struct func_info *fi = malloc(sizeof(struct func_info));
    if (!fi)
        return NULL;
    if (!func_info_stack_push(&c->funcs, &fi)) {
        free(fi);
        return NULL;
    }

    fi->parent = parent;
    fi->num_regs = 0;
    code_stack_init(&fi->code);
    value_stack_init(&fi->consts);
    upval_def_stack_init(&fi->upvals);
    reg_stack_init(&fi->regs);
    int_stack_init(&fi->break_addrs);
    int_stack_init(&fi->continue_addrs);
    block_info_stack_init(&fi->blocks);
    fi->last_instr_src_loc = loc;
    fh_init_buffer(&fi->code_src_loc);
    return fi;
}

static void pop_func_info(struct fh_compiler *c) {
    struct func_info *fi;
    if (func_info_stack_pop(&c->funcs, &fi) < 0)
        return;
    reg_stack_free(&fi->regs);
    int_stack_free(&fi->break_addrs);
    int_stack_free(&fi->continue_addrs);
    code_stack_free(&fi->code);
    value_stack_free(&fi->consts);
    upval_def_stack_free(&fi->upvals);
    block_info_stack_free(&fi->blocks);
    fh_destroy_buffer(&fi->code_src_loc);
    free(fi);
}

static struct func_info *get_cur_func_info(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info **top = func_info_stack_top(&c->funcs);
    if (!top) {
        fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: no current function");
        return NULL;
    }
    return *top;
}

static struct block_info *new_block_info(struct func_info *fi) {
    struct block_info *bi = block_info_stack_push(&fi->blocks, NULL);
    if (!bi)
        return NULL;

    bi->type = COMP_BLOCK_PLAIN;
    bi->start_addr = -1;
    bi->parent_num_regs = 0;

    return block_info_stack_top(&fi->blocks);
}

/*
 * The body block of the innermost loop around the current statement, whatever
 * kind of loop it is (while bodies are COMP_BLOCK_WHILE, for and repeat bodies
 * COMP_BLOCK_FOR). NULL outside a loop.
 */
static struct block_info *get_cur_loop_block_info(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return NULL;
    for (int i = block_info_stack_size(&fi->blocks) - 1; i >= 0; i--) {
        struct block_info *bi = block_info_stack_item(&fi->blocks, i);
        if (!bi)
            return NULL;
        if (bi->type == COMP_BLOCK_WHILE || bi->type == COMP_BLOCK_FOR)
            return bi;
    }
    return NULL;
}

static int get_cur_pc(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    return code_stack_size(&fi->code);
}

static const char *get_ast_symbol_name(struct fh_compiler *c, fh_symbol_id sym) {
    const char *name = fh_get_ast_symbol(c->ast, sym);
    if (!name)
        name = "<INTERNAL COMPILER ERROR: UNKNOWN VARIABLE>";
    return name;
}

int fh_compiler_error(struct fh_compiler *c, struct fh_src_loc loc, char *fmt, ...) {
    char str[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(str, sizeof(str), fmt, ap);
    va_end(ap);

    fh_set_error(c->prog, "%s:%d:%d: %s", fh_get_ast_file_name(c->ast, loc.file_id), loc.line, loc.col, str);
    return -1;
}

static struct fh_func_def *new_func_def(struct fh_compiler *c, struct fh_src_loc loc, const char *name, int n_params) {
    struct fh_func_def *func_def = fh_make_func_def(c->prog, true);
    if (!func_def)
        return NULL;
    func_def->name = NULL;
    func_def->n_params = n_params;
    func_def->n_regs = 0;
    func_def->code = NULL;
    func_def->code_size = 0;
    func_def->consts = NULL;
    func_def->n_consts = 0;
    func_def->upvals = NULL;
    func_def->n_upvals = 0;
    func_def->code_src_loc = NULL;
    func_def->code_src_loc_size = 0;
    func_def->code_creation_loc = loc;
    func_def->doc_string = NULL;
    if (name) {
        func_def->name = fh_make_string(c->prog, true, name);
        if (!func_def->name)
            return NULL;
    }
    return func_def;
}

static int add_instr(struct fh_compiler *c, struct fh_src_loc loc, uint32_t instr) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    if (!code_stack_push(&fi->code, &instr))
        return fh_compiler_error(c, loc, "out of memory for bytecode");

    if (fh_encode_src_loc_change(&fi->code_src_loc, &fi->last_instr_src_loc, &loc) < 0)
        return fh_compiler_error(c, loc, "out of memory for bytecode source location");
    fi->last_instr_src_loc = loc;
    return 0;
}

static int set_jmp_target(struct fh_compiler *c, struct fh_src_loc loc, int instr_addr, int target_addr) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    const int diff = target_addr - instr_addr - 1;
    if (diff < -(1 << 17) || diff > (1 << 17))
        return fh_compiler_error(c, loc, "too far to jump (%u to %u)", instr_addr, target_addr);
    int cur_pc = get_cur_pc(c, loc);
    if (target_addr > cur_pc)
        return fh_compiler_error(c, loc, "invalid jump target location (%d)", target_addr);

    //printf("diff = %u - %u - 1 = %ld\n", target_addr, instr_addr, diff);

    uint32_t *p_instr = code_stack_item(&fi->code, instr_addr);
    if (!p_instr)
        return fh_compiler_error(c, loc, "invalid instruction location (%d)", instr_addr);
    *p_instr &= ~INSTR_RS_MASK;
    *p_instr |= PLACE_INSTR_RS(diff);
    return 0;
}

static struct fh_value *add_const(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return NULL;

    if (value_stack_size(&fi->consts) >= MAX_FUNC_POOL_CONSTS) {
        fh_compiler_error(c, loc, "too many constants in function (more than %d)",
                          MAX_FUNC_POOL_CONSTS);
        return NULL;
    }

    struct fh_value *val = value_stack_push(&fi->consts, NULL);
    if (!val) {
        fh_compiler_error(c, loc, "out of memory");
        return NULL;
    }
    return val;
}

static int add_const_null(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = 0;
    stack_foreach(struct fh_value, *, c, &fi->consts) {
        if (c->type == FH_VAL_NULL)
            return k;
        k++;
    }

    k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    val->type = FH_VAL_NULL;
    return k;
}

static int add_const_bool(struct fh_compiler *c, struct fh_src_loc loc, bool b) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = 0;
    stack_foreach(struct fh_value, *, c, &fi->consts) {
        if (c->type == FH_VAL_BOOL && c->data.b == b)
            return k;
        k++;
    }

    k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    val->type = FH_VAL_BOOL;
    val->data.b = b;
    return k;
}

static int add_const_number(struct fh_compiler *c, struct fh_src_loc loc, double num) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = 0;
    stack_foreach(struct fh_value, *, c, &fi->consts) {
        if (c->type == FH_VAL_FLOAT && c->data.num == num)
            return k;
        k++;
    }

    k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    val->type = FH_VAL_FLOAT;
    val->data.num = num;
    return k;
}

static int add_const_integer(struct fh_compiler *c, struct fh_src_loc loc, int64_t i) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = 0;
    stack_foreach(struct fh_value, *, c, &fi->consts) {
        if (c->type == FH_VAL_INTEGER && c->data.i == i)
            return k;
        k++;
    }

    k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    val->type = FH_VAL_INTEGER;
    val->data.i = i;
    return k;
}

static int add_const_string_cstr(struct fh_compiler *c, struct fh_src_loc loc, const char *str) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = 0;
    stack_foreach(struct fh_value, *, c, &fi->consts) {
        if (c->type == FH_VAL_STRING && strcmp(fh_get_string(c), str) == 0)
            return k;
        k++;
    }

    k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    struct fh_string *str_obj = fh_make_string(c->prog, true, str);
    if (!str_obj) {
        value_stack_pop(&fi->consts, NULL);
        return -1;
    }
    val->type = FH_VAL_STRING;
    val->data.obj = str_obj;
    return k;
}

static int add_const_string(struct fh_compiler *c, struct fh_src_loc loc, fh_string_id str_id) {
    const char *str = fh_get_ast_string(c->ast, str_id);
    return add_const_string_cstr(c, loc, str);
}

static int add_const_global_func(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id func) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    const char *name = fh_get_ast_symbol(c->ast, func);

    // closure
    struct fh_closure *closure = fh_get_global_func_by_name(c->prog, name);
    if (closure) {
        int k = 0;
        stack_foreach(struct fh_value, *, c, &fi->consts) {
            if (c->type == FH_VAL_CLOSURE && c->data.obj == closure)
                return k;
            k++;
        }

        k = value_stack_size(&fi->consts);
        struct fh_value *val = add_const(c, loc);
        if (!val)
            return -1;
        val->type = FH_VAL_CLOSURE;
        val->data.obj = closure;
        return k;
    }

    // C function
    fh_c_func c_func = fh_get_c_func_by_name(c->prog, name);
    if (c_func) {
        int k = 0;
        stack_foreach(struct fh_value, *, c, &fi->consts) {
            if (c->type == FH_VAL_C_FUNC && c->data.c_func == c_func)
                return k;
            k++;
        }
        k = value_stack_size(&fi->consts);
        struct fh_value *val = add_const(c, loc);
        if (!val)
            return -1;
        val->type = FH_VAL_C_FUNC;
        val->data.c_func = c_func;
        return k;
    }

    return fh_compiler_error(c, loc, "undefined function '%s'", get_ast_symbol_name(c, func));
}

static int add_const_func_def(struct fh_compiler *c, struct fh_src_loc loc, struct fh_func_def *func_def) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    int k = value_stack_size(&fi->consts);
    struct fh_value *val = add_const(c, loc);
    if (!val)
        return -1;
    val->type = FH_VAL_FUNC_DEF;
    val->data.obj = func_def;
    return k;
}

static int add_upval(struct fh_compiler *c, struct fh_src_loc loc, struct func_info *fi, enum fh_upval_def_type type,
                     int num) {
    int upval = 0;
    stack_foreach(struct fh_upval_def, *, uv, &fi->upvals) {
        if (uv->type == type && num == uv->num)
            return upval;
        upval++;
    }

    upval = upval_def_stack_size(&fi->upvals);
    struct fh_upval_def *uv = upval_def_stack_push(&fi->upvals, NULL);
    if (!uv) {
        fh_compiler_error(c, loc, "out of memory");
        return -1;
    }
    uv->type = type;
    uv->num = num;
    return upval;
}

static int alloc_reg(struct fh_compiler *c, const struct fh_src_loc loc, const fh_symbol_id var) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    int new_reg = -1;
    int i = 0;
    stack_foreach(struct reg_info, *, ri, &fi->regs) {
        if (!ri->alloc) {
            new_reg = i;
            break;
        }
        i++;
    }

    if (new_reg < 0) {
        new_reg = reg_stack_size(&fi->regs);
        if (new_reg >= MAX_FUNC_REGS)
            return fh_compiler_error(c, loc, "too many registers used");
        if (!reg_stack_push(&fi->regs, NULL))
            return fh_compiler_error(c, loc, "out of memory");
    }

    struct reg_info *ri = reg_stack_item(&fi->regs, new_reg);
    ri->var = var;
    ri->alloc = true;
    ri->used_by_inner_func = false;
    ri->hint = H_UNKNOWN;

    if (fi->num_regs <= new_reg)
        fi->num_regs = new_reg + 1;
    return new_reg;
}

static void free_reg(struct fh_compiler *c, struct fh_src_loc loc, int reg) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi) {
        fprintf(stderr, "%s\n", fh_get_error(c->prog));
        return;
    }

    struct reg_info *ri = reg_stack_item(&fi->regs, reg);
    if (!ri) {
        fprintf(stderr, "INTERNAL COMPILER ERROR: freeing invalid register (%d)\n", reg);
        return;
    }

    ri->alloc = false;
}

static int alloc_n_regs(struct fh_compiler *c, struct fh_src_loc loc, int n) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    int last_alloc = -1;
    for (int i = reg_stack_size(&fi->regs) - 1; i >= 0; i--) {
        const struct reg_info *ri = reg_stack_item(&fi->regs, i);
        if (ri->alloc) {
            last_alloc = i;
            break;
        }
    }

    const int first_reg = last_alloc + 1;
    if (first_reg + n > MAX_FUNC_REGS)
        return fh_compiler_error(c, loc, "too many registers used");
    for (int i = 0; i < n; i++) {
        const int reg = first_reg + i;
        if (reg_stack_size(&fi->regs) <= reg) {
            if (!reg_stack_push(&fi->regs, NULL))
                return fh_compiler_error(c, loc, "out of memory");
        }
        struct reg_info *ri = reg_stack_item(&fi->regs, reg);
        ri->var = TMP_VARIABLE;
        ri->alloc = true;
        ri->used_by_inner_func = false;
        ri->hint = H_UNKNOWN;
    }

    if (fi->num_regs <= first_reg + n - 1)
        fi->num_regs = first_reg + n;
    return first_reg;
}

static void free_tmp_regs(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return;

    stack_foreach(struct reg_info, *, ri, &fi->regs) {
        if (ri->alloc && ri->var == TMP_VARIABLE)
            ri->alloc = false;
    }
}

static void free_var_regs(struct fh_compiler *c, struct fh_src_loc loc, int first_var_reg) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return;

    for (int i = reg_stack_size(&fi->regs) - 1; i >= first_var_reg; i--) {
        struct reg_info *ri = reg_stack_item(&fi->regs, i);
        if (ri->alloc && ri->var != TMP_VARIABLE)
            ri->alloc = false;
    }
}

static int set_reg_var(struct fh_compiler *c, struct fh_src_loc loc, int reg, fh_symbol_id var) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    struct reg_info *ri = reg_stack_item(&fi->regs, reg);
    if (!ri)
        return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: unknown register %d", reg);
    ri->var = var;
    return 0;
}

static int get_func_var_reg(struct func_info *fi, fh_symbol_id var) {
    for (int i = reg_stack_size(&fi->regs) - 1; i >= 0; i--) {
        struct reg_info *ri = reg_stack_item(&fi->regs, i);
        if (ri->alloc && ri->var == var)
            return i;
    }
    return -1;
}

static int get_var_reg(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id var) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    return get_func_var_reg(fi, var);
}

static int add_func_var_upval(struct fh_compiler *c, struct fh_src_loc loc, struct func_info *fi, fh_symbol_id var,
                              int *ret_upval) {
    if (!fi->parent) {
        *ret_upval = -1;
        return 0;
    }

    const int reg = get_func_var_reg(fi->parent, var);
    if (reg >= 0) {
        struct reg_info *ri = reg_stack_item(&fi->parent->regs, reg);
        ri->used_by_inner_func = true;

        int upval = add_upval(c, loc, fi, FH_UPVAL_TYPE_REG, reg);
        if (upval < 0)
            return -1;
        *ret_upval = upval;
        return 0;
    }

    if (add_func_var_upval(c, loc, fi->parent, var, ret_upval) < 0)
        return -1;
    if (*ret_upval < 0)
        return 0;
    int upval = add_upval(c, loc, fi, FH_UPVAL_TYPE_UPVAL, *ret_upval);
    if (upval < 0)
        return -1;
    *ret_upval = upval;
    return 0;
}

static int add_var_upval(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id var, int *ret_upval) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    return add_func_var_upval(c, loc, fi, var, ret_upval);
}

static int get_top_var_reg(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    for (int i = reg_stack_size(&fi->regs) - 1; i >= 0; i--) {
        const struct reg_info *ri = reg_stack_item(&fi->regs, i);
        if (ri->alloc && ri->var != TMP_VARIABLE)
            return i;
    }
    return -1;
}

/*
 * The RA operand of a JMP that has to close the upvalues of the variables in
 * registers >= first_var_reg: 0 when none of them is captured by an inner
 * function, otherwise 1 + the lowest captured register. The VM closes every
 * open upvalue at or above that register (see op_JMP).
 *
 * It is an address and not a count on purpose. Whether an upvalue is open
 * depends on whether the closure was actually created at run time
 * (`if (x) { f = fn() { return k; }; }`), which the compiler cannot know; a
 * count would close some other, still live variable's upvalue in its place.
 */
static int get_close_upvals_operand(struct fh_compiler *c, struct fh_src_loc loc,
                                    int first_var_reg) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    if (first_var_reg < 0)
        first_var_reg = 0;
    for (int i = first_var_reg; i < reg_stack_size(&fi->regs); i++) {
        const struct reg_info *ri = reg_stack_item(&fi->regs, i);
        if (ri->alloc && ri->used_by_inner_func) {
            if (ri->var == TMP_VARIABLE)
                return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: tmp reg used by inner function");
            if (i + 1 >= MAX_FUNC_REGS) // RA (8 bits) must hold 1 + the register
                return fh_compiler_error(c, loc, "too many registers used");
            return i + 1;
        }
    }
    return 0;
}

/*
 * The RK operand for constant `k`. An RK field has 9 bits, so it can name
 * only the first MAX_FUNC_CONSTS constants; a constant past those is loaded
 * into a temporary register with LDC (18-bit index) and that register is the
 * operand. Programs with fewer constants compile exactly as before.
 */
static int rk_from_const(struct fh_compiler *c, struct fh_src_loc loc, const int k) {
    if (k < 0)
        return -1;
    if (k < MAX_FUNC_CONSTS)
        return RK_FROM_CONST(k);
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    const int reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (reg < 0)
        return -1;
    if (add_instr(c, loc, MAKE_INSTR_AU(OPC_LDC, reg, (uint32_t)k)) < 0)
        return -1;
    set_reg_hint(fi, reg, hint_of_const(value_stack_item(&fi->consts, k)));
    return reg;
}

/* The name of a local variable of the current function that var is probably
 * a misspelling of, or NULL. */
static const char *suggest_var(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id var) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return NULL;
    const char *var_name = get_ast_symbol_name(c, var);
    const char *suggestion = NULL;
    int min_distance = SUGGEST_MAX_DISTANCE + 1;
    for (int i = 0; i < reg_stack_size(&fi->regs); i++) {
        const struct reg_info *ri = reg_stack_item(&fi->regs, i);
        const char *candidate = ri->var != TMP_VARIABLE ? get_ast_symbol_name(c, ri->var) : NULL;
        const int dist = candidate ? levenshtein_distance(var_name, candidate) : INT_MAX;
        if (dist < min_distance) {
            min_distance = dist;
            suggestion = candidate;
        }
    }
    return suggestion;
}

static int compile_unknown_var(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id var) {
    const char *var_name = get_ast_symbol_name(c, var);
    const char *suggestion = suggest_var(c, loc, var);
    if (suggestion)
        return fh_compiler_error(c, loc, "unknown variable or function '%s'. Did you mean '%s'?",
                                 var_name, suggestion);
    return fh_compiler_error(c, loc, "unknown variable or function '%s'", var_name);
}

static int compile_global_var(struct fh_compiler *c, struct fh_src_loc loc, const char *name) {
    // Add variable name as string constant
    const int k = add_const_string_cstr(c, loc, name);
    if (k < 0)
        return -1;

    // Allocate register and generate GETGLOBAL instruction
    const int reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (reg < 0)
        return -1;
    const int name_rk = rk_from_const(c, loc, k);
    if (name_rk < 0)
        return -1;
    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_GETGLOBAL, reg, name_rk)) < 0)
        return -1;
    return reg;
}

static int compile_var(struct fh_compiler *c, struct fh_src_loc loc, fh_symbol_id var) {
    // local variable
    const int reg = get_var_reg(c, loc, var);
    if (reg >= 0)
        return reg;

    // parent function variable
    int upval;
    if (add_var_upval(c, loc, var, &upval) < 0)
        return -1;
    if (upval >= 0) {
        const int reg = alloc_reg(c, loc, TMP_VARIABLE);
        if (reg < 0)
            return -1;
        if (add_instr(c, loc, MAKE_INSTR_AB(OPC_GETUPVAL, reg, upval)) < 0)
            return -1;
        return reg;
    }

    // global variable
    const char *name = get_ast_symbol_name(c, var);
    if (fh_get_global_var(c->prog, name))
        return compile_global_var(c, loc, name);

    // global function. Out of memory for its constant, it was reported an
    // unknown variable.
    if (fh_get_global_func_by_name(c->prog, name) || fh_get_c_func_by_name(c->prog, name))
        return rk_from_const(c, loc, add_const_global_func(c, loc, var));

    return compile_unknown_var(c, loc, var);
}

static bool is_test_bin_op(struct fh_p_expr_bin_op *expr) {
    switch (expr->op) {
        case '>':
        case '<':
        case AST_OP_GE:
        case AST_OP_LE:
        case AST_OP_EQ:
        case AST_OP_NEQ:
            return true;

        default:
            return false;
    }
}

static int compile_postfix_incdec_discard(struct fh_compiler *c, struct fh_p_expr_postfix *pf) {
    struct fh_p_expr *arg = pf->arg;
    const struct fh_src_loc loc = arg->loc;

    if (arg->type != EXPR_VAR && arg->type != EXPR_INDEX)
        return fh_compiler_error(c, loc, "postfix ++/-- expects a variable or index");

    // FAST PATH: local var in reg => just INC/DEC in place
    if (arg->type == EXPR_VAR) {
        const int var_reg = get_var_reg(c, loc, arg->data.var);
        if (var_reg >= 0) {
            const enum fh_bc_opcode incdec = (pf->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;

            if (add_instr(c, loc, MAKE_INSTR_AB(incdec, var_reg, var_reg)) < 0)
                return -1;

            struct func_info *fi = get_cur_func_info(c, loc);
            const uint8_t hv = hint_of_rk(c, fi, var_reg);
            set_reg_hint(fi, var_reg, hv);

            return 0;
        }
    }

    // GENERIC PATH (index / upval / anything else): load -> inc/dec -> store back
    const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
    if (tmp < 0) return -1;

    if (compile_load_lvalue_to_reg(c, arg, tmp) < 0) return -1;

    const enum fh_bc_opcode incdec = (pf->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;
    if (add_instr(c, loc, MAKE_INSTR_AB(incdec, tmp, tmp)) < 0) return -1;

    // update hint for tmp (numeric stays numeric)
    struct func_info *fi2 = get_cur_func_info(c, loc);
    const uint8_t ht_before = hint_of_rk(c, fi2, tmp);
    const uint8_t ht_after = (ht_before == H_FLOAT) ? H_FLOAT : (ht_before == H_INT) ? H_INT : H_UNKNOWN;
    set_reg_hint(fi2, tmp, ht_after);

    if (compile_store_reg_to_lvalue(c, arg, tmp) < 0) return -1;

    return 0;
}

static int compile_postfix_incdec_to_reg(struct fh_compiler *c, struct fh_p_expr_postfix *pf, int dest_reg) {
    struct fh_p_expr *arg = pf->arg;
    const struct fh_src_loc loc = arg->loc;

    if (arg->type != EXPR_VAR && arg->type != EXPR_INDEX)
        return fh_compiler_error(c, loc, "postfix ++/-- expects a variable or index");

    /*
     * FAST PATH: local variable in a register.
     *
     * postfix semantics:
     *   dest = old
     *   var  = var +/- 1
     *
     * This avoids tmp + load/store for the common case `x++` where `x` is local.
     */
    if (arg->type == EXPR_VAR) {
        const int var_reg = get_var_reg(c, loc, arg->data.var);
        if (var_reg >= 0) {
            const enum fh_bc_opcode incdec = (pf->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;

            // If dest_reg == var_reg, we can't return OLD and also mutate in-place without a tmp.
            // Fall back to generic path.
            if (dest_reg != var_reg) {
                // dest = old
                if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, var_reg)) < 0)
                    return -1;

                // var = var +/- 1
                if (add_instr(c, loc, MAKE_INSTR_AB(incdec, var_reg, var_reg)) < 0)
                    return -1;

                // hints: dest has old hint, var stays numeric hint
                struct func_info *fi = get_cur_func_info(c, loc);
                const uint8_t hv = hint_of_rk(c, fi, var_reg);
                set_reg_hint(fi, dest_reg, hv);
                set_reg_hint(fi, var_reg, hv);

                return dest_reg;
            }
        }
    }

    /*
     * GENERIC PATH: works for indexes + upvals + anything not a local var reg.
     */
    const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
    if (tmp < 0) return -1;

    // tmp = old
    if (compile_load_lvalue_to_reg(c, arg, tmp) < 0) return -1;

    // result = old
    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, tmp)) < 0) return -1;

    // tmp = old +/- 1
    // NOTE: keep your existing op check to match your AST encoding.
    const enum fh_bc_opcode opc = (pf->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;
    if (add_instr(c, loc, MAKE_INSTR_AB(opc, tmp, tmp)) < 0) return -1;

    // store back
    if (compile_store_reg_to_lvalue(c, arg, tmp) < 0) return -1;

    return dest_reg;
}

static int compile_load_lvalue_to_reg(struct fh_compiler *c, struct fh_p_expr *lv, int dst_reg) {
    const struct fh_src_loc loc = lv->loc;

    if (lv->type == EXPR_VAR) {
        // local?
        const int r = get_var_reg(c, loc, lv->data.var);
        if (r >= 0) {
            return add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dst_reg, r));
        }

        // upval?
        int upval;
        if (add_var_upval(c, loc, lv->data.var, &upval) < 0) return -1;
        if (upval >= 0) {
            return add_instr(c, loc, MAKE_INSTR_AB(OPC_GETUPVAL, dst_reg, upval));
        }

        return fh_compiler_error(c, loc, "undeclared variable: '%s'", fh_get_ast_symbol(c->ast, lv->data.var));
    }

    if (lv->type == EXPR_INDEX) {
        int container_rk = compile_expr(c, lv->data.index.container);
        if (container_rk < 0) return -1;

        if (RK_IS_CONST(container_rk)) {
            const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
            if (tmp < 0) return -1;
            if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, tmp, container_rk)) < 0) return -1;
            container_rk = tmp;
        }

        const int index_rk = compile_expr(c, lv->data.index.index);
        if (index_rk < 0) return -1;

        return add_instr(c, loc, MAKE_INSTR_ABC(OPC_GETEL, dst_reg, container_rk, index_rk));
    }

    return fh_compiler_error(c, loc, "invalid lvalue");
}

static int compile_store_reg_to_lvalue(struct fh_compiler *c, struct fh_p_expr *lv, int src_rk) {
    const struct fh_src_loc loc = lv->loc;

    if (lv->type == EXPR_VAR) {
        // local?
        const int r = get_var_reg(c, loc, lv->data.var);
        if (r >= 0) {
            return add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, r, src_rk));
        }

        // upval?
        int upval;
        if (add_var_upval(c, loc, lv->data.var, &upval) < 0) return -1;
        if (upval >= 0) {
            return add_instr(c, loc, MAKE_INSTR_AB(OPC_SETUPVAL, upval, src_rk));
        }

        // global variable?
        const char *gvar_name2 = fh_get_ast_symbol(c->ast, lv->data.var);
        if (fh_get_global_var(c->prog, gvar_name2)) {
            // Add variable name as string constant
            const int k = add_const_string_cstr(c, loc, gvar_name2);
            if (k < 0) return -1;

            // Generate SETGLOBAL instruction (RA unused, RB=name, RC=value)
            const int name_rk = rk_from_const(c, loc, k);
            if (name_rk < 0)
                return -1;
            return add_instr(c, loc, MAKE_INSTR_ABC(OPC_SETGLOBAL, 0, name_rk, src_rk));
        }

        return fh_compiler_error(c, loc, "undeclared variable: '%s'", fh_get_ast_symbol(c->ast, lv->data.var));
    }

    if (lv->type == EXPR_INDEX) {
        int container_rk = compile_expr(c, lv->data.index.container);
        if (container_rk < 0) return -1;

        if (RK_IS_CONST(container_rk)) {
            const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
            if (tmp < 0) return -1;
            if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, tmp, container_rk)) < 0) return -1;
            container_rk = tmp;
        }

        const int index_rk = compile_expr(c, lv->data.index.index);
        if (index_rk < 0) return -1;

        // SETEL A=container, B=index, C=value
        return add_instr(c, loc, MAKE_INSTR_ABC(OPC_SETEL, container_rk, index_rk, src_rk));
    }

    return fh_compiler_error(c, loc, "invalid lvalue");
}


// Helper: Check if expression is a compile-time constant
static bool is_const_expr(struct fh_p_expr *expr) {
    return (expr->type == EXPR_INTEGER || expr->type == EXPR_FLOAT ||
            expr->type == EXPR_BOOL || expr->type == EXPR_NULL);
}

// Helper: Fold constant binary operations at compile time
static int try_fold_const_bin_op(struct fh_compiler *c, struct fh_src_loc loc,
                                  struct fh_p_expr_bin_op *expr, int dest_reg) {
    // Only fold if both operands are compile-time constants
    if (!is_const_expr(expr->left) || !is_const_expr(expr->right))
        return -1;

    // Only fold arithmetic and comparison operations
    const uint32_t op = expr->op;
    if (op != '+' && op != '-' && op != '*' && op != '/' && op != '%' &&
        op != AST_OP_LT && op != AST_OP_GT && op != AST_OP_LE && op != AST_OP_GE &&
        op != AST_OP_EQ && op != AST_OP_NEQ)
        return -1;

    // Get constant values
    int64_t left_int = 0, right_int = 0;
    double left_float = 0.0, right_float = 0.0;
    bool left_is_int = false, right_is_int = false;

    if (expr->left->type == EXPR_INTEGER) {
        left_int = expr->left->data.i;
        left_is_int = true;
    } else if (expr->left->type == EXPR_FLOAT) {
        left_float = expr->left->data.num;
    } else {
        return -1;  // Can't fold non-numeric constants
    }

    if (expr->right->type == EXPR_INTEGER) {
        right_int = expr->right->data.i;
        right_is_int = true;
    } else if (expr->right->type == EXPR_FLOAT) {
        right_float = expr->right->data.num;
    } else {
        return -1;
    }

    // Perform constant folding based on operation
    int result_k = -1;

    // '/' always produces a float, so int/int division is folded through the
    // floating-point path below rather than truncating here.
    if (left_is_int && right_is_int && op != '/') {
        // Integer operation
        int64_t result;
        switch (op) {
            case '+': result = left_int + right_int; break;
            case '-': result = left_int - right_int; break;
            case '*': result = left_int * right_int; break;
            case '%':
                if (right_int == 0) return -1;  // Don't fold modulo by zero
                result = left_int % right_int;
                break;
            case AST_OP_LT: result = (left_int < right_int); break;
            case AST_OP_GT: result = (left_int > right_int); break;
            case AST_OP_LE: result = (left_int <= right_int); break;
            case AST_OP_GE: result = (left_int >= right_int); break;
            case AST_OP_EQ: result = (left_int == right_int); break;
            case AST_OP_NEQ: result = (left_int != right_int); break;
            default: return -1;
        }

        // For comparisons, emit boolean constant
        if (op == AST_OP_LT || op == AST_OP_GT || op == AST_OP_LE || op == AST_OP_GE ||
            op == AST_OP_EQ || op == AST_OP_NEQ) {
            result_k = add_const_bool(c, loc, result != 0);
        } else {
            result_k = add_const_integer(c, loc, result);
        }
    } else {
        // Float operation (or mixed int/float)
        double left_val = left_is_int ? (double)left_int : left_float;
        double right_val = right_is_int ? (double)right_int : right_float;
        double result;

        switch (op) {
            case '+': result = left_val + right_val; break;
            case '-': result = left_val - right_val; break;
            case '*': result = left_val * right_val; break;
            case '/':
                if (right_val == 0.0) return -1;
                result = left_val / right_val;
                break;
            case '%':
                if (right_val == 0.0) return -1;
                result = fmod(left_val, right_val);
                break;
            case AST_OP_LT: result = (left_val < right_val); break;
            case AST_OP_GT: result = (left_val > right_val); break;
            case AST_OP_LE: result = (left_val <= right_val); break;
            case AST_OP_GE: result = (left_val >= right_val); break;
            case AST_OP_EQ: result = (left_val == right_val); break;
            case AST_OP_NEQ: result = (left_val != right_val); break;
            default: return -1;
        }

        // For comparisons, emit boolean constant
        if (op == AST_OP_LT || op == AST_OP_GT || op == AST_OP_LE || op == AST_OP_GE ||
            op == AST_OP_EQ || op == AST_OP_NEQ) {
            result_k = add_const_bool(c, loc, result != 0.0);
        } else {
            result_k = add_const_number(c, loc, result);
        }
    }

    if (result_k < 0)
        return -1;

    // Emit LDC instruction to load the constant
    if (add_instr(c, loc, MAKE_INSTR_AU(OPC_LDC, dest_reg, (uint32_t)result_k)) < 0)
        return -1;

    return dest_reg;
}

static int compile_bin_op_to_reg(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_bin_op *expr,
                                 int dest_reg) {
    // Try constant folding first
    if (try_fold_const_bin_op(c, loc, expr, dest_reg) >= 0)
        return dest_reg;

    if (expr->op == '=') {
        const int reg = compile_bin_op(c, loc, expr);
        if (reg < 0 || add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, reg)) < 0)
            return -1;
        return dest_reg;
    }

    if (is_test_bin_op(expr)) {
        int k_true = add_const_bool(c, loc, true);
        int k_false = add_const_bool(c, loc, false);
        if (k_true < 0 || k_false < 0)
            return -1;
        // LDC takes any constant index; MOV only the first MAX_FUNC_CONSTS
        const uint32_t ld_true = k_true < MAX_FUNC_CONSTS
                                     ? MAKE_INSTR_AB(OPC_MOV, dest_reg, RK_FROM_CONST(k_true))
                                     : MAKE_INSTR_AU(OPC_LDC, dest_reg, (uint32_t)k_true);
        const uint32_t ld_false = k_false < MAX_FUNC_CONSTS
                                      ? MAKE_INSTR_AB(OPC_MOV, dest_reg, RK_FROM_CONST(k_false))
                                      : MAKE_INSTR_AU(OPC_LDC, dest_reg, (uint32_t)k_false);
        if (add_instr(c, loc, ld_true) < 0)
            return -1;
        if (compile_test_bin_op(c, loc, expr, false) < 0)
            return -1;
        if (add_instr(c, loc, ld_false) < 0)
            return -1;
        return dest_reg;
    }

    if (expr->op == AST_OP_AND || expr->op == AST_OP_OR) {
        if (compile_expr_to_reg(c, expr->left, dest_reg) < 0)
            return -1;
        if (add_instr(c, loc, MAKE_INSTR_AB(OPC_TEST, expr->op == AST_OP_OR, dest_reg)) < 0)
            return -1;
        const int jmp_addr = get_cur_pc(c, loc);
        if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
            return -1;
        if (compile_expr_to_reg(c, expr->right, dest_reg) < 0)
            return -1;
        if (set_jmp_target(c, loc, jmp_addr, get_cur_pc(c, loc)) < 0)
            return -1;
        return dest_reg;
    }

    const int left_rk = compile_expr(c, expr->left);
    if (left_rk < 0) {
        return -1;
    }

    const int right_rk = compile_expr(c, expr->right);
    if (right_rk < 0)
        return -1;

    struct func_info *fi = get_cur_func_info(c, loc);
    const uint8_t hl = hint_of_rk(c, fi, left_rk);
    const uint8_t hr = hint_of_rk(c, fi, right_rk);

    enum fh_bc_opcode opc;
    switch (expr->op) {
        case '+': {
            if (hl == H_INT && hr == H_INT) {
                opc = OPC_ADDI;
                set_reg_hint(fi, dest_reg, H_INT);
            } else if (hl == H_FLOAT && hr == H_FLOAT) {
                opc = OPC_ADDF;
                set_reg_hint(fi, dest_reg, H_FLOAT);
            } else {
                opc = OPC_ADD;
                // mixed/unknown => could be float at runtime, could be int
                // safest: unknown (or float if you want "float dominates")
                set_reg_hint(fi, dest_reg, numeric_result_hint(hl, hr));
            }
            break;
        }

        case '-':
            opc = OPC_SUB;
            set_reg_hint(fi, dest_reg, numeric_result_hint(hl, hr));
            break;

        case '*':
            opc = OPC_MUL;
            set_reg_hint(fi, dest_reg, numeric_result_hint(hl, hr));
            break;

        case '/':
            if (hl == H_INT && hr == H_INT) {
                // Int/int fast path, but division still produces a float.
                opc = OPC_DIVI;
                set_reg_hint(fi, dest_reg, H_FLOAT);
            } else if (hl == H_FLOAT && hr == H_FLOAT) {
                opc = OPC_DIVF;
                set_reg_hint(fi, dest_reg, H_FLOAT);
            } else {
                opc = OPC_DIV;
                // Generic division returns float
                set_reg_hint(fi, dest_reg, H_FLOAT);
            }
            break;

        case '%':
            /* int % int stays integer; anything with a known float in it
             * comes back as a float (the VM falls back to fmod). */
            opc = OPC_MOD;
            if (hl == H_INT && hr == H_INT)
                set_reg_hint(fi, dest_reg, H_INT);
            else if (hl == H_FLOAT || hr == H_FLOAT)
                set_reg_hint(fi, dest_reg, H_FLOAT);
            else
                set_reg_hint(fi, dest_reg, H_UNKNOWN);
            break;

        case '|':
            if (require_int_operands_if_known(c, loc, "bitwise or", fi, left_rk, right_rk) < 0)
                return -1;
            opc = OPC_BOR;
            set_reg_hint(fi, dest_reg, H_INT);
            break;

        case '&':
            if (require_int_operands_if_known(c, loc, "bitwise and", fi, left_rk, right_rk) < 0)
                return -1;
            opc = OPC_BAND;
            set_reg_hint(fi, dest_reg, H_INT);
            break;

        case '^':
            if (require_int_operands_if_known(c, loc, "bitwise xor", fi, left_rk, right_rk) < 0)
                return -1;
            opc = OPC_BXOR;
            set_reg_hint(fi, dest_reg, H_INT);
            break;

        case AST_OP_RSH:
            if (require_int_operands_if_known(c, loc, "right shift", fi, left_rk, right_rk) < 0)
                return -1;
            opc = OPC_RSHIFT;
            set_reg_hint(fi, dest_reg, H_INT);
            break;

        case AST_OP_LSH:
            if (require_int_operands_if_known(c, loc, "left shift", fi, left_rk, right_rk) < 0)
                return -1;
            opc = OPC_LSHIFT;
            set_reg_hint(fi, dest_reg, H_INT);
            break;

        default:
            return fh_compiler_error(c, loc, "compilation of operator '%s' is not implemented",
                                     fh_get_op_name(expr->op));
    }
    if (add_instr(c, loc, MAKE_INSTR_ABC(opc, dest_reg, left_rk, right_rk)) < 0)
        return -1;

    return dest_reg;
}

static int compile_bin_op(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_bin_op *expr) {
    if (expr->op == '=') {
        if (expr->left->type == EXPR_VAR) {
            // local var
            int left_reg = get_var_reg(c, loc, expr->left->data.var);
            if (left_reg >= 0)
                return compile_expr_to_reg(c, expr->right, left_reg);

            // var local to parent function
            int upval;
            if (add_var_upval(c, loc, expr->left->data.var, &upval) < 0)
                return -1;
            if (upval >= 0) {
                left_reg = alloc_reg(c, loc, TMP_VARIABLE);
                if (left_reg < 0)
                    return -1;
                if (compile_expr_to_reg(c, expr->right, left_reg) < 0)
                    return -1;
                if (add_instr(c, loc, MAKE_INSTR_AB(OPC_SETUPVAL, upval, left_reg)) < 0)
                    return -1;

                return left_reg;
            }

            // global variable
            const char *gvar_name_assign = fh_get_ast_symbol(c->ast, expr->left->data.var);
            if (fh_get_global_var(c->prog, gvar_name_assign)) {
                // Compile the right-hand side value
                int val_reg = compile_expr(c, expr->right);
                if (val_reg < 0)
                    return -1;

                // Add variable name as string constant
                const int k = add_const_string_cstr(c, loc, gvar_name_assign);
                if (k < 0)
                    return -1;

                // Generate SETGLOBAL instruction (RA unused, RB=name, RC=value)
                const int name_rk = rk_from_const(c, loc, k);
                if (name_rk < 0)
                    return -1;
                if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_SETGLOBAL, 0, name_rk, val_reg)) < 0)
                    return -1;

                return val_reg;
            }

            // no such variable
            return fh_compiler_error(c, expr->left->loc, "undeclared variable: '%s'",
                                     fh_get_ast_symbol(c->ast, expr->left->data.var));
        }

        if (expr->left->type == EXPR_INDEX) {
            int container_rk = compile_expr(c, expr->left->data.index.container);
            if (container_rk < 0)
                return -1;
            if (RK_IS_CONST(container_rk)) {
                // container must be a register (RA)
                int tmp_reg = alloc_reg(c, loc, TMP_VARIABLE);
                if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, tmp_reg, container_rk)) < 0)
                    return -1;
                container_rk = tmp_reg;
            }

            int index_rk = compile_expr(c, expr->left->data.index.index);
            if (index_rk < 0)
                return -1;
            const int val_rk = compile_expr(c, expr->right);
            if (val_rk < 0)
                return -1;

            if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_SETEL, container_rk, index_rk, val_rk)) < 0)
                return -1;
            return val_rk;
        }

        if (expr->left->type == EXPR_CONST) {
            return fh_compiler_error(c, expr->left->loc, "cannot reassign constant variable");
        }

        return fh_compiler_error(c, loc, "invalid assignment");
    }

    int dest_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (dest_reg < 0)
        return -1;
    return compile_bin_op_to_reg(c, loc, expr, dest_reg);
}

static int compile_un_op_to_reg(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_un_op *expr,
                                int dest_reg) {
    if (expr->op == AST_OP_PRE_INC || expr->op == AST_OP_PRE_DEC) {
        if (expr->arg->type != EXPR_VAR && expr->arg->type != EXPR_INDEX)
            return fh_compiler_error(c, loc, "%s operator can only be applied to variables or indexes",
                                     expr->op == AST_OP_PRE_INC ? "increment" : "decrement");

        if (expr->arg->type == EXPR_VAR) {
            const int var_reg = get_var_reg(c, loc, expr->arg->data.var);
            if (var_reg >= 0) {
                const enum fh_bc_opcode incdec = (expr->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;

                if (add_instr(c, loc, MAKE_INSTR_AB(incdec, var_reg, var_reg)) < 0)
                    return -1;

                struct func_info *fi = get_cur_func_info(c, loc);
                const uint8_t hv = hint_of_rk(c, fi, var_reg);
                set_reg_hint(fi, var_reg, hv);

                // If no result is needed, we are done.
                if (dest_reg < 0) return 0;
                // If result is needed, return it (either same reg or MOV)
                if (dest_reg == var_reg) return dest_reg;

                set_reg_hint(fi, dest_reg, hv);
                if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, var_reg)) < 0)
                    return -1;
                return dest_reg;
            }
        }

        const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
        if (tmp < 0) return -1;

        if (compile_load_lvalue_to_reg(c, expr->arg, tmp) < 0) return -1;

        enum fh_bc_opcode incdec = (expr->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;
        if (add_instr(c, loc, MAKE_INSTR_AB(incdec, tmp, tmp)) < 0) return -1;

        struct func_info *fi2 = get_cur_func_info(c, loc);
        const uint8_t ht_before = hint_of_rk(c, fi2, tmp);
        const uint8_t ht_after = (ht_before == H_FLOAT) ? H_FLOAT : (ht_before == H_INT) ? H_INT : H_UNKNOWN;
        set_reg_hint(fi2, tmp, ht_after);
        if (compile_store_reg_to_lvalue(c, expr->arg, tmp) < 0) return -1;

        if (dest_reg < 0) return 0;

        set_reg_hint(fi2, dest_reg, ht_after);
        if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, tmp)) < 0) return -1;
        return dest_reg;
    }


    const int arg_rk = compile_expr(c, expr->arg);
    if (arg_rk < 0) {
        return -1;
    }
    struct func_info *fi = get_cur_func_info(c, loc);
    const uint8_t ha = hint_of_rk(c, fi, arg_rk);
    enum fh_bc_opcode opc;
    switch (expr->op) {
        case '~': {
            if (rk_is_float_const(fi, arg_rk)) // a hint is not proof; the VM checks the rest
                return fh_compiler_error(c, loc, "bitwise not expects integer");

            opc = OPC_BNOT;
            set_reg_hint(fi, dest_reg, H_INT);
            break;
        }
        case '!':
            opc = OPC_NOT;
            break;
        case AST_OP_UNM:
            opc = OPC_NEG;

            uint8_t ht_after = H_UNKNOWN;
            if (ha == H_INT) ht_after = H_INT;
            else if (ha == H_FLOAT) ht_after = H_FLOAT;

            set_reg_hint(fi, dest_reg, ht_after);
            break;
        default:
            return fh_compiler_error(c, loc, "unknown operator '%s'", fh_get_op_name(expr->op));
    }
    if (add_instr(c, loc, MAKE_INSTR_AB(opc, dest_reg, arg_rk)) < 0)
        return -1;
    return dest_reg;
}

static int compile_un_op(struct fh_compiler *c, const struct fh_src_loc loc, struct fh_p_expr_un_op *expr) {
    if (expr->op == AST_OP_PRE_INC || expr->op == AST_OP_PRE_DEC) {
        if (expr->arg->type == EXPR_VAR) {
            const int var_reg = get_var_reg(c, loc, expr->arg->data.var);
            if (var_reg >= 0) {
                const enum fh_bc_opcode incdec = (expr->op == AST_OP_PRE_INC) ? OPC_INC : OPC_DEC;

                if (add_instr(c, loc, MAKE_INSTR_AB(incdec, var_reg, var_reg)) < 0)
                    return -1;

                struct func_info *fi = get_cur_func_info(c, loc);
                const uint8_t hv = hint_of_rk(c, fi, var_reg);
                set_reg_hint(fi, var_reg, hv);

                return var_reg;
            }
        }
        // else: EXPR_INDEX, upval, etc -> fall through to generic path (needs tmp + store-back)
    }

    const int dest_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (dest_reg < 0) return -1;
    return compile_un_op_to_reg(c, loc, expr, dest_reg);
}

static int compile_expr_discard(struct fh_compiler *c, struct fh_p_expr *expr) {
    if (!expr) return 0;

    if (expr->type == EXPR_UN_OP) {
        struct fh_p_expr_un_op *u = &expr->data.un_op;
        if (u->op == AST_OP_PRE_INC || u->op == AST_OP_PRE_DEC) {
            return compile_un_op_to_reg(c, expr->loc, u, -1);
        }
    }

    if (expr->type == EXPR_POST_INC || expr->type == EXPR_POST_DEC) {
        return compile_postfix_incdec_discard(c, &expr->data.postfix);
    }

    return compile_expr(c, expr);
}

static const char *try_get_called_name(struct fh_compiler *c, struct fh_p_expr *callee) {
    if (!callee || callee->type != EXPR_VAR) return NULL;
    return fh_get_ast_symbol(c->ast, callee->data.var);
}

static int compile_func_call(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_func_call *expr) {
    int n_args = fh_expr_list_size(expr->arg_list);

    const char *name = try_get_called_name(c, expr->func);
    if (name && strcmp(name, "len") == 0) {
        if (n_args != 1)
            return fh_compiler_error(c, loc, "len() expects 1 argument");

        const int dest = alloc_reg(c, loc, TMP_VARIABLE);
        if (dest < 0) return -1;

        const int arg_rk = compile_expr(c, expr->arg_list);
        if (arg_rk < 0) return -1;

        if (add_instr(c, loc, MAKE_INSTR_AB(OPC_LEN, dest, arg_rk)) < 0)
            return -1;

        return dest;
    }
    if (name && strcmp(name, "append") == 0) {
        if (n_args != 2)
            return fh_compiler_error(c, loc, "append() expects 2 arguments");

        // compile args
        struct fh_p_expr *a0 = expr->arg_list;
        struct fh_p_expr *a1 = expr->arg_list->next;

        int arr_rk = compile_expr(c, a0);
        if (arr_rk < 0) return -1;

        if (RK_IS_CONST(arr_rk)) {
            const int tmp = alloc_reg(c, loc, TMP_VARIABLE);
            if (tmp < 0) return -1;
            if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, tmp, arr_rk)) < 0) return -1;
            arr_rk = tmp;
        }

        const int val_rk = compile_expr(c, a1);
        if (val_rk < 0) return -1;

        if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_APPEND, arr_rk, val_rk, arr_rk)) < 0)
            return -1;

        return arr_rk;
    }
    const int func_reg = alloc_n_regs(c, loc, n_args + 1);
    if (func_reg < 0 || compile_expr_to_reg(c, expr->func, func_reg) < 0)
        return -1;
    int reg = func_reg + 1;
    for (struct fh_p_expr *e = expr->arg_list; e != NULL; e = e->next) {
        if (compile_expr_to_reg(c, e, reg++) < 0)
            return -1;
    }

    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_CALL, func_reg, n_args)) < 0)
        return -1;
    c->last_func_call = loc;

    for (int i = 1; i < n_args + 1; i++)
        free_reg(c, loc, func_reg + i);

    return func_reg;
}

/* object:method(a, b) -- fetch object.method and call it with the object
 * itself in front of the given arguments.
 *
 * The call convention wants [callee][arg0][arg1]... in consecutive
 * registers, and arg0 here *is* the object -- so the object is compiled
 * straight into its slot as arg0, and the method is then read out of that
 * register into the callee slot. The object expression is evaluated once,
 * which is the whole reason this is a node of its own instead of sugar for
 * `obj.method(obj, ...)`.
 */
static int compile_method_call(struct fh_compiler *c, struct fh_src_loc loc,
                               struct fh_p_expr_method_call *expr) {
    const int n_args = fh_expr_list_size(expr->arg_list);

    /* callee + the object + the explicit arguments */
    const int func_reg = alloc_n_regs(c, loc, n_args + 2);
    if (func_reg < 0)
        return -1;

    const int self_reg = func_reg + 1;
    if (compile_expr_to_reg(c, expr->object, self_reg) < 0)
        return -1;

    const int method_rk = compile_expr(c, expr->method);
    if (method_rk < 0)
        return -1;

    if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_GETEL, func_reg, self_reg, method_rk)) < 0)
        return -1;

    int reg = self_reg + 1;
    for (struct fh_p_expr *e = expr->arg_list; e != NULL; e = e->next) {
        if (compile_expr_to_reg(c, e, reg++) < 0)
            return -1;
    }

    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_CALL, func_reg, n_args + 1)) < 0)
        return -1;
    c->last_func_call = loc;

    for (int i = 1; i < n_args + 2; i++)
        free_reg(c, loc, func_reg + i);

    return func_reg;
}

static int compile_index_to_reg(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_index *expr,
                                int dest_reg) {
    int container_rk = compile_expr(c, expr->container);
    if (container_rk < 0) {
        return -1;
    }
    int index_rk = compile_expr(c, expr->index);
    if (index_rk < 0)
        return -1;

    if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_GETEL, dest_reg, container_rk, index_rk)) < 0)
        return -1;
    return dest_reg;
}

static int compile_index(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_index *expr) {
    int dest_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (dest_reg < 0)
        return -1;
    return compile_index_to_reg(c, loc, expr, dest_reg);
}

static int compile_optional_index(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_index *expr) {
    // Generate: if (container == null) return null; else return container[index];

    int dest_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (dest_reg < 0)
        return -1;

    // Compile container expression
    int container_rk = compile_expr(c, expr->container);
    if (container_rk < 0)
        return -1;

    // Allocate null register and load null
    int null_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (null_reg < 0)
        return -1;

    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_LDNULL, null_reg, 0)) < 0)
        return -1;

    // Compare container with null: if container == null, skip jmp (fall through to ldnull)
    if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_CMP_EQ, 0, container_rk, null_reg)) < 0)
        return -1;

    free_reg(c, loc, null_reg);

    // Jump to do_index if container != null
    int jmp_do_index = get_cur_pc(c, loc);
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
        return -1;

    // Container is null: load null into dest_reg
    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_LDNULL, dest_reg, 0)) < 0)
        return -1;

    // Jump to end
    int jmp_end = get_cur_pc(c, loc);
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
        return -1;

    // do_index label
    int do_index_pc = get_cur_pc(c, loc);
    if (set_jmp_target(c, loc, jmp_do_index, do_index_pc) < 0)
        return -1;

    // Compile index expression
    int index_rk = compile_expr(c, expr->index);
    if (index_rk < 0)
        return -1;

    // Get element: dest_reg = container[index]
    if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_GETEL, dest_reg, container_rk, index_rk)) < 0)
        return -1;

    // end label
    int end_pc = get_cur_pc(c, loc);
    if (set_jmp_target(c, loc, jmp_end, end_pc) < 0)
        return -1;

    return dest_reg;
}

static int compile_array_lit(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_array_lit *expr) {
    const int n_elems = fh_expr_list_size(expr->elem_list);
    int array_reg = alloc_n_regs(c, loc, n_elems + 1);
    if (array_reg < 0)
        return -1;
    int reg = array_reg + 1;
    for (struct fh_p_expr *e = expr->elem_list; e != NULL; e = e->next) {
        if (compile_expr_to_reg(c, e, reg++) < 0)
            return -1;
    }

    if (add_instr(c, loc, MAKE_INSTR_AU(OPC_NEWARRAY, array_reg, n_elems)) < 0)
        return -1;

    for (int i = 1; i < n_elems + 1; i++)
        free_reg(c, loc, array_reg + i);

    return array_reg;
}

static int compile_map_lit(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_map_lit *expr) {
    const int n_elems = fh_expr_list_size(expr->elem_list);
    int map_reg = alloc_n_regs(c, loc, n_elems + 1);
    if (map_reg < 0)
        return -1;
    int reg = map_reg + 1;
    for (struct fh_p_expr *e = expr->elem_list; e != NULL; e = e->next) {
        if ((reg - map_reg - 1) % 2 == 0 && e->type == EXPR_NULL)
            return fh_compiler_error(c, loc, "map key can't be null");
        if (compile_expr_to_reg(c, e, reg++) < 0)
            return -1;
    }

    if (add_instr(c, loc, MAKE_INSTR_AU(OPC_NEWMAP, map_reg, n_elems)) < 0)
        return -1;

    for (int i = 1; i < n_elems + 1; i++)
        free_reg(c, loc, map_reg + i);

    return map_reg;
}

static int compile_inner_func_to_reg_special(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_func *expr,
                                             int dest_reg, const char *name) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    struct fh_func_def *func_def = new_func_def(c, loc, name, expr->n_params);
    if (!func_def || compile_func(c, loc, expr, func_def, fi) < 0)
        return -1;
    // Each closure made of it gets the docstring, fn(): "doc" {...}. It was
    // parsed, and then dropped: docstring() gave "".
    if (expr->doc_string) {
        func_def->doc_string = fh_make_string(c->prog, true, expr->doc_string);
        if (!func_def->doc_string)
            return fh_compiler_error(c, loc, "out of memory");
    }

    // Every function expression gets its own func_def. Two of them are never
    // the same function even when their code is: each has its own name and
    // source locations, which errors and tracebacks report.
    const int k = rk_from_const(c, loc, add_const_func_def(c, loc, func_def));
    if (k < 0 || add_instr(c, loc, MAKE_INSTR_AB(OPC_CLOSURE, dest_reg, k)) < 0)
        return -1;
    return dest_reg;
}


static int compile_inner_func_to_reg(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_func *expr,
                                     int dest_reg) {
    return compile_inner_func_to_reg_special(c, loc, expr, dest_reg, NULL);
}

static int compile_inner_func(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr_func *expr) {
    const int dest_reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (dest_reg < 0)
        return -1;
    return compile_inner_func_to_reg(c, loc, expr, dest_reg);
}

static int compile_expr(struct fh_compiler *c, struct fh_p_expr *expr) {
    switch (expr->type) {
        case EXPR_CONST:
        case EXPR_VAR: return compile_var(c, expr->loc, expr->data.var);
        case EXPR_BIN_OP: return compile_bin_op(c, expr->loc, &expr->data.bin_op);
        case EXPR_UN_OP: return compile_un_op(c, expr->loc, &expr->data.un_op);
        case EXPR_FUNC_CALL: return compile_func_call(c, expr->loc, &expr->data.func_call);
        case EXPR_METHOD_CALL: return compile_method_call(c, expr->loc, &expr->data.method_call);
        case EXPR_ARRAY_LIT: return compile_array_lit(c, expr->loc, &expr->data.array_lit);
        case EXPR_MAP_LIT: return compile_map_lit(c, expr->loc, &expr->data.map_lit);
        case EXPR_INDEX: return compile_index(c, expr->loc, &expr->data.index);
        case EXPR_OPTIONAL_INDEX: return compile_optional_index(c, expr->loc, &expr->data.index);
        case EXPR_FUNC: return compile_inner_func(c, expr->loc, &expr->data.func);
        case EXPR_POST_INC:
        case EXPR_POST_DEC: {
            const int dest_reg = alloc_reg(c, expr->loc, TMP_VARIABLE);
            if (dest_reg < 0) return -1;
            return compile_postfix_incdec_to_reg(c, &expr->data.postfix, dest_reg);
        }

        case EXPR_NULL: {
            int k = add_const_null(c, expr->loc);
            k = rk_from_const(c, expr->loc, k);
            return k;
        }

        case EXPR_BOOL: {
            int k = add_const_bool(c, expr->loc, expr->data.b);
            k = rk_from_const(c, expr->loc, k);
            return k;
        }

        case EXPR_FLOAT: {
            int k = add_const_number(c, expr->loc, expr->data.num);
            k = rk_from_const(c, expr->loc, k);
            return k;
        }

        case EXPR_INTEGER: {
            int k = add_const_integer(c, expr->loc, expr->data.i);
            k = rk_from_const(c, expr->loc, k);
            return k;
        }

        case EXPR_STRING: {
            int k = add_const_string(c, expr->loc, expr->data.str);
            k = rk_from_const(c, expr->loc, k);
            return k;
        }

        case EXPR_NONE:
            if (add_instr(c, expr->loc, MAKE_INSTR_AB(OPC_MOV, 0, 0)) < 0) // NOP
                return -1;
            return 0;
    }

    return fh_compiler_error(c, expr->loc, "INTERNAL COMPILER ERROR: invalid expression type %d", expr->type);
}

static int compile_expr_to_reg_special(struct fh_compiler *c, struct fh_p_expr *expr, int dest_reg, const char *name) {
    struct func_info *fi = get_cur_func_info(c, expr->loc);

    switch (expr->type) {
        case EXPR_BIN_OP: return compile_bin_op_to_reg(c, expr->loc, &expr->data.bin_op, dest_reg);
        case EXPR_UN_OP: return compile_un_op_to_reg(c, expr->loc, &expr->data.un_op, dest_reg);
        case EXPR_INDEX: return compile_index_to_reg(c, expr->loc, &expr->data.index, dest_reg);
        case EXPR_FUNC: return compile_inner_func_to_reg_special(c, expr->loc, &expr->data.func, dest_reg, name);
        default: break;
    }

    const int tmp_rk = compile_expr(c, expr);
    if (tmp_rk < 0)
        return -1;
    if (RK_IS_REG(tmp_rk)) {
        if (add_instr(c, expr->loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, tmp_rk)) < 0)
            return -1;
        const uint8_t h = hint_of_rk(c, fi, tmp_rk);
        set_reg_hint(fi, dest_reg, h);
    } else {
        if (add_instr(c, expr->loc, MAKE_INSTR_AU(OPC_LDC, dest_reg, (uint32_t)RK_CONST_INDEX(tmp_rk))) < 0)
            return -1;
        const uint8_t h = hint_of_rk(c, fi, tmp_rk);
        set_reg_hint(fi, dest_reg, h);
    }

    if (expr->type == EXPR_INTEGER) set_reg_hint(fi, dest_reg, H_INT);
    else if (expr->type == EXPR_FLOAT) set_reg_hint(fi, dest_reg, H_FLOAT);

    return dest_reg;
}

static int compile_expr_to_reg(struct fh_compiler *c, struct fh_p_expr *expr, const int dest_reg) {
    struct func_info *fi = get_cur_func_info(c, expr->loc);

    switch (expr->type) {
        case EXPR_BIN_OP: return compile_bin_op_to_reg(c, expr->loc, &expr->data.bin_op, dest_reg);
        case EXPR_UN_OP: return compile_un_op_to_reg(c, expr->loc, &expr->data.un_op, dest_reg);
        case EXPR_INDEX: return compile_index_to_reg(c, expr->loc, &expr->data.index, dest_reg);
        case EXPR_FUNC: return compile_inner_func_to_reg(c, expr->loc, &expr->data.func, dest_reg);
        case EXPR_POST_INC:
        case EXPR_POST_DEC:
            return compile_postfix_incdec_to_reg(c, &expr->data.postfix, dest_reg);
        default: break;
    }

    const int tmp_rk = compile_expr(c, expr);
    if (tmp_rk < 0)
        return -1;
    if (RK_IS_REG(tmp_rk)) {
        if (add_instr(c, expr->loc, MAKE_INSTR_AB(OPC_MOV, dest_reg, tmp_rk)) < 0)
            return -1;
        const uint8_t h = hint_of_rk(c, fi, tmp_rk);
        set_reg_hint(fi, dest_reg, h);
    } else {
        if (add_instr(c, expr->loc, MAKE_INSTR_AU(OPC_LDC, dest_reg, (uint32_t)RK_CONST_INDEX(tmp_rk))) < 0)
            return -1;
        const uint8_t h = hint_of_rk(c, fi, tmp_rk);
        set_reg_hint(fi, dest_reg, h);
    }

    if (expr->type == EXPR_INTEGER) set_reg_hint(fi, dest_reg, H_INT);
    else if (expr->type == EXPR_FLOAT) set_reg_hint(fi, dest_reg, H_FLOAT);

    return dest_reg;
}

static int compile_var_decl(struct fh_compiler *c, const struct fh_src_loc loc, const struct fh_p_stmt_decl *decl) {
    const int reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (reg < 0)
        return -1;
    if (decl->val) {
        const char *name = get_ast_symbol_name(c, decl->var);
        if (compile_expr_to_reg_special(c, decl->val, reg, name) < 0)
            return -1;
    } else {
        if (add_instr(c, loc, MAKE_INSTR_A(OPC_LDNULL, reg)) < 0)
            return -1;
    }
    if (set_reg_var(c, loc, reg, decl->var) < 0)
        return -1;
    free_tmp_regs(c, loc);
    return 0;
}

static int compile_const_decl(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_decl *decl) {
    const int reg = alloc_reg(c, loc, TMP_VARIABLE);
    if (reg < 0)
        return -1;
    if (decl->val) {
        if (compile_expr_to_reg(c, decl->val, reg) < 0)
            return -1;
    } else {
        fh_compiler_error(c, loc, "constant variable cannot be set to null");
        return -1;
    }
    if (set_reg_var(c, loc, reg, decl->var) < 0)
        return -1;
    free_tmp_regs(c, loc);
    return 0;
}

static int compile_test_bin_op(struct fh_compiler *c, struct fh_src_loc loc,
                               struct fh_p_expr_bin_op *bin_op,
                               bool invert_test) {
    const int left_rk = compile_expr(c, bin_op->left);
    if (left_rk < 0) return -1;

    const int right_rk = compile_expr(c, bin_op->right);
    if (right_rk < 0) return -1;

    struct func_info *fi = get_cur_func_info(c, loc);
    const uint8_t hl = hint_of_rk(c, fi, left_rk);
    const uint8_t hr = hint_of_rk(c, fi, right_rk);

    bool invert = false;
    enum fh_bc_opcode opc;

    switch (bin_op->op) {
        case '<':
            opc = (hl == H_INT && hr == H_INT)
                      ? OPC_CMP_LTI
                      : (hl == H_FLOAT && hr == H_FLOAT)
                            ? OPC_CMP_LTF
                            : OPC_CMP_LT;
            break;

        case '>':
            opc = (hl == H_INT && hr == H_INT)
                      ? OPC_CMP_GTI
                      : (hl == H_FLOAT && hr == H_FLOAT)
                            ? OPC_CMP_GTF
                            : OPC_CMP_GT;
            break;

        case AST_OP_LE:
            opc = (hl == H_INT && hr == H_INT)
                      ? OPC_CMP_LEI
                      : (hl == H_FLOAT && hr == H_FLOAT)
                            ? OPC_CMP_LEF
                            : OPC_CMP_LE;
            break;

        case AST_OP_GE:
            opc = (hl == H_INT && hr == H_INT)
                      ? OPC_CMP_GEI
                      : (hl == H_FLOAT && hr == H_FLOAT)
                            ? OPC_CMP_GEF
                            : OPC_CMP_GE;
            break;

        case AST_OP_EQ:
            invert = false;
            opc = (hl == H_INT && hr == H_INT)
                      ? OPC_CMP_EQI
                      : (hl == H_FLOAT && hr == H_FLOAT)
                            ? OPC_CMP_EQF
                            : OPC_CMP_EQ;
            break;

        case AST_OP_NEQ:
            invert = true;
            opc = OPC_CMP_EQ;
            break;

        default:
            return fh_compiler_error(c, loc, "invalid operator for test: '%u'", bin_op->op);
    }

    if (add_instr(c, loc, MAKE_INSTR_ABC(opc, invert_test ^ invert, left_rk, right_rk)) < 0)
        return -1;
    return 0;
}

static int compile_test(struct fh_compiler *c, struct fh_p_expr *test, bool invert_test) {
    if (test->type == EXPR_UN_OP && test->data.un_op.op == '!') {
        invert_test = !invert_test;
        test = test->data.un_op.arg;
    }

    if (test->type == EXPR_BIN_OP && is_test_bin_op(&test->data.bin_op))
        return compile_test_bin_op(c, test->loc, &test->data.bin_op, invert_test);

    int rk;
    if (test->type == EXPR_FLOAT) {
        rk = rk_from_const(c, test->loc, add_const_number(c, test->loc, test->data.num));
    } else if (test->type == EXPR_INTEGER) {
        rk = rk_from_const(c, test->loc, add_const_integer(c, test->loc, test->data.i));
    } else {
        rk = compile_expr(c, test);
    }
    if (rk < 0)
        return -1;
    if (add_instr(c, test->loc, MAKE_INSTR_AB(OPC_TEST, invert_test, rk)) < 0)
        return -1;
    return 0;
}

static int compile_branch(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_expr *test,
                          struct fh_p_stmt *body, int *exit_jump) {
    if (compile_test(c, test, false) < 0)
        return -1;
    free_tmp_regs(c, loc);

    int on_false = get_cur_pc(c, loc);
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0 || compile_stmt(c, body) < 0)
        return -1;

    *exit_jump = get_cur_pc(c, loc);
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
        return -1;
    return set_jmp_target(c, loc, on_false, get_cur_pc(c, loc));
}

static int compile_if(struct fh_compiler *c, struct fh_src_loc loc,
                      const struct fh_p_stmt_if *stmt) {
    if (stmt->num_elif_stmts > FH_MAX_NESTED_ELIF)
        return fh_compiler_error(c, loc, "Too many elif statements");

    int exits[1 + FH_MAX_NESTED_ELIF];
    if (compile_branch(c, loc, stmt->test, stmt->true_stmt, &exits[0]) < 0)
        return -1;
    for (size_t i = 0; i < stmt->num_elif_stmts; ++i) {
        const struct fh_p_stmt_elif *branch = &stmt->elif_stmt[i]->data.stmt_elif;
        if (compile_branch(c, loc, branch->test, branch->stmt, &exits[i + 1]) < 0)
            return -1;
    }
    if (stmt->false_stmt && compile_stmt(c, stmt->false_stmt) < 0)
        return -1;

    // Every taken branch skips the remaining tests, even without a final else.
    int end = get_cur_pc(c, loc);
    for (size_t i = 0; i <= stmt->num_elif_stmts; ++i) {
        if (set_jmp_target(c, loc, exits[i], end) < 0)
            return -1;
    }
    return 0;
}

/*
 * A loop body that is a single statement, not a block (`for (...) if (x)
 * break;`). It declares no variables, but break/continue inside it still
 * need a loop to belong to: give it a loop block record for its duration.
 */
static int compile_loop_body_stmt(struct fh_compiler *c, struct fh_p_stmt *stmt,
                                  enum compiler_block_type block_type) {
    struct func_info *fi = get_cur_func_info(c, stmt->loc);
    if (!fi)
        return -1;
    struct block_info *bi = new_block_info(fi);
    if (!bi)
        return fh_compiler_error(c, stmt->loc, "out of memory");
    bi->type = block_type;
    bi->start_addr = -1;
    bi->parent_num_regs = get_top_var_reg(c, stmt->loc) + 1;
    const int bi_index = block_info_stack_size(&fi->blocks) - 1;

    const int ret = compile_stmt(c, stmt);
    block_info_stack_set_size(&fi->blocks, bi_index);
    return ret;
}

static int compile_while(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_while *stmt_while) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    int parent_num_break_addrs = int_stack_size(&fi->break_addrs);
    int parent_num_continue_addrs = int_stack_size(&fi->continue_addrs);

    int addr_jmp_to_end = -1;
    int start_addr = get_cur_pc(c, loc);
    if (!(stmt_while->test->type == EXPR_BOOL && stmt_while->test->data.b)) {
        if (compile_test(c, stmt_while->test, false) < 0)
            return -1;
        free_tmp_regs(c, loc);

        // jmp to_end
        addr_jmp_to_end = get_cur_pc(c, loc);
        if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
            return -1;
    }

    // Fused counter loop: when the body is a block whose LAST statement is
    // an increment-by-one of the tested variable (`while (v < limit) { ...;
    // v++; }` / `v = v + 1;`), compile the body without that statement and
    // emit a fused FORLOOP back-edge instead. `continue` then jumps to the
    // entry test (it must skip the increment, as it did originally).
    bool fused = false;
    int fuse_var_reg = -1, fuse_limit_rk = -1;
    if (addr_jmp_to_end >= 0 && stmt_while->stmt->type == STMT_BLOCK) {
        struct fh_p_stmt_block *block = &stmt_while->stmt->data.block;
        if (block->stmt_vector.length > 0) {
            struct fh_p_stmt *last = block->stmt_vector.data[block->stmt_vector.length - 1];
            if (last->type == STMT_EXPR) {
                const int m = match_fused_counter_loop(c, loc, stmt_while->test, last->data.expr,
                                                       &fuse_var_reg, &fuse_limit_rk);
                if (m < 0) return -1;
                fused = (m == 1);
            }
        }
        if (fused) {
            // Don't fuse if the block shadows the counter variable at its
            // top level: the trailing increment would then refer to the
            // inner variable, not the one the match resolved.
            struct fh_p_expr *target = incr_by_one_target(
                ((struct fh_p_stmt *) block->stmt_vector.data[block->stmt_vector.length - 1])->data.expr);
            for (int si = 0; si < block->stmt_vector.length - 1 && fused; si++) {
                struct fh_p_stmt *s = block->stmt_vector.data[si];
                if ((s->type == STMT_VAR_DECL || s->type == STMT_CONST_DECL) &&
                    s->data.decl.var == target->data.var)
                    fused = false;
            }
        }
    }

    // statement
    switch (stmt_while->stmt->type) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL: return fh_compiler_error(c, stmt_while->stmt->loc,
                                                       "variable declaration must be inside block");
        case STMT_BREAK: return fh_compiler_error(c, stmt_while->stmt->loc, "break must be inside while block");
        case STMT_CONTINUE: return fh_compiler_error(c, stmt_while->stmt->loc, "continue must be inside while block");

        case STMT_BLOCK:
            if (fused) {
                struct fh_p_stmt_block *block = &stmt_while->stmt->data.block;
                const int body_start_addr = get_cur_pc(c, loc);

                block->stmt_vector.length--; // hide the trailing increment
                const int r = compile_block(c, stmt_while->stmt->loc, block, COMP_BLOCK_WHILE, start_addr);
                block->stmt_vector.length++; // restore the AST
                if (r < 0)
                    return -1;

                // The block emitted its back-edge JMP (which also closes the
                // block's upvals) targeting the test.
                const int block_back_edge = get_cur_pc(c, loc) - 1;
                uint32_t *be = code_stack_item(&fi->code, block_back_edge);
                if (be && GET_INSTR_OP(*be) == OPC_JMP && GET_INSTR_RA(*be) == 0) {
                    // no upvals to close: turn that JMP itself into the FORLOOP
                    *be = MAKE_INSTR_AB(OPC_FORLOOP, fuse_var_reg, fuse_limit_rk);
                    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, body_start_addr - get_cur_pc(c, loc) - 1)) < 0)
                        return -1;
                } else {
                    // upvals in the block: keep the closing JMP as a
                    // fall-through and put the FORLOOP right below it
                    if (set_jmp_target(c, loc, block_back_edge, get_cur_pc(c, loc)) < 0)
                        return -1;
                    if (emit_fused_backedge(c, loc, fuse_var_reg, fuse_limit_rk, body_start_addr) < 0)
                        return -1;
                }
            } else {
                if (compile_block(c, stmt_while->stmt->loc, &stmt_while->stmt->data.block, COMP_BLOCK_WHILE,
                                  start_addr) < 0)
                    return -1;
            }
            break;

        default:
            if (compile_loop_body_stmt(c, stmt_while->stmt, COMP_BLOCK_WHILE) < 0)
                return -1;
            if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, start_addr - get_cur_pc(c, loc) - 1)) < 0)
                return -1;
    }

    // to_end:
    int addr_end = get_cur_pc(c, loc);
    if (addr_jmp_to_end >= 0) {
        if (set_jmp_target(c, loc, addr_jmp_to_end, addr_end) < 0)
            return -1;
    }

    while (int_stack_size(&fi->break_addrs) > parent_num_break_addrs) {
        int break_addr;
        if (int_stack_pop(&fi->break_addrs, &break_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop break address");
        if (set_jmp_target(c, loc, break_addr, addr_end) < 0)
            return -1;
    }
    // continue: in a while loop it must re-run the test WITHOUT the
    // increment, so in the fused form it jumps to the entry test; in the
    // generic form it goes through the block's back-edge JMP as before.
    const int continue_target = fused ? start_addr : addr_end - 1;
    while (int_stack_size(&fi->continue_addrs) > parent_num_continue_addrs) {
        int continue_addr;
        if (int_stack_pop(&fi->continue_addrs, &continue_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop continue address");
        if (set_jmp_target(c, loc, continue_addr, continue_target) < 0)
            return -1;
    }
    return 0;
}

static int compile_repeat(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_while *stmt_while) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    const int parent_num_break_addrs = int_stack_size(&fi->break_addrs);
    int parent_num_continue_addrs = int_stack_size(&fi->continue_addrs);

    int start_addr = get_cur_pc(c, loc);

    // statement
    switch (stmt_while->stmt->type) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL:
            return fh_compiler_error(c, stmt_while->stmt->loc, "variable declaration must be inside block");
        case STMT_BREAK:
            return fh_compiler_error(c, stmt_while->stmt->loc, "break must be inside while block");
        case STMT_CONTINUE:
            return fh_compiler_error(c, stmt_while->stmt->loc, "continue must be inside while block");

        case STMT_BLOCK:
            if (compile_block(c, stmt_while->stmt->loc, &stmt_while->stmt->data.block, COMP_BLOCK_FOR, start_addr) < 0)
                return -1;
            break;
        default:
            if (compile_loop_body_stmt(c, stmt_while->stmt, COMP_BLOCK_FOR) < 0)
                return -1;
    }

    // `continue` lands on the test, like reaching the end of the body does
    const int test_addr = get_cur_pc(c, loc);
    if (compile_test(c, stmt_while->test, true) < 0)
        return -1;
    free_tmp_regs(c, loc);

    // jmp to start
    if (add_instr(c, stmt_while->test->loc, MAKE_INSTR_AS(OPC_JMP, 0, start_addr - get_cur_pc(c, loc) - 1)) < 0)
        return -1;

    // the end
    int addr_end = get_cur_pc(c, loc);

    while (int_stack_size(&fi->break_addrs) > parent_num_break_addrs) {
        int break_addr;
        if (int_stack_pop(&fi->break_addrs, &break_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop break address");
        if (set_jmp_target(c, loc, break_addr, addr_end) < 0)
            return -1;
    }
    while (int_stack_size(&fi->continue_addrs) > parent_num_continue_addrs) {
        int continue_addr;
        if (int_stack_pop(&fi->continue_addrs, &continue_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop continue address");
        if (set_jmp_target(c, loc, continue_addr, test_addr) < 0)
            return -1;
    }
    return 0;
}

/*
 * Returns the EXPR_VAR node incremented by `incr` when it is an
 * increment-by-one of a plain variable: `v++`, `++v`, `v = v + 1` or
 * `v = 1 + v`. NULL otherwise.
 */
static struct fh_p_expr *incr_by_one_target(struct fh_p_expr *incr) {
    if (!incr) return NULL;

    if (incr->type == EXPR_POST_INC && incr->data.postfix.op == AST_OP_PRE_INC) {
        struct fh_p_expr *arg = incr->data.postfix.arg;
        return (arg && arg->type == EXPR_VAR) ? arg : NULL;
    }
    if (incr->type == EXPR_UN_OP && incr->data.un_op.op == AST_OP_PRE_INC) {
        struct fh_p_expr *arg = incr->data.un_op.arg;
        return (arg && arg->type == EXPR_VAR) ? arg : NULL;
    }
    if (incr->type == EXPR_BIN_OP && incr->data.bin_op.op == '=') {
        struct fh_p_expr *lhs = incr->data.bin_op.left;
        struct fh_p_expr *rhs = incr->data.bin_op.right;
        if (!lhs || lhs->type != EXPR_VAR ||
            !rhs || rhs->type != EXPR_BIN_OP || rhs->data.bin_op.op != '+')
            return NULL;
        struct fh_p_expr *a = rhs->data.bin_op.left;
        struct fh_p_expr *b = rhs->data.bin_op.right;
        if (a && a->type == EXPR_VAR && a->data.var == lhs->data.var &&
            b && b->type == EXPR_INTEGER && b->data.i == 1)
            return lhs;
        if (b && b->type == EXPR_VAR && b->data.var == lhs->data.var &&
            a && a->type == EXPR_INTEGER && a->data.i == 1)
            return lhs;
    }
    return NULL;
}

/*
 * Checks whether `test` + `incr` form the canonical fusable counter loop
 * `v < limit` / increment-by-one of v, where v is a plain local and limit
 * is a local or a numeric constant (so re-evaluating it emits no code).
 * On match, fills var_reg/limit_rk and returns 1; 0 when the pattern does
 * not apply; -1 on error.
 */
static int match_fused_counter_loop(struct fh_compiler *c, struct fh_src_loc loc,
                                    struct fh_p_expr *test, struct fh_p_expr *incr,
                                    int *var_reg_out, int *limit_rk_out) {
    if (!test || !incr) return 0;
    if (test->type != EXPR_BIN_OP || test->data.bin_op.op != '<') return 0;

    struct fh_p_expr *target = incr_by_one_target(incr);
    if (!target) return 0;

    // test must compare that same variable
    struct fh_p_expr *left = test->data.bin_op.left;
    if (left->type != EXPR_VAR || left->data.var != target->data.var) return 0;

    const int var_reg = get_var_reg(c, loc, target->data.var);
    if (var_reg < 0) return 0; // upval/global: keep the generic path

    struct fh_p_expr *right = test->data.bin_op.right;
    int limit_rk;
    if (right->type == EXPR_VAR) {
        limit_rk = get_var_reg(c, loc, right->data.var);
        if (limit_rk < 0) return 0;
    } else if (right->type == EXPR_INTEGER) {
        const int k = add_const_integer(c, loc, right->data.i);
        if (k < 0) return -1;
        if (k >= MAX_FUNC_CONSTS)
            return 0; // not nameable by FORLOOP's RK field
        limit_rk = RK_FROM_CONST(k);
    } else if (right->type == EXPR_FLOAT) {
        const int k = add_const_number(c, loc, right->data.num);
        if (k < 0) return -1;
        if (k >= MAX_FUNC_CONSTS)
            return 0; // not nameable by FORLOOP's RK field
        limit_rk = RK_FROM_CONST(k);
    } else {
        return 0;
    }

    *var_reg_out = var_reg;
    *limit_rk_out = limit_rk;
    return 1;
}

/*
 * Emits the fused back-edge: FORLOOP + JMP. The JMP only carries the
 * back-edge offset to the body start (FORLOOP reads its RS field without
 * dispatching it).
 */
static int emit_fused_backedge(struct fh_compiler *c, struct fh_src_loc loc,
                               const int var_reg, const int limit_rk, const int body_start_addr) {
    if (add_instr(c, loc, MAKE_INSTR_AB(OPC_FORLOOP, var_reg, limit_rk)) < 0)
        return -1;
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, body_start_addr - get_cur_pc(c, loc) - 1)) < 0)
        return -1;
    return 0;
}

/*
 * Try to emit a fused FORLOOP back-edge for `for (...; v < limit; v++)`.
 * `continue` still lands on FORLOOP (addr_end-2). Returns 1 if emitted,
 * 0 if the pattern does not apply, -1 on error.
 */
static int compile_for_fused_backedge(struct fh_compiler *c, struct fh_src_loc loc,
                                      struct fh_p_stmt_for *stmt_for, const int body_start_addr) {
    int var_reg, limit_rk;
    const int m = match_fused_counter_loop(c, loc, stmt_for->test, stmt_for->increment,
                                           &var_reg, &limit_rk);
    if (m <= 0) return m;
    if (emit_fused_backedge(c, loc, var_reg, limit_rk, body_start_addr) < 0)
        return -1;
    return 1;
}

static int compile_for(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_for *stmt_for) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    const int parent_num_break_addrs = int_stack_size(&fi->break_addrs);
    const int parent_num_continue_addrs = int_stack_size(&fi->continue_addrs);

    if (compile_stmt(c, stmt_for->init) < 0) {
        fh_compiler_error(c, stmt_for->stmt->loc, "failed to compile init section in for-loop");
        return -1;
    }

    int addr_jmp_to_end = -1;
    int start_addr = get_cur_pc(c, loc);
    if (!(stmt_for->test->type == EXPR_BOOL && stmt_for->test->data.b)) {
        if (compile_test(c, stmt_for->test, false) < 0)
            return -1;
        free_tmp_regs(c, loc);

        // jmp to_end
        addr_jmp_to_end = get_cur_pc(c, loc);
        if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
            return -1;
    }

    const int body_start_addr = get_cur_pc(c, loc);

    // statement
    switch (stmt_for->stmt->type) {
        case STMT_VAR_DECL:
        case STMT_CONST_DECL:
            return fh_compiler_error(c, stmt_for->stmt->loc, "variable declaration must be inside block");
        case STMT_BREAK:
            return fh_compiler_error(c, stmt_for->stmt->loc, "break must be inside while block");
        case STMT_CONTINUE:
            return fh_compiler_error(c, stmt_for->stmt->loc, "continue must be inside while block");

        case STMT_BLOCK: {
            if (compile_block(c, stmt_for->stmt->loc, &stmt_for->stmt->data.block, COMP_BLOCK_FOR, start_addr) < 0)
                return -1;
            break;
        }

        default:
            if (compile_loop_body_stmt(c, stmt_for->stmt, COMP_BLOCK_FOR) < 0)
                return -1;
    }

    // `continue` lands here, on the first instruction of the step (the
    // FORLOOP in the fused form). It must not be computed from the end of
    // the loop: the step can be any number of instructions long.
    const int step_addr = get_cur_pc(c, loc);

    // back edge: fused FORLOOP when the loop matches `v < limit; v++`,
    // otherwise generic increment + JMP back to the test
    const int fused = compile_for_fused_backedge(c, loc, stmt_for, body_start_addr);
    if (fused < 0)
        return -1;
    if (!fused) {
        // an empty step (`for (...; ...;)`) is EXPR_NONE: nothing to emit
        if (stmt_for->increment->type != EXPR_NONE &&
            compile_expr_discard(c, stmt_for->increment) < 0) {
            fh_compiler_error(c, stmt_for->stmt->loc, "failed to compile increment section in for-loop");
            return -1;
        }
        if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, start_addr - get_cur_pc(c, loc) - 1)) < 0)
            return -1;
    }

    // to_end:
    int addr_end = get_cur_pc(c, loc);
    if (addr_jmp_to_end >= 0) {
        if (set_jmp_target(c, loc, addr_jmp_to_end, addr_end) < 0)
            return -1;
    }

    while (int_stack_size(&fi->break_addrs) > parent_num_break_addrs) {
        int break_addr;
        if (int_stack_pop(&fi->break_addrs, &break_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop break address");
        if (set_jmp_target(c, loc, break_addr, addr_end) < 0)
            return -1;
    }
    while (int_stack_size(&fi->continue_addrs) > parent_num_continue_addrs) {
        int continue_addr;
        if (int_stack_pop(&fi->continue_addrs, &continue_addr) < 0)
            return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't pop continue address");
        if (set_jmp_target(c, loc, continue_addr, step_addr) < 0)
            return -1;
    }
    return 0;
}

static int compile_break(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    // the innermost loop: its body's variables are the ones to close
    struct block_info *bi = get_cur_loop_block_info(c, loc);
    if (!bi)
        return fh_compiler_error(c, loc, "break must be inside while or for");
    const int close_from = get_close_upvals_operand(c, loc, bi->parent_num_regs);
    if (close_from < 0)
        return -1;
    int break_addr = get_cur_pc(c, loc);
    if (!int_stack_push(&fi->break_addrs, &break_addr))
        return fh_compiler_error(c, loc, "out of memory");
    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, close_from, 0)) < 0)
        return -1;
    return 0;
}

static int compile_continue(struct fh_compiler *c, struct fh_src_loc loc) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;
    // the innermost loop: its body's variables are the ones to close.
    // Where the jump lands is decided by that loop (compile_while/for/repeat).
    struct block_info *bi = get_cur_loop_block_info(c, loc);
    if (!bi)
        return fh_compiler_error(c, loc, "continue must be inside while or for");
    const int close_from = get_close_upvals_operand(c, loc, bi->parent_num_regs);
    if (close_from < 0)
        return -1;
    int continue_addr = get_cur_pc(c, loc);
    if (!int_stack_push(&fi->continue_addrs, &continue_addr))
        return fh_compiler_error(c, loc, "out of memory");

    if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, close_from, 0)) < 0)
        return -1;
    return 0;
}

static int compile_return(struct fh_compiler *c, struct fh_src_loc loc, struct fh_p_stmt_return *ret) {
    if (ret->val) {
        int tmp_rk = compile_expr(c, ret->val);
        if (tmp_rk < 0)
            return -1;
        free_tmp_regs(c, loc);
        return add_instr(c, loc, MAKE_INSTR_AB(OPC_RET, 1, tmp_rk));
    }
    return add_instr(c, loc, MAKE_INSTR_AB(OPC_RET, 0, 0));
}

static int compile_stmt(struct fh_compiler *c, struct fh_p_stmt *stmt) {
    switch (stmt->type) {
        case STMT_NONE:
        case STMT_EMPTY:
            return 0;

        case STMT_EXPR:
            if (compile_expr_discard(c, stmt->data.expr) < 0)
                return -1;
            free_tmp_regs(c, stmt->loc);
            return 0;

        case STMT_VAR_DECL:
            return compile_var_decl(c, stmt->loc, &stmt->data.decl);
        case STMT_CONST_DECL:
            return compile_const_decl(c, stmt->loc, &stmt->data.decl);
        case STMT_BLOCK:
            return compile_block(c, stmt->loc, &stmt->data.block, COMP_BLOCK_PLAIN, -1);
        case STMT_RETURN:
            return compile_return(c, stmt->loc, &stmt->data.ret);
        case STMT_IF:
            return compile_if(c, stmt->loc, &stmt->data.stmt_if);
        case STMT_ELIF:
            return -1;
        case STMT_WHILE:
            return compile_while(c, stmt->loc, &stmt->data.stmt_while);
        case STMT_REPEAT:
            return compile_repeat(c, stmt->loc, &stmt->data.stmt_while);
        case STMT_FOR:
            return compile_for(c, stmt->loc, &stmt->data.stmt_for);
        case STMT_BREAK:
            return compile_break(c, stmt->loc);
        case STMT_CONTINUE:
            return compile_continue(c, stmt->loc);
    }

    return fh_compiler_error(c, stmt->loc, "invalid statement node type: %d", stmt->type);
}

static int compile_block(struct fh_compiler *c, struct fh_src_loc loc,
                         struct fh_p_stmt_block *block, enum compiler_block_type block_type,
                         int32_t block_start_addr) {
    struct func_info *fi = get_cur_func_info(c, loc);
    if (!fi)
        return -1;

    struct block_info *bi = new_block_info(fi);
    if (!bi)
        return fh_compiler_error(c, loc, "out of memory");

    bi->type = block_type;
    bi->start_addr = block_start_addr;
    bi->parent_num_regs = get_top_var_reg(c, loc) + 1;
    // Blocks compiled below push onto the same stack and may move it, so
    // keep the index, not the pointer.
    const int bi_index = block_info_stack_size(&fi->blocks) - 1;

    for (int i = 0; i < block->stmt_vector.length; i++) {
        struct fh_p_stmt *s = block->stmt_vector.data[i];
        if (compile_stmt(c, s) < 0)
            return -1;
    }
    bi = block_info_stack_item(&fi->blocks, bi_index);
    if (!bi)
        return fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: lost block info");

    const int close_from = get_close_upvals_operand(c, loc, bi->parent_num_regs);
    if (close_from < 0)
        return -1;
    switch (bi->type) {
        case COMP_BLOCK_WHILE:
            if (add_instr(c, loc,
                          MAKE_INSTR_AS(OPC_JMP, close_from,
                                        bi->start_addr - get_cur_pc(c, loc) - 1)) < 0)
                return -1;
            break;
        case COMP_BLOCK_FUNC:
            // OPC_RET closes everything the frame still has open
            break;

        case COMP_BLOCK_FOR:
            // The body of a for or repeat loop. The loop itself emits the
            // step/test and the back edge, but every round must still get
            // its own copy of the variables declared in the body: close
            // them here, as COMP_BLOCK_WHILE does in its back edge, or a
            // closure made in this round keeps pointing at a register that
            // the next round (or the code after the loop) overwrites.
        case COMP_BLOCK_PLAIN:
            if (close_from > 0) {
                if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, close_from, 0)) < 0)
                    return -1;
            }
            break;
    }
    free_var_regs(c, loc, bi->parent_num_regs);
    // The block has ended: break/continue after it must not find it any
    // more (get_cur_loop_block_info() walks this stack from the top).
    block_info_stack_set_size(&fi->blocks, bi_index);
    return 0;
}

/*
 * Peephole optimization: remove redundant MOV instructions.
 *
 * Jump offsets are already baked in by the time this runs, so an instruction
 * cannot simply be dropped: every OPC_JMP that steps over the hole would then
 * land one instruction too far. Deciding what to remove, remapping the jumps
 * and only then compacting keeps the two in step. The source locations go the
 * same way: code_src_loc holds one entry per instruction, and an entry left
 * behind for a removed instruction gives every later one the location of the
 * instruction before it.
 */

/* A test or compare runs the instruction after it, or skips it. */
static bool peephole_skips_next(const uint32_t instr) {
    const int op = (int)GET_INSTR_OP(instr);
    return op == OPC_TEST || op == OPC_FORLOOP || (op >= OPC_CMP_EQ && op <= OPC_CMP_GEF);
}

/* Marks the instructions that can be reached other than by falling through
 * from the one before: a jump's target, and the instruction after the one a
 * test skips. */
static void peephole_mark_entries(const uint32_t *instrs, const int size, bool *entry) {
    for (int i = 0; i < size; i++) {
        int target = -1;
        if (GET_INSTR_OP(instrs[i]) == OPC_JMP)
            target = i + 1 + GET_INSTR_RS(instrs[i]);
        else if (peephole_skips_next(instrs[i]))
            target = i + 2;
        if (target >= 0 && target < size)
            entry[target] = true;
    }
}

/* Marks the MOVs that change nothing:
 *  - MOV Ra, Ra, a move to itself;
 *  - MOV Rb, Ra right after MOV Ra, Rb, which only undoes nothing when the
 *    first one ran: not when a jump or a skipped instruction leads to it. */
static void peephole_mark_removed(const uint32_t *instrs, const int size, const bool *entry,
                                  bool *removed) {
    for (int i = 0; i < size; i++) {
        if (GET_INSTR_OP(instrs[i]) != OPC_MOV)
            continue;
        const int ra = (int)GET_INSTR_RA(instrs[i]);
        const int rb = (int)GET_INSTR_RB(instrs[i]);
        if (ra == rb) {
            removed[i] = true;
            continue;
        }
        if (i + 1 < size && !entry[i + 1] && GET_INSTR_OP(instrs[i + 1]) == OPC_MOV &&
            ra == (int)GET_INSTR_RB(instrs[i + 1]) && rb == (int)GET_INSTR_RA(instrs[i + 1])) {
            removed[i + 1] = true;
            i++;
        }
    }
}

/* Where every address ends up; returns the new code size. new_addr has one
 * slot more than the code: a jump may target the address just past the last
 * instruction, and that has to map to the new end. A removed instruction maps
 * to whatever follows it, which is what a jump that targeted it now reaches. */
static int peephole_new_addrs(const bool *removed, const int size, int *new_addr) {
    int next = 0;
    for (int i = 0; i < size; i++) {
        new_addr[i] = next;
        if (!removed[i])
            next++;
    }
    new_addr[size] = next;
    return next;
}

/* The source locations of the kept instructions, in a new buffer. */
static int peephole_drop_src_locs(struct fh_buffer *src_loc, const bool *removed, const int size) {
    struct fh_buffer kept;
    fh_init_buffer(&kept);
    struct fh_src_loc loc = fh_make_src_loc(0, 0, 0);
    struct fh_src_loc last = loc;
    const char *p = src_loc->p;
    const char *end = p + src_loc->size;
    for (int i = 0; i < size && p != NULL; i++) {
        p = fh_decode_src_loc(p, (int)(end - p), &loc, 1);
        if (removed[i])
            continue;
        if (fh_encode_src_loc_change(&kept, &last, &loc) < 0)
            p = NULL;
        last = loc;
    }
    if (p == NULL || fh_buf_shrink_to_fit(&kept) < 0) {
        fh_destroy_buffer(&kept);
        return -1;
    }
    fh_destroy_buffer(src_loc);
    *src_loc = kept;
    return 0;
}

/* Rewrites the jumps while the old addresses still hold, then compacts. */
static void peephole_apply(struct code_stack *code, const bool *removed, const int *new_addr) {
    const int size = code_stack_size(code);
    uint32_t *instrs = code_stack_data(code);
    for (int i = 0; i < size; i++) {
        if (removed[i] || GET_INSTR_OP(instrs[i]) != OPC_JMP)
            continue;
        int target = i + 1 + GET_INSTR_RS(instrs[i]);
        if (target < 0)
            target = 0;
        if (target > size)
            target = size;
        const int diff = new_addr[target] - new_addr[i] - 1;
        instrs[i] &= ~INSTR_RS_MASK;
        instrs[i] |= PLACE_INSTR_RS(diff);
    }
    int write_idx = 0;
    for (int i = 0; i < size; i++) {
        if (!removed[i])
            instrs[write_idx++] = instrs[i];
    }
    code_stack_set_size(code, write_idx);
}

static void peephole_optimize(struct func_info *fi) {
    const int size = code_stack_size(&fi->code);
    if (size < 2)
        return;
    const uint32_t *instrs = code_stack_data(&fi->code);
    bool *entry = calloc((size_t)size, sizeof(bool));
    bool *removed = calloc((size_t)size, sizeof(bool));
    int *new_addr = malloc(((size_t)size + 1) * sizeof(int));
    /* skipping the pass is always safe; a half-applied one is not, so the
     * locations, the one step that can fail, go before the code changes */
    if (entry && removed && new_addr) {
        peephole_mark_entries(instrs, size, entry);
        peephole_mark_removed(instrs, size, entry, removed);
        if (peephole_new_addrs(removed, size, new_addr) != size &&
            peephole_drop_src_locs(&fi->code_src_loc, removed, size) == 0)
            peephole_apply(&fi->code, removed, new_addr);
    }
    free(entry);
    free(removed);
    free(new_addr);
}

static int compile_func(struct fh_compiler *c, struct fh_src_loc loc,
                        struct fh_p_expr_func *func, struct fh_func_def *func_def,
                        struct func_info *parent) {
    struct func_info *fi = new_func_info(c, loc, parent);
    if (!fi) {
        fh_compiler_error(c, loc, "out of memory");
        goto err;
    }

    for (int i = 0; i < func_def->n_params; i++) {
        if (alloc_reg(c, loc, func->params[i]) < 0)
            goto err;
    }

    // Generate initialization code for default parameters
    // For each parameter with a default, generate: if (param == null) param = default_value
    for (int i = 0; i < func_def->n_params; i++) {
        if (func->default_values && func->default_values[i]) {
            // Get parameter register
            int param_reg = get_var_reg(c, loc, func->params[i]);
            if (param_reg < 0) goto err;

            // Compile default value to a temporary register
            int default_reg = compile_expr(c, func->default_values[i]);
            if (default_reg < 0) goto err;

            // Generate conditional assignment: if param is null, set to default
            // Use OPC_ISNULL to check, then MOV to assign
            // Actually, simpler: just always assign if value is null
            // We'll use: TEST_NULL param_reg, skip_label; MOV param_reg, default_reg; skip_label:

            // For simplicity, always check and assign
            // Skip if not null: we need a conditional jump
            // Let's use a simpler approach: unconditional default assignment at function start
            // if argc < param_index, then assign default

            // Actually, the VM already initializes missing params to NULL
            // So we just need: if (param == null) param = default

            // Compile: param = (param == null) ? default : param
            // Or simpler: if param is null, mov default into it

            // For now, let's use a simple approach: compile the default into a temp,
            // then check param for null and assign if needed
            // This requires conditional logic which is complex

            // Simplest working approach: Just always evaluate and assign defaults
            // Users can work around this by not passing arguments
            // But this doesn't give true default parameter behavior

            // Check if param is null by comparing with null constant
            int null_reg = alloc_reg(c, loc, TMP_VARIABLE);
            if (null_reg < 0) goto err;

            // Load null into null_reg
            if (add_instr(c, loc, MAKE_INSTR_AB(OPC_LDNULL, null_reg, 0)) < 0)
                goto err;

            // Compare param with null: CMP_EQ invert, rb, rc
            // If param == null, skip next instruction (skip the jmp)
            // If param != null, don't skip, execute the jmp to skip default assignment
            if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_CMP_EQ, 0, param_reg, null_reg)) < 0)
                goto err;

            free_reg(c, loc, null_reg);

            // If param is NOT null, skip the default assignment
            int jmp_skip_default = get_cur_pc(c, loc);
            if (add_instr(c, loc, MAKE_INSTR_AS(OPC_JMP, 0, 0)) < 0)
                goto err;

            // Param is null, assign default value
            if (add_instr(c, loc, MAKE_INSTR_AB(OPC_MOV, param_reg, default_reg)) < 0)
                goto err;

            if (RK_IS_REG(default_reg))
                free_reg(c, loc, default_reg);

            // Set jump target to skip default assignment
            if (set_jmp_target(c, loc, jmp_skip_default, get_cur_pc(c, loc)) < 0)
                goto err;
        }
    }

    if (compile_block(c, loc, &func->body, COMP_BLOCK_FUNC, -1) < 0)
        goto err;

    struct fh_p_stmt *last_stmt = func->body.stmt_vector.length > 0
                                      ? func->body.stmt_vector.data[func->body.stmt_vector.length - 1]
                                      : NULL;

    if (!last_stmt || last_stmt->type != STMT_RETURN) {
        if (add_instr(c, loc, MAKE_INSTR_AB(OPC_RET, 0, 0)) < 0)
            goto err;
    }

    if (code_stack_shrink_to_fit(&fi->code) < 0
        || value_stack_shrink_to_fit(&fi->consts) < 0
        || fh_buf_shrink_to_fit(&fi->code_src_loc) < 0) {
        fh_compiler_error(c, loc, "out of memory");
        goto err;
    }

    func_def->n_regs = fi->num_regs;

    // Peephole optimization: remove redundant instructions
    peephole_optimize(fi);

    func_def->code_size = code_stack_size(&fi->code);
    func_def->code = code_stack_data(&fi->code);
    code_stack_init(&fi->code);

    func_def->n_consts = value_stack_size(&fi->consts);
    func_def->consts = value_stack_data(&fi->consts);
    value_stack_init(&fi->consts);

    func_def->n_upvals = upval_def_stack_size(&fi->upvals);
    func_def->upvals = upval_def_stack_data(&fi->upvals);
    upval_def_stack_init(&fi->upvals);

    func_def->code_src_loc_size = fi->code_src_loc.size;
    func_def->code_src_loc = fi->code_src_loc.p;
    fh_init_buffer(&fi->code_src_loc);

    pop_func_info(c);
    return 0;

err:
    pop_func_info(c);
    return -1;
}

static int compile_named_func(struct fh_compiler *c,
                              struct fh_p_named_func *func, struct fh_func_def *func_def) {
    if (compile_func(c, func->loc, &func->func->data.func, func_def, NULL) < 0)
        return -1;

    if (func_info_stack_size(&c->funcs) > 0)
        return fh_compiler_error(c, func->loc, "INTERNAL COMPILER ERROR: function info was not cleared");

    return 0;
}

static const char *get_func_name(struct fh_compiler *c, struct fh_p_named_func *f) {
    const char *name = fh_get_ast_symbol(c->ast, f->name);
    if (!name) {
        fh_compiler_error(c, f->loc, "INTERNAL COMPILER ERROR: can't find function name");
        return NULL;
    }
    return name;
}

/* Compile the chunk's global initializers into one `<globals>` function.
 *
 * A global used to be limited to whatever a compile-time evaluator could
 * fold, which ruled out the initializers people actually write: a closure,
 * a call, a map holding functions, or anything mentioning another global.
 * Now each initializer is ordinary compiled code -- `name = <expr>;` --
 * gathered into a function that fh_compile_input() runs once the chunk is
 * loaded, before anything else in it can be called.
 *
 * The names are already declared (as null) by the time this runs, so an
 * initializer resolves them as globals, and every function in the chunk is
 * already compiled, so an initializer may call one. Initializers run in
 * declaration order, which is what makes `let b = a + 1;` after
 * `let a = 1;` work and what leaves a forward reference reading null.
 */
static int compile_globals_init(struct fh_compiler *c, struct fh_func_def *func_def) {
    const struct fh_p_global_var *first = c->ast->global_vars_vector->data[0];
    const struct fh_src_loc func_loc = first->loc;

    struct func_info *fi = new_func_info(c, func_loc, NULL);
    if (!fi) {
        fh_compiler_error(c, func_loc, "out of memory");
        return -1;
    }

    for (int i = 0; i < c->ast->global_vars_vector->length; i++) {
        const struct fh_p_global_var *gv = c->ast->global_vars_vector->data[i];
        const struct fh_src_loc loc = gv->loc;

        const char *name = fh_get_ast_symbol(c->ast, gv->name);
        if (!name) {
            fh_compiler_error(c, loc, "INTERNAL COMPILER ERROR: can't find global variable name");
            goto err;
        }

        const int k = add_const_string_cstr(c, loc, name);
        if (k < 0)
            goto err;

        /* No initializer at all leaves the null the declaration pass set. */
        if (!gv->init_val)
            continue;

        const int src_rk = compile_expr(c, gv->init_val);
        if (src_rk < 0)
            goto err;

        const int name_rk = rk_from_const(c, loc, k);
        if (name_rk < 0)
            goto err;
        if (add_instr(c, loc, MAKE_INSTR_ABC(OPC_SETGLOBAL, 0, name_rk, src_rk)) < 0)
            goto err;

        free_tmp_regs(c, loc);
    }

    if (add_instr(c, func_loc, MAKE_INSTR_AB(OPC_RET, 0, 0)) < 0)
        goto err;

    if (code_stack_shrink_to_fit(&fi->code) < 0
        || value_stack_shrink_to_fit(&fi->consts) < 0
        || fh_buf_shrink_to_fit(&fi->code_src_loc) < 0) {
        fh_compiler_error(c, func_loc, "out of memory");
        goto err;
    }

    func_def->n_regs = fi->num_regs;

    peephole_optimize(fi);

    func_def->code_size = code_stack_size(&fi->code);
    func_def->code = code_stack_data(&fi->code);
    code_stack_init(&fi->code);

    func_def->n_consts = value_stack_size(&fi->consts);
    func_def->consts = value_stack_data(&fi->consts);
    value_stack_init(&fi->consts);

    func_def->n_upvals = upval_def_stack_size(&fi->upvals);
    func_def->upvals = upval_def_stack_data(&fi->upvals);
    upval_def_stack_init(&fi->upvals);

    func_def->code_src_loc_size = fi->code_src_loc.size;
    func_def->code_src_loc = fi->code_src_loc.p;
    fh_init_buffer(&fi->code_src_loc);

    pop_func_info(c);
    return 0;

err:
    pop_func_info(c);
    return -1;
}

/* Declares a global, as null, before anything is compiled, so that a
 * function body and an initializer alike resolve the name as a global no
 * matter what order they appear in. The value arrives later, from <globals>. */
static int declare_global(struct fh_compiler *c, const struct fh_p_global_var *gv) {
    const char *name = fh_get_ast_symbol(c->ast, gv->name);
    if (!name)
        return fh_compiler_error(c, gv->loc,
                                 "INTERNAL COMPILER ERROR: can't find global variable name");

    // A script's own global may take over a std namespace name.
    fh_claim_std_namespace(c->prog, name);

    // Check if already exists
    if (fh_get_global_var(c->prog, name))
        return fh_compiler_error(c, gv->loc, "global variable '%s' already exists", name);

    struct fh_value init_val = fh_new_null();
    if (fh_add_global_var(c->prog, name, &init_val) < 0)
        return fh_compiler_error(c, gv->loc, "out of memory");
    return 0;
}

/* f's docstring, if it has one, onto its closure, as a string of the
 * program's; fh -o prints it too. Out of memory, it was dropped. */
static int set_doc_string(struct fh_compiler *c, struct fh_p_named_func *f,
                          struct fh_closure *closure, const char *name) {
    char *doc = f->func->data.func.doc_string;
    closure->doc_string = NULL;
    if (!doc)
        return 0;
    closure->doc_string = fh_make_string(c->prog, true, doc);
    if (!closure->doc_string)
        return fh_compiler_error(c, f->loc, "out of memory");
    if (fh_dump_doc) {
        printf("documentation for function '%s' in %s:%d:%d: %s\n", name,
               fh_get_symbol_name(&c->prog->src_file_names, f->loc.file_id), f->loc.line,
               f->loc.col, doc);
    }
    free(doc);
    f->func->data.func.doc_string = NULL; // fh_free_expr() frees it otherwise
    return 0;
}

/* A closure for f, among the program's functions, so that every function in
 * the chunk can call it. Its code is compiled once all are declared. */
static int declare_func(struct fh_compiler *c, struct fh_p_named_func *f) {
    const char *name = get_func_name(c, f);
    if (!name)
        return -1;
    if (fh_get_global_func_by_name(c->prog, name))
        return fh_compiler_error(c, f->loc, "function '%s' already exists", name);
    // Globals resolve before functions, so a namespace map named like
    // this function would hide it.
    fh_claim_std_namespace(c->prog, name);

    struct fh_func_def *func_def = new_func_def(c, f->loc, name, f->func->data.func.n_params);
    if (!func_def)
        return fh_compiler_error(c, f->loc, "out of memory");

    struct fh_closure *closure = fh_make_closure(c->prog, true, func_def);
    if (!closure)
        return fh_compiler_error(c, f->loc, "out of memory");
    if (set_doc_string(c, f, closure, name) < 0)
        return -1;

    if (fh_add_global_func(c->prog, closure) < 0)
        return fh_compiler_error(c, f->loc, "out of memory");
    return 0;
}

/* The code of every function declare_func() declared. */
static int compile_funcs(struct fh_compiler *c) {
    for (size_t i = 0; i < c->ast->func_vector->length; i++) {
        struct fh_p_named_func *f = c->ast->func_vector->data[i];

        const char *name = get_func_name(c, f);
        if (!name)
            return -1;
        struct fh_closure *closure = fh_get_global_func_by_name(c->prog, name);
        if (!closure)
            return fh_compiler_error(c, f->loc, "INTERNAL COMPILER ERROR: can't find function '%s'",
                                     name);
        if (compile_named_func(c, f, closure->func_def) < 0)
            return -1;
    }
    return 0;
}

/* <globals>, which runs the initializers. Last, so an initializer may call
 * any function in the chunk. */
static int make_globals_init(struct fh_compiler *c) {
    if (c->ast->global_vars_vector->length == 0)
        return 0;
    const struct fh_p_global_var *first = c->ast->global_vars_vector->data[0];

    struct fh_func_def *func_def = new_func_def(c, first->loc, "<globals>", 0);
    if (!func_def)
        return fh_compiler_error(c, first->loc, "out of memory");

    struct fh_closure *closure = fh_make_closure(c->prog, true, func_def);
    if (!closure)
        return fh_compiler_error(c, first->loc, "out of memory");
    closure->doc_string = NULL;

    if (compile_globals_init(c, func_def) < 0)
        return -1;

    /* Handed to fh_compile_input(), which runs it and clears the slot.
     * It is a GC root in the meantime -- nothing else refers to it. */
    c->prog->globals_init = closure;
    return 0;
}

/* Declares the chunk's global variables and functions, and counts in
 * *n_globals and *n_funcs those it did, until one fails. */
static int declare_all(struct fh_compiler *c, int *n_globals, int *n_funcs) {
    const vec_void_t *globals = c->ast->global_vars_vector;
    const vec_void_t *funcs = c->ast->func_vector;
    for (*n_globals = 0; *n_globals < globals->length; (*n_globals)++)
        if (declare_global(c, globals->data[*n_globals]) < 0)
            return -1;
    for (*n_funcs = 0; *n_funcs < funcs->length; (*n_funcs)++)
        if (declare_func(c, funcs->data[*n_funcs]) < 0)
            return -1;
    return 0;
}

/* Takes out of the program the chunk's first n_globals global variables and
 * n_funcs functions, which fh_compile() declared before it failed. Left
 * there, a function was called, its code never compiled, and the host
 * crashed; and the corrected chunk could not be compiled again: "global
 * variable 'x' already exists". */
static void undeclare(struct fh_compiler *c, const int n_globals, const int n_funcs) {
    for (int i = 0; i < n_globals; i++) {
        const struct fh_p_global_var *gv = c->ast->global_vars_vector->data[i];
        fh_remove_global_var(c->prog, fh_get_ast_symbol(c->ast, gv->name));
    }
    for (int i = 0; i < n_funcs; i++) {
        const struct fh_p_named_func *f = c->ast->func_vector->data[i];
        fh_remove_global_func(c->prog, fh_get_ast_symbol(c->ast, f->name));
    }
}

int fh_compile(struct fh_compiler *c, struct fh_ast *ast) {
    reset_compiler(c);
    c->ast = ast;

    // What is made here stays pinned until the program can reach it, and
    // the pins go whatever happens. A function declared twice returned
    // before they went, and left all made so far pinned for good.
    const int pin_state = fh_get_pin_state(c->prog);
    const unsigned claimed = c->prog->std_namespaces_claimed;
    int n_globals = 0;
    int n_funcs = 0;
    int ret = declare_all(c, &n_globals, &n_funcs);
    if (ret == 0)
        ret = compile_funcs(c);
    if (ret == 0)
        ret = make_globals_init(c);
    if (ret < 0) {
        undeclare(c, n_globals, n_funcs);
        fh_unclaim_std_namespaces(c->prog, claimed);
    }
    fh_restore_pin_state(c->prog, pin_state);
    return ret;
}
