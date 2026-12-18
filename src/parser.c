/* parser.c */

#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include "parser.h"
#include "ast.h"
#include "parser_stacks.h"

/* The most parameters a function may have. */
#define FH_MAX_FUNC_PARAMS 64

/*
 * How deeply statements and expressions may nest. Each parenthesis, block,
 * statement in a statement, function body and operator in a chain such as
 * a + b + c is a level. The parser, the compiler and fh_free_expr() recurse
 * once a level or so, and a program nested much deeper overflowed the C
 * stack: a crash, which eval() let a script inflict on its host.
 */
#define FH_MAX_NESTING 200

/* How deeply files may include one another. A file that included itself
 * opened the next copy of itself until no file descriptor was left. */
#define FH_MAX_INCLUDE_DEPTH 64

static struct fh_p_stmt_block *parse_block(struct fh_parser *p, struct fh_token *tok,
                                           struct fh_p_stmt_block *block);

static struct fh_p_expr *parse_func(struct fh_parser *p, bool is_named);

static struct fh_p_expr *parse_expr(struct fh_parser *p, bool consume_stop, char *stop_chars);

static struct fh_p_stmt *parse_stmt(struct fh_parser *p);

static void reset_parser(struct fh_parser *p);

void fh_init_parser(struct fh_parser *p, struct fh_program *prog) {
    p->prog = prog;
    fh_init_buffer(&p->tmp_buf);
    p->tokenizer = NULL;
    reset_parser(p);
}

void fh_destroy_parser(struct fh_parser *p) {
    reset_parser(p);
    fh_destroy_buffer(&p->tmp_buf);
}

static void close_tokenizer(struct fh_parser *p) {
    struct fh_tokenizer *next = p->tokenizer->next;
    fh_close_input(p->tokenizer->in);
    fh_free_tokenizer(p->tokenizer);
    p->tokenizer = next;
}

static void reset_parser(struct fh_parser *p) {
    p->ast = NULL;
    p->depth = 0;
    p->tmp_buf.size = 0;
    p->has_saved_tok = 0;
    p->semicolon_at_eof = false;
    p->last_loc = fh_make_src_loc(-1, 0, 0);
    while (p->tokenizer) {
        close_tokenizer(p);
    }
}

/* An error at loc. Before the first file is open there is no place to give:
 * its name was passed to "%s" as NULL. */
