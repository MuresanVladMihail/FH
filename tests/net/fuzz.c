/* fuzz.c -- damaged and hostile input for src/net/
 *
 *     make fuzz-net                     # 5 seconds under ASan and UBSan
 *     make fuzz-net FUZZ_SECONDS=600
 *
 * Four targets take turns: the packet reader, the snapshot reader, a host on
 * this machine that gets raw datagrams from a stranger while a real friend is
 * connected, and a host and a friend with somebody in between who adds damaged
 * copies of what they say. Nothing may crash, read out of bounds or stop
 * working; only in the last one may the connection itself suffer. The sequence only
 * depends on the seed, which is printed and can be given as the second argument.
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET socket_type;
#define close_socket closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int socket_type;
#define close_socket close
#endif

#include "../../src/fh.h"
#include "../../src/net/net.h"

static uint32_t seed;

static uint32_t rnd(uint32_t n) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(1); \
        } \
    } while (0)

/* --- packets and snapshots ----------------------------------------------- */

static size_t damage(uint8_t *data, size_t size, size_t cap) {
    for (uint32_t n = rnd(6); n > 0 && size > 0; n--) {
        switch (rnd(4)) {
            case 0: data[rnd((uint32_t) size)] ^= (uint8_t) (1u << rnd(8)); break;
            case 1: data[rnd((uint32_t) size)] = (uint8_t) rnd(256); break;
            case 2: size = rnd((uint32_t) size + 1); break;
            case 3:
                while (size < cap && rnd(8) != 0)
                    data[size++] = (uint8_t) rnd(256);
                break;
        }
    }
    return size;
}

static void fuzz_packet(void) {
    uint8_t data[64];
    const size_t size = rnd(sizeof(data));
    for (size_t i = 0; i < size; i++)
        data[i] = (uint8_t) rnd(256);

    struct fh_net_packet *p = fh_net_packet_new();
    CHECK(p && fh_net_packet_set(p, data, size));
    size_t bits = 0;
    while (!p->bad) {
        const int n = (int) rnd(32) + 1;
        const uint32_t v = fh_net_packet_read(p, n);
        CHECK(n == 32 || v < (1u << n));
        bits += (size_t) n;
        CHECK(p->bad == (bits > size * 8));
    }
    CHECK(fh_net_packet_read(p, 32) == 0);
    fh_net_packet_free(p);
}

static struct fh_net_schema *random_schema(void) {
    struct fh_net_schema *s = fh_net_schema_new();
    CHECK(s);
    s->n_fields = (int) rnd(FH_NET_MAX_FIELDS - 1) + 2;
    for (int i = 0; i < s->n_fields; i++) {
        struct fh_net_field *f = &s->fields[i];
        f->bits = (int) rnd(i == 0 ? FH_NET_MAX_ID_BITS : 32) + 1;
        f->small = i == 0 ? 0 : (int) rnd((uint32_t) f->bits);
        f->steps = 1;
    }
    return s;
}

