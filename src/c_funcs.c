/* c_funcs.c */

#include <stdlib.h>
#include <limits.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <string.h>
#include <ctype.h>
#include <float.h>
#include <inttypes.h>
#include <errno.h>

#include "fh.h"
#include "value.h"
#include "fh_internal.h"
#include "program.h"
#include "regex/re.h"
#include "crypto/md5.h"
#include "crypto/bcrypt.h"
#include "cJSON.h"
#include "net/net_funcs.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifndef FLT_EPSILON
#define FLT_EPSILON 1E-6
#endif

#define DEG_TO_RAD(angleInDegrees) ((angleInDegrees) * M_PI / 180.0)
#define RAD_TO_DEG(angleInRadians) ((angleInRadians) * 180.0 / M_PI)
#define MAX(x, y) (((x) > (y)) ? (x) : (y))
#define MIN(x, y) (((x) < (y)) ? (x) : (y))

#define MAX_ITEM 512

#if defined(WIN32) || defined(_WIN32)
#include <direct.h>
#if defined(_MSC_VER) || defined(_MSC_EXTENSIONS)
#define DELTA_EPOCH_IN_MICROSECS  11644473600000000Ui64
#else
#define DELTA_EPOCH_IN_MICROSECS  11644473600000000ULL
#endif

/*
 * gettimeofday.c
 *    Win32 gettimeofday() replacement
 *
 * src/port/gettimeofday.c
 *
 * Copyright (c) 2003 SRA, Inc.
 * Copyright (c) 2003 SKC, Inc.
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose, without fee, and without a
 * written agreement is hereby granted, provided that the above
 * copyright notice and this paragraph and the following two
 * paragraphs appear in all copies.
 *
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE TO ANY PARTY FOR DIRECT,
 * INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING
 * LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
 * DOCUMENTATION, EVEN IF THE UNIVERSITY OF CALIFORNIA HAS BEEN ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * THE AUTHOR SPECIFICALLY DISCLAIMS ANY WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS ON AN "AS
 * IS" BASIS, AND THE AUTHOR HAS NO OBLIGATIONS TO PROVIDE MAINTENANCE,
 * SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.
 */

#include <windows.h>
#include <stdint.h>
#include <io.h>
#include <tchar.h>
#include <sys/stat.h>

/* FILETIME of Jan 1 1970 00:00:00. */
static const unsigned __int64 epoch = ((unsigned __int64) 116444736000000000ULL);

/*
 * timezone information is stored outside the kernel so tzp isn't used anymore.
 *
 * GetSystemTimePreciseAsFileTime (Windows 8 and later) reads the clock to
 * well under a microsecond. GetSystemTime, used here before, only moves once
 * per scheduler tick, about 15.6 ms by default, and has no field finer than
 * a millisecond: os_difftime() between two close os_time() calls came out 0.
 */
int
gettimeofday(struct timeval *tp, struct timezone *tzp) {
    FILETIME file_time;
    ULARGE_INTEGER ularge;

    GetSystemTimePreciseAsFileTime(&file_time);
    ularge.LowPart = file_time.dwLowDateTime;
    ularge.HighPart = file_time.dwHighDateTime;

    /* 100 ns units since 1601 to seconds and microseconds since 1970. */
    const unsigned __int64 since_epoch = ularge.QuadPart - epoch;
    tp->tv_sec = (long) (since_epoch / 10000000ULL);
    tp->tv_usec = (long) ((since_epoch % 10000000ULL) / 10ULL);

    return 0;
}
#else
#include <sys/time.h>
#include <sys/types.h>
#include <sys/stat.h>
#endif


#ifndef S_IFMT
#define S_IFMT 0160000 /* type of file: */
#endif
#ifndef S_IFDIR
#define S_IFDIR 0040000 /* directory */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "program.h"
#include "value.h"
#include "fh.h"

static void fh_value_repr(struct fh_program *prog, const struct fh_value *v,
                          char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;

    const char *t = fh_type_to_str(prog, v->type);

    switch (v->type) {
        case FH_VAL_NULL:
            snprintf(out, out_sz, "%s", t);
            return;

        case FH_VAL_BOOL:
            snprintf(out, out_sz, "%s %s", t, v->data.b ? "true" : "false");
            return;

        case FH_VAL_INTEGER:
            snprintf(out, out_sz, "%s %lld", t, (long long)v->data.i);
            return;

        case FH_VAL_FLOAT: {
            double d = v->data.num;
            if (isnan(d)) {
                snprintf(out, out_sz, "%s NaN", t);
            } else if (!isfinite(d)) {
                snprintf(out, out_sz, "%s %sInfinity", t, (d < 0.0 ? "-" : "+"));
            } else {
                // %g gives compact representation; tweak if you want fixed decimals
                snprintf(out, out_sz, "%s %g", t, d);
            }
            return;
        }

        case FH_VAL_STRING: {
            const char *s = fh_get_string(v);
            if (!s) {
                snprintf(out, out_sz, "%s <invalid>", t);
                return;
            }
            // avoid flooding the error with huge strings
            const size_t max_preview = 120;
            size_t n = strlen(s);
            if (n <= max_preview) {
                snprintf(out, out_sz, "%s \"%s\"", t, s);
            } else {
                // print prefix only
                char tmp[128];
                memcpy(tmp, s, max_preview);
                tmp[max_preview] = 0;
                snprintf(out, out_sz, "%s \"%s…\" (len=%zu)", t, tmp, n);
            }
            return;
        }

        case FH_VAL_ARRAY: {
            const struct fh_array *arr = GET_VAL_ARRAY((struct fh_value*)v);
            const uint32_t len = arr ? arr->len : 0;
            snprintf(out, out_sz, "%s(len=%u)", t, (unsigned)len);
            return;
        }

        case FH_VAL_MAP: {
            const struct fh_map *map = GET_VAL_MAP((struct fh_value*)v);
            uint32_t len = map ? map->len : 0;
            snprintf(out, out_sz, "%s(len=%u)", t, (unsigned)len);
            return;
        }

        case FH_VAL_CLOSURE: {
            struct fh_closure *c = GET_VAL_CLOSURE((struct fh_value*)v);
            const char *name = (c && c->func_def) ? fh_get_func_def_name(c->func_def) : NULL;
            if (name)
                snprintf(out, out_sz, "%s(%s)", t, name);
            else
                snprintf(out, out_sz, "%s", t);
            return;
        }

        case FH_VAL_FUNC_DEF: {
            struct fh_func_def *fd = GET_VAL_FUNC_DEF((struct fh_value*)v);
            const char *name = fd ? fh_get_func_def_name(fd) : NULL;
            if (name)
                snprintf(out, out_sz, "%s(%s)", t, name);
            else
                snprintf(out, out_sz, "%s", t);
            return;
        }

        case FH_VAL_C_FUNC:
            snprintf(out, out_sz, "%s(%p)", t, (void*)v->data.c_func);
            return;

        case FH_VAL_C_OBJ: {
            struct fh_c_obj *o = fh_get_c_obj((struct fh_value*)v);
            int usr_type = o ? o->type : 0;
            void *ptr = o ? o->ptr : NULL;
            snprintf(out, out_sz, "%s(type=%d, ptr=%p)", t, usr_type, ptr);
            return;
        }

        default:
            snprintf(out, out_sz, "%s", t);
            return;
    }
}

static void print_value(struct fh_value *val) {
    if (val->type == FH_VAL_UPVAL)
        val = GET_OBJ_UPVAL(val->data.obj)->val;

    switch (val->type) {
        case FH_VAL_NULL: printf("null");
            return;
        case FH_VAL_BOOL: printf("%s", (val->data.b) ? "true" : "false");
            return;
        case FH_VAL_FLOAT: printf("%.17g", val->data.num);
            return;
        case FH_VAL_INTEGER: printf("%lld", val->data.i);
            return;
        case FH_VAL_STRING: printf("%s", GET_VAL_STRING_DATA(val));
            return;
        case FH_VAL_ARRAY: {
            const struct fh_array *v = GET_VAL_ARRAY(val);
            if (v->len == 0) {
                printf("[]");
                return;
            }
            for (uint32_t i = 0; i < v->len; i++) {
                printf("[%u] ", i);
                fh_dump_value(&v->items[i]);
                printf("\n");
            }
            return;
        }
        case FH_VAL_MAP: {
            const struct fh_map *v = GET_VAL_MAP(val);
            if (v->len == 0) {
                printf("{}");
                return;
            }
            for (uint32_t i = 0; i < v->cap; i++) {
                const struct fh_map_entry *e = &v->entries[i];
                if (e->key.type != FH_VAL_NULL) {
                    printf("[%u] ", i);

                    fh_dump_value(&e->key);
                    printf(" -> ");
                    fh_dump_value(&e->val);
                    printf("\n");
                }
            }
            return;
        }
        case FH_VAL_CLOSURE: printf("<closure %p>", val->data.obj);
            return;
        case FH_VAL_UPVAL: printf("<internal error (upval)>");
            return;
        case FH_VAL_FUNC_DEF: printf("<func def %p>", val->data.obj);
            return;
        case FH_VAL_C_FUNC: {
            printf("<C function 0x");
            unsigned char *p = (unsigned char *) &val->data.c_func;
            p += sizeof(val->data.c_func);
            for (size_t i = 0; i < sizeof(val->data.c_func); i++)
                if (*--p)
                    printf("%02x", *p);
            printf(">");
            return;
        }
        case FH_VAL_C_OBJ: {
            printf("<C obj 0x");
            unsigned char *p = (unsigned char *) &val->data.obj;
            p += sizeof(val->data.obj);
            for (size_t i = 0; i < sizeof(val->data.obj); i++)
                if (*--p)
                    printf("%02x", *p);
            printf(">");
            return;
        }
    }
    printf("<invalid value %d>", val->type);
}

static int check_n_args(struct fh_program *prog, const char *func_name, int n_expected, int n_received) {
    if (n_expected >= 0 && n_received != n_expected)
        return fh_set_error(prog, "%s: expected %d argument(s), got %d", func_name, n_expected, n_received);
    if (n_received != INT_MIN && n_received < -n_expected)
        return fh_set_error(prog, "%s: expected at least %d argument(s), got %d", func_name, -n_expected, n_received);
    return 0;
}

/*********** Math functions ***********/
static int fn_math_md5(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_md5()", 1, n_args);

    const char *key = fh_get_string(&args[0]);
    uint8_t *res_i = md5String((char *) key);
    char res_s[33]; // 16 * 2 + 1
    char *ptr = &res_s[0];
    for (int i = 0; i < 16; ++i) {
        /* "sprintf" converts each byte in the "buf" array into a 2 hex string
         * characters appended with a null byte, for example 10 => "0A\0".
         *
         * This string would then be added to the output array starting from the
         * position pointed at by "ptr". For example if "ptr" is pointing at the 0
         * index then "0A\0" would be written as output[0] = '0', output[1] = 'A' and
         * output[2] = '\0'.
         *
         * "sprintf" returns the number of chars in its output excluding the null
         * byte, in our case this would be 2. So we move the "ptr" location two
         * steps ahead so that the next hex string would be written at the new
         * location, overriding the null byte from the previous hex string.
         *
         * We don't need to add a terminating null byte because it's been already
         * added for us from the last hex string. */
        ptr += sprintf(ptr, "%02x", res_i[i]);
    }

    *ret = fh_new_string(prog, res_s);
    free(res_i);
    return 0;
}

static int fn_math_bcrypt_gen_salt(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_bcrypt_gen_salt()", 1, n_args);

    char salt[BCRYPT_HASHSIZE];

    int32_t factor32;
    if (fh_arg_int32(prog, &args[0], "math_bcrypt_gen_salt()", 0, &factor32) < 0) return -1;
    const int factor = (int) factor32;
    if (factor < 4 || factor > 31) {
        return fh_set_error(
            prog, "math_bcrypt_gen_salt(): expected first argument, 'factor', to be between 4 and 31, got %d", factor);
    }

    if (bcrypt_gensalt(factor, salt) != 0) {
        return fh_set_error(prog, "math_bcrypt_gen_salt(): failed to generate salt");
    }

    *ret = fh_new_string(prog, salt);

    return 0;
}

static int fn_math_bcrypt_hashpw(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "math_bcrypt_hashpw()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0])) {
        return fh_set_error(prog, "math_bcrypt_hashpw(): expected string as first argument, got %s",
                            fh_type_to_str(prog, args[0].type));
    }
    if (!fh_is_string(&args[1])) {
        return fh_set_error(prog, "math_bcrypt_hashpw(): expected string as second argument, got %s",
                            fh_type_to_str(prog, args[1].type));
    }

    const char *passwd = fh_get_string(&args[0]);
    const char *salt = fh_get_string(&args[1]);
    char hash[BCRYPT_HASHSIZE];

    if (bcrypt_hashpw(passwd, salt, hash) != 0) {
        return fh_set_error(prog, "math_bcrypt_hashpw(): failed to hash");
    }

    *ret = fh_new_string(prog, hash);
    return 0;
}

static int fn_math_abs(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_abs()", 1, n_args);

    if (fh_is_float(&args[0])) {
        *ret = fh_make_float(fabs(args[0].data.num));
        return 0;
    }
    if (fh_is_integer(&args[0])) {
        const int64_t x = args[0].data.i;
        if (x == INT64_MIN) {
            return fh_set_error(prog, "math_abs(): integer overflow");
        }
        *ret = fh_make_integer(llabs((long long)x));
        return 0;
    }
    return fh_set_error(prog, "math_abs(): expected number/integer, got %s", fh_type_to_str(prog, args[0].type));
}

static int fn_math_acos(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_acos()", 1, n_args);

    double x;
    if (fh_arg_double(prog, &args[0], "math_acos()", 0, &x) < 0) return -1;

    *ret = fh_make_float(acos(x));
    return 0;
}

static int fn_math_asin(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_asin()", 1, n_args);

    double x;
    if (fh_arg_double(prog, &args[0], "math_asin()", 0, &x) < 0) return -1;

    *ret = fh_make_float(asin(x));
    return 0;
}

static int fn_math_atan(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_atan()", 1, n_args);

    double x;
    if (fh_arg_double(prog, &args[0], "math_atan()", 0, &x) < 0) return -1;

    *ret = fh_make_float(atan(x));
    return 0;
}

static int fn_math_cos(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_cos()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_cos()", 0, &x) < 0) return -1;
    *ret = fh_make_float(cos(x));
    return 0;
}

static int fn_math_cosh(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_cosh()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_cosh()", 0, &x) < 0) return -1;
    *ret = fh_make_float(cosh(x));
    return 0;
}