void *fh_parse_error(struct fh_parser *p, struct fh_src_loc loc, char *fmt, ...) {
    char str[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(str, sizeof(str), fmt, ap);
    va_end(ap);

    const char *file = fh_get_ast_file_name(p->ast, loc.file_id);
    if (file)
        fh_set_error(p->prog, "%s:%d:%d: %s", file, loc.line, loc.col, str);
    else
        fh_set_error(p->prog, "%s", str);
    return NULL;
}

void *fh_parse_error_oom(struct fh_parser *p, struct fh_src_loc loc) {
    return fh_parse_error(p, loc, "out of memory");
}

void *fh_parse_error_expected(struct fh_parser *p, struct fh_src_loc loc, char *expected) {
    return fh_parse_error(p, loc, "expected %s", expected);
}

static int get_token(struct fh_parser *p, struct fh_token *tok) {
    if (p->has_saved_tok) {
        *tok = p->saved_tok;
        p->has_saved_tok = 0;
        p->last_loc = tok->loc;
        // printf("::: re-token '%s'  @%d:%d\n", fh_dump_token(p->ast, tok), tok->loc.line, tok->loc.col);
        return 0;
    }

    /* the last input was closed with the end of it: there is nothing more */
    if (!p->tokenizer) {
        tok->type = TOK_EOF;
        tok->loc = p->last_loc;
        return 0;
    }

    while (true) {
        if (fh_read_token(p->tokenizer, tok) < 0)
            return -1;
        if (tok_is_eof(tok)) {
            close_tokenizer(p);
            if (!p->tokenizer)
                break;
            continue;
        }
        break;
    }

    if (tok_is_eof(tok) && p->semicolon_at_eof) {
        p->semicolon_at_eof = false;
        tok->type = TOK_PUNCT;
        tok->data.punct = ';';
    }
    p->last_loc = tok->loc;
    //printf(":::::: token '%s'  @%d:%d\n", fh_dump_token(p->ast, tok), tok->loc.line, tok->loc.col);
    return 0;
}

static void unget_token(struct fh_parser *p, const struct fh_token *tok) {
    if (p->has_saved_tok) {
        fprintf(stderr, "ERROR: can't unget token: buffer full\n");
        return;
    }
    p->saved_tok = *tok;
    p->has_saved_tok = 1;
}

static struct fh_p_expr *new_expr(struct fh_parser *p, struct fh_src_loc loc,
                                  enum fh_expr_type type, size_t extra_size) {
    struct fh_p_expr *expr = fh_new_expr(p->ast, loc, type, extra_size);
    if (!expr)
        return fh_parse_error_oom(p, loc);
    return expr;
}

static struct fh_p_stmt *new_stmt(struct fh_parser *p, struct fh_src_loc loc,
                                  enum fh_stmt_type type, size_t extra_size) {
    struct fh_p_stmt *stmt = fh_new_stmt(p->ast, loc, type, extra_size);
    if (!stmt)
        return fh_parse_error_oom(p, loc);
    return stmt;
}

/* parse_expr() and parse_stmt() go a level deeper, from the last token. */
static int enter_nesting(struct fh_parser *p) {
    if (p->depth >= FH_MAX_NESTING) {
        fh_parse_error(p, p->last_loc, "nesting too deep");
        return -1;
    }
    p->depth++;
    return 0;
}

/* Sets expr's height, from its children's, and fails over the limit. */
static int check_expr_height(struct fh_parser *p, struct fh_p_expr *expr) {
    if (fh_update_expr_height(expr) <= FH_MAX_NESTING)
        return 0;
    fh_parse_error(p, expr->loc, "nesting too deep");
    return -1;
}

static int check_stmt_height(struct fh_parser *p, struct fh_p_stmt *stmt) {
    if (fh_update_stmt_height(stmt) <= FH_MAX_NESTING)
        return 0;
    fh_parse_error(p, stmt->loc, "nesting too deep");
    return -1;
}

/* Pushes expr, whole, onto opns: on an error, it is there to be freed. */
static int push_operand(struct fh_parser *p, struct fh_p_expr **opns, struct fh_p_expr *expr) {
    push_opn(opns, expr);
    return check_expr_height(p, expr);
}

static int tok_is_op(struct fh_token *tok, const char *op) {
    if (tok->type != TOK_OP)
        return 0;

    if (!op)
        return 1;

    const char *tok_op = fh_get_token_op(tok);
    if (tok_op != NULL && strcmp(op, tok_op) == 0)
        return 1;
    return 0;
}

static int parse_expr_list(struct fh_parser *p, struct fh_p_expr **ret_list) {
    struct fh_token tok;

    if (get_token(p, &tok) < 0)
        return -1;

    struct fh_p_expr *list = NULL;
    struct fh_p_expr **list_tail = &list;
    int num_exprs = 0;

    if (!tok_is_punct(&tok, ')')) {
        unget_token(p, &tok);
        while (1) {
            struct fh_p_expr *e = parse_expr(p, false, ",)");
            if (!e)
                goto err;
            *list_tail = e;
            list_tail = &e->next;
            num_exprs++;

            if (get_token(p, &tok) < 0)
                goto err;
            if (tok_is_punct(&tok, ')'))
                break;
            if (tok_is_punct(&tok, ','))
                continue;
            fh_parse_error(p, tok.loc, "expected ',' or ')'");
            goto err;
        }
    }

    *ret_list = list;
    return num_exprs;

err:
    fh_free_expr_list(list);
    return -1;
}

static int parse_array_literal(struct fh_parser *p, struct fh_p_expr_array_lit *array_lit) {
    struct fh_token tok;

    if (get_token(p, &tok) < 0)
        return -1;

    array_lit->elem_list = NULL;
    struct fh_p_expr **list_tail = &array_lit->elem_list;

    if (!tok_is_punct(&tok, ']')) {
        unget_token(p, &tok);
        while (1) {
            struct fh_p_expr *e = parse_expr(p, false, ",]");
            if (!e)
                goto err;
            *list_tail = e;
            list_tail = &e->next;

            if (get_token(p, &tok) < 0)
                goto err;
            if (tok_is_punct(&tok, ']'))
                break;
            if (tok_is_punct(&tok, ',')) {
                if (get_token(p, &tok) < 0)
                    goto err;
                if (tok_is_punct(&tok, ']'))
                    break;
                unget_token(p, &tok);
                continue;
            }
            fh_parse_error(p, tok.loc, "expected ',' or ']'");
            goto err;
        }
    }

    return 0;

err:
    fh_free_expr_list(array_lit->elem_list);
    return -1;
}

static int parse_map_literal(struct fh_parser *p, struct fh_p_expr_map_lit *map_lit) {
    struct fh_token tok;

    if (get_token(p, &tok) < 0)
        return -1;

    map_lit->elem_list = NULL;
    struct fh_p_expr **list_tail = &map_lit->elem_list;

    if (!tok_is_punct(&tok, '}')) {
        unget_token(p, &tok);
        while (1) {
            // key
            struct fh_p_expr *e = parse_expr(p, true, ":");
            if (!e)
                goto err;
            *list_tail = e;
            list_tail = &e->next;

            // value
            e = parse_expr(p, false, ",}");
            if (!e)
                goto err;
            *list_tail = e;
            list_tail = &e->next;

            if (get_token(p, &tok) < 0)
                goto err;
            if (tok_is_punct(&tok, '}'))
                break;
            if (tok_is_punct(&tok, ',')) {
                if (get_token(p, &tok) < 0)
                    goto err;
                if (tok_is_punct(&tok, '}'))
                    break;
                unget_token(p, &tok);
                continue;
            }
            fh_parse_error(p, tok.loc, "expected ',' or '}'");
            goto err;
        }
    }

    return 0;

err:
    fh_free_expr_list(map_lit->elem_list);
    return -1;
}

static void dump_opn_stack(struct fh_parser *p, struct fh_p_expr *opns) {
    int size = opn_stack_size(&opns);
    printf("**** opn stack has %d elements\n", size);
    int i = 0;
    for (struct fh_p_expr *e = opns; e != NULL; e = e->next) {
        printf("[%d] ", size - i - 1);
        fh_dump_expr(p->ast, e);
        printf("\n");
        i++;
    }
}

static void dump_opr_stack(struct fh_parser *p, struct opr_info *oprs) {
    UNUSED(p);
    int size = opr_stack_size(&oprs);
    printf("**** opr stack has %d elements\n", size);
    int i = 0;
    for (struct opr_info *o = oprs; o != NULL; o = o->next) {
        printf("[%d] %s\n", size - i - 1, o->op->name);
        i++;
    }
}

/* op, at op_loc, applied to the operands on top of opns, onto opns in their
 * place. */
static int apply_operator(struct fh_parser *p, struct fh_src_loc loc, struct fh_p_expr **opns,
                          const struct fh_operator *op, struct fh_src_loc op_loc) {
    const bool binary = op->assoc == FH_ASSOC_LEFT || op->assoc == FH_ASSOC_RIGHT;
    if (!binary && op->assoc != FH_ASSOC_PREFIX) {
        fh_parse_error(p, loc, "bad operator assoc: %d", op->assoc);
        return -1;
    }
    if (opn_stack_size(opns) < (binary ? 2 : 1)) {
        fh_parse_error(p, loc, "syntax error");
        return -1;
    }
    struct fh_p_expr *expr = new_expr(p, op_loc, binary ? EXPR_BIN_OP : EXPR_UN_OP, 0);
    if (!expr) {
        fh_parse_error_oom(p, loc);
        return -1;
    }
    if (binary) {
        expr->data.bin_op.op = op->op;
        expr->data.bin_op.right = pop_opn(opns);
        expr->data.bin_op.left = pop_opn(opns);
    } else {
        expr->data.un_op.op = op->op;
        expr->data.un_op.arg = pop_opn(opns);
    }
    return push_operand(p, opns, expr);
}

/* Applies the operators on oprs to the operands on opns, while they bind at
 * least as tightly as stop_prec. */
static int resolve_expr_stack(struct fh_parser *p, struct fh_src_loc loc,
                              struct fh_p_expr **opns, struct opr_info **oprs, int32_t stop_prec) {
    while (*oprs != NULL) {
        struct fh_operator *op;
        struct fh_src_loc op_loc;
        opr_stack_top(oprs, &op, &op_loc);
        const int32_t op_prec = (op->assoc == FH_ASSOC_RIGHT) ? op->prec - 1 : op->prec;
        if (op_prec < stop_prec)
            return 0;
        pop_opr(oprs);
        if (apply_operator(p, loc, opns, op, op_loc) < 0)
            return -1;
    }
    return 0;
}

/* Is `c` one of the punctuation characters the caller asked us to stop at? */
static bool punct_is_stop(const char *stop_chars, char c) {
    if (!stop_chars)
        return false;
    for (const char *stop = stop_chars; *stop != '\0'; stop++) {
        if (*stop == c)
            return true;
    }
    return false;
}

static bool expr_is_lvalue(struct fh_p_expr *e) {
    if (!e) return false;
    return e->type == EXPR_VAR || e->type == EXPR_INDEX || e->type == EXPR_OPTIONAL_INDEX;
}

/*
 * container.name, after the '.', the container being the operand on top of
 * opns. The name's string used to be made first, and was left behind when
 * the stack then failed to give a container, out of memory.
 */
static int parse_field(struct fh_parser *p, struct fh_p_expr **opns, struct opr_info **oprs) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    if (!tok_is_symbol(&tok)) {
        fh_parse_error(p, tok.loc, "expected name");
        return -1;
    }
    if (resolve_expr_stack(p, tok.loc, opns, oprs, FUNC_CALL_PREC) < 0)
        return -1;
    struct fh_p_expr *container = pop_opn(opns);
    if (!container) {
        fh_parse_error(p, tok.loc, "syntax error (no container on stack!)");
        return -1;
    }

    const char *name = fh_get_token_symbol(p->ast, &tok);
    struct fh_p_expr *index = new_expr(p, tok.loc, EXPR_STRING, 0);
    struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_INDEX, 0);
    if (index)
        index->data.str = fh_buf_add_string(&p->ast->string_pool, name, strlen(name));
    if (!index || !expr || index->data.str < 0) {
        free(index);
        free(expr);
        fh_free_expr(container);
        fh_parse_error_oom(p, tok.loc);
        return -1;
    }
    expr->data.index.container = container;
    expr->data.index.index = index;
    return push_operand(p, opns, expr);
}

/*
 * result + piece, into result, for a string with ${...} in it: the pieces
 * make a chain as tall as there are of them. On an error, it frees both.
 */
