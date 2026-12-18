/* history.c -- lists of things, sent as changes since an older snapshot
 *
 * Both sides remember the last FH_NET_HISTORY_LEN snapshots. The writer is told
 * which one the reader has (the base) and writes only what differs from it.
 * When the base is gone, everything is written; a lost packet therefore never
 * needs to be sent again.
 *
 * What a snapshot looks like in a packet:
 *
 *   5 bits      n - 1, the width of the next number
 *   n bits      length in bits of all that follows, so that a reader who does
 *               not have the base can step over it
 *   32 bits     tick
 *   2 bits      base: 0 none, 1 and 2: tick - base in 8 or 16 bits
 *   for each row of the base, in order of id:
 *     0         unchanged
 *     1 1       gone
 *     1 0       changed; for each field but the id:
 *                 0        the same
 *                 1 1 d    changed by d, in `small` bits (fields that have it)
 *                 1 0 v    the new value
 *   16 bits     number of new rows, then every field of each, in order of id
 *
 * Rows are sorted by id on both sides. That is why unchanged things cost one
 * bit and no id.
 */

#include <stdlib.h>
#include <string.h>

#include "net.h"

struct fh_net_schema *fh_net_schema_new(void) {
    struct fh_net_schema *schema = calloc(1, sizeof(struct fh_net_schema));
    if (schema)
        schema->refs = 1;
    return schema;
}

void fh_net_schema_unref(struct fh_net_schema *schema) {
    if (schema && --schema->refs == 0)
        free(schema);
}

struct fh_net_history *fh_net_history_new(struct fh_net_schema *schema) {
    struct fh_net_history *h = calloc(1, sizeof(struct fh_net_history));
    if (!h)
        return NULL;
    h->body = fh_net_packet_new();
    if (!h->body) {
        free(h);
        return NULL;
    }
    h->schema = schema;
    schema->refs++;
    h->newest = -1;
    h->need_whole = true;
    return h;
}

void fh_net_history_free(struct fh_net_history *h) {
    if (!h)
        return;
    for (int i = 0; i < FH_NET_HISTORY_LEN; i++)
        free(h->ring[i].rows);
    free(h->shown);
    fh_net_packet_free(h->body);
    fh_net_schema_unref(h->schema);
    free(h);
}

const struct fh_net_snapshot *fh_net_history_newest(const struct fh_net_history *h) {
    return h->newest < 0 ? NULL : &h->ring[h->newest];
}

static const struct fh_net_snapshot *find_tick(const struct fh_net_history *h, uint32_t tick) {
    if (tick == 0)
        return NULL;
    for (int i = 0; i < FH_NET_HISTORY_LEN; i++)
        if (h->ring[i].tick == tick)
            return &h->ring[i];
    return NULL;
}

/* The slot the next snapshot goes into, with room for `count` rows. It is the
 * oldest one, and stays empty until commit(). */
static struct fh_net_snapshot *next_slot(struct fh_net_history *h, uint64_t count) {
    struct fh_net_snapshot *s = &h->ring[(h->newest + 1) % FH_NET_HISTORY_LEN];
    const uint64_t need = count * (uint64_t) h->schema->n_fields;

    s->tick = 0;
    s->count = 0;
    if (need > s->cap) {
        if (need > UINT32_MAX / sizeof(uint32_t))
            return NULL;
        uint32_t *rows = realloc(s->rows, (size_t) need * sizeof(uint32_t));
        if (!rows)
            return NULL;
        s->rows = rows;
        s->cap = (uint32_t) need;
    }
    return s;
}

static void commit(struct fh_net_history *h, struct fh_net_snapshot *s, uint32_t tick) {
    s->tick = tick;
    h->newest = (int) (s - h->ring);
}

static int bit_width(uint32_t v) {
    int bits = 1;
    while (bits < 32 && (v >> bits) != 0)
        bits++;
    return bits;
}