static int fn_math_exp(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_exp()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_exp()", 0, &x) < 0) return -1;
    *ret = fh_make_float(exp(x));
    return 0;
}

static int fn_math_log(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_log()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_log()", 0, &x) < 0) return -1;
    *ret = fh_make_float(log(x));
    return 0;
}

static int fn_math_log10(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_log10()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_log10()", 0, &x) < 0) return -1;
    *ret = fh_make_float(log10(x));
    return 0;
}

static int fn_math_deg(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_deg()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_deg()", 0, &x) < 0) return -1;
    *ret = fh_make_float(RAD_TO_DEG(x));
    return 0;
}

static int fn_math_rad(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_rad()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_rad()", 0, &x) < 0) return -1;
    *ret = fh_make_float(DEG_TO_RAD(x));
    return 0;
}

static int fn_math_atan2(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "math_atan2()", 2, n_args))
        return -1;

    // integers too, like every other math_* function (math_atan2(1, 2))
    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_atan2(): expected number/integer, got %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));
    }

    *ret = fh_make_float(atan2(fh_get_number(&args[0]), fh_get_number(&args[1])));

    return 0;
}

static int fn_math_ceil(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_ceil()", 1, n_args);

    if (fh_is_integer(&args[0])) {
        *ret = fh_make_integer(args[0].data.i);
        return 0;
    }
    if (fh_is_float(&args[0])) {
        *ret = fh_make_float(ceil(args[0].data.num));
        return 0;
    }
    return fh_set_error(prog, "math_ceil(): expected number/integer, got %s", fh_type_to_str(prog, args[0].type));
}

static int fn_math_floor(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_floor()", 1, n_args);

    if (fh_is_integer(&args[0])) {
        *ret = fh_make_integer(args[0].data.i);
        return 0;
    }
    if (fh_is_float(&args[0])) {
        *ret = fh_make_float(floor(args[0].data.num));
        return 0;
    }
    return fh_set_error(prog, "math_floor(): expected number/integer, got %s", fh_type_to_str(prog, args[0].type));
}

static int fn_math_fmod(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "math_fmod()", 2, n_args))
        return -1;

    // integers too, like every other math_* function (math_fmod(1, 2))
    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_fmod(): expected number/integer, got %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));
    }

    *ret = fh_make_float(fmod(fh_get_number(&args[0]), fh_get_number(&args[1])));
    return 0;
}

static int fn_math_frexp(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "math_frexp()", 1, n_args))
        return -1;

    if (!fh_is_number(&args[0])) {
        return fh_set_error(prog, "math_frexp(): expected number, got %s", fh_type_to_str(prog, args[0].type));
    }

    double fract_part = 0;
    int e = 0;
    fract_part = frexp(fh_to_double(&args[0]), &e);

    int pin_state = fh_get_pin_state(prog);
    struct fh_array *arr = fh_make_array(prog, true);
    if (!arr) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }
    const struct fh_value fp = fh_new_float(fract_part);
    const struct fh_value ip = fh_make_float(e);

    struct fh_value *new_items = fh_grow_array_object(prog, arr, 2);
    if (!new_items) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }

    arr->items[1] = fp;
    arr->items[0] = ip;

    struct fh_value v = { .type = FH_VAL_ARRAY, .data = { .obj = (union fh_object *) arr } };

    *ret = v;
    fh_restore_pin_state(prog, pin_state);
    return 0;
}

static int fn_math_huge(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(prog);
    UNUSED(args);
    UNUSED(n_args);
    *ret = fh_make_float(HUGE_VAL);
    return 0;
}

static int fn_math_ldexp(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_ldexp()", 2, n_args);

    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_ldexp(): expected numbers as arguments");
    }

    int32_t n32;
    if (fh_arg_int32(prog, &args[1], "math_ldexp()", 1, &n32) < 0) return -1;

    *ret = fh_new_float(ldexp(fh_to_double(&args[0]), n32));
    return 0;
}

static int fn_math_clamp(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_clamp()", 3, n_args);

    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1]) || !fh_is_number(&args[2]))
        return fh_set_error(prog, "math_clamp(): expected 3 numbers|integers");

    double a;
    if (fh_arg_double(prog, &args[0], "math_clamp()", 0, &a) < 0) return -1;
    double x;
    if (fh_arg_double(prog, &args[1], "math_clamp()", 1, &x) < 0) return -1;
    double y;
    if (fh_arg_double(prog, &args[2], "math_clamp()", 2, &y) < 0) return -1;

    *ret = fh_new_float(MAX(x, MIN(y, a)));
    return 0;
}

static int fn_math_max(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_max()", 2, n_args);


    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_max(): expected number|integer, got %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));
    }

    double x;
    if (fh_arg_double(prog, &args[0], "math_max()", 0, &x) < 0) return -1;
    double y;
    if (fh_arg_double(prog, &args[1], "math_max()", 1, &y) < 0) return -1;

    *ret = fh_make_float(MAX(x, y));
    return 0;
}

static int fn_math_min(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_min()", 2, n_args);

    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_min(): expected number, got %s and %s", fh_type_to_str(prog, args[0].type),
                            fh_type_to_str(prog, args[1].type));
    }

    *ret = fh_make_float(MIN(fh_to_double(&args[0]), fh_to_double(&args[1])));
    return 0;
}

static int fn_math_modf(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_modf()", 1, n_args);

    if (!fh_is_number(&args[0])) {
        return fh_set_error(prog, "math_modf(): expected number, got %s", fh_type_to_str(prog, args[0].type));
    }

    double fract_part = 0, int_part = 0;
    fract_part = modf(fh_to_double(&args[0]), &int_part);

    int pin_state = fh_get_pin_state(prog);
    struct fh_array *arr = fh_make_array(prog, true);
    if (!arr) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }
    const struct fh_value fp = fh_new_float(fract_part);
    const struct fh_value ip = fh_make_float(int_part);

    struct fh_value *new_items = fh_grow_array_object(prog, arr, 2);
    if (!new_items) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }

    arr->items[1] = fp;
    arr->items[0] = ip;

    struct fh_value v = { .type = FH_VAL_ARRAY, .data = { .obj = (union fh_object *) arr } };

    *ret = v;
    fh_restore_pin_state(prog, pin_state);
    return 0;
}

static int fn_math_pi(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_pi()", 0, n_args);
    *ret = fh_make_float(M_PI);
    return 0;
}

static int fn_math_flt_epsilon(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);

    *ret = fh_make_float(FLT_EPSILON);
    return 0;
}

static int fn_math_pow(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "math_pow()", 2, n_args))
        return -1;

    if (!fh_is_number(&args[0]) || !fh_is_number(&args[1])) {
        return fh_set_error(prog, "math_pow(): expected two numbers, got %s and %s", fh_type_to_str(prog, args[0].type),
                            fh_type_to_str(prog, args[1].type));
    }

    *ret = fh_make_float(pow(fh_to_double(&args[0]), fh_to_double(&args[1])));
    return 0;
}

static uint32_t rand_uniform(uint32_t range) {
    uint32_t x;
    const uint32_t limit = UINT32_MAX - (UINT32_MAX % range);
    do {
        x = mt19937_next32(mt19937_generator);
    } while (x >= limit);
    return x % range;
}

static int fn_math_random(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args > 2)
        return fh_set_error(prog, "math_random(): expected 0, 1 or 2 arguments");

    /* math_random() -> float [0,1)
     *
     * Dividing by 2^32 (not UINT32_MAX) is what keeps 1.0 out of the range:
     * with UINT32_MAX as the divisor, drawing UINT32_MAX returned exactly
     * 1.0, and `math_random() * n` could then hand back n itself. */
    if (n_args == 0) {
        const uint32_t r = mt19937_next32(mt19937_generator);
        *ret = fh_make_float((double) r / 4294967296.0);
        return 0;
    }

    /* Validate args are numbers */
    if (!fh_is_number(&args[0]) || (n_args == 2 && !fh_is_number(&args[1])))
        return fh_set_error(prog, "math_random(): arguments must be numbers");

    /* math_random(n) -> int [1..n] */
    if (n_args == 1) {
        int32_t max32;
        if (fh_arg_int32(prog, &args[0], "math_random()", 0, &max32) < 0) return -1;
        const int max = (int) max32;
        if (max <= 0)
            return fh_set_error(prog, "math_random(): argument must be > 0");

        const uint32_t r = rand_uniform((uint32_t) max);
        *ret = fh_new_integer((int64_t) r + 1);
        return 0;
    }

    /* math_random(min, max) -> int [min..max] */
    int32_t min32, max32;
    if (fh_arg_int32(prog, &args[0], "math_random()", 0, &min32) < 0) return -1;
    if (fh_arg_int32(prog, &args[1], "math_random()", 1, &max32) < 0) return -1;

    const int min = (int) min32;
    const int max = (int) max32;

    if (min > max)
        return fh_set_error(prog, "math_random(): min must be <= max");

    const int64_t diff = (int64_t) max - (int64_t) min;
    if (diff < 0) return fh_set_error(prog, "math_random(): min must be <= max");
    if (diff >= (int64_t) UINT32_MAX) return fh_set_error(prog, "math_random(): range too large");
    const uint32_t range = (uint32_t) (diff + 1);

    const uint32_t r = rand_uniform(range);

    *ret = fh_new_integer((int64_t) min + (int64_t) r);
    return 0;
}

static int fn_math_randomseed(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    uint32_t seed;

    if (n_args == 0) {
        seed = (uint32_t) time(NULL);
    } else if (n_args == 1 && fh_is_integer(&args[0])) {
        seed = (uint32_t) fh_get_integer(&args[0]);
    } else if (n_args == 1 && fh_is_float(&args[0])) {
        seed = (uint32_t) fh_get_float(&args[0]);
    } else {
        return fh_set_error(prog, "math_randomseed(): expected 0 or 1 number");
    }

    mt19937_seed(mt19937_generator, seed);
    *ret = fh_make_null();
    return 0;
}

static int fn_math_sin(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_sin()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_sin()", 0, &x) < 0) return -1;
    *ret = fh_make_float(sin(x));
    return 0;
}

static int fn_math_sinh(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_sinh()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_sinh()", 0, &x) < 0) return -1;
    *ret = fh_make_float(sinh(x));
    return 0;
}

static int fn_math_sqrt(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_sqrt()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_sqrt()", 0, &x) < 0) return -1;
    *ret = fh_make_float(sqrt(x));
    return 0;
}

static int fn_math_tan(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_tan()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_tan()", 0, &x) < 0) return -1;
    *ret = fh_make_float(tan(x));
    return 0;
}

static int fn_math_tanh(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "math_tanh()", 1, n_args);
    double x;
    if (fh_arg_double(prog, &args[0], "math_tanh()", 0, &x) < 0) return -1;
    *ret = fh_make_float(tanh(x));
    return 0;
}

static int fn_math_maxval(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    if (check_n_args(prog, "math_maxval()", 0, n_args))
        return -1;

    *ret = fh_new_float(DBL_MAX);
    return 0;
}

/*********** End Math functions ***********/

/*********** I/O functions ***********/

static void io_tar_gc_callback(void *data) {
    if (data) {
        mtar_close((mtar_t *) data);
        free(data);
    }
}

static int fn_io_tar_open(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args < 1 || n_args > 2) {
        return fh_set_error(prog, "io_tar_open(): expected 1 or 2 arguments, got %d", n_args);
    }
    if (!fh_is_string(&args[0])) {
        return fh_set_error(prog, "io_tar_open(): expected tar path (string)");
    }

    const char *path = fh_get_string(&args[0]);
    const char *mode = fh_optstring(args, n_args, 1, "r");

    mtar_t *tar = malloc(sizeof(mtar_t));
    if (!tar)
        return fh_set_error(prog, "io_tar_open(): out of memory");

    if (mtar_open(tar, path, mode) != MTAR_ESUCCESS) {
        free(tar);
        return fh_set_error(prog, "Couldn't open tar file at location: %s", path);
    }

    *ret = fh_new_c_obj(prog, tar, io_tar_gc_callback, FH_IO_TAR_STRUCT_ID);
    return 0;
}

static int fn_io_tar_read(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args != 2) {
        return fh_set_error(prog, "Invalid number of arguments");
    }
    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID)) {
        return fh_set_error(prog, "Expected tar object as first argument");
    }
    if (!fh_is_string(&args[1])) {
        return fh_set_error(prog, "Expected string as second argument");
    }

    mtar_t *tar = fh_get_c_obj_value(&args[0]);
    if (!tar) return fh_set_error(prog, "io_tar_read(): tar handle is closed");
    const char *file = fh_get_string(&args[1]);

    mtar_header_t h;

    int err = mtar_find(tar, file, &h);
    if (err != MTAR_ESUCCESS) {
        return fh_set_error(prog, "Couldn't read file: %s in tar", file);
    }
    char *c = malloc((size_t) h.size + 1);
    if (!c) {
        return fh_set_error(prog, "io_tar_read(): out of memory");
    }
    c[h.size] = 0;
    c[h.size] = 0;
    err = mtar_read_data(tar, c, h.size);
    if (err != MTAR_ESUCCESS) {
        free(c);
        return fh_set_error(prog, "Couldn't read file: %s", file);
    }

    *ret = fh_new_string(prog, c);
    free(c);
    return 0;
}

static int fn_io_tar_list(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_tar_list()", 1, n_args);

    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID)) {
        return fh_set_error(prog, "Expected tar object as first argument");
    }

    mtar_t *tar = fh_get_c_obj_value(&args[0]);
    if (!tar) return fh_set_error(prog, "io_tar_list(): tar handle is closed");

    struct fh_value arr = fh_new_array(prog);
    if (fh_is_null(&arr))
        return -1;

    /* From the start, whatever an earlier call read; one item per entry. A
     * damaged archive is an error, not a list that never ends. */
    mtar_header_t h;
    int err = mtar_rewind(tar);
    while (err == MTAR_ESUCCESS && (err = mtar_read_header(tar, &h)) == MTAR_ESUCCESS) {
        struct fh_value *item = fh_grow_array(prog, &arr, 1);
        if (!item)
            return -1;
        *item = fh_new_string(prog, h.name);
        err = mtar_next(tar);
    }
    if (err != MTAR_ENULLRECORD)
        return fh_set_error(prog, "io_tar_list(): %s", mtar_strerror(err));

    *ret = arr;
    return 0;
}

