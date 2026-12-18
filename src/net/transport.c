/* transport.c -- sessions over UDP, on top of ENet
 *
 * This is the only file that knows ENet (src/enet/enet.h, not patched). What it
 * adds:
 *
 * - A greeting. ENet connects anybody who speaks ENet. Here a client then says
 *   which protocol number and key it has, on a channel of its own, and the host
 *   answers with the client's number or with the reason why not. Only after
 *   that does the script hear of it, so strangers never reach a script.
 * - One "disconnect" for every "connect", with a reason.
 * - Last words. ENet drops what it has received but not handed over when the
 *   sender disconnects, so "you won" followed by a goodbye would often be lost.
 *   Here a goodbye waits until everything before it was handed over.
 * - A bounded amount of work per round of fh_net_poll(), so that a flood
 *   cannot keep a script in its receive loop.
 * - A simulated bad network.
 *
 * ENet internals it relies on, to check when upgrading:
 *
 * - enet_host_service() returns -1 after 256 datagrams without an event, so -1
 *   means "call again", not "broken".
 * - A datagram can be handed to enet_protocol_handle_incoming_commands() after
 *   setting receivedAddress, receivedData and receivedDataLength. That is how
 *   held back datagrams are delivered late. commandSizes[] has the size of each
 *   command without its data.
 * - dispatchQueue is empty when everything received was handed over.
 * - With a NULL event, enet_host_service() keeps connections alive and leaves
 *   what arrives in ENet's own queues, which maximumWaitingData limits.
 * - sendmsg() and WSASendTo() are the only ways out; both are wrapped below.
 *
 * And one thing not to use: enet_address_set_host() and its relatives. When a
 * lookup fails they call freeaddrinfo(NULL), which glibc, macOS and Windows put
 * up with and musl (Alpine Linux) answers with a segmentation fault. A script
 * that mistypes an address must get an error. find_address() below does the
 * lookup instead.
 */

/* ENet needs more than -std=c99 shows on glibc and musl. Before any header. */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "../fh.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef FH_NO_NET

static const char *const no_net = "this build of FH has no networking";

bool fh_net_is_supported(void) {
    return false;
}

void fh_net_service(void) {
}

struct fh_net_session *fh_net_host(const struct fh_net_options *opt, char *err, size_t err_size) {
    (void) opt;
    snprintf(err, err_size, "%s", no_net);
    return NULL;
}

struct fh_net_session *fh_net_client(const struct fh_net_options *opt, char *err, size_t err_size) {
    (void) opt;
    snprintf(err, err_size, "%s", no_net);
    return NULL;
}

/* No session can exist, so none of these is ever called. */
void fh_net_close(struct fh_net_session *s, int code, int wait_ms) {
    (void) s; (void) code; (void) wait_ms;
}

void fh_net_session_free(struct fh_net_session *s) {
    (void) s;
}

bool fh_net_poll(struct fh_net_session *s, struct fh_net_event *ev, int wait_ms) {
    (void) s; (void) ev; (void) wait_ms;
    return false;
}

void fh_net_event_done(struct fh_net_event *ev) {
    (void) ev;
}

bool fh_net_send(struct fh_net_session *s, int peer, int channel, const struct fh_net_packet *p, bool reliable) {
    (void) s; (void) peer; (void) channel; (void) p; (void) reliable;
    return false;
}

int fh_net_broadcast(struct fh_net_session *s, int channel, const struct fh_net_packet *p, bool reliable) {
    (void) s; (void) channel; (void) p; (void) reliable;
    return 0;
}

void fh_net_flush(struct fh_net_session *s) {
    (void) s;
}

bool fh_net_disconnect(struct fh_net_session *s, int peer, int code) {
    (void) s; (void) peer; (void) code;
    return false;
}

enum fh_net_state fh_net_get_state(const struct fh_net_session *s) {
    (void) s;
    return FH_NET_CLOSED;
}

bool fh_net_was_closed(const struct fh_net_session *s) {
    (void) s;
    return true;
}

int fh_net_get_id(const struct fh_net_session *s) {
    (void) s;
    return -1;
}

int fh_net_get_port(const struct fh_net_session *s) {
    (void) s;
    return 0;
}

int fh_net_get_peers(const struct fh_net_session *s, int numbers[FH_NET_MAX_PLAYERS]) {
    (void) s; (void) numbers;
    return 0;
}

bool fh_net_get_stats(const struct fh_net_session *s, int peer, struct fh_net_stats *out) {
    (void) s; (void) peer; (void) out;
    return false;
}

void fh_net_simulate(struct fh_net_session *s, int delay_ms, int jitter_ms, double loss) {
    (void) s; (void) delay_ms; (void) jitter_ms; (void) loss;
}

void fh_net_local_addresses(void (*add)(void *ctx, const char *address), void *ctx) {
    (void) add; (void) ctx;
}

#else /* !FH_NO_NET */

/* --- ENet, with its ways out wrapped ------------------------------------- */

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <errno.h>
#endif

/* Set while a session sends, see fh_net_simulate(). */
static double outgoing_loss;