static int append_piece(struct fh_parser *p, struct fh_src_loc loc, struct fh_p_expr **result,
                        struct fh_p_expr *piece) {
    if (*result == NULL) {
        *result = piece;
        return 0;
    }
    struct fh_p_expr *concat = new_expr(p, loc, EXPR_BIN_OP, 0);
    if (!concat) {
        fh_free_expr(piece);
        fh_free_expr(*result);
        *result = NULL;
        return -1;
    }
    concat->data.bin_op.op = '+';
    concat->data.bin_op.left = *result;
    concat->data.bin_op.right = piece;
    *result = concat;
    if (check_expr_height(p, concat) == 0)
        return 0;
    fh_free_expr(concat);
    *result = NULL;
    return -1;
}

static struct fh_p_expr *parse_expr(struct fh_parser *p, bool consume_stop, char *stop_chars) {
    struct fh_p_expr *opns = NULL;
    struct opr_info *oprs = NULL;
    char *interp_copy = NULL; // see the string case below
    bool expect_opn = true;
    if (enter_nesting(p) < 0)
        return NULL;

    while (1) {
        struct fh_token tok;
        if (get_token(p, &tok) < 0)
            goto err;

        /* function */
        if (tok_is_keyword(&tok, KW_FUNCTION)) {
            if (!expect_opn) {
                fh_parse_error_expected(p, tok.loc, "'(' or operator");
                goto err;
            }
            struct fh_p_expr *func = parse_func(p, false);
            if (!func)
                goto err;
            if (push_operand(p, &opns, func) < 0)
                goto err;
            expect_opn = false;
            continue;
        }

        /* symbol */
        if (tok_is_symbol(&tok)) {
            if (!expect_opn) {
                fh_parse_error_expected(p, tok.loc, "'(' or operator");
                goto err;
            }
            const char *sym_name = fh_get_ast_symbol(p->ast, tok.data.symbol_id);
            if (!sym_name) {
                fh_parse_error(p, tok.loc, "invalid symbol '%s'", fh_dump_token(p->ast, &tok));
                goto err;
            }

            struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_NONE, 0);
            if (!expr)
                goto err;

            if (strcmp(sym_name, "null") == 0) {
                expr->type = EXPR_NULL;
            } else if (strcmp(sym_name, "true") == 0) {
                expr->type = EXPR_BOOL;
                expr->data.b = true;
            } else if (strcmp(sym_name, "false") == 0) {
                expr->type = EXPR_BOOL;
                expr->data.b = false;
            } else {
                expr->type = EXPR_VAR;
                /* Check to see if we have a constant expression */
                if (fh_string_is_upper((char *) sym_name) == 0) {
                    expr->type = EXPR_CONST;
                }
                expr->data.var = tok.data.symbol_id;
            }
            if (push_operand(p, &opns, expr) < 0)
                goto err;
            expect_opn = false;
            continue;
        }

        /* ( expr... ) */
        if (tok_is_punct(&tok, '(')) {
            struct fh_p_expr *expr;
            if (expect_opn) {
                expr = parse_expr(p, true, ")");
                if (!expr)
                    goto err;
                expect_opn = false;
            } else {
                if (resolve_expr_stack(p, tok.loc, &opns, &oprs, FUNC_CALL_PREC) < 0)
                    goto err;
                struct fh_p_expr *func = pop_opn(&opns);
                if (!func) {
                    fh_parse_error(p, tok.loc, "syntax error (no function on stack!)");
                    goto err;
                }

                expr = new_expr(p, func->loc, EXPR_FUNC_CALL, 0);
                if (!expr) {
                    fh_free_expr(func);
                    goto err;
                }

                expr->data.func_call.func = func;
                if (parse_expr_list(p, &expr->data.func_call.arg_list) < 0) {
                    free(expr);
                    fh_free_expr(func);
                    goto err;
                }
            }

            if (push_operand(p, &opns, expr) < 0)
                goto err;
            continue;
        }
        /* object:method(args)
         *
         * ':' is also the separator in a map literal, where the key is parsed
         * with ':' as its stop char -- so a ':' that the caller is waiting
         * for is left alone, and `{"a": 1}` still parses as a map. */
        if (tok_is_punct(&tok, ':') && !expect_opn && !punct_is_stop(stop_chars, ':')) {
            struct fh_token name_tok;
            if (get_token(p, &name_tok) < 0)
                goto err;
            if (!tok_is_symbol(&name_tok)) {
                fh_parse_error(p, name_tok.loc, "expected a method name after ':'");
                goto err;
            }

            struct fh_p_expr *method = new_expr(p, name_tok.loc, EXPR_STRING, 0);
            if (!method)
                goto err;
            const char *method_str = fh_get_token_symbol(p->ast, &name_tok);
            method->data.str = fh_buf_add_string(&p->ast->string_pool,
                                                 method_str, strlen(method_str));
            if (method->data.str < 0) {
                free(method);
                fh_parse_error_oom(p, name_tok.loc);
                goto err;
            }

            struct fh_token paren_tok;
            if (get_token(p, &paren_tok) < 0) {
                fh_free_expr(method);
                goto err;
            }
            if (!tok_is_punct(&paren_tok, '(')) {
                fh_free_expr(method);
                fh_parse_error(p, paren_tok.loc,
                               "expected '(' -- ':' is only for calling a method, use '.' to read a field");
                goto err;
            }

            if (resolve_expr_stack(p, tok.loc, &opns, &oprs, FUNC_CALL_PREC) < 0) {
                fh_free_expr(method);
                goto err;
            }
            struct fh_p_expr *object = pop_opn(&opns);
            if (!object) {
                fh_free_expr(method);
                fh_parse_error(p, tok.loc, "syntax error (no object on stack!)");
                goto err;
            }

            struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_METHOD_CALL, 0);
            if (!expr) {
                fh_free_expr(object);
                fh_free_expr(method);
                goto err;
            }
            expr->data.method_call.object = object;
            expr->data.method_call.method = method;
            expr->data.method_call.arg_list = NULL;

            if (parse_expr_list(p, &expr->data.method_call.arg_list) < 0) {
                fh_free_expr(expr);
                goto err;
            }