static int fn_io_tar_write_header(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_tar_write_header()", 3, n_args);

    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID))
        return fh_set_error(prog, "Expected tar object as first argument");
    if (!fh_is_string(&args[1]))
        return fh_set_error(prog, "Expected string (file name) as second argument");

    int32_t size32;
    if (fh_arg_int32(prog, &args[2], "io_tar_write_header()", 2, &size32) < 0) return -1;
    if (size32 < 0) return fh_set_error(prog, "io_tar_write_header(): size must be >= 0");

    mtar_t *tar = fh_get_c_obj_value(&args[0]);
    if (!tar) return fh_set_error(prog, "io_tar_write_header(): tar handle is closed");
    const char *file_name = fh_get_string(&args[1]);

    int err = mtar_write_file_header(tar, file_name, (unsigned) size32);
    *ret = fh_new_bool(err == MTAR_ESUCCESS);
    return 0;
}

static int fn_io_tar_write_data(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_tar_write_data()", 2, n_args);

    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID))
        return fh_set_error(prog, "Expected tar object as first argument");
    if (!fh_is_string(&args[1]))
        return fh_set_error(prog, "Expected string (data) as second argument");

    mtar_t *tar = fh_get_c_obj_value(&args[0]);
    if (!tar) return fh_set_error(prog, "io_tar_write_data(): tar handle is closed");
    const char *data = fh_get_string(&args[1]);
    const size_t len = strlen(data);

    if (len > UINT32_MAX)
        return fh_set_error(prog, "io_tar_write_data(): data too large");

    const int err = mtar_write_data(tar, data, (unsigned) len);
    *ret = fh_new_bool(err == MTAR_ESUCCESS);
    return 0;
}

static int fn_io_tar_write_finalize(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_tar_write_finalize()", 1, n_args);
    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID)) {
        return fh_set_error(prog, "Expected tar object as first argument");
    }

    mtar_t *tar = fh_get_c_obj_value(&args[0]);
    if (!tar) return fh_set_error(prog, "io_tar_write_finalize(): tar handle is closed");
    mtar_finalize(tar);
    *ret = fh_new_null();
    return 0;
}

static int fn_io_tar_close(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_tar_close()", 1, n_args);
    if (!fh_is_c_obj_of_type(&args[0], FH_IO_TAR_STRUCT_ID)) {
        return fh_set_error(prog, "Expected tar object as first argument");
    }
    struct fh_c_obj *h = fh_get_c_obj(&args[0]);
    mtar_t *tar = h->ptr;
    if (!tar) return fh_set_error(prog, "io_tar_close(): tar handle is already closed");
    mtar_close(tar);
    free(tar);
    h->ptr = NULL;
    *ret = fh_new_null();
    return 0;
}

static void io_file_gc_callback(void *data) {
    if (data) fclose((FILE *) data);
}

static int fn_io_open(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args == 0 || n_args > 2) {
        return fh_set_error(prog, "io_open(): expected 1 or 2 arguments, got %d", n_args);
    }

    if (!fh_is_string(&args[0])) {
        return fh_set_error(prog, "io_open(): expected string, got %s", fh_type_to_str(prog, args[0].type));
    }
    const char *path = fh_get_string(&args[0]);
    const char *mode = "r";
    if (n_args == 2) {
        if (!fh_is_string(&args[1])) {
            return fh_set_error(prog, "io_open(): expected string as the second argument, got %s",
                                fh_type_to_str(prog, args[1].type));
        }
        mode = fh_get_string(&args[1]);
    }

    FILE *fp = fopen(path, mode);
    if (!fp) {
        return fh_set_error(prog, "io_open(): failed to open file: %s", path);
    }

    *ret = fh_new_c_obj(prog, fp, io_file_gc_callback, FH_IO_STRUCT_ID);
    return 0;
}

char *scan_line(char *line) {
    int ch; // as getchar() returns `int`
    long capacity = 0; // capacity of the buffer
    long length = 0; // maintains the length of the string
    char *temp = NULL; // use additional pointer to perform allocations in order to avoid memory leaks

    while (((ch = getchar()) != '\n') && (ch != EOF)) {
        if ((length + 1) >= capacity) {
            // resetting capacity
            if (capacity == 0) {
                capacity = 8;
            } else {
                capacity <<= 1; // double the size
            }

            if ((temp = realloc(line, capacity * sizeof(char))) == NULL) {
                return NULL;
            }

            line = temp;
        }
        line[length] = (char) ch;
        length++;
    }
    if (length == 0) {
        return NULL;
    }
    line[length] = '\0';

    temp = realloc(line, (length + 1) * sizeof(char));
    if (!temp) {
        return line; // keep original buffer; it's still valid
    }
    line = temp;
    return line;
}


static int fn_io_scan_line(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "io_scan_line()", 0, n_args);

    char *line = NULL;
    line = scan_line(line);

    if (line != NULL) {
        *ret = fh_new_string(prog, line);
        free(line);
    } else {
        *ret = fh_new_string(prog, "");
    }
    return 0;
}

static int fn_io_read(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args == 0) {
        size_t max_len = 1024;
        char *read = malloc(max_len);
        if (!read) return fh_set_error(prog, "io_read(): out of memory");

        size_t i = 0;
        int c = 0;
        while ((c = getchar()) != '\n' && c != EOF) {
            if (i + 1 >= max_len) {
                if (max_len > SIZE_MAX / 2) {
                    free(read);
                    return fh_set_error(prog, "io_read(): input too large");
                }
                max_len <<= 1;
                char *tmp = realloc(read, max_len);
                if (!tmp) {
                    free(read);
                    return fh_set_error(prog, "io_read(): out of memory");
                }
                read = tmp;
            }
            read[i++] = (char) c;
        }
        read[i] = '\0';
        *ret = fh_new_string(prog, read);
        free(read);
        return 0;
    }

    FH_REQUIRE_EXACT_ARGS(prog, "io_read()", 1, n_args);

    if (!fh_is_c_obj(&args[0]) || fh_get_c_obj(&args[0])->type != FH_IO_STRUCT_ID)
        return fh_set_error(prog, "io_read(): expected IO handler");

    FILE *fp = fh_get_c_obj_value(&args[0]);
    if (!fp) return fh_set_error(prog, "io_read(): invalid file pointer");

    if (fseek(fp, 0, SEEK_END) != 0)
        return fh_set_error(prog, "io_read(): couldn't seek to end");

    const long len = ftell(fp);
    if (len < 0)
        return fh_set_error(prog, "io_read(): couldn't determine file size");

    rewind(fp);

    char *buf = malloc((size_t) len + 1);
    if (!buf) return fh_set_error(prog, "io_read(): out of memory");

    /* len is the file's size in bytes, an upper bound on what fread hands
     * back rather than the exact count: a stream opened in text mode on
     * Windows turns each CRLF into LF, so a file with CRLF line endings
     * yields fewer bytes than it holds. A short read is only a failure when
     * the stream reports an error. */
    size_t nread = fread(buf, 1, (size_t) len, fp);
    if (ferror(fp)) {
        free(buf);
        return fh_set_error(prog, "io_read(): couldn't read the file");
    }
    buf[nread] = '\0';

    *ret = fh_new_string(prog, buf);
    free(buf);
    return 0;
}

static int fn_io_write(struct fh_program *prog, struct fh_value *ret,
                       struct fh_value *args, int n_args) {
    if (check_n_args(prog, "io_write()", 2, n_args))
        return -1;

    if (!fh_is_c_obj(&args[0])) {
        return fh_set_error(prog, "io_write(): expected IO handler (cobj), got %s",
                            fh_type_to_str(prog, args[0].type));
    }

    struct fh_c_obj *h = fh_get_c_obj(&args[0]);
    if (!h || h->type != FH_IO_STRUCT_ID) {
        return fh_set_error(prog, "io_write(): expected IO handler (type=%d), got cobj(type=%d)",
                            FH_IO_STRUCT_ID, h ? h->type : 0);
    }

    FILE *fp = (FILE *) fh_get_c_obj_value(&args[0]);
    if (!fp) {
        return fh_set_error(prog, "io_write(): IO handler has NULL FILE*");
    }

    const struct fh_value v = args[1];
    int rc = 0;

    switch (v.type) {
        case FH_VAL_NULL:
            rc = fprintf(fp, "null");
            break;
        case FH_VAL_BOOL:
            rc = fprintf(fp, "%s", v.data.b ? "true" : "false");
            break;
        case FH_VAL_FLOAT: {
            const double d = v.data.num;
            if (isnan(d)) rc = fprintf(fp, "NaN");
            else if (!isfinite(d)) rc = fprintf(fp, "%sInfinity", d < 0.0 ? "-" : "+");
            else rc = fprintf(fp, "%g", d);
            break;
        }
        case FH_VAL_INTEGER:
            rc = fprintf(fp, "%" PRId64, (int64_t) v.data.i);
            break;
        case FH_VAL_STRING: {
            const char *s = fh_get_string(&v);
            rc = fprintf(fp, "%s", s ? s : "");
            break;
        }
        default:
            return fh_set_error(prog, "io_write(): cannot write type: %s",
                                fh_type_to_str(prog, v.type));
    }

    if (rc < 0) {
        return fh_set_error(prog, "io_write(): I/O error: %s", strerror(errno));
    }

    *ret = fh_new_null();
    return 0;
}

static int fn_io_close(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "io_close()", 1, n_args))
        return -1;

    if (!fh_is_c_obj(&args[0]) || fh_get_c_obj(&args[0])->type != FH_IO_STRUCT_ID)
        return fh_set_error(prog, "Expected IO handler");

    struct fh_c_obj *h = fh_get_c_obj(&args[0]);
    FILE *fp = h->ptr;
    if (!fp) return fh_set_error(prog, "io_close(): IO handler is already closed");

    const int close = fclose(fp);
    h->ptr = NULL;
    *ret = fh_new_bool(close == 0 ? true : false);

    return 0;
}


static int fn_io_seek(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "io_seek()", 3, n_args))
        return -1;

    if (!fh_is_c_obj(&args[0]) || fh_get_c_obj(&args[0])->type != FH_IO_STRUCT_ID)
        return fh_set_error(prog, "Expected IO handler");

    FILE *fp = fh_get_c_obj_value(&args[0]);
    if (!fp) return fh_set_error(prog, "io_seek(): IO handler is closed");
    if (!fh_is_number(&args[1])) {
        return fh_set_error(prog, "expected number for the second argument, got: %s",
                            fh_type_to_str(prog, args[1].type));
    }
    int32_t off32;
    if (fh_arg_int32(prog, &args[1], "io_seek()", 1, &off32) < 0) return -1;
    const int offset = (int) off32;
    if (!fh_is_string(&args[2])) {
        return fh_set_error(prog, "expected string for the second argument, got: %s",
                            fh_type_to_str(prog, args[2].type));
    }
    const char *whence = GET_OBJ_STRING_DATA(args[2].data.obj);

    if (strcmp(whence, "set") == 0) {
        *ret = fh_make_bool(fseek(fp, offset, SEEK_SET) == 0 ? true : false);
    } else if (strcmp(whence, "cur") == 0) {
        *ret = fh_make_bool(fseek(fp, offset, SEEK_CUR) == 0 ? true : false);
    } else if (strcmp(whence, "end") == 0) {
        *ret = fh_make_bool(fseek(fp, offset, SEEK_END) == 0 ? true : false);
    } else {
        return fh_set_error(prog, "expected 'set', 'cur' or 'end', got: %s", whence);
    }
    return 0;
}

static int fn_io_remove(struct fh_program *prog,
                        struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_remove()", 1, n_args);

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "Illegal parameter, expected filename:string");
    const char *filename = fh_get_string(&args[0]);

#if defined(FH_OS_WINDOWS)
    /* POSIX remove() deletes an empty directory as well as a file. The
     * Windows C runtime's remove() is _unlink(), which refuses directories,
     * so a directory goes to _rmdir() instead. */
    struct _stat s;
    const int err = (_stat(filename, &s) == 0 && (s.st_mode & _S_IFDIR))
                        ? _rmdir(filename)
                        : remove(filename);
#else
    const int err = remove(filename);
#endif
    if (err != 0)
        return fh_set_error(prog, "Couldn't remove file %s\n", filename);

    *ret = fh_new_bool(true);
    return 0;
}

static int fn_io_rename(struct fh_program *prog,
                        struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_rename()", 2, n_args);

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "Illegal parameter, expected old_filename:string and new_filename:string");
    const char *old_filename = fh_get_string(&args[0]);
    const char *new_filename = fh_get_string(&args[1]);

    *ret = fh_new_bool(rename(old_filename, new_filename) == 0 ? true : false);
    return 0;
}

static int fn_io_mkdir(struct fh_program *prog, struct fh_value *ret,
                       struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_mkdir()", 1, n_args);

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "Illegal parameter, expected string");

    const char *name = fh_get_string(&args[0]);
    int err = 0;
#if defined(WIN32) || defined(_WIN32) || defined(__WIN32) || defined(__WIN32__)
    err = _mkdir(name);
#else
    err = mkdir(name, 0777);
#endif
    *ret = fh_new_bool(err == 0 ? true : false);
    return 0;
}

static int fn_io_filetype(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "io_filetype()", 1, n_args);

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "Illegal parameter, expected string");

    const char *path = fh_get_string(&args[0]);

#if defined(WIN32) || defined(_WIN32)
    if (_access_s(path, 0) == 0) {
        /* _stat with its own struct: _tstat is the wide _wstat in a UNICODE
         * build, and with MinGW `struct stat` is not the type _stat takes,
         * which GCC 14 and later reject. */
        struct _stat s;
        _stat(path, &s);
        if (s.st_mode & S_IFDIR) {
            *ret = fh_new_string(prog, "directory");
        } else if (s.st_mode & S_IFMT) {
            *ret = fh_new_string(prog, "file");
        } else {
            *ret = fh_new_string(prog, "unknown");
        }
    } else {
        *ret = fh_new_null();
    }

#else

    struct stat s;
    if (stat(path, &s) == 0) {
        if (s.st_mode & S_IFDIR) {
            *ret = fh_new_string(prog, "directory");
        } else if (s.st_mode & S_IFMT) {
            *ret = fh_new_string(prog, "file");
        } else {
            *ret = fh_new_string(prog, "unknown");
        }
    } else {
        *ret = fh_new_null();
    }
#endif
    return 0;
}

/*********** End I/O functions ***********/

/*********** String functions ***********/
static struct fh_value fh_new_string_slice_local(struct fh_program *prog, const char *src, size_t off, size_t n) {
    char *buf = (char *) malloc(n + 1);
    if (!buf) {
        return fh_new_null();
    }
    if (n)
        memcpy(buf, src + off, n);
    buf[n] = '\0';

    struct fh_value v = fh_new_string(prog, buf);
    free(buf);
    return v;
}

