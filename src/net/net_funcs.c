/* net_funcs.c -- the net_* functions a script calls
 *
 * Two kinds of mistakes, two answers:
 *
 * - A wrong argument is the programmer's, and raises an error like everywhere
 *   else in FH.
 * - Wrong data from the network is nobody's here, and never raises anything:
 *   an uncaught error ends the program, and a stranger must not be able to do
 *   that. Reads give 0 and mark the packet as bad, and a snapshot that makes
 *   no sense is answered with null.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../program.h"
#include "../value.h"
#include "net.h"
#include "net_funcs.h"

#define MAX_ITEMS UINT16_MAX /* things in one snapshot */
#define MAX_STRING 65535     /* bytes in one written string */

void fh_set_net_enabled(struct fh_program *prog, bool enabled) {
    prog->net_enabled = enabled;
}

/* --- objects and their methods ------------------------------------------- */

/* enum fh_net_kind is in program.h, which keeps one method map for each. */
#define SESSION FH_NET_KIND_SESSION
#define PACKET FH_NET_KIND_PACKET
#define SCHEMA FH_NET_KIND_SCHEMA
#define HISTORY FH_NET_KIND_HISTORY

static const struct net_type {
    int id;
    const char *name;
    struct fh_named_c_func methods[16];
} net_types[FH_NET_KINDS] = {
    [SESSION] = { FH_NET_SESSION_STRUCT_ID, "a session", {
        { "poll", fn_net_poll },
        { "send", fn_net_send },
        { "broadcast", fn_net_broadcast },
        { "flush", fn_net_flush },
        { "disconnect", fn_net_disconnect },
        { "close", fn_net_close },
        { "state", fn_net_state },
        { "id", fn_net_id },
        { "port", fn_net_port },
        { "peers", fn_net_peers },
        { "stats", fn_net_stats },
        { "simulate", fn_net_simulate },
    } },
    [PACKET] = { FH_NET_PACKET_STRUCT_ID, "a packet", {
        { "write_bits", fn_net_packet_write_bits },
        { "write_bool", fn_net_packet_write_bool },
        { "write_number", fn_net_packet_write_number },
        { "write_float", fn_net_packet_write_float },
        { "write_string", fn_net_packet_write_string },
        { "read_bits", fn_net_packet_read_bits },
        { "read_bool", fn_net_packet_read_bool },
        { "read_number", fn_net_packet_read_number },
        { "read_float", fn_net_packet_read_float },
        { "read_string", fn_net_packet_read_string },
        { "is_bad", fn_net_packet_is_bad },
        { "size", fn_net_packet_size },
        { "reset", fn_net_packet_reset },
    } },
    [SCHEMA] = { FH_NET_SCHEMA_STRUCT_ID, "a schema", { { NULL, NULL } } },
    [HISTORY] = { FH_NET_HISTORY_STRUCT_ID, "a history", {
        { "write", fn_net_history_write },
        { "read", fn_net_history_read },
        { "tick", fn_net_history_tick },
    } },
};

/* Makes the maps behind session:poll() and the like. They are not the net.*
 * namespace, which a script may change or replace.
 *
 * Called once, when a program starts. The maps are pinned and never unpinned,
 * as vm.char_cache is, so they are roots for as long as the program lives and
 * the collector needs to know nothing about them. */
int fh_net_init_methods(struct fh_program *prog) {
    for (int kind = 0; kind < ARRAY_SIZE(net_types); kind++) {
        prog->net_methods[kind] = fh_make_map(prog, true);
        if (!prog->net_methods[kind])
            return fh_set_error(prog, "out of memory");
    }

    const int pin_state = fh_get_pin_state(prog); /* above the maps: those stay */
    for (int kind = 0; kind < ARRAY_SIZE(net_types); kind++) {
        for (int i = 0; i < ARRAY_SIZE(net_types[kind].methods) && net_types[kind].methods[i].name; i++) {
            const struct fh_named_c_func *method = &net_types[kind].methods[i];
            struct fh_string *name = fh_make_string(prog, true, method->name);
            struct fh_value key = { .type = FH_VAL_STRING, .data.obj = name };
            struct fh_value func = fh_new_c_func(method->func);
            if (!name || fh_add_map_object_entry(prog, prog->net_methods[kind], &key, &func) < 0)
                return fh_set_error(prog, "out of memory");
        }
    }
    fh_restore_pin_state(prog, pin_state);
    return 0;
}

/* Wraps ptr, or frees it and raises an error. */
static int new_object(struct fh_program *prog, struct fh_value *ret, enum fh_net_kind kind, void *ptr,
                      fh_c_obj_gc_callback free_ptr) {
    *ret = fh_new_c_obj(prog, ptr, free_ptr, net_types[kind].id);
    if (!fh_is_c_obj(ret)) {
        free_ptr(ptr);
        return fh_set_error(prog, "out of memory");
    }
    fh_get_c_obj(ret)->methods = prog->net_methods[kind];
    return 0;
}

static void free_session(void *ptr) {
    fh_net_session_free(ptr);
}

static void free_packet(void *ptr) {
    fh_net_packet_free(ptr);
}

static void free_schema(void *ptr) {
    fh_net_schema_unref(ptr);
}

static void free_history(void *ptr) {
    fh_net_history_free(ptr);
}

/* --- arguments ----------------------------------------------------------- */

static int check_count(struct fh_program *prog, const char *fn, int min, int max, int n_args) {
    if (n_args >= min && n_args <= max)
        return 0;
    if (min == max)
        return fh_set_error(prog, "%s: expected %d argument(s), got %d", fn, min, n_args);
    return fh_set_error(prog, "%s: expected %d to %d arguments, got %d", fn, min, max, n_args);
}

static void *get_object(struct fh_program *prog, const char *fn, struct fh_value *args, int index,
                        enum fh_net_kind kind) {
    if (!fh_is_c_obj_of_type(&args[index], net_types[kind].id)) {
        fh_set_error(prog, "%s: expected %s as argument %d, got %s", fn, net_types[kind].name, index + 1,
                     fh_type_to_str(prog, args[index].type));
        return NULL;
    }
    return fh_get_c_obj_value(&args[index]);
}