            if (push_operand(p, &opns, expr) < 0)
                goto err;
            continue;
        }
        /* . */
        if (tok_is_punct(&tok, '.')) {
            if (expect_opn) {
                fh_parse_error(p, tok.loc, "unexpected '.'");
                goto err;
            }
            if (parse_field(p, &opns, &oprs) < 0)
                goto err;
            continue;
        }
        /* [ */
        if (tok_is_punct(&tok, '[')) {
            struct fh_p_expr *expr;
            if (expect_opn) {
                expr = new_expr(p, tok.loc, EXPR_ARRAY_LIT, 0);
                if (!expr)
                    goto err;
                if (parse_array_literal(p, &expr->data.array_lit) < 0) {
                    free(expr);
                    goto err;
                }
                expect_opn = false;
            } else {
                if (resolve_expr_stack(p, tok.loc, &opns, &oprs, FUNC_CALL_PREC) < 0)
                    goto err;
                struct fh_p_expr *container = pop_opn(&opns);
                if (!container) {
                    fh_parse_error(p, tok.loc, "syntax error (no container on stack!)");
                    goto err;
                }

                expr = new_expr(p, tok.loc, EXPR_INDEX, 0);
                if (!expr) {
                    fh_free_expr(container);
                    goto err;
                }
                expr->data.index.container = container;
                expr->data.index.index = parse_expr(p, true, "]");
                if (!expr->data.index.index) {
                    free(expr);
                    fh_free_expr(container);
                    goto err;
                }
            }

            if (push_operand(p, &opns, expr) < 0)
                goto err;
            continue;
        }
        /* { */
        if (tok_is_punct(&tok, '{')) {
            if (!expect_opn) {
                fh_parse_error(p, tok.loc, "unexpected '{'");
                goto err;
            }
            struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_MAP_LIT, 0);
            if (!expr)
                goto err;
            if (parse_map_literal(p, &expr->data.map_lit) < 0) {
                free(expr);
                goto err;
            }
            expect_opn = false;
            if (push_operand(p, &opns, expr) < 0)
                goto err;
            continue;
        }
        /* postfix prefix let a = 0; --/++a; */
        if (!expect_opn && tok.type == TOK_OP) {
            const char *opname = fh_get_token_op(&tok);
            if (opname && (strcmp(opname, "++") == 0 || strcmp(opname, "--") == 0)) {
                if (resolve_expr_stack(p, tok.loc, &opns, &oprs, FUNC_CALL_PREC) < 0)
                    goto err;

                struct fh_p_expr *arg = pop_opn(&opns);
                if (!arg) {
                    fh_parse_error(p, tok.loc, "syntax error (postfix %s with no operand)", opname);
                    goto err;
                }

                if (!expr_is_lvalue(arg)) {
                    fh_free_expr(arg);
                    fh_parse_error(p, tok.loc, "postfix %s expects a modifiable l-value", opname);
                    goto err;
                }

                struct fh_p_expr *post = new_expr(p, tok.loc, (opname[0] == '+') ? EXPR_POST_INC : EXPR_POST_DEC, 0);
                if (!post) {
                    fh_free_expr(arg);
                    goto err;
                }

                post->data.postfix.op = (opname[0] == '+') ? AST_OP_PRE_INC : AST_OP_PRE_DEC;
                post->data.postfix.arg = arg;

                if (push_operand(p, &opns, post) < 0)
                    goto err;
                expect_opn = false;
                continue;
            }
        }
        /* operator */
        if (tok_is_op(&tok, NULL)) {
            if (expect_opn) {
                struct fh_operator *op = fh_get_prefix_op(tok.data.op_name);
                if (!op) {
                    fh_parse_error(p, tok.loc, "unexpected '%s'", fh_dump_token(p->ast, &tok));
                    goto err;
                }
                if (push_opr(&oprs, op, tok.loc) < 0) {
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }
            } else {
                // Special handling for optional chaining operator ?.
                if (tok_is_op(&tok, "?.")) {
                    // Expect [ to follow
                    struct fh_token bracket_tok;
                    if (get_token(p, &bracket_tok) < 0)
                        goto err;
                    if (!tok_is_punct(&bracket_tok, '[')) {
                        fh_parse_error(p, bracket_tok.loc, "expected '[' after '?.'");
                        goto err;
                    }

                    // Resolve expression stack and pop container
                    if (resolve_expr_stack(p, tok.loc, &opns, &oprs, FUNC_CALL_PREC) < 0)
                        goto err;
                    struct fh_p_expr *container = pop_opn(&opns);
                    if (!container) {
                        fh_parse_error(p, tok.loc, "syntax error (no container on stack!)");
                        goto err;
                    }

                    // Create optional index expression
                    struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_OPTIONAL_INDEX, 0);
                    if (!expr) {
                        fh_free_expr(container);
                        goto err;
                    }
                    expr->data.index.container = container;
                    expr->data.index.index = parse_expr(p, true, "]");
                    if (!expr->data.index.index) {
                        free(expr);
                        fh_free_expr(container);
                        goto err;
                    }

                    if (push_operand(p, &opns, expr) < 0)
                        goto err;
                    expect_opn = false;
                    continue;
                }

                struct fh_operator *op = fh_get_binary_op(tok.data.op_name);
                if (!op) {
                    fh_parse_error_expected(p, tok.loc, "'(' or binary operator");
                    goto err;
                }
                if (resolve_expr_stack(p, tok.loc, &opns, &oprs, op->prec) < 0)
                    goto err;
                if (push_opr(&oprs, op, tok.loc) < 0) {
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }
                expect_opn = true;
            }
            continue;
        }
        /* number or integer */
        if (tok_is_number(&tok) || tok_is_integer(&tok)) {
            if (!expect_opn) {
                fh_parse_error_expected(p, tok.loc, "'(' or operator");
                goto err;
            }

            struct fh_p_expr *num;
            if (tok_is_integer(&tok)) {
                num = new_expr(p, tok.loc, EXPR_INTEGER, 0);
                if (!num)
                    goto err;
                num->data.i = tok.data.i;
            } else {
                num = new_expr(p, tok.loc, EXPR_FLOAT, 0);
                if (!num)
                    goto err;
                num->data.num = tok.data.num;
            }

            if (push_operand(p, &opns, num) < 0)
                goto err;
            expect_opn = false;
            continue;
        }
        /* string */
        if (tok_is_string(&tok)) {
            if (!expect_opn) {
                fh_parse_error_expected(p, tok.loc, "'(' or operator");
                goto err;
            }

            // Check for string interpolation ${...}
            const char *str_content = fh_get_ast_string(p->ast, tok.data.str);
            const char *interp_start = strstr(str_content, "${");

            if (interp_start == NULL) {
                // No interpolation - simple string
                struct fh_p_expr *str = new_expr(p, tok.loc, EXPR_STRING, 0);
                if (!str)
                    goto err;
                str->data.str = tok.data.str;
                if (push_operand(p, &opns, str) < 0)
                    goto err;
                expect_opn = false;
                continue;
            }

            // String interpolation - parse and build concatenation tree.
            //
            // str_content points into p->ast->string_pool, and every
            // fh_buf_add_string() below adds to that same pool: when it grows,
            // realloc() moves it and str_content/current/dollar would point
            // into freed memory. Walk a private copy instead.
            const size_t str_size = strlen(str_content) + 1;
            interp_copy = malloc(str_size); // no strdup(): not in C99
            if (interp_copy)
                memcpy(interp_copy, str_content, str_size);
            if (!interp_copy) {
                fh_parse_error_oom(p, tok.loc);
                goto err;
            }
            struct fh_p_expr *result = NULL;
            const char *current = interp_copy;

            while (current && *current) {
                const char *dollar = strstr(current, "${");

                if (dollar == NULL) {
                    // Remaining literal string
                    if (*current) {
                        struct fh_p_expr *lit = new_expr(p, tok.loc, EXPR_STRING, 0);
                        if (!lit) {
                            fh_free_expr(result);
                            goto err;
                        }
                        lit->data.str = fh_buf_add_string(&p->ast->string_pool, current, strlen(current));
                        if (lit->data.str < 0) {
                            free(lit);
                            fh_free_expr(result);
                            fh_parse_error_oom(p, tok.loc);
                            goto err;
                        }

                        if (append_piece(p, tok.loc, &result, lit) < 0)
                            goto err;
                    }
                    break;
                }

                // Add literal part before ${
                if (dollar > current) {
                    struct fh_p_expr *lit = new_expr(p, tok.loc, EXPR_STRING, 0);
                    if (!lit) {
                        fh_free_expr(result);
                        goto err;
                    }
                    size_t len = dollar - current;
                    lit->data.str = fh_buf_add_string(&p->ast->string_pool, current, len);
                    if (lit->data.str < 0) {
                        free(lit);
                        fh_free_expr(result);
                        fh_parse_error_oom(p, tok.loc);
                        goto err;
                    }

                    if (append_piece(p, tok.loc, &result, lit) < 0)
                        goto err;
                }

                // Find matching }
                const char *expr_start = dollar + 2;
                const char *expr_end = strchr(expr_start, '}');
                if (expr_end == NULL) {
                    fh_free_expr(result);
                    fh_parse_error(p, tok.loc, "unterminated ${...} in string interpolation");
                    goto err;
                }

                // Parse expression inside ${...}
                // For now, support variable names and simple expressions
                size_t expr_len = expr_end - expr_start;

                // Trim whitespace
                while (expr_len > 0 && isspace((unsigned char)*expr_start)) {
                    expr_start++;
                    expr_len--;
                }
                while (expr_len > 0 && isspace((unsigned char)expr_start[expr_len - 1])) {
                    expr_len--;
                }

                if (expr_len == 0) {
                    fh_free_expr(result);
                    fh_parse_error(p, tok.loc, "empty expression in ${...}");
                    goto err;
                }

                // Create expression node - for now just support variable names
                // TODO: Support full expressions by recursively calling parser
                char *expr_str = malloc(expr_len + 1);
                if (!expr_str) {
                    fh_free_expr(result);
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }
                memcpy(expr_str, expr_start, expr_len);
                expr_str[expr_len] = '\0';

                // Add variable name to symbol table
                fh_symbol_id sym_id = fh_add_symbol(&p->ast->symtab, expr_str);
                free(expr_str);

                if (sym_id < 0) {
                    fh_free_expr(result);
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }

                // Create variable expression
                struct fh_p_expr *expr = new_expr(p, tok.loc, EXPR_VAR, 0);
                if (!expr) {
                    fh_free_expr(result);
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }
                expr->data.var = sym_id;

                // Add expression to result
                if (append_piece(p, tok.loc, &result, expr) < 0)
                    goto err;

                current = expr_end + 1;
            }

            if (result == NULL) {
                // Empty interpolation resulted in empty string
                struct fh_p_expr *str = new_expr(p, tok.loc, EXPR_STRING, 0);
                if (!str)
                    goto err;
                str->data.str = fh_buf_add_string(&p->ast->string_pool, "", 0);
                if (str->data.str < 0) {
                    free(str);
                    fh_parse_error_oom(p, tok.loc);
                    goto err;
                }
                result = str;
            }

            free(interp_copy);
            interp_copy = NULL;
            if (push_operand(p, &opns, result) < 0)
                goto err;
            expect_opn = false;
            continue;
        }

        /* stop char */
        if (stop_chars != NULL && tok.type == TOK_PUNCT) {
            bool is_stop = false;
            for (char *stop = stop_chars; *stop != '\0'; stop++) {
                if ((uint8_t) *stop == tok.data.punct) {
                    is_stop = true;
                    break;
                }
            }
            if (is_stop) {
                if (!consume_stop)
                    unget_token(p, &tok);

                // printf("BEFORE:\n");
                // dump_opn_stack(p, opns);
                // dump_opr_stack(p, oprs);
                if (resolve_expr_stack(p, tok.loc, &opns, &oprs, INT32_MIN) < 0) {
                    goto err;
                }
                // printf("AFTER:\n");
                // dump_opn_stack(p, opns);
                // dump_opr_stack(p, oprs);

                if (opn_stack_size(&opns) > 1) {
                    dump_opn_stack(p, opns);
                    dump_opr_stack(p, oprs);
                    fh_parse_error(p, tok.loc, "syntax error (stack not empty!)");
                    goto err;
                }
                struct fh_p_expr *ret = pop_opn(&opns);
                if (!ret) {
                    fh_parse_error(p, tok.loc, "unexpected '%s'", fh_dump_token(p->ast, &tok));
                    goto err;
                }
                opr_stack_free(oprs);
                p->depth--;
                return ret;
            }
        }
        if (stop_chars && !consume_stop) {
            if (tok_is_eof(&tok)) {
                fh_parse_error_expected(p, p->last_loc, stop_chars);
                goto err;
            }
            fh_parse_error(p, p->last_loc, "missing '%s'", stop_chars);
            goto err;
        }

        /* unrecognized token */
        fh_parse_error(p, tok.loc, "unexpected '%s'", fh_dump_token(p->ast, &tok));
        goto err;
    }