static int fn_string_slice(struct fh_program *prog, struct fh_value *ret,
                           struct fh_value *args, int n_args) {
    if (n_args != 2 && n_args != 3)
        return fh_set_error(prog, "string_slice() expects 2 or 3 arguments");

    if (!fh_is_string(&args[0]) || !fh_is_integer(&args[1]) || (n_args == 3 && !fh_is_integer(&args[2])))
        return fh_set_error(prog, "string_slice() expects (string, number[, number])");

    const char *s = fh_get_string(&args[0]);
    const size_t len = strlen(s);

    int32_t start_i32;
    if (fh_arg_int32(prog, &args[1], "string_slice()", 1, &start_i32) < 0) return -1;
    if (start_i32 < 0) return fh_set_error(prog, "Start index out of bounds!");
    if (start_i32 > len) return fh_set_error(prog, "Start index out of bounds!");

    size_t end = len;
    if (n_args == 3) {
        int32_t end_i32;
        if (fh_arg_int32(prog, &args[2], "string_slice()", 2, &end_i32) < 0) return -1;
        if (end_i32 < 0) return fh_set_error(prog, "Invalid end index value");
        end = (size_t) end_i32;
        if (end < start_i32 || end > len)
            return fh_set_error(prog, "Invalid end index value");
    }

    struct fh_value out = fh_new_array(prog);
    if (out.type != FH_VAL_ARRAY)
        return fh_set_error(prog, "out of memory");

    const uint32_t out_len = (n_args == 2) ? 2u : 3u;
    if (!fh_grow_array(prog, &out, out_len))
        return fh_set_error(prog, "out of memory");

    const struct fh_array *a = GET_VAL_ARRAY(&out);

    // prefix: [0..start)
    a->items[0] = fh_new_string_slice_local(prog, s, 0, start_i32);
    if (a->items[0].type == FH_VAL_NULL) return fh_set_error(prog, "out of memory");

    if (n_args == 2) {
        // suffix: [start..len)
        a->items[1] = fh_new_string_slice_local(prog, s, start_i32, len - start_i32);
        if (a->items[1].type == FH_VAL_NULL) return fh_set_error(prog, "out of memory");
    } else {
        // middle: [start..end)
        a->items[1] = fh_new_string_slice_local(prog, s, start_i32, end - start_i32);
        if (a->items[1].type == FH_VAL_NULL) return fh_set_error(prog, "out of memory");

        // suffix: [end..len)
        a->items[2] = fh_new_string_slice_local(prog, s, end, len - end);
        if (a->items[2].type == FH_VAL_NULL) return fh_set_error(prog, "out of memory");
    }

    *ret = out;
    return 0;
}

static int fn_string_split(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_split()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "expected two strings, got: %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));

    const char *string = fh_get_string(&args[0]);
    const char *delimiter = fh_get_string(&args[1]);

    char *buffer[1024];
    uint32_t arr_len = 0;
    for (uint32_t i = 0; i < 1024; i++) buffer[i] = NULL;

    char *str_cpy = malloc(strlen(string) + 1);
    if (!str_cpy) return fh_set_error(prog, "string_split(): out of memory");
    strcpy(str_cpy, string);

    char *token = strtok(str_cpy, delimiter);
    while (token) {
        if (arr_len >= 1024) {
            for (uint32_t i = 0; i < arr_len; i++) free(buffer[i]);
            free(str_cpy);
            return fh_set_error(prog, "Cannot have more than 1024 split objects");
        }

        buffer[arr_len] = malloc(strlen(token) + 1);
        if (!buffer[arr_len]) {
            for (uint32_t i = 0; i < arr_len; i++) free(buffer[i]);
            free(str_cpy);
            return fh_set_error(prog, "string_split(): out of memory");
        }
        strcpy(buffer[arr_len], token);
        arr_len++;

        token = strtok(NULL, delimiter);
    }
    free(str_cpy);

    struct fh_value arr = fh_new_array(prog);
    struct fh_array *arr_val = GET_VAL_ARRAY(&arr);
    if (!fh_grow_array(prog, &arr, arr_len)) {
        for (uint32_t i = 0; i < arr_len; i++) free(buffer[i]);
        return fh_set_error(prog, "string_split(): out of memory");
    }

    for (uint32_t i = 0; i < arr_len; i++) {
        arr_val->items[i] = fh_new_string(prog, buffer[i]);
        free(buffer[i]);
    }

    *ret = arr;
    return 0;
}

static int fn_string_upper(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_upper()", 1, n_args))
        return -1;

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string value, got: %s", fh_type_to_str(prog, args[0].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    size_t i = 0, len = strlen(str);
    char *s = malloc(sizeof(char) * len + 1);
    if (!s) return fh_set_error(prog, "string_lower(): out of memory");

    while (i < len) {
        s[i] = (char) toupper(str[i]);
        i++;
    }
    s[len] = '\0';
    *ret = fh_new_string(prog, s);
    free(s);
    return 0;
}

static int fn_string_lower(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_lower()", 1, n_args))
        return -1;

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string value, got: %s", fh_type_to_str(prog, args[0].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    size_t i = 0, len = strlen(str);
    char *s = malloc(len + 1);
    if (!s) return fh_set_error(prog, "string_lower(): out of memory");

    while (i < len) {
        s[i] = (char) tolower((unsigned char) str[i]);
        i++;
    }
    s[len] = '\0';
    *ret = fh_new_string(prog, s);
    free(s);
    return 0;
}

static int fn_string_match(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_match()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "expected string values, got: %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type)
        );

    const char *input_str = GET_VAL_STRING_DATA(&args[0]);
    const char *input_pat = GET_VAL_STRING_DATA(&args[1]);

    re_t pattern = re_compile(input_pat);
    int match_idx = re_matchp(pattern, input_str);
    if (match_idx != -1) {
        *ret = fh_new_float(match_idx);
        return 0;
    }
    *ret = fh_new_null();
    return 0;
}

static int fn_string_find(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_find()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "expected string values, got: %s and %s", fh_type_to_str(prog, args[0].type),
                            fh_type_to_str(prog, args[1].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    const char *find = GET_VAL_STRING_DATA(&args[1]);

    const char *r = strstr(str, find);
    *ret = fh_new_integer(r ? (int)(r - str) : -1);
    return 0;
}

static void reverse_string(char *str) {
    const size_t len = strlen(str);
    if (len == 0)
        return;

    /* get range */
    char *start = str;
    char *end = start + len - 1; /* -1 for \0 */
    char temp;

    /* reverse */
    while (end > start) {
        /* swap */
        temp = *start;
        *start = *end;
        *end = temp;

        /* move */
        ++start;
        --end;
    }
}

static int fn_string_reverse(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_reverse()", 1, n_args))
        return -1;

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string values, got: %s", fh_type_to_str(prog, args[0].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);

    /* We have to alloc a new space in memory because otherwise there's no way to avoid this:
     * let a = "hi";
     * let b = string_reverse(a);
     * b becomes "ih" but 'a' as well!
     */
    char *reverse = malloc(sizeof(char) * strlen(str) + 1);
    strcpy(reverse, str);

    reverse_string(reverse);

    *ret = fh_new_string(prog, reverse);
    free(reverse);
    return 0;
}

/* string_rep(s, n [, sep]) -- s repeated n times, with sep between copies.
 * Modelled on Lua's string.rep; n <= 0 gives the empty string. */
static int fn_string_rep(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args < 2 || n_args > 3)
        return fh_set_error(prog, "string_rep(): expected 2 or 3 arguments (string, count [, separator])");

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "string_rep(): argument 1 must be a string, got %s",
                            fh_type_to_str(prog, args[0].type));

    int32_t count32;
    if (fh_arg_int32(prog, &args[1], "string_rep()", 1, &count32) < 0)
        return -1;

    const char *sep = "";
    if (n_args == 3) {
        if (!fh_is_string(&args[2]))
            return fh_set_error(prog, "string_rep(): argument 3 must be a string, got %s",
                                fh_type_to_str(prog, args[2].type));
        sep = GET_VAL_STRING_DATA(&args[2]);
    }

    if (count32 <= 0) {
        *ret = fh_new_string(prog, "");
        return 0;
    }

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    const size_t len = strlen(str);
    const size_t sep_len = strlen(sep);
    const size_t n = (size_t) count32;

    /* n * (len + sep_len) can wrap on a 32-bit size_t long before malloc has
     * a chance to fail, so check the multiplication itself. */
    const size_t per_copy = len + sep_len;
    if (per_copy != 0 && n > (SIZE_MAX - 1) / per_copy)
        return fh_set_error(prog, "string_rep(): resulting string is too large");

    const size_t total = n * len + (n - 1) * sep_len;
    char *res = malloc(total + 1);
    if (!res) return fh_set_error(prog, "string_rep(): out of memory");

    char *w = res;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && sep_len) {
            memcpy(w, sep, sep_len);
            w += sep_len;
        }
        memcpy(w, str, len);
        w += len;
    }
    *w = '\0';

    *ret = fh_new_string(prog, res);
    free(res);
    return 0;
}

static int fn_string_starts_with(struct fh_program *prog, struct fh_value *ret,
                                 struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_starts_with()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "string_starts_with(): expected two strings");

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    const char *prefix = GET_VAL_STRING_DATA(&args[1]);
    const size_t prefix_len = strlen(prefix);

    *ret = fh_new_bool(strlen(str) >= prefix_len && memcmp(str, prefix, prefix_len) == 0);
    return 0;
}

static int fn_string_ends_with(struct fh_program *prog, struct fh_value *ret,
                               struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_ends_with()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1]))
        return fh_set_error(prog, "string_ends_with(): expected two strings");

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    const char *suffix = GET_VAL_STRING_DATA(&args[1]);
    const size_t str_len = strlen(str);
    const size_t suffix_len = strlen(suffix);

    *ret = fh_new_bool(str_len >= suffix_len &&
                       memcmp(str + str_len - suffix_len, suffix, suffix_len) == 0);
    return 0;
}

static char *substr(char const *input, size_t start, size_t len) {
    char *ret = malloc(len + 1);
    if (!ret) return NULL;
    memcpy(ret, input + start, len);
    ret[len] = '\0';
    return ret;
}

static int fn_string_substr(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_substr()", 3, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_integer(&args[1]) || !fh_is_integer(&args[2]))
        return fh_set_error(prog, "expected string, integer and integer values, got: %s %s and %s",
                            fh_type_to_str(prog, args[0].type),
                            fh_type_to_str(prog, args[1].type), fh_type_to_str(prog, args[2].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    int32_t start32, len32;
    if (fh_arg_int32(prog, &args[1], "string_substr()", 1, &start32) < 0) return -1;
    if (fh_arg_int32(prog, &args[2], "string_substr()", 2, &len32) < 0) return -1;

    const int start = (int) start32;
    int len = (int)len32;
    if (len < 0 || start < 0)
        return fh_set_error(prog, "cannot have a negative start or length");
    const int str_len = (int)strlen(str);
    if (start > str_len)
        return fh_set_error(prog, "start index out of bounds");
    // a length past the end means "to the end": never copy beyond the string
    if (len > str_len - start)
        len = str_len - start;
    char *ret_str = substr(str, (size_t)start, (size_t)len);
    if (!ret_str)
        return fh_set_error(prog, "string_substr(): out of memory");
    *ret = fh_new_string(prog, ret_str);
    free(ret_str);
    return 0;
}

static int fn_string_join(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args < 2) {
        return fh_set_error(prog, "Expected at least 2 arguments of type string for string_join()\n");
    }

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "Expected string for the first parameter, got %s\n",
                            fh_type_to_str(prog, args[0].type));

    const char *join = GET_OBJ_STRING_DATA((&args[0])->data.obj);
    size_t join_len = strlen(join);

    // Validate all args and compute total length
    size_t total = 0;
    for (int i = 1; i < n_args; i++) {
        if (!fh_is_string(&args[i])) {
            return fh_set_error(prog, "Expected string for parameter %d, got %s\n", i,
                                fh_type_to_str(prog, args[i].type));
        }
        total += strlen(GET_OBJ_STRING_DATA((&args[i])->data.obj));
        if (n_args == 2) {
            // old behavior: always append join once
            total += join_len;
        } else {
            // join only between elements
            if (i < n_args - 1) total += join_len;
        }
    }

    char *res = malloc(total + 1);
    if (!res) return fh_set_error(prog, "string_join(): out of memory");
    char *p = res;

    for (int i = 1; i < n_args; i++) {
        const char *val = GET_OBJ_STRING_DATA((&args[i])->data.obj);
        size_t val_len = strlen(val);

        memcpy(p, val, val_len);
        p += val_len;

        if (n_args == 2) {
            memcpy(p, join, join_len);
            p += join_len;
        } else {
            if (i < n_args - 1) {
                memcpy(p, join, join_len);
                p += join_len;
            }
        }
    }

    *p = '\0';
    *ret = fh_new_string(prog, res);
    free(res);
    return 0;
}

// Helper function to convert cJSON to FH value
static int cjson_to_fh_value(struct fh_program *prog, cJSON *json, struct fh_value *val) {
    if (cJSON_IsNull(json)) {
        *val = fh_new_null();
        return 0;
    }
    if (cJSON_IsBool(json)) {
        *val = fh_new_bool(cJSON_IsTrue(json));
        return 0;
    }
    if (cJSON_IsNumber(json)) {
        double num = cJSON_GetNumberValue(json);
        // INT64_MAX rounds up to 2^63 as a double. Check the exclusive
        // upper bound before narrowing a potentially untrusted JSON number.
        if (num >= (double)INT64_MIN && num < -(double)INT64_MIN && num == (int64_t)num) {
            *val = fh_new_integer((int64_t)num);
        } else {
            *val = fh_new_float(num);
        }
        return 0;
    }
    if (cJSON_IsString(json)) {
        *val = fh_new_string(prog, cJSON_GetStringValue(json));
        return 0;
    }
    if (cJSON_IsArray(json)) {
        // Pinned: children are built by recursive calls that may themselves
        // allocate (and thus trigger a nested GC) before this array is
        // stored anywhere else reachable.
        struct fh_array *arr = fh_make_array(prog, true);
        if (!arr) return -1;

        int size = cJSON_GetArraySize(json);
        for (int i = 0; i < size; i++) {
            cJSON *item = cJSON_GetArrayItem(json, i);
            struct fh_value item_val;
            if (cjson_to_fh_value(prog, item, &item_val) < 0) {
                return -1;
            }
            struct fh_value *slot = fh_grow_array_object(prog, arr, 1);
            if (!slot) return -1;
            *slot = item_val;
        }

        val->type = FH_VAL_ARRAY;
        val->data.obj = (union fh_object *)arr;
        return 0;
    }
    if (cJSON_IsObject(json)) {
        // Pinned for the same reason as the array case above.
        struct fh_map *map = fh_make_map(prog, true);
        if (!map) return -1;

        cJSON *child = json->child;
        while (child) {
            struct fh_value key = fh_new_string(prog, child->string);
            struct fh_value value;
            if (cjson_to_fh_value(prog, child, &value) < 0) {
                return -1;
            }
            if (fh_add_map_object_entry(prog, map, &key, &value) < 0) {
                return -1;
            }
            child = child->next;
        }

        val->type = FH_VAL_MAP;
        val->data.obj = (union fh_object *)map;
        return 0;
    }
    return -1;
}