static uint32_t random_state = 2463534242u;

static double random_unit(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return (double) random_state / 4294967296.0;
}

/* ENet stops serving every peer of a host when a send to one of them fails. But
 * "no route to that address", as after a friend's Wi-Fi went away, says nothing
 * about the others. For UDP a datagram that could not be sent is a lost one, and
 * ENet knows how to deal with those: the peer times out on its own. */
#ifdef _WIN32
static int send_or_lose(SOCKET sock, LPWSABUF buffers, DWORD n_buffers, LPDWORD sent, DWORD flags,
                        const struct sockaddr *to, int to_len, LPWSAOVERLAPPED overlapped,
                        LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    DWORD size = 0;
    for (DWORD i = 0; i < n_buffers; i++)
        size += (DWORD) buffers[i].len;

    if (outgoing_loss <= 0 || random_unit() >= outgoing_loss) {
        if (WSASendTo(sock, buffers, n_buffers, sent, flags, to, to_len, overlapped, done) == 0)
            return 0;
        if (WSAGetLastError() == WSAEWOULDBLOCK)
            return SOCKET_ERROR;
    }
    *sent = size;
    return 0;
}
#define WSASendTo send_or_lose
#else
static ssize_t send_or_lose(int sock, const struct msghdr *msg, int flags) {
    size_t size = 0;
    for (size_t i = 0; i < (size_t) msg->msg_iovlen; i++)
        size += msg->msg_iov[i].iov_len;

    if (outgoing_loss <= 0 || random_unit() >= outgoing_loss) {
        const ssize_t sent = sendmsg(sock, msg, flags);
        if (sent >= 0 || errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)
            return sent;
    }
    return (ssize_t) size;
}
#define sendmsg send_or_lose
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include "enet_names.h"
#define ENET_IMPLEMENTATION
#include "../enet/enet.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* --- sessions ------------------------------------------------------------ */

/* The largest datagram: what is left of the smallest IPv6 packet every network
 * must carry (1280) after the IP and UDP headers. A packet of up to 1204 bytes
 * travels in one piece. */
#define MTU 1232

#define WAIT_STEP_MS 10    /* ENet has things to repeat and to time out */
#define GREETING_CHANNEL 0 /* the script's channel n is ENet's n + 1 */
#define GREETING_MS 5000   /* how long a client may take to say who it is */
#define SPARE_PEERS 4      /* connections to tell "full" or "wrong key" to */
#define MAX_WAITING (4 * 1024 * 1024) /* bytes ENet queues per peer */
#define ROUND_EVENTS 1024  /* ENet events per round of fh_net_poll() */
#define MAX_HELD 4096      /* datagrams held back by fh_net_simulate() */
#define MAX_EARLY 256      /* packets that overtook the greeting */

static const char magic[4] = { 'F', 'H', 'N', '1' };
enum { HELLO = 1, WELCOME = 2 };

/* What travels with a disconnect. Anything else, and ENet's own 0, means that
 * the connection broke. */
#define GOODBYE 0x464E0000u
enum goodbye_kind { BYE_CLOSED, BYE_PROTOCOL, BYE_KEY, BYE_FULL, BYE_KINDS };
static const char *const goodbye_names[BYE_KINDS] = { "closed", "protocol", "key", "full" };

enum link_state { LINK_FREE, LINK_GREETING, LINK_READY, LINK_LEAVING };

/* One per ENet peer, at the same index. */
struct link {
    enum link_state state;
    int number;        /* LINK_READY: the peer number the script knows */
    enet_uint32 since; /* LINK_GREETING */
};

struct held {
    struct held *next;
    enet_uint32 due;
    bool goodbye; /* not before everything received is handed over */
    ENetAddress address;
    size_t size;
    uint8_t data[];
};

struct queued {
    struct queued *next;
    struct fh_net_event ev;
};

struct fh_net_session {
    struct fh_net_session *next; /* all sessions, for fh_net_service() */
    ENetHost *enet;              /* NULL once closed */
    struct link *links;          /* enet->peerCount of them */
    ENetPeer *peers[FH_NET_MAX_PLAYERS]; /* by number, NULL when not there */
    bool is_host;
    bool was_closed;             /* by fh_net_close() */
    enum fh_net_state state;
    int players;
    int id;
    int port;
    int timeout_ms;
    uint32_t protocol;
    size_t key_len;
    char key[FH_NET_MAX_KEY];

    struct queued *queue, **queue_end; /* events to hand out before ENet's */
    struct queued *early, **early_end; /* client: data before the WELCOME */
    int n_early;

    bool in_round;
    int round_left;

    struct held *held;           /* sorted by due time */
    int n_held;
    int delay_ms, jitter_ms;
    double loss;
};

static struct fh_net_session *all_sessions;
static int enet_users;

bool fh_net_is_supported(void) {
    return true;
}

/* ENet is started with the first session and stopped with the last: on Windows
 * that loads Winsock and raises the timer resolution of the whole system. */