err:
    free(interp_copy);
    fh_free_expr_list(opns);
    opr_stack_free(oprs);
    p->depth--;
    return NULL;
}

static struct fh_p_stmt *parse_stmt_elif(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_punct(&tok, '('))
        return fh_parse_error_expected(p, tok.loc, "'('");

    struct fh_p_stmt *stmt = new_stmt(p, tok.loc, STMT_ELIF, 0);
    if (!stmt)
        return NULL;
    stmt->data.stmt_elif.test = NULL;
    stmt->data.stmt_elif.stmt = NULL;

    stmt->data.stmt_elif.test = parse_expr(p, true, ")");
    if (!stmt->data.stmt_elif.test)
        goto err;

    stmt->data.stmt_elif.stmt = parse_stmt(p);
    if (!stmt->data.stmt_elif.stmt)
        goto err;

    return stmt;
err:
    fh_free_stmt(stmt);
    return NULL;
}

static struct fh_p_stmt *parse_stmt_if(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_punct(&tok, '('))
        return fh_parse_error_expected(p, tok.loc, "'('");

    struct fh_p_stmt *stmt = new_stmt(p, tok.loc, STMT_IF, 0);
    if (!stmt)
        return NULL;
    stmt->data.stmt_if.test = NULL;
    stmt->data.stmt_if.true_stmt = NULL;
    stmt->data.stmt_if.false_stmt = NULL;

    stmt->data.stmt_if.num_elif_stmts = 0;

    stmt->data.stmt_if.test = parse_expr(p, true, ")");
    if (!stmt->data.stmt_if.test)
        goto err;

    stmt->data.stmt_if.true_stmt = parse_stmt(p);
    if (!stmt->data.stmt_if.true_stmt)
        goto err;

    if (get_token(p, &tok) < 0)
        goto err;

    if (tok_is_keyword(&tok, KW_ELIF)) {
        while (tok_is_keyword(&tok, KW_ELIF)) {
            if (stmt->data.stmt_if.num_elif_stmts >= FH_MAX_NESTED_ELIF) {
                fh_parse_error(p, tok.loc, "Cannot parse more than 32 elifs statements");
                goto err;
            }

            stmt->data.stmt_if.elif_stmt[stmt->data.stmt_if.num_elif_stmts] = parse_stmt_elif(p);
            if (!stmt->data.stmt_if.elif_stmt[stmt->data.stmt_if.num_elif_stmts])
                goto err;

            //printf("No. of elif: %zu\n",stmt->data.stmt_if.num_elif_stmts);

            stmt->data.stmt_if.num_elif_stmts++;

            if (get_token(p, &tok) < 0)
                goto err;
        }

        if (tok_is_keyword(&tok, KW_ELSE)) {
            stmt->data.stmt_if.false_stmt = parse_stmt(p);
            if (!stmt->data.stmt_if.false_stmt)
                goto err;
        } else {
            unget_token(p, &tok);
            stmt->data.stmt_if.false_stmt = NULL;
        }
    } else if (tok_is_keyword(&tok, KW_ELSE)) {
        stmt->data.stmt_if.false_stmt = parse_stmt(p);
        if (!stmt->data.stmt_if.false_stmt)
            goto err;
    } else {
        unget_token(p, &tok);
        stmt->data.stmt_if.false_stmt = NULL;
    }
    return stmt;

err:
    fh_free_stmt(stmt);
    return NULL;
}