// Helper function to convert FH value to cJSON
static cJSON *fh_value_to_cjson(struct fh_program *prog, struct fh_value *val) {
    switch (val->type) {
        case FH_VAL_NULL:
            return cJSON_CreateNull();
        case FH_VAL_BOOL:
            return cJSON_CreateBool(val->data.b);
        case FH_VAL_INTEGER:
            return cJSON_CreateNumber((double)val->data.i);
        case FH_VAL_FLOAT:
            return cJSON_CreateNumber(val->data.num);
        case FH_VAL_STRING: {
            const char *str = GET_OBJ_STRING_DATA(val->data.obj);
            return cJSON_CreateString(str);
        }
        case FH_VAL_ARRAY: {
            struct fh_array *arr = GET_VAL_ARRAY(val);
            cJSON *json_arr = cJSON_CreateArray();
            if (!json_arr) return NULL;

            for (uint32_t i = 0; i < arr->len; i++) {
                cJSON *item = fh_value_to_cjson(prog, &arr->items[i]);
                if (!item) {
                    cJSON_Delete(json_arr);
                    return NULL;
                }
                cJSON_AddItemToArray(json_arr, item);
            }
            return json_arr;
        }
        case FH_VAL_MAP: {
            struct fh_map *map = GET_VAL_MAP(val);
            cJSON *json_obj = cJSON_CreateObject();
            if (!json_obj) return NULL;

            // fh_next_map_object_key() returns 0 even when the iteration is
            // over, signalling the end by handing back a null key. Stop on
            // that, otherwise a null key restarts the scan from the first
            // slot and this loop never terminates.
            struct fh_value key = fh_new_null();
            struct fh_value next_key;
            while (fh_next_map_object_key(map, &key, &next_key) == 0
                   && next_key.type != FH_VAL_NULL) {
                key = next_key;
                if (key.type != FH_VAL_STRING) continue;

                const char *key_str = GET_OBJ_STRING_DATA(key.data.obj);
                struct fh_value map_val;
                if (fh_get_map_object_value(map, &key, &map_val) < 0) continue;

                cJSON *json_val = fh_value_to_cjson(prog, &map_val);
                if (!json_val) {
                    cJSON_Delete(json_obj);
                    return NULL;
                }
                cJSON_AddItemToObject(json_obj, key_str, json_val);
            }
            return json_obj;
        }
        default:
            return cJSON_CreateNull();
    }
}

static int fn_json_parse(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "json_parse()", 1, n_args))
        return -1;

    if (args[0].type != FH_VAL_STRING)
        return fh_set_error(prog, "json_parse() expects a string argument");

    const char *json_str = GET_OBJ_STRING_DATA(args[0].data.obj);
    const struct fh_string *input = (const struct fh_string *)args[0].data.obj;
    if (strlen(json_str) + 1 != input->size)
        return fh_set_error(prog, "json_parse() unexpected NUL in document");
    cJSON *json = cJSON_ParseWithOpts(json_str, NULL, 1);

    if (!json) {
        const char *error_ptr = cJSON_GetErrorPtr();
        if (error_ptr) {
            return fh_set_error(prog, "json_parse() error: %s", error_ptr);
        }
        return fh_set_error(prog, "json_parse() failed to parse JSON");
    }

    int pin_state = fh_get_pin_state(prog);
    int result = cjson_to_fh_value(prog, json, ret);
    fh_restore_pin_state(prog, pin_state);
    cJSON_Delete(json);

    if (result < 0)
        return fh_set_error(prog, "json_parse() failed to convert JSON to FH value");

    return 0;
}

/*
 * json_stringify(value, [pretty])
 *
 * `pretty` is optional and defaults to false, which keeps the compact,
 * single-line output. Pass true for indented output -- worth it whenever the
 * result is a file a human reads or a diff tool has to show.
 */
static int fn_json_stringify(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args < 1 || n_args > 2)
        return fh_set_error(prog, "json_stringify(): expected 1 or 2 arguments, got %d", n_args);

    bool pretty = false;
    if (n_args == 2) {
        if (!fh_is_bool(&args[1]))
            return fh_set_error(prog, "json_stringify(): expected a boolean as the second argument");
        pretty = fh_get_bool(&args[1]);
    }

    cJSON *json = fh_value_to_cjson(prog, &args[0]);
    if (!json)
        return fh_set_error(prog, "json_stringify() failed to convert value to JSON");

    char *json_str = pretty ? cJSON_Print(json) : cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    if (!json_str)
        return fh_set_error(prog, "json_stringify() out of memory");

    *ret = fh_new_string(prog, json_str);
    cJSON_free(json_str);

    return 0;
}

static int fn_string_char(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "string_char()", 1, n_args))
        return -1;

    if (fh_is_string(&args[0])) {
        const char *c = GET_VAL_STRING_DATA(&args[0]);
        *ret = fh_new_integer(*c - '0');
    } else if (fh_is_integer(&args[0])) {
        int32_t d32;
        if (fh_arg_int32(prog, &args[0], "string_char()", 0, &d32) < 0) return -1;
        const int c = (int) d32 + '0';
        char ret_str[32];
        snprintf(ret_str, 32, "%c", c);

        *ret = fh_new_string(prog, ret_str);
    } else
        return fh_set_error(prog, "expected string or integer value, got: %s", fh_type_to_str(prog, args[0].type));

    return 0;
}

static int fn_string_format(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args == 0 || !fh_is_string(&args[0])) {
        *ret = fh_make_null();
        return 0;
    }

    const char *format = fh_get_string(&args[0]);
    int next_arg = 1;

    char buffer[MAX_ITEM];
    size_t occupied = 0;

    for (const char *c = format; *c != '\0'; c++) {
        if (*c != '%') {
            if (occupied + 1 >= MAX_ITEM)
                return fh_set_error(prog, "string_format(): output too long");
            buffer[occupied++] = *c;
            continue;
        }

        c++;
        if (*c == '\0')
            return fh_set_error(prog, "string_format(): dangling '%%' at end");

        if (next_arg >= n_args)
            return fh_set_error(prog, "string_format(): no argument supplied for '%%%c'", *c);

        size_t remaining = (occupied < MAX_ITEM) ? (MAX_ITEM - occupied) : 0;
        if (remaining == 0)
            return fh_set_error(prog, "string_format(): output too long");

        int written = 0;
        switch (*c) {
            case 'd':
                if (!fh_is_number(&args[next_arg]))
                    return fh_set_error(prog, "string_format(): invalid argument type for '%%%c'", *c);
                written = snprintf(buffer + occupied, remaining, "%lld",
                                   (long long)fh_as_i64(prog, &args[next_arg], "string_format()"));
                break;

            case 'u':
            case 'x': {
                if (!fh_is_number(&args[next_arg]))
                    return fh_set_error(prog, "string_format(): invalid argument type for '%%%c'", *c);
                unsigned long long v = (unsigned long long) fh_as_i64(prog, &args[next_arg], "string_format()");
                written = snprintf(buffer + occupied, remaining, (*c == 'u') ? "%llu" : "%llx", v);
                break;
            }

            case 'f':
            case 'g':
                if (!fh_is_float(&args[next_arg]))
                    return fh_set_error(prog, "string_format(): invalid argument type for '%%%c'", *c);
                written = snprintf(buffer + occupied, remaining, (*c == 'f') ? "%f" : "%g", args[next_arg].data.num);
                break;

            case 's':
            case 'c':
                if (!fh_is_string(&args[next_arg]))
                    return fh_set_error(prog, "string_format(): invalid argument type for '%%%c'", *c);
                written = snprintf(buffer + occupied, remaining, "%s", GET_VAL_STRING_DATA(&args[next_arg]));
                break;

            case '%':
                written = snprintf(buffer + occupied, remaining, "%%");
                next_arg--;
                break;

            default:
                return fh_set_error(prog, "string_format(): invalid format specifier: '%%%c'", *c);
        }

        if (written < 0 || (size_t) written >= remaining)
            return fh_set_error(prog, "string_format(): output too long");

        occupied += (size_t) written;
        next_arg++;
    }

    buffer[occupied] = '\0';
    *ret = fh_new_string(prog, buffer);
    return 0;
}

static inline size_t trimwhitespace(char *out, const size_t len, const char *str) {
    if (len == 0)
        return 0;

    // Trim leading space
    while (isspace((unsigned char) *str)) str++;

    if (*str == 0) {
        // All spaces?
        *out = 0;
        return 1;
    }

    // Trim trailing space
    char *end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char) *end)) end--;
    end++;

    // Set output size to minimum of trimmed string length and buffer size minus 1
    size_t out_size = (end - str) < len - 1 ? (end - str) : len - 1;

    // Copy trimmed string and add null terminator
    memcpy(out, str, out_size);
    out[out_size] = 0;

    return out_size;
}

static int fn_string_trim(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_MIN_ARGS(prog, "string_trim()", 1, n_args);

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string value, got: %s", fh_type_to_str(prog, args[0].type));

    const char *input_str = GET_VAL_STRING_DATA(&args[0]);
    const size_t len = strlen(input_str);

    char *out = malloc(len + 1);
    if (!out) return fh_set_error(prog, "string_trim(): out of memory");

    trimwhitespace(out, len + 1, input_str);

    *ret = fh_new_string(prog, out);
    free(out);
    return 0;
}

/*********** End String functions ***********/

/*********** OS functions ***********/
/* int64_t, not long: long is 32 bits on Windows, where a difference over
 * about 35 minutes of microseconds would not fit. */
static int64_t timedifference_usec(const struct timeval t0, const struct timeval t1) {
    return (int64_t) (t1.tv_sec - t0.tv_sec) * 1000000 + (int64_t) (t1.tv_usec - t0.tv_usec);
}

static int fn_os_time(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "os_time()", 0, n_args);

    struct timeval *t = malloc(sizeof(struct timeval));
    if (!t) return fh_set_error(prog, "os_time(): out of memory");

    if (gettimeofday(t, NULL) != 0) {
        free(t);
        return fh_set_error(prog, "os_time(): clock unavailable");
    }
    *ret = fh_new_c_obj(prog, t, free, FH_TIME_STRUCT_ID);
    if (!fh_is_c_obj(ret)) {
        free(t);
        return fh_set_error(prog, "os_time(): out of memory");
    }
    return 0;
}

static int fn_os_difftime(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "os_difftime()", 2, n_args))
        return -1;

    if (!fh_is_c_obj_of_type(&args[0], FH_TIME_STRUCT_ID) || !fh_is_c_obj_of_type(&args[1], FH_TIME_STRUCT_ID))
        return fh_set_error(prog, "expected two time objects");

    const struct timeval *start = (struct timeval *) fh_get_c_obj_value(&args[0]);
    const struct timeval *final = (struct timeval *) fh_get_c_obj_value(&args[1]);
    *ret = fh_new_integer(timedifference_usec(*start, *final));
    return 0;
}

/* os_clock() -- CPU time used by the process, in seconds, like Lua's
 * os.clock(). Only differences between two readings are meaningful. */
static int fn_os_clock(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "os_clock()", 0, n_args);

    const clock_t c = clock();
    if (c == (clock_t) -1)
        return fh_set_error(prog, "os_clock(): CPU time is not available on this platform");

    *ret = fh_make_float((double) c / (double) CLOCKS_PER_SEC);
    return 0;
}

/* os_monotonic() -- seconds from a monotonic clock, as a float.
 *
 * This is the one to time a benchmark with: unlike os_time() it never jumps
 * when the wall clock is adjusted, it has nanosecond resolution where the
 * platform offers it, and it needs no c_obj allocation per reading. */
static int fn_os_monotonic(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "os_monotonic()", 0, n_args);

#if defined(FH_OS_WINDOWS)
    LARGE_INTEGER freq, counter;
    if (QueryPerformanceFrequency(&freq) && QueryPerformanceCounter(&counter) && freq.QuadPart != 0) {
        *ret = fh_make_float((double) counter.QuadPart / (double) freq.QuadPart);
        return 0;
    }
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        *ret = fh_make_float((double) ts.tv_sec + (double) ts.tv_nsec / 1e9);
        return 0;
    }
#endif

    /* No monotonic source: fall back to the wall clock rather than failing,
     * so a benchmark script still runs (it is just adjustment-sensitive). */
    {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) != 0)
            return fh_set_error(prog, "os_monotonic(): no clock available on this platform");
        *ret = fh_make_float((double) tv.tv_sec + (double) tv.tv_usec / 1e6);
        return 0;
    }
}

static int fn_os_localtime(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "os_localtime()", 0, n_args);

    time_t rawtime;
    time(&rawtime);

    struct tm *timeinfo = localtime(&rawtime);
    *ret = fh_new_string(prog, asctime(timeinfo));
    return 0;
}

static int fn_os_command(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "os_command()", 1, n_args))
        return -1;
    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string value, got: %s", fh_type_to_str(prog, args[0].type));

#if defined(FH_OS_IOS)
    /* An iOS app cannot start other programs: the SDK marks system()
     * unavailable, so calling it would not even compile. There is no shell
     * to run the command in, so the command did not succeed -- the same
     * answer system() gives where no command processor exists -- and a
     * script that treats the command as optional carries on. */
    *ret = fh_make_bool(false);
    return 0;
#else
    const char *command = fh_get_string(&args[0]);
    const int rc = system(command);
    *ret = fh_make_bool(rc == 0);
    return 0;
#endif
}

static int fn_os_getenv(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "os_getenv()", 1, n_args))
        return -1;
    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "expected string value, got: %s", fh_type_to_str(prog, args[0].type));

    const char *env = fh_get_string(&args[0]);
    const char *path = getenv(env);
    if (path) {
        *ret = fh_new_string(prog, path);
        return 0;
    }
    *ret = fh_new_null();
    return 0;
}

static int fn_os_getOS(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    if (check_n_args(prog, "os_getOS()", 0, n_args))
        return -1;

    *ret = fh_new_string(prog, FH_OS);
    return 0;
}

