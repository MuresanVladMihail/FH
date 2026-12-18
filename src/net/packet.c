/* packet.c -- bits in, bits out
 *
 * Bits fill each byte from the lowest one up, and a number is written from its
 * lowest bit up, so the format does not depend on the machine.
 *
 * Reading never fails: what is past the end reads as 0 and marks the packet as
 * bad. The bytes may come from anybody, and a script must be able to read them
 * all the way through and look at `bad` once, at the end.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "net.h"

struct fh_net_packet *fh_net_packet_new(void) {
    return calloc(1, sizeof(struct fh_net_packet));
}

void fh_net_packet_free(struct fh_net_packet *p) {
    if (!p)
        return;
    free(p->data);
    free(p);
}

void fh_net_packet_reset(struct fh_net_packet *p) {
    p->n_bits = 0;
    p->pos = 0;
    p->bad = false;
}

static bool reserve_bytes(struct fh_net_packet *p, size_t size) {
    if (size <= p->cap)
        return true;
    if (size > FH_NET_MAX_PACKET)
        return false;
    size_t cap = p->cap ? p->cap : 64;
    while (cap < size)
        cap *= 2;
    uint8_t *data = realloc(p->data, cap);
    if (!data)
        return false;
    p->data = data;
    p->cap = cap;
    return true;
}

bool fh_net_packet_set(struct fh_net_packet *p, const void *data, size_t size) {
    fh_net_packet_reset(p);
    if (!reserve_bytes(p, size))
        return false;
    if (size > 0)
        memcpy(p->data, data, size);
    p->n_bits = size * 8;
    return true;
}

bool fh_net_packet_write(struct fh_net_packet *p, uint32_t v, int bits) {
    if (!reserve_bytes(p, (p->n_bits + (size_t) bits + 7) / 8))
        return false;

    size_t at = p->n_bits;
    p->n_bits += (size_t) bits;
    while (bits > 0) {
        const int used = (int) (at & 7);
        const int n = bits < 8 - used ? bits : 8 - used;
        const uint8_t part = (uint8_t) ((v & ((1u << n) - 1)) << used);

        if (used == 0)
            p->data[at >> 3] = part; /* the byte may hold old contents */
        else
            p->data[at >> 3] = (uint8_t) (p->data[at >> 3] | part);
        v >>= n;
        at += (size_t) n;
        bits -= n;
    }
    return true;
}

static uint32_t read_at(const struct fh_net_packet *p, size_t at, int bits) {
    uint32_t v = 0;
    for (int got = 0; got < bits;) {
        const int used = (int) (at & 7);
        const int n = bits - got < 8 - used ? bits - got : 8 - used;
        const uint32_t part = ((uint32_t) p->data[at >> 3] >> used) & ((1u << n) - 1);

        v |= part << got;
        got += n;
        at += (size_t) n;
    }
    return v;
}

bool fh_net_packet_append(struct fh_net_packet *p, const struct fh_net_packet *from) {
    if (!reserve_bytes(p, (p->n_bits + from->n_bits + 7) / 8))
        return false;
    for (size_t at = 0; at < from->n_bits; at += 32) {
        const size_t left = from->n_bits - at;
        const int n = left < 32 ? (int) left : 32;
        fh_net_packet_write(p, read_at(from, at, n), n);
    }
    return true;
}

uint32_t fh_net_packet_read(struct fh_net_packet *p, int bits) {
    if (p->bad || p->n_bits - p->pos < (size_t) bits) {
        p->bad = true;
        return 0;
    }
    const uint32_t v = read_at(p, p->pos, bits);
    p->pos += (size_t) bits;
    return v;
}

size_t fh_net_packet_size(const struct fh_net_packet *p) {
    return (p->n_bits + 7) / 8;
}

uint32_t fh_net_quantize(double v, int bits, double steps, double min) {
    const double max = (double) (bits >= 32 ? UINT32_MAX : (1u << bits) - 1);
    const double q = floor((v - min) * steps + 0.5);

    if (!(q > 0)) /* and NaN */
        return 0;
    return q >= max ? (uint32_t) max : (uint32_t) q;
}

double fh_net_dequantize(uint32_t q, double steps, double min) {
    return (double) q / steps + min;
}
