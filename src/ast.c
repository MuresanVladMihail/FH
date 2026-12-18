/* ast.c */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "ast.h"

struct fh_ast *fh_new_ast(struct fh_symtab *file_names) {
    struct fh_ast *ast = malloc(sizeof(struct fh_ast));
    if (!ast)
        return NULL;
    ast->func_vector = malloc(sizeof(vec_void_t));
    vec_init(ast->func_vector);

    ast->global_vars_vector = malloc(sizeof(vec_void_t));
    vec_init(ast->global_vars_vector);

    ast->file_names = file_names;
    fh_init_symtab(&ast->symtab);
    fh_init_buffer(&ast->string_pool);
    return ast;
}

void fh_free_ast(struct fh_ast *ast) {
    fh_free_named_func_vector(ast->func_vector);
    vec_deinit(ast->func_vector);
    free(ast->func_vector);

    fh_free_global_vars_vector(ast->global_vars_vector);
    vec_deinit(ast->global_vars_vector);
    free(ast->global_vars_vector);

    fh_destroy_buffer(&ast->string_pool);
    fh_destroy_symtab(&ast->symtab);
    free(ast);
}

const char *fh_get_ast_symbol(struct fh_ast *ast, const fh_symbol_id id) {
    return fh_get_symbol_name(&ast->symtab, id);
}

const char *fh_get_ast_string(struct fh_ast *ast, fh_string_id id) {
    return ast->string_pool.p + id;
}

fh_symbol_id fh_add_ast_file_name(struct fh_ast *ast, const char *filename) {
    return fh_add_symbol(ast->file_names, filename);
}

const char *fh_get_ast_file_name(struct fh_ast *ast, fh_symbol_id file_id) {
    return fh_get_symbol_name(ast->file_names, file_id);
}

/* node creation */

struct fh_p_named_func *fh_new_named_func(struct fh_ast *ast, struct fh_src_loc loc) {
    UNUSED(ast);
    struct fh_p_named_func *func = malloc(sizeof(struct fh_p_named_func));
    if (!func)
        return NULL;
    func->next = NULL;
    func->loc = loc;
    return func;
}

struct fh_p_global_var *fh_new_global_var(struct fh_ast *ast, struct fh_src_loc loc) {
    UNUSED(ast);
    struct fh_p_global_var *var = malloc(sizeof(struct fh_p_global_var));
    if (!var)
        return NULL;
    var->next = NULL;
    var->loc = loc;
    var->init_val = NULL;
    return var;
}

struct fh_p_expr *fh_new_expr(struct fh_ast *ast, struct fh_src_loc loc, enum fh_expr_type type, size_t extra_size) {
    UNUSED(ast);
    // zeroed, so a node the parser abandons half-built frees cleanly
    struct fh_p_expr *expr = calloc(1, sizeof(struct fh_p_expr) + extra_size);
    if (!expr)
        return NULL;
    expr->next = NULL;
    expr->type = type;
    expr->loc = loc;
    expr->height = 1;
    return expr;
}

struct fh_p_stmt *fh_new_stmt(struct fh_ast *ast, struct fh_src_loc loc, enum fh_stmt_type type, size_t extra_size) {
    UNUSED(ast);
    // zeroed, so a node the parser abandons half-built frees cleanly
    struct fh_p_stmt *stmt = calloc(1, sizeof(struct fh_p_stmt) + extra_size);
    if (!stmt)
        return NULL;
    stmt->next = NULL;
    stmt->type = type;
    stmt->loc = loc;
    stmt->height = 1;
    return stmt;
}

/* node utility functions */
int fh_expr_list_size(struct fh_p_expr *list) {
    int n = 0;
    for (struct fh_p_expr *e = list; e != NULL; e = e->next)
        n++;
    return n;
}

int fh_stmt_list_size(struct fh_p_stmt *list) {
    int n = 0;
    for (struct fh_p_stmt *s = list; s != NULL; s = s->next)
        n++;
    return n;
}

/*
 * Heights. A node's is 1 more than its tallest child's, and a leaf's is 1:
 * how deep the compiler, and fh_free_expr(), will recurse into it. The
 * parser sets each as it builds the node, from its children's, which are
 * set by then, and so keeps every tree under its nesting limit.
 */

static int max_height(const int a, const int b) { return a > b ? a : b; }

static int expr_height(const struct fh_p_expr *expr) { return expr ? expr->height : 0; }