/*********** End OS functions ***********/
static int fn_getversion(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    FH_REQUIRE_EXACT_ARGS(prog, "getversion()", 0, n_args);

    *ret = fh_new_string(prog, FH_VERSION);
    return 0;
}

static int fn_tostring(struct fh_program *prog, struct fh_value *ret,
                       struct fh_value *args, int n_args) {
    if (check_n_args(prog, "tostring()", 1, n_args)) return -1;

    if (!fh_is_number(&args[0]))
        return fh_set_error(prog, "tostring(): expected number/integer");

    if (fh_is_integer(&args[0])) {
        int needed = snprintf(NULL, 0, "%lld", (long long)args[0].data.i);
        char *buf = malloc((size_t) needed + 1);
        if (!buf) return fh_set_error(prog, "tostring(): out of memory");
        snprintf(buf, (size_t)needed + 1, "%lld", (long long)args[0].data.i);
        *ret = fh_new_string(prog, buf);
        free(buf);
        return 0;
    }

    int needed = snprintf(NULL, 0, "%g", args[0].data.num);
    char *buf = malloc((size_t) needed + 1);
    if (!buf) return fh_set_error(prog, "tostring(): out of memory");
    snprintf(buf, (size_t)needed + 1, "%g", args[0].data.num);
    *ret = fh_new_string(prog, buf);
    free(buf);
    return 0;
}


static int fn_tonumber(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "tonumber()", 1, n_args))
        return -1;

    if (!fh_is_string(&args[0]))
        return fh_set_error(prog, "tonumber(): expected string, got: %s", fh_type_to_str(prog, args[0].type));

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    if (!str) {
        *ret = fh_make_null();
        return 0;
    }

    errno = 0;
    char *end = NULL;
    const double d = strtod(str, &end);

    if (end == str) {
        *ret = fh_make_null();
        return 0;
    }

    // allow trailing whitespace only
    while (*end && isspace((unsigned char) *end)) end++;

    if (*end != '\0') {
        *ret = fh_make_null();
        return 0;
    }

    if (errno == ERANGE) {
        return fh_set_error(prog, "tonumber(): number out of range");
    }

    *ret = fh_new_float(d);
    return 0;
}

static int fn_tointeger(struct fh_program *prog, struct fh_value *ret,
                        struct fh_value *args, int n_args) {
    if (check_n_args(prog, "tointeger()", 1, n_args)) return -1;

    if (!fh_is_number(&args[0]))
        return fh_set_error(prog, "tointeger(): expected number/integer");

    const int64_t x = fh_as_i64(prog, &args[0], "tointeger()");
    if (!fh_running) {
        return -1;
    }
    *ret = fh_new_integer(x);
    return 0;
}

static int fn_gc(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) args;
    (void) n_args;

    fh_collect_garbage(prog);
    *ret = fh_new_null();
    return 0;
}

static int fn_gc_frequency(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "gc_frequency()", 1, n_args);

    if (!fh_is_number(&args[0]))
        return fh_set_error(prog, "gc_frequency(): expected number/integer");

    const int64_t freq = fh_as_i64(prog, &args[0], "gc_frequency()");
    if (!fh_running) return -1;
    if (freq < 0) return fh_set_error(prog, "gc_frequency(): must be >= 0");

    prog->gc_collect_at = (uint64_t) freq;
    *ret = fh_new_null();
    return 0;
}

static int fn_gc_pause(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    FH_REQUIRE_EXACT_ARGS(prog, "gc_pause()", 1, n_args);
    if (!fh_is_bool(&args[0]))
        return fh_set_error(prog, "gc_pause(): expected boolean");
    prog->gc_isPaused = fh_get_bool(&args[0]);
    *ret = fh_new_null();
    return 0;
}

static int fn_gc_info(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    UNUSED(args);
    if (check_n_args(prog, "gc_info()", 0, n_args))
        return fh_set_error(prog, "Expected 0 arguments");
    *ret = fh_new_float((double) prog->gc_live_bytes);
    return 0;
}

static int fn_type(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "type()", 1, n_args))
        return -1;

    *ret = fh_new_string(prog, fh_type_to_str(prog, args[0].type));

    return 0;
}

static int fn_docstring(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "docstring()", 1, n_args))
        return -1;

    if (args[0].type != FH_VAL_CLOSURE) {
        return fh_set_error(prog, "Only closures support docstrings");
    }

    const struct fh_closure *c = (struct fh_closure *) args[0].data.obj;

    *ret = fh_new_string(prog, c->doc_string ? GET_OBJ_STRING_DATA(c->doc_string) : "");
    return 0;
}

/**
 * has(array/map, object);
 * Searches for @object inside an array or a map in O(n) time.
 * If it's found then it returns the found object and an index to it, otherwise
 * returns 'false'.
 */
static int fn_has(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "has()", 2, n_args))
        return -1;

    int pin_state = fh_get_pin_state(prog);
    struct fh_array *ret_arr = fh_make_array(prog, true);
    if (!ret_arr) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }
    if (!fh_grow_array_object(prog, ret_arr, 2)) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "out of memory");
    }

    struct fh_value new_val = { .type = FH_VAL_ARRAY, .data = { .obj = (union fh_object *) ret_arr } };

    const struct fh_array *arr = GET_VAL_ARRAY(&args[0]);
    if (arr) {
        for (size_t i = 0; i < arr->len; i++) {
            struct fh_value v = arr->items[i];
            if (fh_vals_are_equal(&args[1], &v)) {
                ret_arr->items[0] = v;
                ret_arr->items[1] = fh_new_integer(i);
                new_val.data.obj = ret_arr;

                *ret = new_val;
                fh_restore_pin_state(prog, pin_state);
                return 0;
            }
        }
        *ret = fh_new_bool(false);
        fh_restore_pin_state(prog, pin_state);
        return 0;
    }
    const struct fh_map *map = GET_VAL_MAP(&args[0]);
    if (map) {
        for (uint32_t i = 0; i < map->cap; i++) {
            struct fh_map_entry *e = &map->entries[i];
            if (fh_vals_are_equal(&args[1], &e->key)) {
                ret_arr->items[0] = e->val;
                ret_arr->items[1] = fh_new_integer(i);
                new_val.data.obj = ret_arr;

                *ret = new_val;
                fh_restore_pin_state(prog, pin_state);
                return 0;
            }
        }
        *ret = fh_new_bool(false);
        fh_restore_pin_state(prog, pin_state);
        return 0;
    }
    fh_restore_pin_state(prog, pin_state);
    return fh_set_error(prog, "Expected an array or a map as the second argument.");
}

static bool fh_is_truthy(const struct fh_value *v) {
    switch (v->type) {
        case FH_VAL_NULL: return false;
        case FH_VAL_BOOL: return v->data.b;
        case FH_VAL_FLOAT: return v->data.num != 0.0;
        case FH_VAL_INTEGER: return v->data.i != 0;
        default:
            return v->data.obj != NULL;
    }
}

static int fn_assert(struct fh_program *prog, struct fh_value *ret,
                     struct fh_value *args, int n_args) {
    if (n_args < 1 || n_args > 2)
        return fh_set_error(prog, "assert() expects 1 or 2 arguments");

    if (fh_is_truthy(&args[0])) {
        *ret = fh_new_bool(true);
        return 0;
    }

    // condition repr
    char cond_buf[256];
    fh_value_repr(prog, &args[0], cond_buf, sizeof(cond_buf));

    // message handling
    if (n_args == 2) {
        if (fh_is_string(&args[1])) {
            const char *msg = fh_get_string(&args[1]);
            if (msg && msg[0] != '\0') {
                return fh_set_error(prog, "assert() failed: %s (cond=%s)", msg, cond_buf);
            }
            // empty string => still show condition
            return fh_set_error(prog, "assert() failed (cond=%s)", cond_buf);
        }

        // non-string msg: include its repr too
        char msg_buf[256];
        fh_value_repr(prog, &args[1], msg_buf, sizeof(msg_buf));
        return fh_set_error(prog, "assert() failed (cond=%s, msg=%s)", cond_buf, msg_buf);
    }

    return fh_set_error(prog, "assert() failed (cond=%s)", cond_buf);
}

static int fn_error(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) ret;

    if (check_n_args(prog, "error()", 1, n_args))
        return -1;

    const char *str = GET_VAL_STRING_DATA(&args[0]);
    if (str)
        return fh_set_error(prog, "%s", str);

    /* error(42), error(["a", "b"]): render whatever it was. Replacing the
     * message the caller meant with a complaint about its type loses the only
     * thing they were trying to say. */
    char buf[256];
    fh_value_repr(prog, &args[0], buf, sizeof(buf));
    return fh_set_error(prog, "%s", buf);
}

/* setproto(map, proto_or_null) -- give `map` a prototype, and return `map`.
 *
 * A key that `map` does not have is then looked up in `proto`, and in its
 * prototype in turn: the same job Lua gives `__index`, minus the metatable
 * around it. The prototype lives in a slot on the map rather than under a
 * reserved key, so it never shows up in next_key() or json_stringify() --
 * an object should not serialize the class it was made from.
 *
 * What this buys is one shared copy of an object's methods instead of a
 * fresh closure per method per instance.
 */
static int fn_setproto(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "setproto()", 2, n_args))
        return -1;

    if (args[0].type != FH_VAL_MAP)
        return fh_set_error(prog, "setproto(): argument 1 must be a map, got %s",
                            fh_type_to_str(prog, args[0].type));

    struct fh_map *map = GET_OBJ_MAP(args[0].data.obj);

    if (args[1].type == FH_VAL_NULL) {
        map->proto = NULL;
        *ret = args[0];
        return 0;
    }

    if (args[1].type != FH_VAL_MAP)
        return fh_set_error(prog, "setproto(): argument 2 must be a map or null, got %s",
                            fh_type_to_str(prog, args[1].type));

    struct fh_map *proto = GET_OBJ_MAP(args[1].data.obj);

    /* Reject a cycle here rather than letting every later lookup walk into
     * it. The existing chain is acyclic, so following it once is enough. */
    for (struct fh_map *p = proto; p; p = p->proto) {
        if (p == map)
            return fh_set_error(prog, "setproto(): that would make a prototype cycle");
    }

    map->proto = proto;
    *ret = args[0];
    return 0;
}

/* getproto(map) -- the map's prototype, or null if it has none. */
static int fn_getproto(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "getproto()", 1, n_args))
        return -1;

    if (args[0].type != FH_VAL_MAP)
        return fh_set_error(prog, "getproto(): argument 1 must be a map, got %s",
                            fh_type_to_str(prog, args[0].type));

    struct fh_map *proto = GET_OBJ_MAP(args[0].data.obj)->proto;
    if (!proto) {
        *ret = fh_new_null();
        return 0;
    }

    ret->type = FH_VAL_MAP;
    ret->data.obj = proto;
    return 0;
}

/* sort(array [, comparator]) -- sort an array in place, and return it.
 *
 * Without a comparator, numbers sort numerically and strings sort by
 * strcmp(); a mix of the two (or anything else) is an error, because there
 * is no defensible order between a number and a map. With one,
 * `comparator(a, b)` is asked whether a must come *before* b, which is Lua's
 * table.sort convention.
 *
 * Two properties are worth the machinery below.
 *
 * It is a stable bottom-up merge sort, which is what a script actually wants
 * when it sorts by one field after another. Merge sort also costs about half
 * the comparisons of a heapsort, and every comparison here can be a full VM
 * call -- that is the whole cost of the operation.
 *
 * And it sorts a permutation of *indices*, not the values: the values never
 * leave arr->items, which the collector reaches through the caller's
 * register. A merge sort that moved fh_values through a malloc'd scratch
 * buffer would be holding the only reference to them somewhere the GC does
 * not walk, and a comparator that allocates would collect them.
 */

struct sort_ctx {
    struct fh_program *prog;
    struct fh_array *arr;
    uint32_t len; /* the length the sort started with */
    struct fh_value comparator; /* null when there is none */
    bool has_comparator;
};

/* Ordering used when no comparator was given. Returns 1 for a < b, 0 for
 * not, -1 for "these two cannot be compared" (with the error set). */
static int sort_default_less(struct sort_ctx *ctx, const struct fh_value *a, const struct fh_value *b,
                             int *out_less) {
    if (fh_is_number(a) && fh_is_number(b)) {
        if (fh_is_integer(a) && fh_is_integer(b))
            *out_less = (a->data.i < b->data.i);
        else {
            const double da = fh_is_integer(a) ? (double) a->data.i : a->data.num;
            const double db = fh_is_integer(b) ? (double) b->data.i : b->data.num;
            *out_less = (da < db);
        }
        return 0;
    }

    if (fh_is_string(a) && fh_is_string(b)) {
        const char *sa = GET_OBJ_STRING_DATA(a->data.obj);
        const char *sb = GET_OBJ_STRING_DATA(b->data.obj);
        *out_less = (strcmp(sa, sb) < 0);
        return 0;
    }

    return fh_set_error(ctx->prog, "sort(): don't know how to order %s against %s "
                        "(pass a comparator function)",
                        fh_type_to_str(ctx->prog, a->type),
                        fh_type_to_str(ctx->prog, b->type));
}

/* Is items[ia] < items[ib]? 1 yes, 0 no, -1 error. */
static int sort_less(struct sort_ctx *ctx, uint32_t ia, uint32_t ib, int *out_less) {
    /* arr->items can have moved since the last comparison: a comparator is
     * free to append to the array. Re-read it every time. */
    const struct fh_value *items = ctx->arr->items;
    const struct fh_value a = items[ia];
    const struct fh_value b = items[ib];

    if (!ctx->has_comparator)
        return sort_default_less(ctx, &a, &b, out_less);

    struct fh_value cmp_args[2] = {a, b};
    struct fh_value cmp_ret = fh_new_null();
    int r;

    if (ctx->comparator.type == FH_VAL_CLOSURE) {
        r = fh_call_vm_function(&ctx->prog->vm, GET_OBJ_CLOSURE(ctx->comparator.data.obj),
                                cmp_args, 2, &cmp_ret);
    } else {
        r = ctx->comparator.data.c_func(ctx->prog, &cmp_ret, cmp_args, 2);
    }
    if (r < 0)
        return -1;

    /* The comparator ran arbitrary script. If it resized the array, every
     * index the sort is carrying is now meaningless -- stop rather than
     * shuffle whatever is left. */
    if (ctx->arr->len != ctx->len)
        return fh_set_error(ctx->prog, "sort(): the array was resized while it was being sorted");

    *out_less = fh_is_truthy(&cmp_ret) ? 1 : 0;
    return 0;
}

