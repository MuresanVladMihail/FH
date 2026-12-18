/* net.h -- networking: packets, snapshots and sessions
 *
 * The C side of the net_* functions. Nothing here knows about FH values
 * (that is net_funcs.c), and nothing outside transport.c knows about ENet.
 *
 *   packet.c     bits in, bits out
 *   history.c    lists of things, sent as changes since an older snapshot
 *   transport.c  sessions over UDP; a stub when built with FH_NO_NET
 *   net_funcs.c  the functions a script calls
 *
 * What an embedding program may use is in fh.h: fh_net_is_supported(),
 * fh_set_net_enabled() and fh_net_service().
 *
 * One thread only, like the rest of FH.
 */

#ifndef FH_NET_H_FILE
#define FH_NET_H_FILE

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Browsers have no UDP. */
#if defined(__EMSCRIPTEN__) && !defined(FH_NO_NET)
#define FH_NO_NET 1
#endif

/* --- packets ------------------------------------------------------------- */

/* The largest packet that can be written, sent or received. Far above what a
 * game sends in one go, and low enough that a stranger who announces a huge
 * packet does not make us allocate much. */
#define FH_NET_MAX_PACKET (256 * 1024)

struct fh_net_packet {
    uint8_t *data;
    size_t cap;    /* bytes allocated */
    size_t n_bits; /* bits written */
    size_t pos;    /* next bit to read */
    bool bad;      /* something read went past the end or made no sense */
};

struct fh_net_packet *fh_net_packet_new(void);

void fh_net_packet_free(struct fh_net_packet *p);

void fh_net_packet_reset(struct fh_net_packet *p);

/* Replaces the contents with bytes that came from the network. */
bool fh_net_packet_set(struct fh_net_packet *p, const void *data, size_t size);

/* The low `bits` (1 to 32) of v. False when the packet is full or memory ran
 * out; nothing is written then. */
bool fh_net_packet_write(struct fh_net_packet *p, uint32_t v, int bits);

/* Appends the first n_bits of another packet. */
bool fh_net_packet_append(struct fh_net_packet *p, const struct fh_net_packet *from);

/* Reading past the end returns 0 and marks the packet as bad. */
uint32_t fh_net_packet_read(struct fh_net_packet *p, int bits);

size_t fh_net_packet_size(const struct fh_net_packet *p); /* bytes */

/* A number as `bits` bits: steps per unit, counted from min. Rounds to the
 * nearest step and clamps to what fits. */
uint32_t fh_net_quantize(double v, int bits, double steps, double min);

double fh_net_dequantize(uint32_t q, double steps, double min);

/* --- snapshots ----------------------------------------------------------- */

#define FH_NET_MAX_FIELDS 32
#define FH_NET_MAX_ID_BITS 16
#define FH_NET_HISTORY_LEN 32 /* snapshots remembered */

struct fh_net_field {
    int bits;
    int small;    /* bits for a small change, 0 for none */
    double steps;
    double min;
    bool whole;   /* every value is a whole number */
};

/* Shared by the histories made from it, hence the reference count: when a
 * program ends, FH frees its objects in no particular order. */
struct fh_net_schema {
    int refs;
    int n_fields;
    struct fh_net_field fields[FH_NET_MAX_FIELDS];
};

struct fh_net_schema *fh_net_schema_new(void);

void fh_net_schema_unref(struct fh_net_schema *schema);

/* One row per thing and n_fields numbers per row, already quantized. Field 0
 * is the id; rows are sorted by it and no id appears twice. */
struct fh_net_snapshot {
    uint32_t tick; /* 0: empty */
    uint32_t count;
    uint32_t cap;  /* numbers allocated in rows */
    uint32_t *rows;
};

struct fh_net_history {
    struct fh_net_schema *schema;
    struct fh_net_snapshot ring[FH_NET_HISTORY_LEN];
    int newest;                 /* index in ring, -1 when empty */
    bool need_whole;            /* reading: the next one has to be complete */
    uint32_t *shown;            /* reading: ids handed to the script so far */
    uint32_t n_shown, shown_cap;
    struct fh_net_packet *body; /* writing: scratch */
};

struct fh_net_history *fh_net_history_new(struct fh_net_schema *schema);

void fh_net_history_free(struct fh_net_history *h);

/* Newest snapshot written or read, NULL when there is none. */
const struct fh_net_snapshot *fh_net_history_newest(const struct fh_net_history *h);

enum fh_net_write_result {
    FH_NET_WRITE_OK,
    FH_NET_WRITE_OLD_TICK, /* tick is not above the newest one */
    FH_NET_WRITE_FULL,     /* does not fit into the packet */
    FH_NET_WRITE_NO_MEMORY
};