static int get_int(struct fh_program *prog, const char *fn, const struct fh_value *args, int index,
                   const char *what, int min, int max, int *out) {
    int32_t v;
    *out = min;
    if (fh_arg_int32(prog, &args[index], fn, index, &v) < 0)
        return -1;
    if (v < min || v > max)
        return fh_set_error(prog, "%s: %s must be %d to %d, got %d", fn, what, min, max, (int) v);
    *out = v;
    return 0;
}

/* Whole numbers up to 32 bits arrive as integers or as floats (10.0). */
static bool as_uint32(const struct fh_value *v, uint32_t *out) {
    if (fh_is_integer(v)) {
        if (v->data.i < 0 || v->data.i > UINT32_MAX)
            return false;
        *out = (uint32_t) v->data.i;
        return true;
    }
    if (fh_is_float(v)) {
        if (!(v->data.num >= 0 && v->data.num <= UINT32_MAX) || floor(v->data.num) != v->data.num)
            return false;
        *out = (uint32_t) v->data.num;
        return true;
    }
    return false;
}

static int get_uint32(struct fh_program *prog, const char *fn, const struct fh_value *args, int index,
                      const char *what, uint32_t *out) {
    if (as_uint32(&args[index], out))
        return 0;
    if (!fh_is_number(&args[index]))
        return fh_set_error(prog, "%s: %s must be a number, got %s", fn, what,
                            fh_type_to_str(prog, args[index].type));
    return fh_set_error(prog, "%s: %s must be a whole number from 0 to 4294967295, got %g", fn, what,
                        fh_to_double(&args[index]));
}

/* An optional number of seconds. */
static int get_wait(struct fh_program *prog, const char *fn, const struct fh_value *args, int n_args,
                    int index, double *out) {
    *out = 0;
    if (index >= n_args)
        return 0;
    if (fh_arg_double(prog, &args[index], fn, index, out) < 0)
        return -1;
    if (*out < 0 || *out > 10)
        return fh_set_error(prog, "%s: the time to wait must be 0 to 10 seconds, got %g", fn, *out);
    return 0;
}

static int get_bool(struct fh_program *prog, const char *fn, const struct fh_value *args, int n_args,
                    int index, bool *out) {
    *out = false;
    if (index >= n_args || fh_is_null(&args[index]))
        return 0;
    if (!fh_is_bool(&args[index]))
        return fh_set_error(prog, "%s: expected true or false as argument %d, got %s", fn, index + 1,
                            fh_type_to_str(prog, args[index].type));
    *out = fh_get_bool(&args[index]);
    return 0;
}

static bool get_entry(struct fh_program *prog, struct fh_map *map, const char *name, struct fh_value *out) {
    struct fh_value key = fh_new_string(prog, name);
    return fh_is_string(&key) && fh_get_map_object_value(map, &key, out) == 0 && !fh_is_null(out);
}

static int set_entry(struct fh_program *prog, struct fh_value *map, const char *name, struct fh_value value) {
    struct fh_value key = fh_new_string(prog, name);
    if (!fh_is_string(&key) || fh_add_map_entry(prog, map, &key, &value) < 0)
        return fh_set_error(prog, "out of memory");
    return 0;
}

/* Numbers of an options map, with limits. A missing one keeps its default. */
static int option_number(struct fh_program *prog, const char *fn, struct fh_map *map, const char *name,
                         double min, double max, double *out) {
    struct fh_value v;
    if (!get_entry(prog, map, name, &v))
        return 0;
    if (!fh_is_number(&v))
        return fh_set_error(prog, "%s: option '%s' must be a number, got %s", fn, name,
                            fh_type_to_str(prog, v.type));
    const double d = fh_to_double(&v);
    if (!(d >= min && d <= max))
        return fh_set_error(prog, "%s: option '%s' must be %g to %g, got %g", fn, name, min, max, d);
    *out = d;
    return 0;
}

static int option_string(struct fh_program *prog, const char *fn, struct fh_map *map, const char *name,
                         const char **out, size_t *len) {
    struct fh_value v;
    if (!get_entry(prog, map, name, &v))
        return 0;
    if (!fh_is_string(&v))
        return fh_set_error(prog, "%s: option '%s' must be a string, got %s", fn, name,
                            fh_type_to_str(prog, v.type));
    *out = fh_get_string(&v);
    *len = GET_VAL_STRING(&v)->size - 1;
    return 0;
}

/* A misspelled option would otherwise just be ignored. */
static int check_options(struct fh_program *prog, const char *fn, struct fh_value *arg,
                         const char *const *names, struct fh_map **out) {
    if (!fh_is_map(arg))
        return fh_set_error(prog, "%s: expected a map of options, got %s", fn, fh_type_to_str(prog, arg->type));
    struct fh_map *map = GET_VAL_MAP(arg);

    struct fh_value key = fh_new_null(), next;
    while (fh_next_map_object_key(map, &key, &next) == 0 && !fh_is_null(&next)) {
        key = next;
        bool known = false;
        for (int i = 0; names[i] && fh_is_string(&key) && !known; i++)
            known = strcmp(fh_get_string(&key), names[i]) == 0;
        if (!known)
            return fh_set_error(prog, "%s: unknown option '%s'", fn,
                                fh_is_string(&key) ? fh_get_string(&key) : fh_type_to_str(prog, key.type));
    }
    *out = map;
    return 0;
}

/* --- opening a session --------------------------------------------------- */

int fn_net_is_supported(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) args;
    if (check_count(prog, "net_is_supported()", 0, 0, n_args) < 0)
        return -1;
    *ret = fh_new_bool(prog->net_enabled && fh_net_is_supported());
    return 0;
}