/* One merge pass over [lo, mid) and [mid, hi) of src, into dst. */
static int sort_merge(struct sort_ctx *ctx, const uint32_t *src, uint32_t *dst,
                      uint32_t lo, uint32_t mid, uint32_t hi) {
    uint32_t i = lo, j = mid, k = lo;

    while (i < mid && j < hi) {
        int less = 0;
        /* Ask whether the *right* element is strictly smaller: when it is
         * not, the left one goes first, which is what keeps equal elements
         * in their original order. */
        if (sort_less(ctx, src[j], src[i], &less) < 0)
            return -1;
        dst[k++] = less ? src[j++] : src[i++];
    }
    while (i < mid) dst[k++] = src[i++];
    while (j < hi) dst[k++] = src[j++];
    return 0;
}

static int fn_sort(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args < 1 || n_args > 2)
        return fh_set_error(prog, "sort(): expected 1 or 2 arguments (array [, comparator])");

    if (args[0].type != FH_VAL_ARRAY)
        return fh_set_error(prog, "sort(): argument 1 must be an array, got %s",
                            fh_type_to_str(prog, args[0].type));

    struct sort_ctx ctx;
    ctx.prog = prog;
    ctx.arr = GET_OBJ_ARRAY(args[0].data.obj);
    ctx.len = ctx.arr->len;
    ctx.comparator = fh_new_null();
    ctx.has_comparator = false;

    if (n_args == 2 && args[1].type != FH_VAL_NULL) {
        if (args[1].type != FH_VAL_CLOSURE && args[1].type != FH_VAL_C_FUNC)
            return fh_set_error(prog, "sort(): argument 2 must be a function, got %s",
                                fh_type_to_str(prog, args[1].type));
        ctx.comparator = args[1];
        ctx.has_comparator = true;
    }

    /* args[] points into the VM value stack, which a comparator call can
     * realloc out from under us; everything read from it is copied above.
     * The array itself stays a GC root through the caller's register. */
    const struct fh_value arr_val = args[0];
    const uint32_t n = ctx.len;

    *ret = arr_val;
    if (n < 2)
        return 0;

    if (n > (uint32_t) (SIZE_MAX / sizeof(uint32_t)) / 2)
        return fh_set_error(prog, "sort(): array is too large to sort");

    uint32_t *idx = malloc((size_t) n * sizeof(uint32_t));
    uint32_t *buf = malloc((size_t) n * sizeof(uint32_t));
    if (!idx || !buf) {
        free(idx);
        free(buf);
        return fh_set_error(prog, "sort(): out of memory");
    }
    for (uint32_t i = 0; i < n; i++)
        idx[i] = i;

    /* A comparator can leave vm->pc pointing into its own function; the
     * traceback for a later error is rendered from it. Put it back. */
    uint32_t *saved_pc = prog->vm.pc;

    int failed = 0;
    for (uint32_t width = 1; width < n && !failed; width *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * width) {
            const uint32_t mid = (lo + width < n) ? lo + width : n;
            const uint32_t hi = (lo + 2 * width < n) ? lo + 2 * width : n;
            if (sort_merge(&ctx, idx, buf, lo, mid, hi) < 0) {
                failed = 1;
                break;
            }
        }
        if (failed)
            break;
        uint32_t *swap = idx;
        idx = buf;
        buf = swap;
    }

    prog->vm.pc = saved_pc;

    if (failed) {
        free(idx);
        free(buf);
        return -1;
    }

    /* Apply the permutation in place, cycle by cycle: idx[i] is the slot the
     * value for position i is currently in. Nothing here allocates or calls
     * back into the VM, so the one value held in `tmp` cannot be collected
     * while it is out of the array. */
    struct fh_value *items = ctx.arr->items;
    for (uint32_t i = 0; i < n; i++) {
        if (idx[i] == i)
            continue;

        const struct fh_value tmp = items[i];
        uint32_t j = i;
        for (;;) {
            const uint32_t k = idx[j];
            idx[j] = j;
            if (k == i)
                break;
            items[j] = items[k];
            j = k;
        }
        items[j] = tmp;
    }

    free(idx);
    free(buf);

    *ret = arr_val;
    return 0;
}

/* pcall(f [, args...]) -- call f, and come back with the error instead of dying.
 *
 * FH has no try/catch and no unwinding: an error is a -1 all the way up, so
 * every failure -- a missing file in a binding, an index into a null, an
 * error() the script raised on purpose -- kills the program. That is fine for
 * a script and useless for a game, which wants to fail one level and carry on.
 *
 * It returns a map, always with the same three keys:
 *
 *     { ok: true,  value: <what f returned>, error: null }
 *     { ok: false, value: null, error: "<message>",
 *       file: "...", line: n, col: n, traceback: "..." }
 *
 * so the reading side is `let r = pcall(load_level, 3); if (r.ok) {...}`.
 *
 * f may be a script function or a C function: a binding that returns -1 is
 * caught the same way, which is the case that matters when the host is an
 * engine.
 */
static int fn_pcall(struct fh_program *prog, struct fh_value *ret,
                    struct fh_value *args, int n_args) {
    if (n_args < 1)
        return fh_set_error(prog, "pcall(): expected at least 1 argument (the function to call)");

    const bool is_closure = (args[0].type == FH_VAL_CLOSURE);
    const bool is_c_func  = (args[0].type == FH_VAL_C_FUNC);
    if (!is_closure && !is_c_func)
        return fh_set_error(prog, "pcall(): argument 1 must be a function, got %s",
                            fh_type_to_str(prog, args[0].type));

    struct fh_vm *vm = &prog->vm;
    const int n_call_args = n_args - 1;

    /* args[] points into the VM's value stack, which the call below may
     * realloc -- so take a copy before it can move underneath us. */
    struct fh_value inline_args[8];
    struct fh_value *call_args = inline_args;
    if (n_call_args > (int) (sizeof(inline_args) / sizeof(inline_args[0]))) {
        call_args = malloc(sizeof(struct fh_value) * (size_t) n_call_args);
        if (!call_args)
            return fh_set_error(prog, "pcall(): out of memory");
    }
    if (n_call_args > 0)
        memcpy(call_args, &args[1], sizeof(struct fh_value) * (size_t) n_call_args);

    const int base_depth = call_frame_stack_size(&vm->call_stack);
    uint32_t *saved_pc = vm->pc;

    struct fh_value call_ret = fh_new_null();
    int r;
    if (is_closure) {
        r = fh_call_vm_function(vm, GET_OBJ_CLOSURE(args[0].data.obj),
                                call_args, n_call_args, &call_ret);
    } else {
        r = args[0].data.c_func(prog, &call_ret, call_args, n_call_args);
    }

    if (call_args != inline_args)
        free(call_args);

    vm->pc = saved_pc;

    /* Everything the failed call left behind, read before it is thrown away:
     * fh_get_error() renders the traceback from the frames that are still on
     * the stack, and it overwrites last_error_msg with what it rendered, so
     * the raw message has to be copied out first. */
    char message[sizeof(prog->last_error_msg)] = "";
    char traceback[2048] = "";
    const char *file = NULL;
    int line = 0, col = 0;

    if (r < 0) {
        snprintf(message, sizeof(message), "%s", prog->last_error_msg);

        if (vm->last_error_addr >= 0) {
            const struct fh_src_loc *loc = &vm->last_error_loc;
            file = fh_get_symbol_name(&prog->src_file_names, loc->file_id);
            line = loc->line;
            col = loc->col;
        }
        snprintf(traceback, sizeof(traceback), "%s", fh_get_error(prog));

        fh_unwind_vm_call_stack(vm, base_depth);

        /* Put the program back the way pcall found it: the error is handled
         * now, and fh_set_error() clears fh_running, which several builtins
         * read as "an argument conversion failed". */
        prog->last_error_msg[0] = '\0';
        vm->last_error_addr = -1;
        vm->last_error_frame_index = -1;
        vm->last_error_loc = fh_make_src_loc(0, 0, 0);
        fh_running = true;
    }

    /* Assembling the result allocates a map and a few strings, and call_ret
     * lives in a stack slot the GC no longer walks, so hold the collector off
     * for the handful of allocations rather than pinning each one. */
    const bool was_paused = prog->gc_isPaused;
    const int pin_state = fh_get_pin_state(prog);
    prog->gc_isPaused = true;

    struct fh_map *map = fh_make_map(prog, true);
    int failed = (map == NULL);
    if (!failed)
        failed = (fh_alloc_map_object_len(prog, map, 8) < 0);

    if (!failed) {
        struct fh_value key;

#define PCALL_PUT(k, v) do {                                              \
            key = fh_new_string(prog, (k));                               \
            struct fh_value tmp_val = (v);                                \
            if (fh_add_map_object_entry(prog, map, &key, &tmp_val) < 0) { \
                failed = 1;                                               \
                goto pcall_done;                                          \
            }                                                             \
        } while (0)

        PCALL_PUT("ok", fh_new_bool(r >= 0));
        PCALL_PUT("value", (r >= 0) ? call_ret : fh_new_null());
        PCALL_PUT("error", (r >= 0) ? fh_new_null() : fh_new_string(prog, message));

        if (r < 0) {
            PCALL_PUT("file", file ? fh_new_string(prog, file) : fh_new_null());
            PCALL_PUT("line", fh_new_integer(line));
            PCALL_PUT("col", fh_new_integer(col));
            PCALL_PUT("traceback", fh_new_string(prog, traceback));
        }
#undef PCALL_PUT
    }

pcall_done:
    prog->gc_isPaused = was_paused;

    if (failed) {
        fh_restore_pin_state(prog, pin_state);
        return fh_set_error(prog, "pcall(): out of memory");
    }

    ret->type = FH_VAL_MAP;
    ret->data.obj = (union fh_object *) map;
    fh_restore_pin_state(prog, pin_state);
    return 0;
}

static int fn_delete(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "delete()", 2, n_args))
        return -1;

    struct fh_array *arr = GET_VAL_ARRAY(&args[0]);
    if (arr) {
        if (!fh_is_number(&args[1]))
            return fh_set_error(prog, "delete(): argument 2 must be a number");
        int32_t idx32;
        if (fh_arg_int32(prog, &args[1], "delete()", 1, &idx32) < 0) return -1;
        if (idx32 < 0) return fh_set_error(prog, "delete(): array index out of bounds: %d", (int) idx32);
        const uint32_t index = (uint32_t) idx32;
        if (index >= arr->len)
            return fh_set_error(prog, "delete(): array index out of bounds: %d", index);
        *ret = arr->items[index];
        if (index + 1 < arr->len)
            memmove(arr->items + index, arr->items + index + 1, (arr->len - (index + 1)) * sizeof(struct fh_value));
        arr->len--;
        return 0;
    }
    struct fh_map *map = GET_VAL_MAP(&args[0]);
    if (map) {
        if (fh_get_map_object_value(map, &args[1], ret) < 0
            || fh_delete_map_object_entry(map, &args[1]) < 0)
            return fh_set_error(prog, "delete(): key not in map");
        return 0;
    }
    return fh_set_error(prog, "delete(): argument 1 must be an array or map, got %s and %s",
                        fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));
}

/**
* Resets a map or an array. Doing this you won't have to reallocate an object.
* ex:
* let map = {};
* while (true) {
*  <.... some code ....>
*  map = {}; # reset map, old way
*  reset(map); # reset map, new way
* }
*/
static int fn_reset(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "reset()", 1, n_args))
        return -1;

    struct fh_map *map = GET_VAL_MAP(&args[0]);
    if (map) {
        fh_reset_map(map);
    } else {
        struct fh_array *arr = GET_VAL_ARRAY(&args[0]);
        if (!arr)
            return fh_set_error(prog, "reset(): argument 1 must be a map or array");
        fh_reset_array(arr);
    }

    *ret = fh_new_null();
    return 0;
}

static int fn_next_key(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "next_key()", 2, n_args))
        return -1;

    struct fh_map *map = GET_VAL_MAP(&args[0]);
    if (!map)
        return fh_set_error(prog, "next_key(): argument 1 must be a map");
    if (fh_next_map_object_key(map, &args[1], ret) < 0)
        return fh_set_error(prog, "next_key(): key not in map, got %s and %s",
                            fh_type_to_str(prog, args[0].type), fh_type_to_str(prog, args[1].type));
    return 0;
}

static int fn_contains_key(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "contains_key()", 2, n_args))
        return -1;

    struct fh_map *map = GET_VAL_MAP(&args[0]);
    if (!map)
        return fh_set_error(prog, "contains_key(): argument 1 must be a map");
    if (fh_get_map_object_value(map, &args[1], ret) < 0) {
        *ret = fh_make_bool(false);
        return 0;
    }
    //printf("key "); print_value(&args[1]); printf(" has value "); print_value(ret); printf("\n");
    *ret = fh_make_bool(true);

    return 0;
}

static int fn_reserve(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "reserve()", -2, n_args)) return -1;


    const bool is_array = fh_is_array(&args[0]);
    const bool is_map = fh_is_map(&args[0]);
    if (!is_array && !is_map)
        return fh_set_error(prog, "reserve(): argument 1 must be an array or map");

    if (!fh_is_number(&args[1]))
        return fh_set_error(prog, "reserve(): argument 2 (capacity) must be a number");

    int32_t cap32;
    if (fh_arg_int32(prog, &args[1], "reserve()", 1, &cap32) < 0) return -1;
    if (cap32 < 0) return fh_set_error(prog, "reserve(): invalid capacity");

    if (is_array) {
        struct fh_array *arr = GET_VAL_ARRAY(&args[0]);
        if (fh_reserve_array_capacity(prog, arr, cap32) < 0)
            return -1;
    } else {
        if (fh_alloc_map_len(prog, &args[0], cap32) < 0)
            return -1;
    }

    *ret = args[0];
    return 0;
}

static int fn_print(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) prog;

    for (int i = 0; i < n_args; i++)
        print_value(&args[i]);
    *ret = fh_make_null();
    return 0;
}


static const struct fh_vm_call_frame *fh_find_last_user_frame(const struct fh_vm *vm) {
    const int n = call_frame_stack_size(&vm->call_stack);
    for (int i = n - 1; i >= 0; --i) {
        const struct fh_vm_call_frame *f = call_frame_stack_item(&vm->call_stack, i);
        if (f && f->closure) return f; // non C-call frame
    }
    return NULL;
}

static void fh_print_src_loc_if_any(const struct fh_program *prog,
                                    const struct fh_vm_call_frame *frame) {
    if (!frame || !frame->closure) {
        putchar('\n');
        return;
    }

    const struct fh_func_def *func_def = frame->closure->func_def;

    const char *file = fh_get_symbol_name(&prog->src_file_names, func_def->code_creation_loc.file_id);

    if (!file) file = "<unknown>";

    printf(" %s:%d:%d\n",
           file,
           func_def->code_creation_loc.line,
           func_def->code_creation_loc.col);
}