static bool start_enet(void) {
    if (enet_users == 0 && enet_initialize() != 0)
        return false;
    enet_users++;
    return true;
}

static void stop_enet(void) {
    if (--enet_users == 0)
        enet_deinitialize();
}

/* --- queues -------------------------------------------------------------- */

static void push(struct queued ***end, struct fh_net_event ev) {
    struct queued *q = malloc(sizeof(struct queued));
    if (!q) {
        fh_net_event_done(&ev);
        return;
    }
    q->next = NULL;
    q->ev = ev;
    **end = q;
    *end = &q->next;
}

static void drop_queue(struct queued **first, struct queued ***end) {
    while (*first) {
        struct queued *q = *first;
        *first = q->next;
        fh_net_event_done(&q->ev);
        free(q);
    }
    *end = first;
}

void fh_net_event_done(struct fh_net_event *ev) {
    if (ev->owner)
        enet_packet_destroy(ev->owner);
    ev->owner = NULL;
    ev->data = NULL;
}

/* --- datagrams that have to wait ----------------------------------------- */

static struct fh_net_session *session_of(const ENetHost *enet) {
    struct fh_net_session *s = all_sessions;
    while (s && s->enet != enet)
        s = s->next;
    return s;
}

/* Does this datagram end a connection? Walks over it as ENet does in
 * enet_protocol_handle_incoming_commands(), which will check it again. */
static bool has_goodbye(const uint8_t *data, size_t size) {
    if (size < sizeof(ENetProtocolHeaderMinimal))
        return false;
    const bool has_time = (((unsigned) data[0] << 8) & ENET_PROTOCOL_HEADER_FLAG_SENT_TIME) != 0;
    size_t at = has_time ? sizeof(ENetProtocolHeader) : sizeof(ENetProtocolHeaderMinimal);

    while (at + sizeof(ENetProtocolCommandHeader) <= size) {
        const int kind = data[at] & ENET_PROTOCOL_COMMAND_MASK;
        if (kind == ENET_PROTOCOL_COMMAND_DISCONNECT)
            return true;
        if (kind == ENET_PROTOCOL_COMMAND_NONE || kind >= ENET_PROTOCOL_COMMAND_COUNT)
            return false;

        ENetProtocol command;
        const size_t command_size = commandSizes[kind];
        if (command_size > size - at)
            return false;
        memcpy(&command, data + at, command_size);
        at += command_size;
        switch (kind) {
            case ENET_PROTOCOL_COMMAND_SEND_RELIABLE:
                at += ENET_NET_TO_HOST_16(command.sendReliable.dataLength);
                break;
            case ENET_PROTOCOL_COMMAND_SEND_UNRELIABLE:
                at += ENET_NET_TO_HOST_16(command.sendUnreliable.dataLength);
                break;
            case ENET_PROTOCOL_COMMAND_SEND_UNSEQUENCED:
                at += ENET_NET_TO_HOST_16(command.sendUnsequenced.dataLength);
                break;
            case ENET_PROTOCOL_COMMAND_SEND_FRAGMENT:
            case ENET_PROTOCOL_COMMAND_SEND_UNRELIABLE_FRAGMENT:
                at += ENET_NET_TO_HOST_16(command.sendFragment.dataLength);
                break;
            default:
                break;
        }
    }
    return false;
}

/* ENet asks this for every datagram that arrives: 0 to go on with it, 1 when we
 * keep it. */
static int ENET_CALLBACK hold_back(ENetHost *enet, void *event) {
    (void) event;
    struct fh_net_session *s = session_of(enet);
    if (!s)
        return 0;
    const bool bad_network = s->delay_ms > 0 || s->jitter_ms > 0 || s->loss > 0;
    const bool goodbye = has_goodbye(enet->receivedData, enet->receivedDataLength);
    if (!bad_network && !goodbye)
        return 0;
    if ((bad_network && random_unit() < s->loss) || s->n_held >= MAX_HELD)
        return 1;

    struct held *h = malloc(sizeof(struct held) + enet->receivedDataLength);
    if (!h)
        return 1;
    h->due = enet_time_get() + (enet_uint32) (s->delay_ms + (int) (random_unit() * s->jitter_ms));
    h->goodbye = goodbye;
    h->address = enet->receivedAddress;
    h->size = enet->receivedDataLength;
    memcpy(h->data, enet->receivedData, h->size);

    struct held **at = &s->held;
    while (*at && !ENET_TIME_LESS(h->due, (*at)->due))
        at = &(*at)->next;
    h->next = *at;
    *at = h;
    s->n_held++;
    return 1;
}

/* Gives ENet the next held back datagram whose time has come. */
static bool deliver_held(struct fh_net_session *s, ENetEvent *event) {
    ENetHost *enet = s->enet;
    const enet_uint32 now = enet_time_get();
    const bool all_handed_over = enet_list_empty(&enet->dispatchQueue);
    struct held **at = &s->held;

    while (*at && !ENET_TIME_LESS(now, (*at)->due) && (*at)->goodbye && !all_handed_over)
        at = &(*at)->next;
    struct held *h = *at;
    if (!h || ENET_TIME_LESS(now, h->due))
        return false;
    *at = h->next;
    s->n_held--;

    if (h->size <= sizeof(enet->packetData[0])) {
        memcpy(enet->packetData[0], h->data, h->size);
        enet->receivedAddress = h->address;
        enet->receivedData = enet->packetData[0];
        enet->receivedDataLength = h->size;
        enet->serviceTime = now;
        enet_protocol_handle_incoming_commands(enet, event);
    }
    free(h);
    return true;
}