static int open_session(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args,
                        const char *fn, bool host) {
    static const char *const host_options[] = { "port", "players", "address", "protocol", "key", "timeout", NULL };
    static const char *const client_options[] = { "address", "port", "protocol", "key", "timeout", NULL };
    struct fh_net_options opt = { NULL, 0, 4, 0, NULL, 0, 0 };
    double port = -1, players = 4, protocol = 0, timeout = 10;
    size_t address_len = 0;
    struct fh_map *map;

    if (check_count(prog, fn, 1, 1, n_args) < 0 ||
        check_options(prog, fn, &args[0], host ? host_options : client_options, &map) < 0 ||
        option_string(prog, fn, map, "address", &opt.address, &address_len) < 0 ||
        option_number(prog, fn, map, "port", host ? 0 : 1, 65535, &port) < 0 ||
        option_number(prog, fn, map, "players", 2, FH_NET_MAX_PLAYERS, &players) < 0 ||
        option_number(prog, fn, map, "protocol", 0, UINT32_MAX, &protocol) < 0 ||
        option_number(prog, fn, map, "timeout", 0.5, 120, &timeout) < 0 ||
        option_string(prog, fn, map, "key", &opt.key, &opt.key_len) < 0)
        return -1;
    if (port < 0)
        return fh_set_error(prog, "%s: option 'port' is missing", fn);
    if (!host && !opt.address)
        return fh_set_error(prog, "%s: option 'address' is missing", fn);
    if (floor(port) != port || floor(players) != players || floor(protocol) != protocol)
        return fh_set_error(prog, "%s: port, players and protocol must be whole numbers", fn);
    if (opt.key_len > FH_NET_MAX_KEY)
        return fh_set_error(prog, "%s: option 'key' can have at most %d bytes", fn, FH_NET_MAX_KEY);
    if (!prog->net_enabled)
        return fh_set_error(prog, "%s: networking is switched off by the program that runs this script", fn);

    opt.port = (int) port;
    opt.players = (int) players;
    opt.protocol = (uint32_t) protocol;
    opt.timeout_ms = (int) (timeout * 1000);

    char err[160];
    struct fh_net_session *s = host ? fh_net_host(&opt, err, sizeof(err)) : fh_net_client(&opt, err, sizeof(err));
    if (!s)
        return fh_set_error(prog, "%s: %s", fn, err);
    return new_object(prog, ret, SESSION, s, free_session);
}

int fn_net_host(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    return open_session(prog, ret, args, n_args, "net_host()", true);
}

int fn_net_client(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    return open_session(prog, ret, args, n_args, "net_client()", false);
}

struct string_list {
    struct fh_program *prog;
    struct fh_value *array;
    bool failed;
};

static bool array_add(struct fh_program *prog, struct fh_value *array, struct fh_value v) {
    struct fh_value *slot = fh_grow_array(prog, array, 1);
    if (slot)
        *slot = v;
    return slot != NULL;
}

static void add_string(void *ctx, const char *text) {
    struct string_list *list = ctx;
    struct fh_value v = fh_new_string(list->prog, text);
    if (!fh_is_string(&v) || !array_add(list->prog, list->array, v))
        list->failed = true;
}

int fn_net_local_addresses(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) args;
    if (check_count(prog, "net_local_addresses()", 0, 0, n_args) < 0)
        return -1;
    struct fh_value array = fh_new_array(prog);
    struct string_list list = { prog, &array, !fh_is_array(&array) };
    if (!list.failed && prog->net_enabled)
        fh_net_local_addresses(add_string, &list);
    if (list.failed)
        return fh_set_error(prog, "out of memory");
    *ret = array;
    return 0;
}

/* --- using a session ----------------------------------------------------- */

int fn_net_poll(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_poll()";
    struct fh_net_session *s;
    struct fh_net_event ev;
    double wait;

    if (check_count(prog, fn, 1, 2, n_args) < 0 || !(s = get_object(prog, fn, args, 0, SESSION)) ||
        get_wait(prog, fn, args, n_args, 1, &wait) < 0)
        return -1;
    *ret = fh_new_null();
    if (!fh_net_poll(s, &ev, (int) (wait * 1000)))
        return 0;

    const char *type = ev.type == FH_NET_EVENT_CONNECT ? "connect"
                     : ev.type == FH_NET_EVENT_DISCONNECT ? "disconnect" : "data";
    struct fh_value map = fh_new_map(prog);
    struct fh_value text = fh_new_string(prog, type);
    int r = fh_is_map(&map) && fh_is_string(&text) ? 0 : fh_set_error(prog, "out of memory");

    if (r == 0) r = set_entry(prog, &map, "type", text);
    if (r == 0) r = set_entry(prog, &map, "peer", fh_new_integer(ev.peer));
    if (r == 0 && ev.type == FH_NET_EVENT_DISCONNECT) {
        text = fh_new_string(prog, ev.reason);
        r = set_entry(prog, &map, "reason", text);
        if (r == 0) r = set_entry(prog, &map, "code", fh_new_integer(ev.code));
    }
    if (r == 0 && ev.type == FH_NET_EVENT_DATA) {
        r = set_entry(prog, &map, "channel", fh_new_integer(ev.channel));
        /* The key first: making it may collect garbage, and unlike strings and
         * maps a new C object is not kept alive for us until we return. */
        struct fh_value key = fh_new_string(prog, "packet");
        struct fh_net_packet *p = fh_net_packet_new();
        struct fh_value obj;
        if (r == 0 && (!p || !fh_net_packet_set(p, ev.data, ev.size))) {
            fh_net_packet_free(p);
            p = NULL;
            r = fh_set_error(prog, "out of memory");
        }
        if (r == 0) {
            r = new_object(prog, &obj, PACKET, p, free_packet);
            if (r == 0 && (!fh_is_string(&key) || fh_add_map_entry(prog, &map, &key, &obj) < 0))
                r = fh_set_error(prog, "out of memory");
        } else {
            fh_net_packet_free(p);
        }
    }
    fh_net_event_done(&ev);
    if (r == 0)
        *ret = map;
    return r;
}