static int stmt_height(const struct fh_p_stmt *stmt) { return stmt ? stmt->height : 0; }

static int expr_list_height(const struct fh_p_expr *list) {
    int height = 0;
    for (const struct fh_p_expr *e = list; e != NULL; e = e->next)
        height = max_height(height, e->height);
    return height;
}

static int block_height(const struct fh_p_stmt_block *block) {
    int height = 0;
    for (int i = 0; i < block->stmt_vector.length; i++)
        height = max_height(height, stmt_height(block->stmt_vector.data[i]));
    return height;
}

static int func_height(const struct fh_p_expr_func *func) {
    int height = block_height(&func->body);
    for (int i = 0; func->default_values && i < func->n_params; i++)
        height = max_height(height, expr_height(func->default_values[i]));
    return height;
}

static int expr_children_height(const struct fh_p_expr *expr) {
    switch (expr->type) {
    case EXPR_UN_OP:
        return expr_height(expr->data.un_op.arg);
    case EXPR_BIN_OP:
        return max_height(expr_height(expr->data.bin_op.left),
                          expr_height(expr->data.bin_op.right));
    case EXPR_INDEX:
    case EXPR_OPTIONAL_INDEX:
        return max_height(expr_height(expr->data.index.container),
                          expr_height(expr->data.index.index));
    case EXPR_FUNC_CALL:
        return max_height(expr_height(expr->data.func_call.func),
                          expr_list_height(expr->data.func_call.arg_list));
    case EXPR_METHOD_CALL:
        return max_height(expr_height(expr->data.method_call.object),
                          expr_list_height(expr->data.method_call.arg_list));
    case EXPR_ARRAY_LIT:
        return expr_list_height(expr->data.array_lit.elem_list);
    case EXPR_MAP_LIT:
        return expr_list_height(expr->data.map_lit.elem_list);
    case EXPR_FUNC:
        return func_height(&expr->data.func);
    case EXPR_POST_INC:
    case EXPR_POST_DEC:
        return expr_height(expr->data.postfix.arg);
    default:
        return 0;
    }
}

/* Sets expr's height from its children's, and returns it. */
int fh_update_expr_height(struct fh_p_expr *expr) {
    expr->height = 1 + expr_children_height(expr);
    return expr->height;
}

/* An if's elifs are not parsed as statements of their own, and have no height
 * set: their test and statement do. */
static int if_height(const struct fh_p_stmt_if *stmt_if) {
    int height = max_height(expr_height(stmt_if->test), stmt_height(stmt_if->true_stmt));
    height = max_height(height, stmt_height(stmt_if->false_stmt));
    for (size_t i = 0; i < stmt_if->num_elif_stmts; i++) {
        const struct fh_p_stmt_elif *elif = &stmt_if->elif_stmt[i]->data.stmt_elif;
        height =
            max_height(height, 1 + max_height(expr_height(elif->test), stmt_height(elif->stmt)));
    }
    return height;
}

static int stmt_children_height(const struct fh_p_stmt *stmt) {
    const struct fh_p_stmt_for *f = &stmt->data.stmt_for;
    switch (stmt->type) {
    case STMT_EXPR:
        return expr_height(stmt->data.expr);
    case STMT_VAR_DECL:
    case STMT_CONST_DECL:
        return expr_height(stmt->data.decl.val);
    case STMT_RETURN:
        return expr_height(stmt->data.ret.val);
    case STMT_BLOCK:
        return block_height(&stmt->data.block);
    case STMT_IF:
        return if_height(&stmt->data.stmt_if);
    case STMT_ELIF:
        return max_height(expr_height(stmt->data.stmt_elif.test),
                          stmt_height(stmt->data.stmt_elif.stmt));
    case STMT_WHILE:
    case STMT_REPEAT:
        return max_height(expr_height(stmt->data.stmt_while.test),
                          stmt_height(stmt->data.stmt_while.stmt));
    case STMT_FOR:
        return max_height(max_height(stmt_height(f->init), expr_height(f->test)),
                          max_height(expr_height(f->increment), stmt_height(f->stmt)));
    default:
        return 0;
    }
}

/* Sets stmt's height from its children's, and returns it. */
int fh_update_stmt_height(struct fh_p_stmt *stmt) {
    stmt->height = 1 + stmt_children_height(stmt);
    return stmt->height;
}

/* node destruction */