static struct fh_p_stmt *parse_stmt_while(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_punct(&tok, '('))
        return fh_parse_error_expected(p, tok.loc, "'('");

    struct fh_p_stmt *stmt = new_stmt(p, tok.loc, STMT_WHILE, 0);
    if (!stmt)
        return NULL;
    stmt->data.stmt_while.test = NULL;
    stmt->data.stmt_while.stmt = NULL;

    stmt->data.stmt_while.test = parse_expr(p, true, ")");
    if (!stmt->data.stmt_while.test)
        goto err;

    stmt->data.stmt_while.stmt = parse_stmt(p);
    if (!stmt->data.stmt_while.stmt)
        goto err;

    return stmt;

err:
    fh_free_stmt(stmt);
    return NULL;
}

static struct fh_p_stmt *parse_stmt_repeat(struct fh_parser *p) {
    struct fh_p_stmt *stmt = new_stmt(p, p->last_loc, STMT_REPEAT, 0);
    if (!stmt)
        return NULL;
    stmt->data.stmt_while.test = NULL;
    stmt->data.stmt_while.stmt = NULL;

    stmt->data.stmt_while.stmt = parse_stmt(p);
    if (!stmt->data.stmt_while.stmt)
        goto err;

    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        goto err;

    if (!tok_is_keyword(&tok, KW_UNTIL)) {
        fh_parse_error_expected(p, tok.loc, "'until'");
        goto err;
    }

    if (get_token(p, &tok) < 0)
        goto err;

    if (!tok_is_punct(&tok, '(')) {
        fh_parse_error_expected(p, tok.loc, "'('");
        goto err;
    }

    stmt->data.stmt_while.test = parse_expr(p, true, ")");
    if (!stmt->data.stmt_while.test)
        goto err;

    return stmt;

err:
    fh_free_stmt(stmt);
    return NULL;
}

/*
 * The test or step clause of a for loop, up to and including `stop` (';' or
 * ')'). Either may be left out: an empty test is `true` (loop until break or
 * return), an empty step is EXPR_NONE, which compile_for() skips.
 */
static struct fh_p_expr *parse_for_clause(struct fh_parser *p, uint32_t stop, bool empty_is_true) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_punct(&tok, stop)) {
        unget_token(p, &tok);
        char stop_chars[2] = {(char)stop, '\0'};
        return parse_expr(p, true, stop_chars);
    }
    struct fh_p_expr *expr = new_expr(p, tok.loc, empty_is_true ? EXPR_BOOL : EXPR_NONE, 0);
    if (expr && empty_is_true)
        expr->data.b = true;
    return expr;
}

static struct fh_p_stmt *parse_stmt_for(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_punct(&tok, '('))
        return fh_parse_error_expected(p, tok.loc, "'('");

    struct fh_p_stmt *stmt = new_stmt(p, tok.loc, STMT_FOR, 0);
    if (!stmt)
        return NULL;
    stmt->data.stmt_for.test = NULL;
    stmt->data.stmt_for.init = NULL;
    stmt->data.stmt_for.increment = NULL;
    stmt->data.stmt_for.stmt = NULL;

    stmt->data.stmt_for.init = parse_stmt(p);
    if (!stmt->data.stmt_for.init)
        goto err;
    stmt->data.stmt_for.test = parse_for_clause(p, ';', true);
    if (!stmt->data.stmt_for.test)
        goto err;
    stmt->data.stmt_for.increment = parse_for_clause(p, ')', false);
    if (!stmt->data.stmt_for.increment)
        goto err;

    stmt->data.stmt_for.stmt = parse_stmt(p);
    if (!stmt->data.stmt_for.stmt)
        goto err;

    return stmt;

err:
    fh_free_stmt(stmt);
    return NULL;
}

/*
 * break; or continue;, after the keyword, into stmt. Without its ';' it is an
 * error. The error used to be set and the statement kept anyway, with the
 * token in the ';''s place dropped: `break print(i);` ran as `break; (i);`.
 */
static int parse_stmt_jump(struct fh_parser *p, struct fh_p_stmt *stmt, enum fh_stmt_type type) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    if (!tok_is_punct(&tok, ';')) {
        fh_parse_error_expected(p, tok.loc, "';'");
        return -1;
    }
    stmt->type = type;
    return 0;
}

/* let name [= expr] ;, after the 'let', into stmt. */
static int parse_stmt_let(struct fh_parser *p, struct fh_p_stmt *stmt) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    if (!tok_is_symbol(&tok)) {
        fh_parse_error_expected(p, tok.loc, "variable name");
        return -1;
    }
    stmt->data.decl.var = tok.data.symbol_id;

    if (get_token(p, &tok) < 0)
        return -1;
    if (tok_is_punct(&tok, ';')) {
        stmt->data.decl.val = NULL;
    } else if (tok_is_op(&tok, "=")) {
        stmt->data.decl.val = parse_expr(p, true, ";");
        if (!stmt->data.decl.val)
            return -1;
    } else {
        fh_parse_error_expected(p, tok.loc, "'=' or ';'");
        return -1;
    }
    stmt->type = STMT_VAR_DECL;
    return 0;
}

/* return [expr] ;, after the 'return', into stmt. */
static int parse_stmt_return(struct fh_parser *p, struct fh_p_stmt *stmt) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    stmt->data.ret.val = NULL;
    if (!tok_is_punct(&tok, ';')) {
        unget_token(p, &tok);
        stmt->data.ret.val = parse_expr(p, true, ";");
        if (!stmt->data.ret.val)
            return -1;
    }
    stmt->type = STMT_RETURN;
    return 0;
}

/*
 * A statement that is not an if or a loop, from tok, its first token, into
 * stmt. stmt keeps the type STMT_NONE until it is whole, so on an error it
 * owns nothing and the caller only has to free it.
 */
static int parse_simple_stmt(struct fh_parser *p, struct fh_token *tok, struct fh_p_stmt *stmt) {
    if (tok_is_punct(tok, ';')) {
        stmt->type = STMT_EMPTY;
        return 0;
    }
    if (tok_is_keyword(tok, KW_BREAK))
        return parse_stmt_jump(p, stmt, STMT_BREAK);
    if (tok_is_keyword(tok, KW_CONTINUE))
        return parse_stmt_jump(p, stmt, STMT_CONTINUE);
    if (tok_is_keyword(tok, KW_LET))
        return parse_stmt_let(p, stmt);
    if (tok_is_keyword(tok, KW_RETURN))
        return parse_stmt_return(p, stmt);
    if (tok_is_punct(tok, '{')) {
        unget_token(p, tok);
        if (!parse_block(p, tok, &stmt->data.block))
            return -1;
        stmt->type = STMT_BLOCK;
        return 0;
    }
    unget_token(p, tok);
    stmt->data.expr = parse_expr(p, true, ";");
    if (!stmt->data.expr)
        return -1;
    stmt->type = STMT_EXPR;
    return 0;
}

/* A statement, from its first token on. */
static struct fh_p_stmt *parse_any_stmt(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return NULL;

    if (tok_is_keyword(&tok, KW_IF))
        return parse_stmt_if(p);
    // An elif that does not follow an if's statement. The error was set and
    // then lost: the elif was parsed again as an expression.
    if (tok_is_keyword(&tok, KW_ELIF))
        return fh_parse_error(p, tok.loc, "'elif' without a previous 'if'");
    if (tok_is_keyword(&tok, KW_WHILE))
        return parse_stmt_while(p);
    if (tok_is_keyword(&tok, KW_REPEAT))
        return parse_stmt_repeat(p);
    if (tok_is_keyword(&tok, KW_FOR))
        return parse_stmt_for(p);

    struct fh_p_stmt *stmt = new_stmt(p, tok.loc, STMT_NONE, 0);
    if (!stmt)
        return NULL;
    if (parse_simple_stmt(p, &tok, stmt) < 0)
        goto err;
    return stmt;

err:
    free(stmt);
    return NULL;
}