static struct fh_net_session *open_one(struct fh_program *prog, const char *fn, struct fh_value *args) {
    struct fh_net_session *s = get_object(prog, fn, args, 0, SESSION);
    if (s && fh_net_was_closed(s)) {
        fh_set_error(prog, "%s: this session was closed with net_close()", fn);
        return NULL;
    }
    return s;
}

int fn_net_send(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_send()";
    struct fh_net_session *s;
    struct fh_net_packet *p;
    int peer, channel;
    bool reliable;

    if (check_count(prog, fn, 4, 5, n_args) < 0 || !(s = open_one(prog, fn, args)) ||
        get_int(prog, fn, args, 1, "the peer", 0, FH_NET_MAX_PLAYERS - 1, &peer) < 0 ||
        get_int(prog, fn, args, 2, "the channel", 0, FH_NET_CHANNELS - 1, &channel) < 0 ||
        !(p = get_object(prog, fn, args, 3, PACKET)) || get_bool(prog, fn, args, n_args, 4, &reliable) < 0)
        return -1;
    *ret = fh_new_bool(fh_net_send(s, peer, channel, p, reliable));
    return 0;
}

int fn_net_broadcast(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_broadcast()";
    struct fh_net_session *s;
    struct fh_net_packet *p;
    int channel;
    bool reliable;

    if (check_count(prog, fn, 3, 4, n_args) < 0 || !(s = open_one(prog, fn, args)) ||
        get_int(prog, fn, args, 1, "the channel", 0, FH_NET_CHANNELS - 1, &channel) < 0 ||
        !(p = get_object(prog, fn, args, 2, PACKET)) || get_bool(prog, fn, args, n_args, 3, &reliable) < 0)
        return -1;
    *ret = fh_new_integer(fh_net_broadcast(s, channel, p, reliable));
    return 0;
}

int fn_net_flush(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_flush()";
    struct fh_net_session *s;
    if (check_count(prog, fn, 1, 1, n_args) < 0 || !(s = open_one(prog, fn, args)))
        return -1;
    fh_net_flush(s);
    *ret = fh_new_null();
    return 0;
}

int fn_net_disconnect(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_disconnect()";
    struct fh_net_session *s;
    int peer, code = 0;
    if (check_count(prog, fn, 2, 3, n_args) < 0 || !(s = open_one(prog, fn, args)) ||
        get_int(prog, fn, args, 1, "the peer", 0, FH_NET_MAX_PLAYERS - 1, &peer) < 0 ||
        (n_args > 2 && get_int(prog, fn, args, 2, "the code", 0, 255, &code) < 0))
        return -1;
    *ret = fh_new_bool(fh_net_disconnect(s, peer, code));
    return 0;
}

int fn_net_close(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_close()";
    struct fh_net_session *s;
    int code = 0;
    double wait;
    if (check_count(prog, fn, 1, 3, n_args) < 0 || !(s = get_object(prog, fn, args, 0, SESSION)) ||
        (n_args > 1 && get_int(prog, fn, args, 1, "the code", 0, 255, &code) < 0) ||
        get_wait(prog, fn, args, n_args, 2, &wait) < 0)
        return -1;
    fh_net_close(s, code, (int) (wait * 1000));
    *ret = fh_new_null();
    return 0;
}

int fn_net_state(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    static const char *const names[] = {
        [FH_NET_CONNECTING] = "connecting", [FH_NET_OPEN] = "open", [FH_NET_CLOSED] = "closed"
    };
    const struct fh_net_session *s;
    if (check_count(prog, "net_state()", 1, 1, n_args) < 0 ||
        !(s = get_object(prog, "net_state()", args, 0, SESSION)))
        return -1;
    *ret = fh_new_string(prog, names[fh_net_get_state(s)]);
    return 0;
}

int fn_net_id(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_session *s;
    if (check_count(prog, "net_id()", 1, 1, n_args) < 0 || !(s = get_object(prog, "net_id()", args, 0, SESSION)))
        return -1;
    const int id = fh_net_get_id(s);
    if (id < 0)
        *ret = fh_new_null();
    else
        *ret = fh_new_integer(id);
    return 0;
}

int fn_net_port(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_session *s;
    if (check_count(prog, "net_port()", 1, 1, n_args) < 0 ||
        !(s = get_object(prog, "net_port()", args, 0, SESSION)))
        return -1;
    *ret = fh_new_integer(fh_net_get_port(s));
    return 0;
}

int fn_net_peers(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_session *s;
    if (check_count(prog, "net_peers()", 1, 1, n_args) < 0 ||
        !(s = get_object(prog, "net_peers()", args, 0, SESSION)))
        return -1;

    int numbers[FH_NET_MAX_PLAYERS];
    const int n = fh_net_get_peers(s, numbers);
    struct fh_value array = fh_new_array(prog);
    bool ok = fh_is_array(&array);
    for (int i = 0; ok && i < n; i++)
        ok = array_add(prog, &array, fh_new_integer(numbers[i]));
    if (!ok)
        return fh_set_error(prog, "out of memory");
    *ret = array;
    return 0;
}

int fn_net_stats(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_stats()";
    const struct fh_net_session *s;
    struct fh_net_stats stats;
    int peer;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(s = get_object(prog, fn, args, 0, SESSION)) ||
        get_int(prog, fn, args, 1, "the peer", 0, FH_NET_MAX_PLAYERS - 1, &peer) < 0)
        return -1;
    *ret = fh_new_null();
    if (!fh_net_get_stats(s, peer, &stats))
        return 0;

    struct fh_value map = fh_new_map(prog);
    struct fh_value address = fh_new_string(prog, stats.address);
    if (!fh_is_map(&map) || !fh_is_string(&address))
        return fh_set_error(prog, "out of memory");
    if (set_entry(prog, &map, "ping", fh_new_float(stats.ping)) < 0 ||
        set_entry(prog, &map, "jitter", fh_new_float(stats.jitter)) < 0 ||
        set_entry(prog, &map, "loss", fh_new_float(stats.loss)) < 0 ||
        set_entry(prog, &map, "sent", fh_new_integer((int64_t) stats.sent)) < 0 ||
        set_entry(prog, &map, "received", fh_new_integer((int64_t) stats.received)) < 0 ||
        set_entry(prog, &map, "address", address) < 0)
        return -1;
    *ret = map;
    return 0;
}