/* A writer and a reader, with packets lost and damaged in between. */
static void fuzz_history(void) {
    enum { MAX_ROWS = 40 };
    struct fh_net_schema *schema = random_schema();
    struct fh_net_history *w = fh_net_history_new(schema), *r = fh_net_history_new(schema);
    struct fh_net_packet *p = fh_net_packet_new(), *q = fh_net_packet_new();
    uint32_t rows[MAX_ROWS * FH_NET_MAX_FIELDS];
    uint8_t buffer[16384];
    const uint32_t n_fields = (uint32_t) schema->n_fields;
    bool damaged = false;
    CHECK(w && r && p && q);

    uint32_t count = 0;
    for (uint32_t tick = 1; tick < 80; tick++) {
        /* new rows now and then, small changes otherwise */
        if (count == 0 || rnd(10) == 0) {
            const uint32_t ids = 1u << schema->fields[0].bits;
            uint32_t id = rnd(3);
            for (count = 0; count < MAX_ROWS && id < ids; count++, id += 1 + rnd(5))
                for (uint32_t f = 0; f < n_fields; f++)
                    rows[count * n_fields + f] = f == 0 ? id
                        : rnd(UINT32_MAX) >> (32 - schema->fields[f].bits);
        } else {
            for (uint32_t i = 0; i < count; i++) {
                const uint32_t f = 1 + rnd(n_fields - 1);
                uint32_t *v = &rows[i * n_fields + f];
                if (rnd(2) == 0 && *v > 0)
                    *v -= 1;
            }
        }
        const struct fh_net_snapshot *seen = fh_net_history_newest(r);
        const uint32_t base = rnd(20) == 0 ? rnd(200) : seen && !r->need_whole ? seen->tick : 0;
        fh_net_packet_reset(p);
        CHECK(fh_net_history_write(w, p, rows, count, tick, base, NULL, 0) == FH_NET_WRITE_OK);
        CHECK(fh_net_packet_write(p, 0x5A, 8));

        const bool hurt = rnd(5) == 0;
        size_t size = fh_net_packet_size(p);
        CHECK(size < sizeof(buffer) / 2);
        memcpy(buffer, p->data, size);
        if (hurt)
            size = damage(buffer, size, sizeof(buffer));
        if (rnd(5) == 0)
            continue;
        CHECK(fh_net_packet_set(q, buffer, size));
        const bool ok = fh_net_history_read(r, q);
        if (ok) {
            /* whatever it was made of: one row per id, in order */
            seen = fh_net_history_newest(r);
            for (uint32_t i = 1; i < seen->count; i++)
                CHECK(seen->rows[i * n_fields] > seen->rows[(i - 1) * n_fields]);
        }
        if (hurt) {
            damaged = true;
        } else {
            CHECK(fh_net_packet_read(q, 8) == 0x5A && !q->bad);
            if (ok && !damaged) {
                seen = fh_net_history_newest(r);
                CHECK(seen->tick == tick && seen->count == count);
                CHECK(count == 0 || memcmp(seen->rows, rows, count * n_fields * sizeof(uint32_t)) == 0);
            }
        }
    }
    fh_net_history_free(w);
    fh_net_history_free(r);
    fh_net_packet_free(p);
    fh_net_packet_free(q);
    fh_net_schema_unref(schema);
}

/* Two things no writer of ours sends, written by hand. */
static void test_crafted_snapshots(void) {
    struct fh_net_schema *schema = fh_net_schema_new();
    CHECK(schema);
    schema->n_fields = 2;
    schema->fields[0].bits = 8;
    schema->fields[1].bits = 8;
    schema->fields[0].steps = schema->fields[1].steps = 1;
    struct fh_net_history *w = fh_net_history_new(schema), *r = fh_net_history_new(schema);
    struct fh_net_packet *p = fh_net_packet_new();
    const uint32_t rows[4] = { 3, 30, 9, 90 };
    CHECK(w && r && p);

    /* The reader remembers FH_NET_HISTORY_LEN snapshots: ticks 1 to that. */
    for (uint32_t tick = 1; tick <= FH_NET_HISTORY_LEN; tick++) {
        fh_net_packet_reset(p);
        CHECK(fh_net_history_write(w, p, rows, 2, tick, tick - 1, NULL, 0) == FH_NET_WRITE_OK);
        CHECK(fh_net_history_read(r, p));
    }

    /* 1. Based on the oldest of them, which is the one the new snapshot would
     *    be stored over, and written as if that one had no rows: nothing about
     *    old rows, and no new ones. Taken at its word it would empty the world. */
    const uint32_t tick = FH_NET_HISTORY_LEN + 1;
    fh_net_packet_reset(p);
    CHECK(fh_net_packet_write(p, 5, 5) && fh_net_packet_write(p, 32 + 2 + 8 + 16, 6));
    CHECK(fh_net_packet_write(p, tick, 32) && fh_net_packet_write(p, 1, 2) && fh_net_packet_write(p, tick - 1, 8));
    CHECK(fh_net_packet_write(p, 0, 16));
    CHECK(!fh_net_history_read(r, p) && !p->bad && p->pos == p->n_bits);
    CHECK(fh_net_history_newest(r)->tick == FH_NET_HISTORY_LEN);

    /* 2. Complete, with the id 5 twice. */
    fh_net_packet_reset(p);
    CHECK(fh_net_packet_write(p, 6, 5) && fh_net_packet_write(p, 32 + 2 + 16 + 32, 7));
    CHECK(fh_net_packet_write(p, tick, 32) && fh_net_packet_write(p, 0, 2) && fh_net_packet_write(p, 2, 16));
    CHECK(fh_net_packet_write(p, 5, 8) && fh_net_packet_write(p, 1, 8));
    CHECK(fh_net_packet_write(p, 5, 8) && fh_net_packet_write(p, 2, 8));
    CHECK(!fh_net_history_read(r, p) && !p->bad);

    /* ... and the same with 5 and 6 is fine, so the two above failed for the
     * reason they were made for. */
    fh_net_packet_reset(p);
    CHECK(fh_net_packet_write(p, 6, 5) && fh_net_packet_write(p, 32 + 2 + 16 + 32, 7));
    CHECK(fh_net_packet_write(p, tick, 32) && fh_net_packet_write(p, 0, 2) && fh_net_packet_write(p, 2, 16));
    CHECK(fh_net_packet_write(p, 5, 8) && fh_net_packet_write(p, 1, 8));
    CHECK(fh_net_packet_write(p, 6, 8) && fh_net_packet_write(p, 2, 8));
    CHECK(fh_net_history_read(r, p) && fh_net_history_newest(r)->count == 2);

    fh_net_history_free(w);
    fh_net_history_free(r);
    fh_net_packet_free(p);
    fh_net_schema_unref(schema);
}