void fh_free_named_func(struct fh_p_named_func *func) {
    fh_free_expr(func->func);
    free(func);
}

void fh_free_named_func_vector(vec_void_t *vector) {
    for (int i = 0; i < vector->length; i++) {
        struct fh_p_named_func *f = (struct fh_p_named_func *) vector->data[i];
        fh_free_named_func(f);
    }
}

void fh_free_global_var(struct fh_p_global_var *var) {
    if (var->init_val)
        fh_free_expr(var->init_val);
    free(var);
}

void fh_free_global_vars_vector(vec_void_t *vector) {
    for (int i = 0; i < vector->length; i++) {
        struct fh_p_global_var *v = (struct fh_p_global_var *) vector->data[i];
        fh_free_global_var(v);
    }
}

void fh_free_expr_children(struct fh_p_expr *expr) {
    switch (expr->type) {
        case EXPR_NONE:
        case EXPR_VAR:
        case EXPR_CONST:
        case EXPR_NULL:
        case EXPR_BOOL:
        case EXPR_FLOAT:
        case EXPR_INTEGER:
        case EXPR_STRING:
            return;

        case EXPR_UN_OP:
            fh_free_expr(expr->data.un_op.arg);
            return;

        case EXPR_BIN_OP:
            fh_free_expr(expr->data.bin_op.left);
            fh_free_expr(expr->data.bin_op.right);
            return;

        case EXPR_INDEX:
        case EXPR_OPTIONAL_INDEX:
            fh_free_expr(expr->data.index.container);
            fh_free_expr(expr->data.index.index);
            return;

        case EXPR_FUNC_CALL:
            fh_free_expr(expr->data.func_call.func);
            fh_free_expr_list(expr->data.func_call.arg_list);
            return;

        case EXPR_METHOD_CALL:
            fh_free_expr(expr->data.method_call.object);
            fh_free_expr(expr->data.method_call.method);
            fh_free_expr_list(expr->data.method_call.arg_list);
            return;

        case EXPR_ARRAY_LIT:
            fh_free_expr_list(expr->data.array_lit.elem_list);
            return;

        case EXPR_MAP_LIT:
            fh_free_expr_list(expr->data.map_lit.elem_list);
            return;

        case EXPR_FUNC:
            // default_values (and params) point into the same allocation
            // as `expr` itself (see parse_func() in parser.c) and are
            // freed along with it below - but each non-NULL entry is its
            // own separately-allocated expression tree that needs freeing.
            for (int i = 0; i < expr->data.func.n_params; i++) {
                if (expr->data.func.default_values && expr->data.func.default_values[i])
                    fh_free_expr(expr->data.func.default_values[i]);
            }
            fh_free_block(expr->data.func.body);
            free(expr->data.func.doc_string);
            return;
        case EXPR_POST_INC:
        case EXPR_POST_DEC:
            fh_free_expr(expr->data.postfix.arg);
            return;
    }

    fprintf(stderr, "INTERNAL ERROR: unknown expression type '%d'\n", expr->type);
}

void fh_free_expr(struct fh_p_expr *expr) {
    if (expr) {
        fh_free_expr_children(expr);
        free(expr);
    }
}

void fh_free_expr_list(struct fh_p_expr *list) {
    struct fh_p_expr *e = list;
    while (e != NULL) {
        struct fh_p_expr *next = e->next;
        fh_free_expr(e);
        e = next;
    }
}

void fh_free_stmt_children(const struct fh_p_stmt *stmt) {
    switch (stmt->type) {
        case STMT_NONE:
        case STMT_EMPTY:
        case STMT_BREAK:
        case STMT_CONTINUE:
            return;

        case STMT_EXPR:
            fh_free_expr(stmt->data.expr);
            return;

        case STMT_VAR_DECL:
        case STMT_CONST_DECL:
            fh_free_expr(stmt->data.decl.val);
            return;

        case STMT_BLOCK:
            fh_free_block(stmt->data.block);
            return;

        case STMT_RETURN:
            fh_free_expr(stmt->data.ret.val);
            return;

        case STMT_IF:
            fh_free_expr(stmt->data.stmt_if.test);
            fh_free_stmt(stmt->data.stmt_if.true_stmt);
            fh_free_stmt(stmt->data.stmt_if.false_stmt);
            for (size_t i = 0; i < stmt->data.stmt_if.num_elif_stmts; i++) {
                fh_free_stmt(stmt->data.stmt_if.elif_stmt[i]);
            }
            return;

        case STMT_ELIF:
            fh_free_expr(stmt->data.stmt_elif.test);
            fh_free_stmt(stmt->data.stmt_elif.stmt);
            return;

        case STMT_REPEAT:
        case STMT_WHILE:
            fh_free_expr(stmt->data.stmt_while.test);
            fh_free_stmt(stmt->data.stmt_while.stmt);
            return;

        case STMT_FOR:
            fh_free_expr(stmt->data.stmt_for.test);
            fh_free_expr(stmt->data.stmt_for.increment);
            fh_free_stmt(stmt->data.stmt_for.stmt);
            fh_free_stmt(stmt->data.stmt_for.init);
            return;
    }

    fprintf(stderr, "INTERNAL ERROR: unknown statement type '%d'\n", stmt->type);
}