int fn_net_simulate(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    static const char *const names[] = { "delay", "jitter", "loss", NULL };
    const char *fn = "net_simulate()";
    struct fh_net_session *s;
    struct fh_map *map;
    double delay = 0, jitter = 0, loss = 0;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(s = open_one(prog, fn, args)) ||
        check_options(prog, fn, &args[1], names, &map) < 0 ||
        option_number(prog, fn, map, "delay", 0, 10000, &delay) < 0 ||
        option_number(prog, fn, map, "jitter", 0, 10000, &jitter) < 0 ||
        option_number(prog, fn, map, "loss", 0, 1, &loss) < 0)
        return -1;
    fh_net_simulate(s, (int) delay, (int) jitter, loss);
    *ret = fh_new_null();
    return 0;
}

/* --- packets ------------------------------------------------------------- */

static const char *const packet_full = "the packet is full (256 KB)";

int fn_net_packet_new(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    (void) args;
    if (check_count(prog, "net_packet_new()", 0, 0, n_args) < 0)
        return -1;
    struct fh_net_packet *p = fh_net_packet_new();
    if (!p)
        return fh_set_error(prog, "out of memory");
    return new_object(prog, ret, PACKET, p, free_packet);
}

static int written(struct fh_program *prog, struct fh_value *ret, const char *fn, bool ok) {
    if (!ok)
        return fh_set_error(prog, "%s: %s", fn, packet_full);
    *ret = fh_new_null();
    return 0;
}

int fn_net_packet_write_bits(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_write_bits()";
    struct fh_net_packet *p;
    uint32_t v;
    int bits;
    if (check_count(prog, fn, 3, 3, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)) ||
        get_int(prog, fn, args, 2, "the number of bits", 1, 32, &bits) < 0 ||
        get_uint32(prog, fn, args, 1, "the value", &v) < 0)
        return -1;
    if (bits < 32 && (v >> bits) != 0)
        return fh_set_error(prog, "%s: %u does not fit into %d bit(s)", fn, (unsigned) v, bits);
    return written(prog, ret, fn, fh_net_packet_write(p, v, bits));
}

int fn_net_packet_write_bool(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_write_bool()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;
    if (!fh_is_bool(&args[1]))
        return fh_set_error(prog, "%s: expected true or false, got %s", fn, fh_type_to_str(prog, args[1].type));
    return written(prog, ret, fn, fh_net_packet_write(p, fh_get_bool(&args[1]), 1));
}

/* bits, steps and min, from argument `index` on */
static int get_scale(struct fh_program *prog, const char *fn, struct fh_value *args, int n_args, int index,
                     int *bits, double *steps, double *min) {
    *steps = 1;
    *min = 0;
    if (get_int(prog, fn, args, index, "the number of bits", 1, 32, bits) < 0 ||
        (n_args > index + 1 && fh_arg_double(prog, &args[index + 1], fn, index + 1, steps) < 0) ||
        (n_args > index + 2 && fh_arg_double(prog, &args[index + 2], fn, index + 2, min) < 0))
        return -1;
    if (*steps <= 0)
        return fh_set_error(prog, "%s: steps must be above 0, got %g", fn, *steps);
    return 0;
}

static bool is_whole_scale(double steps, double min) {
    return steps == 1 && floor(min) == min && fabs(min) < 1e15;
}

static struct fh_value scaled_value(uint32_t q, double steps, double min, bool whole) {
    if (whole)
        return fh_new_integer((int64_t) q + (int64_t) min);
    return fh_new_float(fh_net_dequantize(q, steps, min));
}

int fn_net_packet_write_number(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_write_number()";
    struct fh_net_packet *p;
    double v, steps, min;
    int bits;
    if (check_count(prog, fn, 3, 5, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)) ||
        fh_arg_double(prog, &args[1], fn, 1, &v) < 0 ||
        get_scale(prog, fn, args, n_args, 2, &bits, &steps, &min) < 0)
        return -1;
    return written(prog, ret, fn, fh_net_packet_write(p, fh_net_quantize(v, bits, steps, min), bits));
}

int fn_net_packet_write_float(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_write_float()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;
    if (!fh_is_number(&args[1]))
        return fh_set_error(prog, "%s: expected a number, got %s", fn, fh_type_to_str(prog, args[1].type));
    const float f = (float) fh_to_double(&args[1]);
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    return written(prog, ret, fn, fh_net_packet_write(p, v, 32));
}

int fn_net_packet_write_string(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_write_string()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;
    if (!fh_is_string(&args[1]))
        return fh_set_error(prog, "%s: expected a string, got %s", fn, fh_type_to_str(prog, args[1].type));

    const char *text = fh_get_string(&args[1]);
    const size_t len = GET_VAL_STRING(&args[1])->size - 1;
    if (len > MAX_STRING)
        return fh_set_error(prog, "%s: a string can have at most %d bytes, got %zu", fn, MAX_STRING, len);
    const size_t start = p->n_bits;
    bool ok = fh_net_packet_write(p, (uint32_t) len, 16);
    for (size_t i = 0; ok && i < len; i++)
        ok = fh_net_packet_write(p, (uint8_t) text[i], 8);
    if (!ok)
        p->n_bits = start;
    return written(prog, ret, fn, ok);
}

int fn_net_packet_read_bits(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_read_bits()";
    struct fh_net_packet *p;
    int bits;
    if (check_count(prog, fn, 2, 2, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)) ||
        get_int(prog, fn, args, 1, "the number of bits", 1, 32, &bits) < 0)
        return -1;
    *ret = fh_new_integer(fh_net_packet_read(p, bits));
    return 0;
}