/* --- a host that gets raw datagrams -------------------------------------- */

struct table {
    struct fh_net_session *host, *friend;
    struct fh_net_packet *word;
    socket_type stranger;
    struct sockaddr_in to_host;
    uint32_t rounds, heard;
};

static void drain(struct fh_net_session *s, struct table *t, uint32_t *heard) {
    struct fh_net_event ev;
    while (fh_net_poll(s, &ev, 0)) {
        CHECK(ev.type != FH_NET_EVENT_DISCONNECT);
        if (ev.type == FH_NET_EVENT_DATA) {
            CHECK(ev.size == 4 && memcmp(ev.data, "word", 4) == 0);
            if (heard)
                ++*heard;
        }
        fh_net_event_done(&ev);
    }
    (void) t;
}

static void set_table(struct table *t) {
    char err[160];
    struct fh_net_options opt = { "127.0.0.1", 0, 3, 7, "key", 3, 10000 };
    memset(t, 0, sizeof(*t));
    t->host = fh_net_host(&opt, err, sizeof(err));
    CHECK(t->host);
    opt.port = fh_net_get_port(t->host);
    t->friend = fh_net_client(&opt, err, sizeof(err));
    CHECK(t->friend);
    for (int i = 0; i < 5000 && fh_net_get_state(t->friend) != FH_NET_OPEN; i++) {
        struct fh_net_event ev;
        if (fh_net_poll(t->host, &ev, 1)) fh_net_event_done(&ev);
        if (fh_net_poll(t->friend, &ev, 1)) fh_net_event_done(&ev);
    }
    CHECK(fh_net_get_state(t->friend) == FH_NET_OPEN);
    drain(t->host, t, NULL);

    t->word = fh_net_packet_new();
    CHECK(t->word && fh_net_packet_set(t->word, "word", 4));
    t->stranger = socket(AF_INET, SOCK_DGRAM, 0);
    t->to_host.sin_family = AF_INET;
    t->to_host.sin_port = htons((uint16_t) opt.port);
    t->to_host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

/* Looks like ENet: a header and commands with believable sizes. */
static size_t forge(uint8_t *data, size_t cap) {
    static const uint8_t sizes[] = { 0, 8, 48, 44, 8, 4, 6, 8, 24, 8, 12, 16, 24 };
    size_t at = 0;
    const uint32_t peer = rnd(3) == 0 ? 0x0FFF : rnd(8);
    const uint32_t flags = rnd(8) == 0 ? rnd(16) << 12 : 0x8000 | rnd(4) << 12;
    data[at++] = (uint8_t) ((peer | flags) >> 8);
    data[at++] = (uint8_t) peer;
    data[at++] = (uint8_t) rnd(256);
    data[at++] = (uint8_t) rnd(256);
    for (uint32_t n = rnd(5); n > 0; n--) {
        const uint32_t kind = rnd(14);
        const size_t size = kind < sizeof(sizes) ? sizes[kind] : rnd(40);
        if (at + size + 64 > cap)
            break;
        const size_t start = at;
        for (size_t i = 0; i < size; i++)
            data[at++] = (uint8_t) (rnd(3) == 0 ? rnd(256) : 0);
        data[start] = (uint8_t) (kind | (rnd(2) ? 0x80 : 0) | (rnd(8) == 0 ? 0x40 : 0));
        for (uint32_t i = rnd(60); i > 0 && at < cap; i--)
            data[at++] = (uint8_t) rnd(256);
    }
    return rnd(6) == 0 ? rnd((uint32_t) at + 1) : at;
}

static void fuzz_host(struct table *t) {
    uint8_t data[2048];
    for (uint32_t i = rnd(20); i > 0; i--) {
        const size_t size = rnd(4) == 0 ? rnd(1400) : forge(data, sizeof(data));
        if (rnd(4) == 0)
            for (size_t k = 0; k < size; k++)
                data[k] = (uint8_t) rnd(256);
        sendto(t->stranger, (const char *) data, (int) size, 0,
               (const struct sockaddr *) &t->to_host, sizeof(t->to_host));
    }
    CHECK(fh_net_send(t->friend, 0, 1, t->word, true));
    t->rounds++;
    drain(t->friend, t, NULL);
    drain(t->host, t, &t->heard);
    fh_net_service();
}

static void clear_table(struct table *t) {
    /* The friend was heard all along. */
    for (int i = 0; i < 2000 && t->heard < t->rounds; i++) {
        struct fh_net_event ev;
        if (fh_net_poll(t->friend, &ev, 1)) fh_net_event_done(&ev);
        drain(t->host, t, &t->heard);
    }
    CHECK(t->heard == t->rounds);
    close_socket(t->stranger);
    fh_net_packet_free(t->word);
    fh_net_session_free(t->friend);
    fh_net_session_free(t->host);
}

/* --- somebody on the line ------------------------------------------------ */

/* The friend talks to the socket by_friend, the host to by_host; what one hears the other says.
 * The copies come from the right address and carry the right session number, so
 * they reach every part of ENet. */
struct line {
    struct fh_net_session *host, *friend;
    struct fh_net_packet *word, *large;
    socket_type by_friend, by_host;
    struct sockaddr_in to_host, to_friend;
    int age;
};

static socket_type open_socket(struct sockaddr_in *address) {
    socklen_t len = sizeof(*address);
    const socket_type sock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(sock, (struct sockaddr *) address, sizeof(*address)) == 0);
    CHECK(getsockname(sock, (struct sockaddr *) address, &len) == 0);
    return sock;
}