void fh_free_stmt(struct fh_p_stmt *stmt) {
    if (stmt) {
        fh_free_stmt_children(stmt);
        free(stmt);
    }
}

void fh_free_stmt_list(struct fh_p_stmt *list) {
    struct fh_p_stmt *s = list;
    while (s != NULL) {
        struct fh_p_stmt *next = s->next;
        fh_free_stmt(s);
        s = next;
    }
}

void fh_free_stmt_vector(vec_void_t *vector) {
    for (int i = 0; i < vector->length; i++) {
        struct fh_p_stmt *v = vector->data[i];
        fh_free_stmt(v);
    }
    vec_deinit(vector);
}

void fh_free_block(struct fh_p_stmt_block block) {
    fh_free_stmt_vector(&block.stmt_vector);
}

int fh_ast_visit_expr_nodes(struct fh_p_expr *expr, int (*visit)(struct fh_p_expr *expr, void *data), void *data) {
    int ret;
    struct fh_p_expr *e;

    if ((ret = visit(expr, data)) != 0)
        return ret;

    switch (expr->type) {
        case EXPR_NONE:
        case EXPR_VAR:
        case EXPR_CONST:
        case EXPR_NULL:
        case EXPR_BOOL:
        case EXPR_FLOAT:
        case EXPR_INTEGER:
        case EXPR_STRING:
        case EXPR_FUNC:
            return 0;

        case EXPR_UN_OP:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.un_op.arg, visit, data)) != 0)
                return ret;
            return 0;

        case EXPR_BIN_OP:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.bin_op.left, visit, data)) != 0)
                return ret;
            if ((ret = fh_ast_visit_expr_nodes(expr->data.bin_op.right, visit, data)) != 0)
                return ret;
            return 0;

        case EXPR_INDEX:
        case EXPR_OPTIONAL_INDEX:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.index.container, visit, data)) != 0)
                return ret;
            if ((ret = fh_ast_visit_expr_nodes(expr->data.index.index, visit, data)) != 0)
                return ret;
            return 0;

        case EXPR_FUNC_CALL:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.func_call.func, visit, data)) != 0)
                return ret;
            for (e = expr->data.func_call.arg_list; e != NULL; e = e->next) {
                if ((ret = fh_ast_visit_expr_nodes(e, visit, data)) != 0)
                    return ret;
            }
            return 0;

        case EXPR_METHOD_CALL:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.method_call.object, visit, data)) != 0)
                return ret;
            for (e = expr->data.method_call.arg_list; e != NULL; e = e->next) {
                if ((ret = fh_ast_visit_expr_nodes(e, visit, data)) != 0)
                    return ret;
            }
            return 0;

        case EXPR_ARRAY_LIT:
            for (e = expr->data.array_lit.elem_list; e != NULL; e = e->next) {
                if ((ret = fh_ast_visit_expr_nodes(e, visit, data)) != 0)
                    return ret;
            }
            return 0;

        case EXPR_MAP_LIT:
            for (e = expr->data.map_lit.elem_list; e != NULL; e = e->next) {
                if ((ret = fh_ast_visit_expr_nodes(e, visit, data)) != 0)
                    return ret;
            }
            return 0;
        case EXPR_POST_INC:
        case EXPR_POST_DEC:
            if ((ret = fh_ast_visit_expr_nodes(expr->data.postfix.arg, visit, data)) != 0)
                return ret;
            return 0;
    }

    fprintf(stderr, "INTERNAL ERROR: unknown expression type '%d'\n", expr->type);
    return 0;
}