int fn_net_packet_read_bool(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_read_bool()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 1, 1, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;
    *ret = fh_new_bool(fh_net_packet_read(p, 1));
    return 0;
}

int fn_net_packet_read_number(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_read_number()";
    struct fh_net_packet *p;
    double steps, min;
    int bits;
    if (check_count(prog, fn, 2, 4, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)) ||
        get_scale(prog, fn, args, n_args, 1, &bits, &steps, &min) < 0)
        return -1;
    *ret = scaled_value(fh_net_packet_read(p, bits), steps, min, is_whole_scale(steps, min));
    return 0;
}

int fn_net_packet_read_float(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_read_float()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 1, 1, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;
    const uint32_t v = fh_net_packet_read(p, 32);
    float f;
    memcpy(&f, &v, sizeof(f));
    if (!isfinite(f)) { /* would spread through every sum it touches */
        p->bad = true;
        f = 0;
    }
    *ret = fh_new_float((double) f);
    return 0;
}

int fn_net_packet_read_string(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_packet_read_string()";
    struct fh_net_packet *p;
    if (check_count(prog, fn, 1, 1, n_args) < 0 || !(p = get_object(prog, fn, args, 0, PACKET)))
        return -1;

    size_t len = fh_net_packet_read(p, 16);
    if (p->bad || len * 8 > p->n_bits - p->pos) {
        p->bad = true;
        len = 0;
    }
    char *text = malloc(len + 1);
    if (!text)
        return fh_set_error(prog, "out of memory");
    for (size_t i = 0; i < len; i++)
        text[i] = (char) fh_net_packet_read(p, 8);
    text[len] = '\0';
    *ret = fh_new_string_n(prog, text, len + 1);
    free(text);
    return fh_is_string(ret) ? 0 : fh_set_error(prog, "out of memory");
}

int fn_net_packet_is_bad(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_packet *p;
    if (check_count(prog, "net_packet_is_bad()", 1, 1, n_args) < 0 ||
        !(p = get_object(prog, "net_packet_is_bad()", args, 0, PACKET)))
        return -1;
    *ret = fh_new_bool(p->bad);
    return 0;
}

int fn_net_packet_size(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_packet *p;
    if (check_count(prog, "net_packet_size()", 1, 1, n_args) < 0 ||
        !(p = get_object(prog, "net_packet_size()", args, 0, PACKET)))
        return -1;
    *ret = fh_new_integer((int64_t) fh_net_packet_size(p));
    return 0;
}

int fn_net_packet_reset(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    struct fh_net_packet *p;
    if (check_count(prog, "net_packet_reset()", 1, 1, n_args) < 0 ||
        !(p = get_object(prog, "net_packet_reset()", args, 0, PACKET)))
        return -1;
    fh_net_packet_reset(p);
    *ret = fh_new_null();
    return 0;
}

/* --- schemas ------------------------------------------------------------- */

/* One field: [name, bits, steps = 1, small = 0, min = 0]. */
static int read_field(struct fh_program *prog, const char *fn, struct fh_value *v, int index,
                      struct fh_net_field *field, struct fh_value *name) {
    const struct fh_array *a = GET_VAL_ARRAY(v);
    double number[4] = { 0, 1, 0, 0 };

    if (!a || a->len < 2 || a->len > 5 || !fh_is_string(&a->items[0]))
        return fh_set_error(prog, "%s: field %d must be [name, bits, steps, small, min]", fn, index);
    for (uint32_t i = 1; i < a->len; i++) {
        if (!fh_is_number(&a->items[i]) || !isfinite(fh_to_double(&a->items[i])))
            return fh_set_error(prog, "%s: field '%s': all but the name must be numbers", fn,
                                fh_get_string(&a->items[0]));
        number[i - 1] = fh_to_double(&a->items[i]);
    }
    const char *text = fh_get_string(&a->items[0]);
    const double bits = number[0], steps = number[1], small = number[2], min = number[3];

    if (!(bits >= 1 && bits <= 32) || floor(bits) != bits)
        return fh_set_error(prog, "%s: field '%s': bits must be 1 to 32, got %g", fn, text, bits);
    if (!(steps > 0))
        return fh_set_error(prog, "%s: field '%s': steps must be above 0, got %g", fn, text, steps);
    if (!(small >= 0 && small < bits) || floor(small) != small)
        return fh_set_error(prog, "%s: field '%s': small must be 0 or less than bits, got %g", fn, text, small);
    if (index == 0 && (bits > FH_NET_MAX_ID_BITS || steps != 1 || small != 0 || min != 0))
        return fh_set_error(prog, "%s: the first field, '%s', is the id: give it 1 to %d bits and nothing else",
                            fn, text, FH_NET_MAX_ID_BITS);
    field->bits = (int) bits;
    field->steps = steps;
    field->small = (int) small;
    field->min = min;
    field->whole = is_whole_scale(steps, min);
    *name = a->items[0];
    return 0;
}