static void drop_held(struct fh_net_session *s) {
    while (s->held) {
        struct held *h = s->held;
        s->held = h->next;
        free(h);
    }
    s->n_held = 0;
}

void fh_net_simulate(struct fh_net_session *s, int delay_ms, int jitter_ms, double loss) {
    s->delay_ms = delay_ms;
    s->jitter_ms = jitter_ms;
    s->loss = loss;
}

/* --- serving ENet -------------------------------------------------------- */

/* True when *event was filled in. Never waits. */
static bool serve(struct fh_net_session *s, ENetEvent *event) {
    bool got = false;

    outgoing_loss = s->loss;
    for (int tries = 0; !got && tries < 4; tries++) {
        bool delivered = false;
        if (event)
            memset(event, 0, sizeof(*event));
        while (!got && deliver_held(s, event)) {
            delivered = true;
            got = event && event->type != ENET_EVENT_TYPE_NONE;
        }
        if (got)
            break;
        const int r = enet_host_service(s->enet, event, 0);
        got = r > 0;
        /* Again after 256 datagrams (-1), and when a goodbye came in. */
        if (r == 0 && !(s->held && (s->held->goodbye || delivered)))
            break;
    }
    outgoing_loss = 0;
    return got;
}

void fh_net_flush(struct fh_net_session *s) {
    if (!s->enet)
        return;
    outgoing_loss = s->loss;
    enet_host_flush(s->enet);
    outgoing_loss = 0;
}

static void wait_for_data(const struct fh_net_session *s, enet_uint32 ms) {
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
    enet_socket_wait(s->enet->socket, &condition, ms);
}

void fh_net_service(void) {
    for (struct fh_net_session *s = all_sessions; s; s = s->next)
        if (s->enet)
            serve(s, NULL);
}

static struct link *link_of(const struct fh_net_session *s, const ENetPeer *peer) {
    return &s->links[peer - s->enet->peers];
}

static bool send_bytes(ENetPeer *peer, int enet_channel, const void *data, size_t size, bool reliable) {
    /* Without the second flag, an unreliable packet that does not fit into one
     * datagram quietly becomes a reliable one. */
    const enet_uint32 flags = reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;
    ENetPacket *packet = enet_packet_create(data, size, flags);
    if (!packet)
        return false;
    if (enet_peer_send(peer, (enet_uint8) enet_channel, packet) != 0) {
        enet_packet_destroy(packet);
        return false;
    }
    return true;
}

/* ENet puts a peer back to its defaults with each disconnect, so this is for
 * every new connection. */
static void set_up_peer(const struct fh_net_session *s, ENetPeer *peer) {
    enet_peer_timeout(peer, 0, (enet_uint32) s->timeout_ms, (enet_uint32) s->timeout_ms);

    /* When the round trip grows, ENet drops unreliable packets on purpose, up to
     * all of them, and takes seconds to trust the line again. That is when a game
     * needs them most. (ENET_PACKET_FLAG_UNTHROTTLED says it prevents this, but
     * nothing in v2.7.3 looks at it.) */
    peer->packetThrottleAcceleration = ENET_PEER_PACKET_THROTTLE_SCALE;
    peer->packetThrottleDeceleration = 0;
}

/* --- opening and closing ------------------------------------------------- */

/* The address behind a name or a number, as ENet wants it: IPv6, with an IPv4
 * address mapped into it. First as a number, which asks nobody, then as a name.
 * A list from getaddrinfo() is only ours to free when the call succeeded. */
static bool find_address(const char *name, ENetAddress *out) {
    /* Windows takes an empty name for "this machine"; elsewhere it is unknown. */
    if (name[0] == '\0')
        return false;
    for (int numeric = 1; numeric >= 0; numeric--) {
        struct addrinfo hints, *list = NULL;
        bool found = false;

        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_DGRAM;
        hints.ai_flags = numeric ? AI_NUMERICHOST : 0;
        if (getaddrinfo(name, NULL, &hints, &list) != 0 || !list)
            continue;

        for (const struct addrinfo *a = list; a && !found; a = a->ai_next) {
            if (!a->ai_addr)
                continue;
            if (a->ai_family == AF_INET && a->ai_addrlen >= sizeof(struct sockaddr_in)) {
                struct sockaddr_in in;
                memcpy(&in, a->ai_addr, sizeof(in));
                enet_inaddr_map4to6(in.sin_addr, &out->host);
                out->sin6_scope_id = 0;
                found = true;
            } else if (a->ai_family == AF_INET6 && a->ai_addrlen >= sizeof(struct sockaddr_in6)) {
                struct sockaddr_in6 in6;
                memcpy(&in6, a->ai_addr, sizeof(in6));
                out->host = in6.sin6_addr;
                out->sin6_scope_id = (enet_uint16) in6.sin6_scope_id;
                found = true;
            }
        }
        freeaddrinfo(list);
        if (found)
            return true;
    }
    return false;
}