/* A statement a level deeper than the one it is in, if any. */
static struct fh_p_stmt *parse_stmt(struct fh_parser *p) {
    if (enter_nesting(p) < 0)
        return NULL;
    struct fh_p_stmt *stmt = parse_any_stmt(p);
    p->depth--;
    if (stmt && check_stmt_height(p, stmt) < 0) {
        fh_free_stmt(stmt);
        return NULL;
    }
    return stmt;
}

/* Appends stmt to block, or frees it: a statement vec_push() could not add was
 * left behind. */
static int push_stmt(struct fh_parser *p, struct fh_p_stmt_block *block, struct fh_p_stmt *stmt) {
    if (vec_push(&block->stmt_vector, stmt) == 0)
        return 0;
    fh_parse_error_oom(p, stmt->loc);
    fh_free_stmt(stmt);
    return -1;
}

static struct fh_p_stmt_block *parse_block_after_first_token(
    struct fh_parser *p, struct fh_token *tok,
    struct fh_p_stmt_block *block, bool allow_semicolon) {
    vec_init(&block->stmt_vector);

    if (allow_semicolon) {
        if (!tok_is_punct(tok, ';') && !tok_is_punct(tok, '{')) {
            fh_parse_error_expected(p, tok->loc, "';' or '{'");
            goto err;
        }
        if (tok_is_punct(tok, ';')) {
            struct fh_p_stmt *stmt = new_stmt(p, tok->loc, STMT_EMPTY, 0);
            if (!stmt || push_stmt(p, block, stmt) < 0)
                goto err;
            return block;
        }
    } else {
        if (!tok_is_punct(tok, '{')) {
            fh_parse_error_expected(p, tok->loc, "'{'");
            goto err;
        }
    }

    while (1) {
        if (get_token(p, tok) < 0)
            goto err;
        if (tok_is_punct(tok, '}'))
            break;

        unget_token(p, tok);
        struct fh_p_stmt *stmt = parse_stmt(p);
        if (!stmt || push_stmt(p, block, stmt) < 0)
            goto err;
    }

    return block;

err:
    fh_free_stmt_vector(&block->stmt_vector);
    return NULL;
}


static struct fh_p_stmt_block *parse_block(struct fh_parser *p, struct fh_token *tok,
                                           struct fh_p_stmt_block *block) {
    if (get_token(p, tok) < 0) return NULL;
    return parse_block_after_first_token(p, tok, block, /*allow_semicolon=*/true);
}

/* A function definition's parameters, while they are parsed: n names, and
 * the default value of each, or NULL. */
struct func_params {
    fh_symbol_id names[FH_MAX_FUNC_PARAMS];
    struct fh_p_expr *defaults[FH_MAX_FUNC_PARAMS];
    int n;
};

static void free_func_params(struct func_params *params) {
    for (int i = 0; i < params->n; i++)
        fh_free_expr(params->defaults[i]);
    params->n = 0;
}

/* One parameter, name [= default], from tok, its name; leaves the token after
 * it in tok. Once a parameter has a default, all after it must have one. */
static int parse_param(struct fh_parser *p, struct fh_token *tok, struct func_params *params) {
    if (!tok_is_symbol(tok)) {
        fh_parse_error_expected(p, tok->loc, "name");
        return -1;
    }
    if (params->n >= FH_MAX_FUNC_PARAMS) {
        fh_parse_error(p, tok->loc, "too many parameters");
        return -1;
    }
    const int i = params->n++;
    params->names[i] = tok->data.symbol_id;
    params->defaults[i] = NULL;

    if (get_token(p, tok) < 0)
        return -1;
    if (tok_is_op(tok, "=")) {
        params->defaults[i] = parse_expr(p, false, ",)");
        if (!params->defaults[i] || get_token(p, tok) < 0)
            return -1;
    } else if (i > 0 && params->defaults[i - 1]) {
        fh_parse_error(p, tok->loc, "non-default parameter follows default parameter");
        return -1;
    }
    return 0;
}

/* The parameters after the '(', up to the ')', which is left in tok. On an
 * error it frees the default values parsed so far. */
static int parse_params(struct fh_parser *p, struct fh_token *tok, struct func_params *params) {
    params->n = 0;
    if (get_token(p, tok) < 0)
        return -1;
    if (tok_is_punct(tok, ')'))
        return 0;
    while (true) {
        if (parse_param(p, tok, params) < 0)
            break;
        if (tok_is_punct(tok, ')'))
            return 0;
        if (!tok_is_punct(tok, ',')) {
            fh_parse_error_expected(p, tok->loc, "')' or ','");
            break;
        }
        if (get_token(p, tok) < 0)
            break;
    }
    free_func_params(params);
    return -1;
}

/* A function with params, which it takes over, no docstring and an empty
 * body: fh_free_expr() can free it whatever is parsed into it after. */
static struct fh_p_expr *new_func(struct fh_parser *p, struct fh_src_loc loc,
                                  struct func_params *params) {
    const size_t n = (size_t)params->n;
    const size_t extra_size = n * sizeof(fh_symbol_id) + n * sizeof(struct fh_p_expr *);
    struct fh_p_expr *func = new_expr(p, loc, EXPR_FUNC, extra_size);
    if (!func) {
        free_func_params(params);
        return NULL;
    }
    func->data.func.n_params = params->n;
    // Place pointers first. An odd count of 32-bit symbols would otherwise
    // leave the pointer array misaligned on 64-bit hosts.
    func->data.func.default_values = (struct fh_p_expr **)(func + 1);
    func->data.func.params = (fh_symbol_id *)(func->data.func.default_values + n);
    memcpy(func->data.func.params, params->names, n * sizeof(*params->names));
    memcpy(func->data.func.default_values, params->defaults, n * sizeof(*params->defaults));
    func->data.func.doc_string = NULL;
    vec_init(&func->data.func.body.stmt_vector);
    return func;
}

/* The docstring after a function's ':', into func. */
static int parse_doc_string(struct fh_parser *p, struct fh_p_expr *func) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    if (!tok_is_string(&tok)) {
        fh_parse_error(p, tok.loc, "Expected string after ':'");
        return -1;
    }
    const char *doc = fh_get_ast_string(p->ast, tok.data.str);
    const size_t size = strlen(doc) + 1;
    func->data.func.doc_string = malloc(size);
    if (!func->data.func.doc_string) {
        fh_parse_error_oom(p, tok.loc);
        return -1;
    }
    memcpy(func->data.func.doc_string, doc, size);
    return 0;
}

/*
 * A function after its 'fn' (and name): (params) [: "docstring"] {body}. The
 * parentheses may be left out before a docstring: fn: "doc" {...}. Anything
 * else in their place is an error. It used to be dropped, so `fn {{...}`
 * parsed, as a function whose body was the inner block.
 *
 * A named function's body may be a ';', for none. A function in an expression
 * must have its braces: it took the ';' that ended the statement, as in
 * `let f = fn();`, and the parse failed at the next statement.
 */
static struct fh_p_expr *parse_func(struct fh_parser *p, bool is_named) {
    struct fh_token tok;
    struct func_params params;
    params.n = 0;