int fn_net_schema_new(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_schema_new()";
    if (check_count(prog, fn, 1, 1, n_args) < 0)
        return -1;
    if (!fh_is_array(&args[0]))
        return fh_set_error(prog, "%s: expected an array of fields, got %s", fn, fh_type_to_str(prog, args[0].type));
    const int n = fh_get_array_len(&args[0]);
    if (n < 2 || n > FH_NET_MAX_FIELDS)
        return fh_set_error(prog, "%s: expected 2 to %d fields, the first one being the id, got %d", fn,
                            FH_NET_MAX_FIELDS, n);

    struct fh_value names = fh_new_array(prog);
    struct fh_net_schema *schema = fh_net_schema_new();
    if (!schema || !fh_is_array(&names)) {
        fh_net_schema_unref(schema);
        return fh_set_error(prog, "out of memory");
    }
    schema->n_fields = n;
    for (int i = 0; i < n; i++) {
        struct fh_value name;
        int r = read_field(prog, fn, fh_get_array_item(&args[0], (uint32_t) i), i, &schema->fields[i], &name);
        for (int j = 0; r == 0 && j < i; j++)
            if (strcmp(fh_get_string(fh_get_array_item(&names, (uint32_t) j)), fh_get_string(&name)) == 0)
                r = fh_set_error(prog, "%s: field '%s' is there twice", fn, fh_get_string(&name));
        if (r == 0 && !array_add(prog, &names, name))
            r = fh_set_error(prog, "out of memory");
        if (r < 0) {
            fh_net_schema_unref(schema);
            return -1;
        }
    }
    if (new_object(prog, ret, SCHEMA, schema, free_schema) < 0)
        return -1;
    /* The names stay with the object. They are the keys for every lookup, and
     * being the same strings the script uses makes those lookups quick. */
    fh_get_c_obj(ret)->retained = names;
    return 0;
}

/* --- histories ----------------------------------------------------------- */

int fn_net_history_new(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_history_new()";
    struct fh_net_schema *schema;
    if (check_count(prog, fn, 1, 1, n_args) < 0 || !(schema = get_object(prog, fn, args, 0, SCHEMA)))
        return -1;
    struct fh_net_history *h = fh_net_history_new(schema);
    if (!h)
        return fh_set_error(prog, "out of memory");
    if (new_object(prog, ret, HISTORY, h, free_history) < 0)
        return -1;
    fh_get_c_obj(ret)->retained = args[0];
    return 0;
}

static struct fh_value *field_names(struct fh_value *history) {
    struct fh_value *schema = &fh_get_c_obj(history)->retained;
    return GET_VAL_ARRAY(&fh_get_c_obj(schema)->retained)->items;
}

/* A field of a thing, or of what it was made from with setproto(). */
static bool find_field(struct fh_map *map, struct fh_value *name, struct fh_value *out) {
    for (int depth = 0; map && depth < 32; depth++) {
        if (fh_get_map_object_value(map, name, out) == 0)
            return true;
        map = map->proto;
    }
    return false;
}

static int read_thing(struct fh_program *prog, const char *fn, const struct fh_net_schema *schema,
                      struct fh_value *names, struct fh_value *thing, uint32_t index, uint32_t *row) {
    if (!fh_is_map(thing))
        return fh_set_error(prog, "%s: item %u of the list is not a map but %s", fn, (unsigned) index,
                            fh_type_to_str(prog, thing->type));
    for (int f = 0; f < schema->n_fields; f++) {
        const struct fh_net_field *field = &schema->fields[f];
        struct fh_value v;
        if (!find_field(GET_VAL_MAP(thing), &names[f], &v) || !fh_is_number(&v))
            return fh_set_error(prog, "%s: item %u of the list has no number '%s'", fn, (unsigned) index,
                                fh_get_string(&names[f]));
        if (f > 0)
            row[f] = fh_net_quantize(fh_to_double(&v), field->bits, field->steps, field->min);
        else if (!as_uint32(&v, &row[0]) || (row[0] >> field->bits) != 0)
            return fh_set_error(prog, "%s: item %u of the list: the id %g does not fit into %d bit(s)", fn,
                                (unsigned) index, fh_to_double(&v), field->bits);
    }
    return 0;
}

static int compare_ids(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b;
    return x < y ? -1 : x > y;
}

/* The list as rows of numbers, sorted by id. The list is an array of things,
 * or a map whose values are the things. */
static uint32_t *read_list(struct fh_program *prog, const char *fn, const struct fh_net_schema *schema,
                           struct fh_value *names, struct fh_value *list, uint32_t *n_rows) {
    const struct fh_array *array = GET_VAL_ARRAY(list);
    struct fh_map *map = GET_VAL_MAP(list);
    if (!array && !map) {
        fh_set_error(prog, "%s: expected an array or a map of things, got %s", fn, fh_type_to_str(prog, list->type));
        return NULL;
    }
    const uint32_t n = array ? array->len : map->len;
    if (n > MAX_ITEMS) {
        fh_set_error(prog, "%s: at most %d things fit into one snapshot, got %u", fn, MAX_ITEMS, (unsigned) n);
        return NULL;
    }

    const size_t width = (size_t) schema->n_fields;
    uint32_t *rows = malloc((n ? n : 1) * width * sizeof(uint32_t));
    if (!rows) {
        fh_set_error(prog, "out of memory");
        return NULL;
    }
    bool sorted = true;
    uint32_t i = 0;
    for (uint32_t at = 0; i < n && at < (array ? array->len : map->cap); at++) {
        if (map && fh_is_null(&map->entries[at].key))
            continue;
        struct fh_value *thing = array ? &array->items[at] : &map->entries[at].val;
        if (read_thing(prog, fn, schema, names, thing, i, rows + i * width) < 0) {
            free(rows);
            return NULL;
        }
        if (i > 0 && rows[i * width] <= rows[(i - 1) * width])
            sorted = false;
        i++;
    }
    if (!sorted) {
        qsort(rows, i, width * sizeof(uint32_t), compare_ids);
        for (uint32_t k = 1; k < i; k++) {
            if (rows[k * width] == rows[(k - 1) * width]) {
                fh_set_error(prog, "%s: the id %u is in the list twice", fn, (unsigned) rows[k * width]);
                free(rows);
                return NULL;
            }
        }
    }
    *n_rows = i;
    return rows;
}