static struct fh_net_session *new_session(const struct fh_net_options *opt, const ENetAddress *bind_to,
                                          int n_peers, char *err, size_t err_size) {
    struct fh_net_session *s = calloc(1, sizeof(struct fh_net_session));
    struct link *links = calloc((size_t) n_peers, sizeof(struct link));
    ENetHost *enet = s && links ? enet_host_create(bind_to, (size_t) n_peers, FH_NET_CHANNELS + 1, 0, 0) : NULL;
    if (!enet) {
        if (s && links && bind_to && bind_to->port != 0)
            snprintf(err, err_size, "could not open UDP port %d (is something else using it?)", bind_to->port);
        else
            snprintf(err, err_size, "could not open a UDP socket");
        free(links);
        free(s);
        stop_enet();
        return NULL;
    }
    enet->mtu = MTU;
    enet->maximumPacketSize = FH_NET_MAX_PACKET;
    enet->maximumWaitingData = MAX_WAITING;
    enet->intercept = hold_back;

    s->enet = enet;
    s->links = links;
    s->state = FH_NET_CONNECTING;
    s->players = opt->players;
    s->id = -1;
    s->port = enet->address.port;
    s->protocol = opt->protocol;
    s->key_len = opt->key_len;
    if (opt->key_len > 0)
        memcpy(s->key, opt->key, opt->key_len);
    s->queue_end = &s->queue;
    s->early_end = &s->early;
    s->timeout_ms = opt->timeout_ms;

    s->next = all_sessions;
    all_sessions = s;
    return s;
}

struct fh_net_session *fh_net_host(const struct fh_net_options *opt, char *err, size_t err_size) {
    ENetAddress address;

    if (!start_enet()) {
        snprintf(err, err_size, "could not start networking");
        return NULL;
    }
    memset(&address, 0, sizeof(address)); /* all zero: every address, IPv6 and IPv4 */
    if (opt->address && !find_address(opt->address, &address)) {
        snprintf(err, err_size, "unknown address '%s'", opt->address);
        stop_enet();
        return NULL;
    }
    address.port = (enet_uint16) opt->port;

    struct fh_net_session *s = new_session(opt, &address, opt->players - 1 + SPARE_PEERS, err, err_size);
    if (s) {
        s->is_host = true;
        s->id = 0;
        s->state = FH_NET_OPEN;
    }
    return s;
}

struct fh_net_session *fh_net_client(const struct fh_net_options *opt, char *err, size_t err_size) {
    ENetAddress address;

    if (!start_enet()) {
        snprintf(err, err_size, "could not start networking");
        return NULL;
    }
    memset(&address, 0, sizeof(address));
    if (!find_address(opt->address, &address)) {
        snprintf(err, err_size, "unknown address '%s'", opt->address);
        stop_enet();
        return NULL;
    }
    address.port = (enet_uint16) opt->port;

    struct fh_net_session *s = new_session(opt, NULL, 1, err, err_size);
    if (!s)
        return NULL;
    if (!enet_host_connect(s->enet, &address, FH_NET_CHANNELS + 1, 0)) {
        snprintf(err, err_size, "out of memory");
        fh_net_session_free(s);
        return NULL;
    }
    enet_peer_timeout(&s->enet->peers[0], 0, (enet_uint32) s->timeout_ms, (enet_uint32) s->timeout_ms);
    fh_net_flush(s);
    return s;
}

static void shut_down(struct fh_net_session *s) {
    if (!s->enet)
        return;
    drop_queue(&s->queue, &s->queue_end);
    drop_queue(&s->early, &s->early_end);
    s->n_early = 0;
    drop_held(s);
    enet_host_destroy(s->enet);
    s->enet = NULL;
    free(s->links);
    s->links = NULL;
    memset(s->peers, 0, sizeof(s->peers));
    s->state = FH_NET_CLOSED;
    stop_enet();
}

static enet_uint32 goodbye(enum goodbye_kind kind, int code) {
    return GOODBYE | ((enet_uint32) kind << 8) | ((enet_uint32) code & 0xFF);
}

static bool is_connected(const ENetPeer *peer) {
    return peer->state != ENET_PEER_STATE_DISCONNECTED && peer->state != ENET_PEER_STATE_ZOMBIE;
}