    if (get_token(p, &tok) < 0)
        return NULL;
    const bool has_parens = tok_is_punct(&tok, '(');
    if (has_parens && parse_params(p, &tok, &params) < 0)
        return NULL;
    struct fh_p_expr *func = new_func(p, tok.loc, &params);
    if (!func)
        return NULL;

    if (has_parens && get_token(p, &tok) < 0)
        goto err;
    if (tok_is_punct(&tok, ':')) {
        if (parse_doc_string(p, func) < 0 || get_token(p, &tok) < 0)
            goto err;
    } else if (!has_parens) {
        fh_parse_error_expected(p, tok.loc, "'('");
        goto err;
    }
    if (!parse_block_after_first_token(p, &tok, &func->data.func.body, is_named))
        goto err;
    return func;

err:
    fh_free_expr(func);
    return NULL;
}

static struct fh_p_named_func *parse_named_func(struct fh_parser *p) {
    struct fh_token tok;

    // function name
    if (get_token(p, &tok) < 0)
        return NULL;
    if (!tok_is_symbol(&tok))
        return fh_parse_error_expected(p, tok.loc, "function name");

    struct fh_p_named_func *func = fh_new_named_func(p->ast, tok.loc);
    if (!func)
        return fh_parse_error_oom(p, tok.loc);
    func->name = tok.data.symbol_id;

    // rest of function
    func->func = parse_func(p, true);
    if (!func->func) {
        free(func);
        return NULL;
    }

    return func;
}

static int new_input(struct fh_parser *p, struct fh_src_loc loc, struct fh_input *in) {
    fh_symbol_id file_id = fh_add_ast_file_name(p->ast, fh_get_input_filename(in));
    if (file_id < 0) {
        fh_parse_error_oom(p, loc);
        fh_close_input(in);
        return -1;
    }
    // It fails only out of memory.
    struct fh_tokenizer *t = fh_new_tokenizer(p->prog, in, p->ast, &p->tmp_buf, (uint16_t) file_id);
    if (!t) {
        fh_parse_error_oom(p, loc);
        fh_close_input(in);
        return -1;
    }
    t->next = p->tokenizer;
    p->tokenizer = t;
    return 0;
}

static int process_include(struct fh_parser *p) {
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        return -1;
    if (!tok_is_string(&tok)) {
        fh_parse_error(p, tok.loc, "expected string");
        return -1;
    }

    int depth = 0;
    for (const struct fh_tokenizer *t = p->tokenizer; t != NULL; t = t->next)
        depth++;
    if (depth >= FH_MAX_INCLUDE_DEPTH) {
        fh_parse_error(p, tok.loc, "include nested too deep");
        return -1;
    }

    const char *filename = fh_get_token_string(p->ast, &tok);
    errno = 0;
    struct fh_input *in = fh_open_input(p->tokenizer->in, filename);
    if (!in && errno == ENOMEM) {
        fh_parse_error_oom(p, tok.loc);
        return -1;
    }
    if (!in) {
        fh_parse_error(p, tok.loc, "can't open file '%s'", filename);
        return -1;
    }
    return new_input(p, tok.loc, in);
}

/* Adds a function called name, with no parameters and an empty body, to the
 * AST, at line 1, column 1 of the input; returns its body. */
static struct fh_p_stmt_block *add_function(struct fh_parser *p, const char *name) {
    const struct fh_src_loc loc = fh_make_src_loc(p->tokenizer->file_id, 1, 1);
    const fh_symbol_id name_id = fh_add_symbol(&p->ast->symtab, name);
    struct fh_p_named_func *func = fh_new_named_func(p->ast, loc);
    struct fh_p_expr *expr = new_expr(p, loc, EXPR_FUNC, 0);
    if (name_id < 0 || !func || !expr || vec_push(p->ast->func_vector, func) != 0) {
        free(func);
        free(expr);
        return fh_parse_error_oom(p, loc);
    }
    func->name = name_id;
    func->func = expr;
    expr->data.func.n_params = 0;
    expr->data.func.params = NULL;
    expr->data.func.default_values = NULL;
    expr->data.func.doc_string = NULL;
    vec_init(&expr->data.func.body.stmt_vector);
    return &expr->data.func.body;
}

/* Parses all of in as the body of a function called name, with no
 * parameters: fh_run_string() runs a string as main(). The last statement
 * needs no ';'. Code that is not a body is an error, a '}' that would end the
 * function first included: when fh_run_string() wrapped the string in
 * "fn main() {...}" as text, `} fn f() {` declared another function. */
int fh_parse_function_body(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in,
                           const char *name) {
    reset_parser(p);
    p->ast = ast;
    if (new_input(p, p->last_loc, in) < 0)
        return -1;
    struct fh_p_stmt_block *body = add_function(p, name);
    if (!body)
        return -1;

    p->semicolon_at_eof = true;
    struct fh_token tok;
    while (true) {
        if (get_token(p, &tok) < 0)
            return -1;
        if (tok_is_eof(&tok))
            return 0;
        unget_token(p, &tok);
        struct fh_p_stmt *stmt = parse_stmt(p);
        if (!stmt || push_stmt(p, body, stmt) < 0)
            return -1;
    }
}

/* let name = expr; at the top of a file, after the 'let': a global variable.
 * On an error it frees the variable, one vec_push() could not add too. */
static int parse_global_var(struct fh_parser *p, struct fh_src_loc loc) {
    struct fh_p_global_var *var = fh_new_global_var(p->ast, loc);
    if (!var) {
        fh_parse_error_oom(p, loc);
        return -1;
    }
    struct fh_token tok;
    if (get_token(p, &tok) < 0)
        goto err;
    if (!tok_is_symbol(&tok)) {
        fh_parse_error_expected(p, tok.loc, "variable name");
        goto err;
    }
    var->name = tok.data.symbol_id;

    if (get_token(p, &tok) < 0)
        goto err;
    if (!tok_is_op(&tok, "=")) {
        fh_parse_error_expected(p, tok.loc, "'='");
        goto err;
    }
    // parse_expr() with consume_stop=true takes the ';' too
    var->init_val = parse_expr(p, true, ";");
    if (!var->init_val)
        goto err;
    if (vec_push(p->ast->global_vars_vector, var) != 0) {
        fh_parse_error_oom(p, loc);
        goto err;
    }
    return 0;

err:
    fh_free_global_var(var);
    return -1;
}

/* fn name(...) {...} at the top of a file, after the 'fn'. */
static int parse_global_func(struct fh_parser *p) {
    struct fh_p_named_func *func = parse_named_func(p);
    if (!func)
        return -1;
    if (vec_push(p->ast->func_vector, func) != 0) {
        fh_parse_error_oom(p, func->loc);
        fh_free_named_func(func);
        return -1;
    }
    return 0;
}

/* What a file has at the top: functions, global variables and includes. */
static int parse_top_level(struct fh_parser *p, struct fh_token *tok) {
    if (tok_is_keyword(tok, KW_FUNCTION))
        return parse_global_func(p);
    if (tok_is_keyword(tok, KW_LET))
        return parse_global_var(p, tok->loc);
    if (tok_is_keyword(tok, KW_INCLUDE))
        return process_include(p);
    fh_parse_error(p, tok->loc, "unexpected '%s'", fh_dump_token(p->ast, tok));
    return -1;
}

int fh_parse(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in) {
    reset_parser(p);
    p->ast = ast;

    if (new_input(p, p->last_loc, in) < 0)
        return -1;

    struct fh_token tok;
    while (true) {
        if (get_token(p, &tok) < 0)
            return -1;
        if (tok_is_eof(&tok))
            return 0;
        if (parse_top_level(p, &tok) < 0)
            return -1;
    }
}