int fn_net_history_write(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_history_write()";
    struct fh_net_history *h;
    struct fh_net_packet *p;
    uint32_t tick, base, n_rows = 0, n_hold = 0;
    uint32_t *hold = NULL;

    if (check_count(prog, fn, 5, 6, n_args) < 0 || !(h = get_object(prog, fn, args, 0, HISTORY)) ||
        !(p = get_object(prog, fn, args, 1, PACKET)) || get_uint32(prog, fn, args, 3, "the tick", &tick) < 0 ||
        get_uint32(prog, fn, args, 4, "the confirmed tick", &base) < 0)
        return -1;

    if (n_args > 5 && !fh_is_null(&args[5])) {
        const struct fh_array *ids = GET_VAL_ARRAY(&args[5]);
        if (!ids)
            return fh_set_error(prog, "%s: expected an array of ids to hold, got %s", fn,
                                fh_type_to_str(prog, args[5].type));
        hold = malloc((ids->len ? ids->len : 1) * sizeof(uint32_t));
        if (!hold)
            return fh_set_error(prog, "out of memory");
        for (; n_hold < ids->len; n_hold++) {
            if (!as_uint32(&ids->items[n_hold], &hold[n_hold])) {
                free(hold);
                return fh_set_error(prog, "%s: item %u of the ids to hold is not an id", fn, (unsigned) n_hold);
            }
        }
        qsort(hold, n_hold, sizeof(uint32_t), compare_ids);
    }

    uint32_t *rows = read_list(prog, fn, h->schema, field_names(&args[0]), &args[2], &n_rows);
    if (!rows) {
        free(hold);
        return -1;
    }
    const enum fh_net_write_result r = fh_net_history_write(h, p, rows, n_rows, tick, base, hold, n_hold);
    free(rows);
    free(hold);
    switch (r) {
        case FH_NET_WRITE_OK:
            break;
        case FH_NET_WRITE_OLD_TICK:
            return fh_set_error(prog, "%s: ticks start at 1 and must grow with every snapshot, got %u", fn,
                                (unsigned) tick);
        case FH_NET_WRITE_FULL:
            return fh_set_error(prog, "%s: %s", fn, packet_full);
        case FH_NET_WRITE_NO_MEMORY:
            return fh_set_error(prog, "out of memory");
    }
    *ret = fh_new_null();
    return 0;
}

/* Puts one row into the script's map of things. */
static int show_row(struct fh_program *prog, const struct fh_net_schema *schema, struct fh_value *names,
                    struct fh_value *items, const uint32_t *row, bool *is_new) {
    struct fh_value key = fh_new_integer(row[0]), thing;
    *is_new = fh_get_map_value(items, &key, &thing) < 0 || !fh_is_map(&thing);
    if (*is_new) {
        thing = fh_new_map(prog);
        if (!fh_is_map(&thing) || fh_add_map_entry(prog, items, &key, &thing) < 0)
            return -1;
    }
    for (int f = 0; f < schema->n_fields; f++) {
        const struct fh_net_field *field = &schema->fields[f];
        const struct fh_value v = scaled_value(row[f], field->steps, field->min, field->whole);
        if (fh_add_map_object_entry(prog, GET_VAL_MAP(&thing), &names[f], &v) < 0)
            return -1;
    }
    return 0;
}

int fn_net_history_read(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const char *fn = "net_history_read()";
    struct fh_net_history *h;
    struct fh_net_packet *p;

    if (check_count(prog, fn, 3, 3, n_args) < 0 || !(h = get_object(prog, fn, args, 0, HISTORY)) ||
        !(p = get_object(prog, fn, args, 1, PACKET)))
        return -1;
    if (!fh_is_map(&args[2]))
        return fh_set_error(prog, "%s: expected a map to put the things in, got %s", fn,
                            fh_type_to_str(prog, args[2].type));
    *ret = fh_new_null();
    if (!fh_net_history_read(h, p))
        return 0;

    const struct fh_net_snapshot *snap = fh_net_history_newest(h);
    const size_t width = (size_t) h->schema->n_fields;
    struct fh_value *names = field_names(&args[0]);
    struct fh_value news = fh_new_map(prog), added = fh_new_array(prog), removed = fh_new_array(prog);
    bool ok = fh_is_map(&news) && fh_is_array(&added) && fh_is_array(&removed);

    /* Compared with what the script was shown last, which is not always the
     * snapshot this one was based on: something can come and go in between. */
    for (uint32_t i = 0, j = 0; ok && i < h->n_shown; i++) {
        while (j < snap->count && snap->rows[j * width] < h->shown[i])
            j++;
        if (j < snap->count && snap->rows[j * width] == h->shown[i])
            continue;
        struct fh_value id = fh_new_integer(h->shown[i]);
        fh_delete_map_entry(&args[2], &id);
        ok = array_add(prog, &removed, id);
    }
    for (uint32_t i = 0; ok && i < snap->count; i++) {
        bool is_new;
        ok = show_row(prog, h->schema, names, &args[2], snap->rows + i * width, &is_new) == 0;
        if (ok && is_new)
            ok = array_add(prog, &added, fh_new_integer(snap->rows[i * width]));
    }

    if (ok && snap->count > h->shown_cap) {
        uint32_t *shown = realloc(h->shown, snap->count * sizeof(uint32_t));
        ok = shown != NULL;
        if (ok) {
            h->shown = shown;
            h->shown_cap = snap->count;
        }
    }
    if (!ok || set_entry(prog, &news, "tick", fh_new_integer(snap->tick)) < 0 ||
        set_entry(prog, &news, "added", added) < 0 || set_entry(prog, &news, "removed", removed) < 0)
        return fh_set_error(prog, "out of memory");
    for (uint32_t i = 0; i < snap->count; i++)
        h->shown[i] = snap->rows[i * width];
    h->n_shown = snap->count;
    *ret = news;
    return 0;
}

int fn_net_history_tick(struct fh_program *prog, struct fh_value *ret, struct fh_value *args, int n_args) {
    const struct fh_net_history *h;
    if (check_count(prog, "net_history_tick()", 1, 1, n_args) < 0 ||
        !(h = get_object(prog, "net_history_tick()", args, 0, HISTORY)))
        return -1;
    const struct fh_net_snapshot *newest = fh_net_history_newest(h);
    *ret = fh_new_integer(newest && !h->need_whole ? newest->tick : 0);
    return 0;
}