static int fn_println(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    for (int i = 0; i < n_args; i++) {
        print_value(&args[i]);
    }

    const struct fh_vm_call_frame *frame = fh_find_last_user_frame(&prog->vm);
    fh_print_src_loc_if_any(prog, frame);

    *ret = fh_make_null();
    return 0;
}

static int fn_printf(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (n_args == 0 || !fh_is_string(&args[0]))
        goto end;

    int next_arg = 1;
    for (const char *c = fh_get_string(&args[0]); *c != '\0'; c++) {
        if (*c != '%') {
            putchar(*c);
            continue;
        }
        c++;
        if (*c == '%') {
            putchar('%');
            continue;
        }
        if (next_arg >= n_args)
            return fh_set_error(prog, "printf(): no argument supplied for '%%%c'", *c);

        switch (*c) {
            case 'd':
                if (!fh_is_integer(&args[next_arg]))
                    return fh_set_error(prog, "printf(): invalid argument type for '%%%c'", *c);
                printf("%lld", args[next_arg].data.i);
                break;

            case 'u':
            case 'x':
                if (!fh_is_integer(&args[next_arg]))
                    return fh_set_error(prog, "printf(): invalid argument type for '%%%c'", *c);
                printf((*c == 'u') ? "%llu" : "%llx", (unsigned long long) args[next_arg].data.i);
                break;

            case 'f':
            case 'g':
                if (!fh_is_float(&args[next_arg]))
                    return fh_set_error(prog, "printf(): invalid argument type for '%%%c'", *c);
                printf((*c == 'f') ? "%f" : "%g", args[next_arg].data.num);
                break;

            case 's':
                print_value(&args[next_arg]);
                break;

            default:
                return fh_set_error(prog, "printf(): invalid format specifier: '%%%c'", *c);
        }
        next_arg++;
    }

end:
    *ret = fh_make_null();
    return 0;
}

static int fn_eval(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    if (check_n_args(prog, "eval()", 2, n_args))
        return -1;

    if (!fh_is_string(&args[0]) || !fh_is_string(&args[1])) {
        return fh_set_error(prog, "Expected string code and function to call from string code");
    }

    const char *code = fh_get_string(&args[0]);
    const char *fn_name = fh_get_string(&args[1]);

    struct fh_input *in = fh_open_input_string(code);

    if (!in) {
        return fh_set_error(prog, "Couldn't read input string: %s",
                            code);
    }

    struct fh_program *p = fh_new_program();
    if (!p) {
        fh_close_input(in);
        return fh_set_error(prog, "eval(): out of memory");
    }
    p->net_enabled = prog->net_enabled; // or eval() would be a way around it
    if (fh_compile_input(p, in) < 0) {
        fh_free_program(p);
        return fh_set_error(prog, "Couldn't compile input string: %s",
                            code);
    }

    /*
     * We don't allow passing parameters from program to the string code
     * because this could expose security breaches!
     */
    if (fh_call_function(p, fn_name, NULL, 0, ret) < 0) {
        fh_free_program(p);
        return fh_set_error(prog, "Couldn't call function %s\n", fn_name);
    }

    // See more about it in fh.h
    if (vec_push(fh_programs_vector, p) != 0) {
        fh_free_program(p);
        return fh_set_error(prog, "eval(): out of memory");
    }
    return 0;
}

#define DEF_FN(name)  { #name, fn_##name }
const struct fh_named_c_func fh_std_c_funcs[] = {
    DEF_FN(math_md5),
    DEF_FN(math_bcrypt_gen_salt),
    DEF_FN(math_bcrypt_hashpw),

    DEF_FN(math_clamp),
    DEF_FN(math_abs),
    DEF_FN(math_acos),
    DEF_FN(math_asin),
    DEF_FN(math_atan),
    DEF_FN(math_atan2),
    DEF_FN(math_ceil),
    DEF_FN(math_cos),
    DEF_FN(math_cosh),
    DEF_FN(math_deg),
    DEF_FN(math_exp),
    DEF_FN(math_floor),
    DEF_FN(math_fmod),
    DEF_FN(math_frexp),
    DEF_FN(math_huge),
    DEF_FN(math_ldexp),
    DEF_FN(math_log),
    DEF_FN(math_log10),
    DEF_FN(math_max),
    DEF_FN(math_min),
    DEF_FN(math_modf),
    DEF_FN(math_pi),
    DEF_FN(math_flt_epsilon),
    DEF_FN(math_pow),
    DEF_FN(math_rad),
    DEF_FN(math_random),
    DEF_FN(math_randomseed),
    DEF_FN(math_sin),
    DEF_FN(math_sinh),
    DEF_FN(math_sqrt),
    DEF_FN(math_tan),
    DEF_FN(math_tanh),
    DEF_FN(math_maxval),

    DEF_FN(io_tar_open),
    DEF_FN(io_tar_read),
    DEF_FN(io_tar_list),
    DEF_FN(io_tar_write_header),
    DEF_FN(io_tar_write_data),
    DEF_FN(io_tar_write_finalize),
    DEF_FN(io_tar_close),
    DEF_FN(io_open),
    DEF_FN(io_read),
    DEF_FN(io_scan_line),
    DEF_FN(io_write),
    DEF_FN(io_close),
    DEF_FN(io_seek),
    DEF_FN(io_rename),
    DEF_FN(io_remove),
    DEF_FN(io_mkdir),
    DEF_FN(io_filetype),

    DEF_FN(string_slice),
    DEF_FN(string_split),
    DEF_FN(string_upper),
    DEF_FN(string_lower),
    DEF_FN(string_find),
    DEF_FN(string_match),
    DEF_FN(string_reverse),
    DEF_FN(string_substr),
    DEF_FN(string_char),
    DEF_FN(string_trim),
    DEF_FN(string_format),
    DEF_FN(string_join),
    DEF_FN(string_rep),
    DEF_FN(string_starts_with),
    DEF_FN(string_ends_with),

    DEF_FN(os_time),
    DEF_FN(os_clock),
    DEF_FN(os_monotonic),
    DEF_FN(os_difftime),
    DEF_FN(os_localtime),
    DEF_FN(os_command),
    DEF_FN(os_getenv),
    DEF_FN(os_getOS),

    DEF_FN(eval),
    DEF_FN(has),
    DEF_FN(getversion),
    DEF_FN(gc),
    DEF_FN(gc_info),
    DEF_FN(gc_pause),
    DEF_FN(gc_frequency),
    DEF_FN(tonumber),
    DEF_FN(tointeger),
    DEF_FN(tostring),
    DEF_FN(type),
    DEF_FN(docstring),
    DEF_FN(error),
    DEF_FN(pcall),
    DEF_FN(assert),
    DEF_FN(print),
    DEF_FN(println),
    DEF_FN(printf),
    DEF_FN(reset),
    DEF_FN(next_key),
    DEF_FN(contains_key),
    DEF_FN(reserve),
    DEF_FN(sort),
    DEF_FN(setproto),
    DEF_FN(getproto),
    DEF_FN(delete),

    DEF_FN(json_parse),
    DEF_FN(json_stringify),

    DEF_FN(net_is_supported),
    DEF_FN(net_host),
    DEF_FN(net_client),
    DEF_FN(net_local_addresses),

    DEF_FN(net_poll),
    DEF_FN(net_send),
    DEF_FN(net_broadcast),
    DEF_FN(net_flush),
    DEF_FN(net_disconnect),
    DEF_FN(net_close),
    DEF_FN(net_state),
    DEF_FN(net_id),
    DEF_FN(net_port),
    DEF_FN(net_peers),
    DEF_FN(net_stats),
    DEF_FN(net_simulate),

    DEF_FN(net_packet_new),
    DEF_FN(net_packet_write_bits),
    DEF_FN(net_packet_write_bool),
    DEF_FN(net_packet_write_number),
    DEF_FN(net_packet_write_float),
    DEF_FN(net_packet_write_string),
    DEF_FN(net_packet_read_bits),
    DEF_FN(net_packet_read_bool),
    DEF_FN(net_packet_read_number),
    DEF_FN(net_packet_read_float),
    DEF_FN(net_packet_read_string),
    DEF_FN(net_packet_is_bad),
    DEF_FN(net_packet_size),
    DEF_FN(net_packet_reset),

    DEF_FN(net_schema_new),

    DEF_FN(net_history_new),
    DEF_FN(net_history_write),
    DEF_FN(net_history_read),
    DEF_FN(net_history_tick),
};
const int fh_std_c_funcs_len = sizeof(fh_std_c_funcs) / sizeof(fh_std_c_funcs[0]);

/*
 * Standard library namespaces.
 *
 * Every math_*, io_*, string_*, os_*, json_* and net_* function is also a field
 * of a global map named after its prefix: math.sin is math_sin, string.split is
 * string_split and io.tar.open is io_tar_open. The field holds the same C
 * function value as the flat name, so both spellings run the same code and
 * compare equal, and every script written against the flat names keeps
 * working.
 *
 * gc_* has no namespace: gc is already a function, and a global map named gc
 * would hide it.
 *
 * Each access goes through a map lookup, which a flat name does not need.
 * In a hot loop, copy the function to a local first: let sin = math.sin;
 */
static const char *const std_namespaces[] = {"math", "io", "string", "os", "json", "net"};

// Families inside a namespace: io_tar_open is io.tar.open, and
// net_packet_new is net.packet.new.
static const struct {
    const char *parent, *name;
} std_families[] = {
    {"io", "tar"},
    {"net", "packet"},
    {"net", "schema"},
    {"net", "history"},
};

static struct fh_map *std_namespace_child(struct fh_program *prog, struct fh_map *parent,
                                          const char *name) {
    struct fh_string *str = fh_make_string(prog, true, name);
    if (!str)
        return NULL;
    struct fh_value key = { .type = FH_VAL_STRING, .data.obj = str };
    struct fh_value child;
    if (fh_get_map_object_value(parent, &key, &child) == 0)
        return GET_VAL_MAP(&child);

    struct fh_map *map = fh_make_map(prog, true);
    if (!map)
        return NULL;
    child = (struct fh_value){ .type = FH_VAL_MAP, .data.obj = map };
    if (fh_add_map_object_entry(prog, parent, &key, &child) < 0)
        return NULL;
    return map;
}

/* func in the map of namespace i, root, if it is named after it: math_sin as
 * math.sin, io_tar_open as io.tar.open. */
static int add_std_member(struct fh_program *prog, struct fh_map *root, int i,
                          const struct fh_named_c_func *func) {
    const char *parent = std_namespaces[i];
    const char *sep = strchr(func->name, '_');
    if (!sep || strlen(parent) != (size_t)(sep - func->name) ||
        strncmp(func->name, parent, (size_t)(sep - func->name)) != 0)
        return 0;

    struct fh_map *target = root;
    const char *field = sep + 1;
    for (int k = 0; k < ARRAY_SIZE(std_families); k++) {
        const size_t len = strlen(std_families[k].name);
        if (strcmp(parent, std_families[k].parent) == 0 &&
            strncmp(field, std_families[k].name, len) == 0 && field[len] == '_') {
            target = std_namespace_child(prog, root, std_families[k].name);
            if (!target)
                return -1;
            field += len + 1;
            break;
        }
    }

    struct fh_string *key_str = fh_make_string(prog, true, field);
    if (!key_str)
        return -1;
    struct fh_value key = {.type = FH_VAL_STRING, .data.obj = key_str};
    struct fh_value fn = fh_new_c_func(func->func);
    return fh_add_map_object_entry(prog, target, &key, &fn);
}

/* Namespace i, as a global variable: a map of the functions named after it.
 * What it makes stays pinned until the caller restores the pin state. */
static int add_std_namespace(struct fh_program *prog, int i) {
    struct fh_map *root = fh_make_map(prog, true);
    if (!root)
        return -1;
    struct fh_value val = {.type = FH_VAL_MAP, .data.obj = root};
    if (fh_add_global_var(prog, std_namespaces[i], &val) < 0)
        return -1;
    for (int f = 0; f < fh_std_c_funcs_len; f++)
        if (add_std_member(prog, root, i, &fh_std_c_funcs[f]) < 0)
            return -1;
    return 0;
}

int fh_add_std_namespaces(struct fh_program *prog) {
    const int pin_state = fh_get_pin_state(prog);
    int ret = 0;
    for (int i = 0; ret == 0 && i < ARRAY_SIZE(std_namespaces); i++)
        ret = add_std_namespace(prog, i);
    // The global variables are roots from here on.
    fh_restore_pin_state(prog, pin_state);
    return ret == 0 ? 0 : fh_set_error(prog, "out of memory");
}

/*
 * A script that declares a global variable or function with a namespace's
 * name (let json = ...; fn string(s) { ... }) gets that name, exactly as it
 * did before the namespaces existed: the namespace global is dropped instead
 * of the declaration failing, or a call resolving to the map. The flat
 * names (json_parse, string_split) are not affected.
 *
 * Only the first declaration takes the name over. A second one is an
 * ordinary redeclaration and fails as any other would.
 */
void fh_claim_std_namespace(struct fh_program *prog, const char *name) {
    for (int i = 0; i < ARRAY_SIZE(std_namespaces); i++) {
        if (strcmp(name, std_namespaces[i]) != 0)
            continue;
        if (prog->std_namespaces_claimed & (1u << i))
            return;
        prog->std_namespaces_claimed |= 1u << i;

        struct fh_value **slot = map_get(&prog->global_vars_map, name);
        if (slot) {
            free(*slot);
            map_remove(&prog->global_vars_map, name);
        }
        return;
    }
}

/*
 * Puts back each namespace claimed since claimed, the earlier
 * std_namespaces_claimed. A chunk that declared a global or a function with a
 * namespace's name failed to compile and took the declaration out again
 * (undeclare() in compiler.c): the namespace was gone with it, and math.sin
 * with it, for the chunks compiled after. Out of memory, it stays gone.
 */
void fh_unclaim_std_namespaces(struct fh_program *prog, unsigned claimed) {
    const int pin_state = fh_get_pin_state(prog);
    for (int i = 0; i < ARRAY_SIZE(std_namespaces); i++) {
        const unsigned bit = 1u << i;
        if ((prog->std_namespaces_claimed & bit) && !(claimed & bit)) {
            prog->std_namespaces_claimed &= ~bit;
            add_std_namespace(prog, i);
        }
    }
    fh_restore_pin_state(prog, pin_state);
}