static bool is_readable(socket_type sock) {
    struct timeval now = { 0, 0 };
    fd_set set;
    FD_ZERO(&set);
    FD_SET(sock, &set);
    return select((int) sock + 1, &set, NULL, NULL, &now) > 0;
}

static void pass_on(socket_type from, struct sockaddr_in *sender, socket_type by, const struct sockaddr_in *to) {
    uint8_t data[2048];
    while (is_readable(from)) {
        struct sockaddr_in address;
        socklen_t len = sizeof(address);
        const int size = (int) recvfrom(from, (char *) data, sizeof(data), 0, (struct sockaddr *) &address, &len);
        if (size <= 0)
            return;
        if (sender)
            *sender = address;
        if (to->sin_port == 0)
            continue;
        sendto(by, (const char *) data, size, 0, (const struct sockaddr *) to, sizeof(*to));
        for (uint32_t copies = rnd(4); copies > 0; copies--) {
            uint8_t copy[2048];
            memcpy(copy, data, (size_t) size);
            const size_t n = damage(copy, (size_t) size, 1400);
            sendto(by, (const char *) copy, (int) n, 0, (const struct sockaddr *) to, sizeof(*to));
        }
    }
}

static void open_line(struct line *l) {
    char err[160];
    struct sockaddr_in by_friend, by_host;
    struct fh_net_options opt = { "127.0.0.1", 0, 3, 7, NULL, 0, 2000 };
    memset(l, 0, sizeof(*l));
    l->host = fh_net_host(&opt, err, sizeof(err));
    l->by_friend = open_socket(&by_friend);
    l->by_host = open_socket(&by_host);
    l->to_host = by_friend;
    l->to_host.sin_port = htons((uint16_t) fh_net_get_port(l->host));
    opt.port = ntohs(by_friend.sin_port);
    l->friend = fh_net_client(&opt, err, sizeof(err));
    l->word = fh_net_packet_new();
    l->large = fh_net_packet_new();
    CHECK(l->host && l->friend && l->word && l->large);
    uint8_t bytes[6000];
    memset(bytes, 'w', sizeof(bytes));
    CHECK(fh_net_packet_set(l->word, bytes, 20) && fh_net_packet_set(l->large, bytes, sizeof(bytes)));
}