void fh_net_close(struct fh_net_session *s, int code, int wait_ms) {
    s->was_closed = true;
    if (!s->enet)
        return;
    ENetHost *enet = s->enet;

    if (wait_ms > 0) {
        const enet_uint32 start = enet_time_get();
        size_t left;
        for (size_t i = 0; i < enet->peerCount; i++)
            enet_peer_disconnect_later(&enet->peers[i], goodbye(BYE_CLOSED, code));
        do {
            ENetEvent event;
            fh_net_flush(s);
            wait_for_data(s, WAIT_STEP_MS);
            while (serve(s, &event))
                if (event.type == ENET_EVENT_TYPE_RECEIVE)
                    enet_packet_destroy(event.packet);
            left = 0;
            for (size_t i = 0; i < enet->peerCount; i++)
                left += is_connected(&enet->peers[i]);
        } while (left > 0 && ENET_TIME_DIFFERENCE(enet_time_get(), start) < (enet_uint32) wait_ms);
    }

    /* Nobody will be here to repeat a goodbye that got lost, so say it three
     * times at once. If all are lost, the other side times out. */
    fh_net_flush(s);
    for (size_t i = 0; i < enet->peerCount; i++) {
        ENetPeer *peer = &enet->peers[i];
        if (!is_connected(peer))
            continue;
        for (int again = 0; again < 2 && peer->state == ENET_PEER_STATE_CONNECTED; again++) {
            ENetProtocol command;
            memset(&command, 0, sizeof(command));
            command.header.command = (int) ENET_PROTOCOL_COMMAND_DISCONNECT |
                                     (int) ENET_PROTOCOL_COMMAND_FLAG_UNSEQUENCED;
            command.header.channelID = 0xFF;
            command.disconnect.data = ENET_HOST_TO_NET_32(goodbye(BYE_CLOSED, code));
            enet_peer_queue_outgoing_command(peer, &command, NULL, 0, 0);
            fh_net_flush(s);
        }
        enet_peer_disconnect_now(peer, goodbye(BYE_CLOSED, code));
    }
    shut_down(s);
}

void fh_net_session_free(struct fh_net_session *s) {
    if (!s)
        return;
    fh_net_close(s, 0, 0);

    struct fh_net_session **at = &all_sessions;
    while (*at && *at != s)
        at = &(*at)->next;
    if (*at)
        *at = s->next;
    free(s);
}

/* --- who is there -------------------------------------------------------- */

static void forget(struct fh_net_session *s, struct link *link) {
    if (link->state == LINK_READY)
        s->peers[link->number] = NULL;
    link->state = LINK_LEAVING;
    if (!s->is_host)
        s->state = FH_NET_CLOSED;
}

static struct fh_net_event gone(int peer, const char *reason, int code) {
    struct fh_net_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FH_NET_EVENT_DISCONNECT;
    ev.peer = peer;
    ev.reason = reason;
    ev.code = code;
    return ev;
}

bool fh_net_disconnect(struct fh_net_session *s, int peer, int code) {
    if (peer < 0 || peer >= FH_NET_MAX_PLAYERS || !s->peers[peer])
        return false;
    ENetPeer *p = s->peers[peer];
    forget(s, link_of(s, p));
    /* "later": after what was sent before this has arrived */
    enet_peer_disconnect_later(p, goodbye(BYE_CLOSED, code));
    push(&s->queue_end, gone(peer, "local", code));
    return true;
}

/* --- the greeting -------------------------------------------------------- */

static void put_u32(uint8_t *at, uint32_t v) {
    for (int i = 0; i < 4; i++)
        at[i] = (uint8_t) (v >> (8 * i));
}

static uint32_t get_u32(const uint8_t *at) {
    return at[0] | (uint32_t) at[1] << 8 | (uint32_t) at[2] << 16 | (uint32_t) at[3] << 24;
}

static void say_hello(struct fh_net_session *s, ENetPeer *peer) {
    uint8_t msg[sizeof(magic) + 6 + FH_NET_MAX_KEY];
    memcpy(msg, magic, sizeof(magic));
    msg[4] = HELLO;
    put_u32(msg + 5, s->protocol);
    msg[9] = (uint8_t) s->key_len;
    memcpy(msg + 10, s->key, s->key_len);
    send_bytes(peer, GREETING_CHANNEL, msg, 10 + s->key_len, true);
}

static void refuse(ENetPeer *peer, struct link *link, enum goodbye_kind why) {
    link->state = LINK_LEAVING;
    enet_peer_disconnect(peer, goodbye(why, 0));
}

/* host: somebody says who they are. True when they may play. */
static bool hear_hello(struct fh_net_session *s, ENetPeer *peer, struct link *link, const ENetPacket *packet) {
    const uint8_t *msg = packet->data;
    const size_t size = packet->dataLength;

    if (link->state != LINK_GREETING)
        return false;
    if (size < 10 || memcmp(msg, magic, sizeof(magic)) != 0 || msg[4] != HELLO ||
        size != 10 + (size_t) msg[9] || get_u32(msg + 5) != s->protocol) {
        refuse(peer, link, BYE_PROTOCOL);
        return false;
    }
    if (msg[9] != s->key_len || memcmp(msg + 10, s->key, s->key_len) != 0) {
        refuse(peer, link, BYE_KEY);
        return false;
    }

    int number = 1;
    while (number < s->players && s->peers[number])
        number++;
    if (number >= s->players) {
        refuse(peer, link, BYE_FULL);
        return false;
    }

    uint8_t answer[7];
    memcpy(answer, magic, sizeof(magic));
    answer[4] = WELCOME;
    answer[5] = (uint8_t) (number & 0xFF);
    answer[6] = (uint8_t) (number >> 8);
    if (!send_bytes(peer, GREETING_CHANNEL, answer, sizeof(answer), true))
        return false;
    s->peers[number] = peer;
    link->state = LINK_READY;
    link->number = number;
    return true;
}