/* Appends a snapshot of `rows` to p and remembers it. `base` is the tick the
 * other side confirmed; 0, or one that is not remembered, sends everything.
 * Ids in `hold` (sorted) are reported as unchanged, whatever their row says. */
enum fh_net_write_result fh_net_history_write(struct fh_net_history *h, struct fh_net_packet *p,
                                              const uint32_t *rows, uint32_t count, uint32_t tick,
                                              uint32_t base, const uint32_t *hold, uint32_t n_hold);

/* Reads a snapshot and remembers it. False when it cannot be used: damaged,
 * out of date, or based on one we do not have. Whatever follows it in the
 * packet can still be read unless the packet itself is bad. */
bool fh_net_history_read(struct fh_net_history *h, struct fh_net_packet *p);

/* --- sessions ------------------------------------------------------------ */

#define FH_NET_MAX_PLAYERS 1024 /* a game has few; a server for many games, many */
#define FH_NET_CHANNELS 8 /* for the script: 0 to 7 */
#define FH_NET_MAX_KEY 64

struct fh_net_options {
    const char *address; /* host: the one to listen on, NULL for all. client: where to go */
    int port;            /* host: 0 picks a free one */
    int players;         /* host: how many can play, the host included */
    uint32_t protocol;
    const char *key;
    size_t key_len;
    int timeout_ms;      /* silence after which the other side counts as gone */
};

enum fh_net_event_type { FH_NET_EVENT_NONE, FH_NET_EVENT_CONNECT, FH_NET_EVENT_DISCONNECT, FH_NET_EVENT_DATA };

struct fh_net_event {
    enum fh_net_event_type type;
    int peer;
    int channel;        /* data */
    const char *reason; /* disconnect */
    int code;           /* disconnect: what the other side gave */
    const void *data;   /* data: valid until fh_net_event_done() */
    size_t size;
    void *owner;
};

struct fh_net_stats {
    double ping, jitter; /* ms */
    double loss;         /* 0 to 1 */
    uint64_t sent, received;
    char address[64];
};

enum fh_net_state { FH_NET_CONNECTING, FH_NET_OPEN, FH_NET_CLOSED };

struct fh_net_session;

/* Both return NULL and a message in err when it cannot be done. */
struct fh_net_session *fh_net_host(const struct fh_net_options *opt, char *err, size_t err_size);

struct fh_net_session *fh_net_client(const struct fh_net_options *opt, char *err, size_t err_size);

/* Says goodbye and closes the socket. With wait_ms it stays up to that long to
 * see that what was sent has arrived. The session stays valid, but closed. */
void fh_net_close(struct fh_net_session *s, int code, int wait_ms);

void fh_net_session_free(struct fh_net_session *s);

/* The next thing that happened. False when there is nothing more for now: the
 * work done between two such answers is bounded. With wait_ms it stays up to
 * that long for something to happen. */
bool fh_net_poll(struct fh_net_session *s, struct fh_net_event *ev, int wait_ms);

void fh_net_event_done(struct fh_net_event *ev);

/* False when that peer is not there (any more). */
bool fh_net_send(struct fh_net_session *s, int peer, int channel, const struct fh_net_packet *p, bool reliable);

int fh_net_broadcast(struct fh_net_session *s, int channel, const struct fh_net_packet *p, bool reliable);

void fh_net_flush(struct fh_net_session *s);

bool fh_net_disconnect(struct fh_net_session *s, int peer, int code);

enum fh_net_state fh_net_get_state(const struct fh_net_session *s);

/* True after fh_net_close(), false when the other side or the network did it. */
bool fh_net_was_closed(const struct fh_net_session *s);

int fh_net_get_id(const struct fh_net_session *s); /* 0 for a host, -1 when not known yet */

int fh_net_get_port(const struct fh_net_session *s);

/* Fills numbers[] and returns how many. */
int fh_net_get_peers(const struct fh_net_session *s, int numbers[FH_NET_MAX_PLAYERS]);

bool fh_net_get_stats(const struct fh_net_session *s, int peer, struct fh_net_stats *out);

/* A bad network, for tests: holds back what arrives for delay_ms plus up to
 * jitter_ms, and loses a share (0 to 1) of what arrives and of what is sent. */
void fh_net_simulate(struct fh_net_session *s, int delay_ms, int jitter_ms, double loss);

/* Addresses of this machine that others on the same network can use. Calls
 * add() for each one. */
void fh_net_local_addresses(void (*add)(void *ctx, const char *address), void *ctx);

#endif /* FH_NET_H_FILE */