static void close_line(struct line *l) {
    if (rnd(2))
        fh_net_close(l->friend, 1, 0);
    fh_net_session_free(l->host);
    fh_net_session_free(l->friend);
    fh_net_packet_free(l->word);
    fh_net_packet_free(l->large);
    close_socket(l->by_friend);
    close_socket(l->by_host);
}

static unsigned long line_heard;

static void listen_to_anything(struct fh_net_session *s) {
    struct fh_net_event ev;
    while (fh_net_poll(s, &ev, 0)) {
        line_heard += ev.type == FH_NET_EVENT_DATA;
        uint32_t sum = 0;
        for (size_t i = 0; i < ev.size; i++)
            sum += ((const uint8_t *) ev.data)[i];
        CHECK(sum <= 255u * FH_NET_MAX_PACKET && ev.size <= FH_NET_MAX_PACKET);
        fh_net_event_done(&ev);
    }
}

static void fuzz_line(struct line *l) {
    if (l->age++ > 200) {
        close_line(l);
        open_line(l);
    }
    for (int i = 0; i < 4; i++) {
        struct fh_net_session *s = rnd(2) ? l->host : l->friend;
        fh_net_broadcast(s, (int) rnd(FH_NET_CHANNELS), rnd(4) ? l->word : l->large, rnd(2) == 0);
    }
    if (rnd(100) == 0)
        fh_net_disconnect(l->host, 1, (int) rnd(256));
    fh_net_flush(l->host);
    fh_net_flush(l->friend);
    pass_on(l->by_friend, &l->to_friend, l->by_host, &l->to_host);
    pass_on(l->by_host, NULL, l->by_friend, &l->to_friend);
    if (rnd(3)) {
        listen_to_anything(l->host);
        listen_to_anything(l->friend);
    } else {
        fh_net_service();
    }
}

int main(int argc, char **argv) {
    const double seconds = argc > 1 ? atof(argv[1]) : 5;
    seed = argc > 2 ? (uint32_t) strtoul(argv[2], NULL, 10) : (uint32_t) time(NULL);
    if (seed == 0)
        seed = 1;
    printf("seed %u, %g seconds\n", (unsigned) seed, seconds);
    fflush(stdout);

    test_crafted_snapshots();

    const bool sockets = fh_net_is_supported();
    struct table table;
    struct line line;
    unsigned long rounds = 0;
    const time_t end = time(NULL) + (time_t) (seconds < 1 ? 1 : seconds);
    if (sockets)
        set_table(&table);
    if (sockets)
        open_line(&line);
    while (time(NULL) < end) {
        for (int i = 0; i < 50; i++)
            fuzz_packet();
        fuzz_history();
        if (sockets) {
            fuzz_host(&table);
            fuzz_line(&line);
        }
        rounds++;
    }
    if (sockets) {
        close_line(&line);
        clear_table(&table);
    }
    /* Or the line was dead from the start, and nothing was tested. */
    CHECK(!sockets || line_heard > rounds / 10);
    if (sockets)
        printf("ok, %lu rounds, %lu packets over the damaged line\n", rounds, line_heard);
    else
        printf("ok, %lu rounds (no networking in this build)\n", rounds);
    return 0;
}