static bool is_held(const uint32_t *hold, uint32_t n_hold, uint32_t id) {
    uint32_t lo = 0, hi = n_hold;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (hold[mid] < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n_hold && hold[lo] == id;
}

/* --- writing ------------------------------------------------------------- */

static bool write_changes(const struct fh_net_schema *schema, struct fh_net_packet *p,
                          const uint32_t *row, const uint32_t *old) {
    bool ok = fh_net_packet_write(p, 1, 1) && fh_net_packet_write(p, 0, 1);

    for (int f = 1; ok && f < schema->n_fields; f++) {
        const struct fh_net_field *field = &schema->fields[f];
        if (row[f] == old[f]) {
            ok = fh_net_packet_write(p, 0, 1);
            continue;
        }
        ok = fh_net_packet_write(p, 1, 1);
        if (ok && field->small) {
            const int64_t half = (int64_t) 1 << (field->small - 1);
            const int64_t d = (int64_t) row[f] - (int64_t) old[f];
            const bool fits = d >= -half && d < half;
            ok = fh_net_packet_write(p, fits, 1);
            if (ok && fits) {
                ok = fh_net_packet_write(p, (uint32_t) (d + half), field->small);
                continue;
            }
        }
        ok = ok && fh_net_packet_write(p, row[f], field->bits);
    }
    return ok;
}

static bool write_body(const struct fh_net_history *h, struct fh_net_packet *p,
                       const struct fh_net_snapshot *base, struct fh_net_snapshot *next,
                       const uint32_t *rows, uint32_t count, const uint32_t *hold, uint32_t n_hold) {
    const struct fh_net_schema *schema = h->schema;
    const size_t n = (size_t) schema->n_fields;
    const size_t row_size = n * sizeof(uint32_t);
    const uint32_t n_base = base ? base->count : 0;
    uint32_t n_new = 0;
    uint32_t i = 0, j = 0;

    /* First the rows of the base, while both lists are merged into `next`. */
    while (i < count || j < n_base) {
        const uint32_t *row = i < count ? rows + i * n : NULL;
        const uint32_t *old = j < n_base ? base->rows + j * n : NULL;
        const uint32_t *keep = NULL;

        if (old && (!row || old[0] < row[0])) { /* gone */
            j++;
            if (!fh_net_packet_write(p, 3, 2))
                return false;
        } else if (row && (!old || row[0] < old[0])) { /* new: written below */
            i++;
            if (!is_held(hold, n_hold, row[0])) {
                keep = row;
                n_new++;
            }
        } else {
            i++;
            j++;
            if (is_held(hold, n_hold, row[0]) || memcmp(row, old, row_size) == 0) {
                keep = old;
                if (!fh_net_packet_write(p, 0, 1))
                    return false;
            } else {
                keep = row;
                if (!write_changes(schema, p, row, old))
                    return false;
            }
        }
        if (keep) {
            memcpy(next->rows + next->count * n, keep, row_size);
            next->count++;
        }
    }

    if (!fh_net_packet_write(p, n_new, 16))
        return false;
    for (i = 0, j = 0; i < count && n_new > 0; i++) {
        const uint32_t *row = rows + i * n;
        while (j < n_base && base->rows[j * n] < row[0])
            j++;
        if ((j < n_base && base->rows[j * n] == row[0]) || is_held(hold, n_hold, row[0]))
            continue;
        for (int f = 0; f < schema->n_fields; f++)
            if (!fh_net_packet_write(p, row[f], schema->fields[f].bits))
                return false;
        n_new--;
    }
    return true;
}

enum fh_net_write_result fh_net_history_write(struct fh_net_history *h, struct fh_net_packet *p,
                                              const uint32_t *rows, uint32_t count, uint32_t tick,
                                              uint32_t base_tick, const uint32_t *hold, uint32_t n_hold) {
    const struct fh_net_snapshot *newest = fh_net_history_newest(h);
    if (tick == 0 || (newest && tick <= newest->tick))
        return FH_NET_WRITE_OLD_TICK;

    /* The slot first: it is the oldest snapshot, which can then no longer be
     * the base. At most `count` rows stay, so that is all the room we need. */
    struct fh_net_snapshot *next = next_slot(h, count);
    if (!next)
        return FH_NET_WRITE_NO_MEMORY;

    const struct fh_net_snapshot *base = find_tick(h, base_tick);
    if (base && tick - base->tick > UINT16_MAX)
        base = NULL;

    struct fh_net_packet *body = h->body;
    fh_net_packet_reset(body);
    bool ok = fh_net_packet_write(body, tick, 32);
    if (!base) {
        ok = ok && fh_net_packet_write(body, 0, 2);
    } else if (tick - base->tick <= UINT8_MAX) {
        ok = ok && fh_net_packet_write(body, 1, 2) && fh_net_packet_write(body, tick - base->tick, 8);
    } else {
        ok = ok && fh_net_packet_write(body, 2, 2) && fh_net_packet_write(body, tick - base->tick, 16);
    }
    ok = ok && write_body(h, body, base, next, rows, count, hold, n_hold);

    if (ok) {
        const size_t start = p->n_bits;
        const int width = bit_width((uint32_t) body->n_bits);
        ok = fh_net_packet_write(p, (uint32_t) width - 1, 5) &&
             fh_net_packet_write(p, (uint32_t) body->n_bits, width) &&
             fh_net_packet_append(p, body);
        if (!ok)
            p->n_bits = start;
    }
    if (!ok) {
        next->count = 0;
        return FH_NET_WRITE_FULL;
    }
    commit(h, next, tick);
    return FH_NET_WRITE_OK;
}

/* --- reading ------------------------------------------------------------- */

/* Every number below comes from the network. A read past the end gives 0 and
 * marks the packet, so loops are bounded by what we hold ourselves (the rows
 * of the base) or checked against the bits that are left. */

static bool read_changes(const struct fh_net_schema *schema, struct fh_net_packet *p,
                         uint32_t *row, const uint32_t *old) {
    row[0] = old[0];
    for (int f = 1; f < schema->n_fields; f++) {
        const struct fh_net_field *field = &schema->fields[f];
        if (!fh_net_packet_read(p, 1)) {
            row[f] = old[f];
        } else if (field->small && fh_net_packet_read(p, 1)) {
            const int64_t half = (int64_t) 1 << (field->small - 1);
            const int64_t v = (int64_t) old[f] + (int64_t) fh_net_packet_read(p, field->small) - half;
            if (v < 0 || v >= ((int64_t) 1 << field->bits))
                return false;
            row[f] = (uint32_t) v;
        } else {
            row[f] = fh_net_packet_read(p, field->bits);
        }
    }
    return !p->bad;
}

static int compare_rows(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b;
    return x < y ? -1 : x > y;
}

static bool read_body(const struct fh_net_history *h, struct fh_net_packet *p, size_t end,
                      const struct fh_net_snapshot *base, struct fh_net_snapshot *next) {
    const struct fh_net_schema *schema = h->schema;
    const size_t n = (size_t) schema->n_fields;
    const uint32_t n_base = base ? base->count : 0;
    size_t row_bits = 0;

    for (int f = 0; f < schema->n_fields; f++)
        row_bits += (size_t) schema->fields[f].bits;

    for (uint32_t j = 0; j < n_base; j++) {
        const uint32_t *old = base->rows + j * n;
        uint32_t *row = next->rows + next->count * n;

        if (!fh_net_packet_read(p, 1)) {
            memcpy(row, old, n * sizeof(uint32_t));
        } else if (fh_net_packet_read(p, 1)) {
            continue;
        } else if (!read_changes(schema, p, row, old)) {
            return false;
        }
        next->count++;
    }

    const uint32_t n_new = fh_net_packet_read(p, 16);
    if (p->bad || p->pos > end || n_new * row_bits != end - p->pos)
        return false;

    const uint32_t kept = next->count;
    if ((uint64_t) (kept + n_new) * n > next->cap) {
        uint32_t *rows = realloc(next->rows, (size_t) (kept + n_new) * n * sizeof(uint32_t));
        if (!rows)
            return false;
        next->rows = rows;
        next->cap = (uint32_t) ((kept + n_new) * n);
    }
    for (uint32_t i = 0; i < n_new; i++) {
        uint32_t *row = next->rows + next->count * n;
        for (int f = 0; f < schema->n_fields; f++)
            row[f] = fh_net_packet_read(p, schema->fields[f].bits);
        next->count++;
    }

    /* Back into one sorted list; an id that is there twice means nonsense. */
    if (kept > 0 && n_new > 0)
        qsort(next->rows, next->count, n * sizeof(uint32_t), compare_rows);
    for (uint32_t i = 1; i < next->count; i++)
        if (next->rows[i * n] <= next->rows[(i - 1) * n])
            return false;
    return !p->bad;
}

static bool read_snapshot(struct fh_net_history *h, struct fh_net_packet *p, size_t end) {
    const uint32_t tick = fh_net_packet_read(p, 32);
    const uint32_t kind = fh_net_packet_read(p, 2);
    const uint32_t back = kind == 1 ? fh_net_packet_read(p, 8) : kind == 2 ? fh_net_packet_read(p, 16) : 0;
    const struct fh_net_snapshot *newest = fh_net_history_newest(h);

    if (p->bad || tick == 0 || kind == 3 || (kind != 0 && (back == 0 || back >= tick)))
        return false;

    if (newest && tick <= newest->tick) {
        if (kind != 0)
            return false;
        /* A complete snapshot from before: the sender started over. */
        for (int i = 0; i < FH_NET_HISTORY_LEN; i++)
            h->ring[i].tick = 0;
        h->newest = -1;
    }

    const struct fh_net_snapshot *base = find_tick(h, tick - back);
    if (kind != 0 && !base)
        return false;

    /* next_slot() empties the oldest snapshot. Were that the base, its rows
     * would be read and written in the same place: the writer remembers no
     * more than we do, so it cannot have meant it. */
    if (base && base == &h->ring[(h->newest + 1) % FH_NET_HISTORY_LEN])
        return false;

    struct fh_net_snapshot *next = next_slot(h, base ? base->count : 0);
    if (!next)
        return false;
    if (!read_body(h, p, end, kind != 0 ? base : NULL, next)) {
        next->count = 0;
        return false;
    }
    commit(h, next, tick);
    return true;
}

bool fh_net_history_read(struct fh_net_history *h, struct fh_net_packet *p) {
    const int width = (int) fh_net_packet_read(p, 5) + 1;
    const size_t length = fh_net_packet_read(p, width);

    if (p->bad || length > p->n_bits - p->pos) {
        p->bad = true;
        h->need_whole = true;
        return false;
    }

    const size_t end = p->pos + length;
    const bool ok = read_snapshot(h, p, end);

    /* Reading inside a snapshot can run into the end of the packet. That is the
     * snapshot's problem: what follows it starts at `end` in any case. */
    p->bad = false;
    p->pos = end;
    h->need_whole = !ok;
    return ok;
}
