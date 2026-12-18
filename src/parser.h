/* parser.h */

#ifndef PARSER_H_FILE
#define PARSER_H_FILE

#include "vec/vec.h"

#include "fh_internal.h"
#include "tokenizer.h"

struct fh_ast;

struct fh_parser {
    struct fh_program *prog;
    struct fh_tokenizer *tokenizer;
    struct fh_ast *ast;
    struct fh_buffer tmp_buf;
    struct fh_src_loc last_loc;
    /* how many parse_expr() and parse_stmt() calls are under way */
    int depth;
    int has_saved_tok;
    struct fh_token saved_tok;
    /* get_token() gives a ';' at the end of the input, once, in place of the
     * end: fh_parse_function_body() sets it, so that its last statement needs
     * no ';' of its own. */
    bool semicolon_at_eof;
};

void fh_init_parser(struct fh_parser *p, struct fh_program *prog);
void fh_destroy_parser(struct fh_parser *p);
int fh_parse(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in);
int fh_parse_function_body(struct fh_parser *p, struct fh_ast *ast, struct fh_input *in,
                           const char *name);
void *fh_parse_error(struct fh_parser *p, struct fh_src_loc loc, char *fmt, ...) FH_PRINTF_FORMAT(3, 4);
void *fh_parse_error_oom(struct fh_parser *p, struct fh_src_loc loc);
void *fh_parse_error_expected(struct fh_parser *p, struct fh_src_loc loc, char *expected);

#endif /* PARSER_H_FILE */