/* client: the host's answer. True when we are in. */
static bool hear_welcome(struct fh_net_session *s, ENetPeer *peer, struct link *link, const ENetPacket *packet) {
    const uint8_t *msg = packet->data;

    if (link->state != LINK_GREETING || packet->dataLength != 7 || memcmp(msg, magic, sizeof(magic)) != 0 ||
        msg[4] != WELCOME)
        return false;
    s->id = msg[5] | msg[6] << 8;
    s->peers[0] = peer;
    link->state = LINK_READY;
    link->number = 0;
    s->state = FH_NET_OPEN;
    return true;
}

static void drop_silent_strangers(struct fh_net_session *s) {
    if (!s->is_host)
        return;
    for (size_t i = 0; i < s->enet->peerCount; i++)
        if (s->links[i].state == LINK_GREETING &&
            ENET_TIME_DIFFERENCE(enet_time_get(), s->links[i].since) > GREETING_MS)
            refuse(&s->enet->peers[i], &s->links[i], BYE_PROTOCOL);
}

/* --- events -------------------------------------------------------------- */

static bool on_packet(struct fh_net_session *s, ENetEvent *event, struct fh_net_event *ev) {
    struct link *link = link_of(s, event->peer);
    ENetPacket *packet = event->packet;

    if (event->channelID == GREETING_CHANNEL) {
        const bool in = s->is_host ? hear_hello(s, event->peer, link, packet)
                                   : hear_welcome(s, event->peer, link, packet);
        enet_packet_destroy(packet);
        if (!in)
            return false;
        ev->type = FH_NET_EVENT_CONNECT;
        ev->peer = link->number;
        /* What overtook the WELCOME comes right after it. */
        if (s->early) {
            *s->queue_end = s->early;
            s->queue_end = s->early_end;
            s->early = NULL;
            s->early_end = &s->early;
            s->n_early = 0;
        }
        return true;
    }

    ev->type = FH_NET_EVENT_DATA;
    ev->channel = event->channelID - 1;
    ev->data = packet->data;
    ev->size = packet->dataLength;
    ev->owner = packet;
    if (link->state == LINK_READY) {
        ev->peer = link->number;
        return true;
    }
    if (!s->is_host && link->state == LINK_GREETING && s->n_early < MAX_EARLY) {
        ev->peer = 0;
        push(&s->early_end, *ev);
        s->n_early++;
    } else {
        fh_net_event_done(ev);
    }
    memset(ev, 0, sizeof(*ev));
    return false;
}

static bool on_gone(struct fh_net_session *s, const ENetEvent *event, struct fh_net_event *ev) {
    struct link *link = link_of(s, event->peer);
    const enum link_state was = link->state;
    const int number = link->number;
    const uint32_t kind = (event->data >> 8) & 0xFF;

    forget(s, link);
    link->state = LINK_FREE;
    if (was == LINK_LEAVING || (s->is_host && was != LINK_READY))
        return false;

    if (event->type == ENET_EVENT_TYPE_DISCONNECT && (event->data & 0xFFFF0000u) == GOODBYE && kind < BYE_KINDS)
        *ev = gone(number, goodbye_names[kind], (int) (event->data & 0xFF));
    else
        *ev = gone(number, was == LINK_READY ? "timeout" : "no_answer", 0);
    return true;
}

static bool translate(struct fh_net_session *s, ENetEvent *event, struct fh_net_event *ev) {
    struct link *link = event->peer ? link_of(s, event->peer) : NULL;

    switch (event->type) {
        case ENET_EVENT_TYPE_CONNECT:
            link->state = LINK_GREETING;
            link->since = enet_time_get();
            set_up_peer(s, event->peer);
            if (!s->is_host)
                say_hello(s, event->peer);
            return false;

        case ENET_EVENT_TYPE_RECEIVE:
            return on_packet(s, event, ev);

        case ENET_EVENT_TYPE_DISCONNECT:
        case ENET_EVENT_TYPE_DISCONNECT_TIMEOUT:
            return on_gone(s, event, ev);

        case ENET_EVENT_TYPE_NONE:
            break;
    }
    return false;
}

static bool next_event(struct fh_net_session *s, struct fh_net_event *ev) {
    memset(ev, 0, sizeof(*ev));

    if (s->queue) {
        struct queued *q = s->queue;
        s->queue = q->next;
        if (!s->queue)
            s->queue_end = &s->queue;
        *ev = q->ev;
        free(q);
        return true;
    }
    if (!s->enet)
        return false;

    if (!s->in_round) {
        s->in_round = true;
        s->round_left = ROUND_EVENTS;
    }
    while (s->round_left > 0) {
        ENetEvent event;
        s->round_left--;
        if (!serve(s, &event))
            break;
        if (translate(s, &event, ev))
            return true;
    }
    s->in_round = false;
    drop_silent_strangers(s);

    /* A client whose host is gone has nothing left to wait for. */
    if (!s->is_host && s->state == FH_NET_CLOSED && s->links[0].state == LINK_FREE)
        shut_down(s);
    else
        fh_net_flush(s); /* the greeting, and answers to what just came */
    return false;
}

bool fh_net_poll(struct fh_net_session *s, struct fh_net_event *ev, int wait_ms) {
    const enet_uint32 start = enet_time_get();

    while (!next_event(s, ev)) {
        const enet_uint32 waited = ENET_TIME_DIFFERENCE(enet_time_get(), start);
        if (!s->enet || waited >= (enet_uint32) wait_ms)
            return false;
        wait_for_data(s, ENET_MIN((enet_uint32) wait_ms - waited, WAIT_STEP_MS));
    }
    return true;
}

bool fh_net_send(struct fh_net_session *s, int peer, int channel, const struct fh_net_packet *p, bool reliable) {
    if (peer < 0 || peer >= FH_NET_MAX_PLAYERS || !s->peers[peer])
        return false;
    return send_bytes(s->peers[peer], channel + 1, p->data, fh_net_packet_size(p), reliable);
}

int fh_net_broadcast(struct fh_net_session *s, int channel, const struct fh_net_packet *p, bool reliable) {
    int sent = 0;
    for (int i = 0; i < FH_NET_MAX_PLAYERS; i++)
        sent += fh_net_send(s, i, channel, p, reliable);
    return sent;
}

/* --- asking about a session ---------------------------------------------- */

enum fh_net_state fh_net_get_state(const struct fh_net_session *s) {
    return s->state;
}

bool fh_net_was_closed(const struct fh_net_session *s) {
    return s->was_closed;
}

int fh_net_get_id(const struct fh_net_session *s) {
    return s->id;
}

int fh_net_get_port(const struct fh_net_session *s) {
    return s->port;
}

int fh_net_get_peers(const struct fh_net_session *s, int numbers[FH_NET_MAX_PLAYERS]) {
    int n = 0;
    for (int i = 0; i < FH_NET_MAX_PLAYERS; i++)
        if (s->peers[i])
            numbers[n++] = i;
    return n;
}

bool fh_net_get_stats(const struct fh_net_session *s, int peer, struct fh_net_stats *out) {
    if (peer < 0 || peer >= FH_NET_MAX_PLAYERS || !s->peers[peer])
        return false;
    const ENetPeer *p = s->peers[peer];
    out->ping = p->roundTripTime;
    out->jitter = p->roundTripTimeVariance;
    out->loss = p->packetLoss / (double) (int) ENET_PEER_PACKET_LOSS_SCALE;
    out->sent = p->totalDataSent;
    out->received = p->totalDataReceived;
    if (enet_address_get_host_ip_new(&p->address, out->address, sizeof(out->address)) != 0)
        out->address[0] = '\0';
    return true;
}

static void add_address(const struct sockaddr *sa, void (*add)(void *ctx, const char *address), void *ctx) {
    char text[INET6_ADDRSTRLEN];

    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *) (const void *) sa;
        if ((ntohl(in->sin_addr.s_addr) >> 24) != 127 &&
            inet_ntop(AF_INET, (void *) (uintptr_t) &in->sin_addr, text, sizeof(text)))
            add(ctx, text);
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *) (const void *) sa;
        /* A link-local address is useless without the name of the interface. */
        if (!IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) && !IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr) &&
            inet_ntop(AF_INET6, (void *) (uintptr_t) &in6->sin6_addr, text, sizeof(text)))
            add(ctx, text);
    }
}

/* IPv4 first: it is the one people can read out and type. */
void fh_net_local_addresses(void (*add)(void *ctx, const char *address), void *ctx) {
    static const int families[] = { AF_INET, AF_INET6 };
#ifdef _WIN32
    char name[256];
    struct addrinfo *list = NULL;
    if (!start_enet())
        return;
    if (gethostname(name, sizeof(name)) == 0 && getaddrinfo(name, NULL, NULL, &list) == 0) {
        for (int f = 0; f < 2; f++)
            for (const struct addrinfo *a = list; a; a = a->ai_next)
                if (a->ai_addr && a->ai_addr->sa_family == families[f] &&
                    (a->ai_socktype == SOCK_DGRAM || a->ai_socktype == 0))
                    add_address(a->ai_addr, add, ctx);
        freeaddrinfo(list);
    }
    stop_enet();
#else
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0)
        return;
    for (int f = 0; f < 2; f++)
        for (const struct ifaddrs *a = list; a; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == families[f] && (a->ifa_flags & IFF_UP))
                add_address(a->ifa_addr, add, ctx);
    freeifaddrs(list);
#endif
}

#endif /* !FH_NO_NET */
