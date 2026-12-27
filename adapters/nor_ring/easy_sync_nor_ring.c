/* Journal on SPI NOR flash. Layout and rules: Easy_Sync_SPEC_v0.4 section 5.3,
 * reasons: docs/design_s4.md. */
#include "easy_sync_nor_ring.h"
#include <string.h>

typedef easy_sync_nor_ring_t ring_t;

#define BLOCK     EASY_SYNC_NOR_BLOCK_BYTES        /* header and meta record; the smallest slot */
#define COMMIT    0xA5C35A3Cu
#define ERASED    0x45524153u
#define NO_SECTOR 0xFFFFu
#define TRIES     3u               /* before a sector or a slot is given up */
#define REREADS   16u              /* of a mark that may be unstable */
#define META_CREATING 1u
#define META_ACTIVE   2u
#define BLANK 1u                   /* fetch: in place of a CRC; 0 is a dead block */
/* Internal: the one erase allowed in this call is used up. */
#define LATER 100

enum { RECORD, HEADER, META };                     /* kinds of blocks */
enum { VALID, STABLE, VARIES, FAILED };            /* fetch */
enum { SEEN_BODY = 1, SEEN_COMMIT = 2 };
enum { S_READY, S_FREE, S_DATA, S_UNKNOWN, S_FAILED };    /* sectors */
enum { A_VERSION = 1, A_FOREIGN = 2, A_GEOMETRY = 4, A_MIXED = 8 };

typedef struct {
    uint64_t first, lost_through, lost_count;
    uint8_t kind, alien;
    uint8_t derived;               /* the header is damaged, first is from a record */
} sector_t;

/* ---- bytes ------------------------------------------------------------------ */
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }
static void put(uint8_t *p, uint64_t v, unsigned bytes)
{
    for (; bytes; --bytes, v >>= 8) *p++ = (uint8_t)v;
}
static int all(const uint8_t *p, uint8_t v, uint32_t n)
{
    while (n && *p == v) { ++p; --n; }
    return !n;
}
/* A block of n bytes ends with its CRC and its commit. The device and the journal id
 * lie in the 16 bytes before a record and are part of its CRC. */
static uint32_t crc_of(const uint8_t *b, int kind, uint32_t n)
{
    return kind == RECORD ? easy_sync_crc32(b - 16, 16u + n - 8u)
         : kind == HEADER ? easy_sync_crc32(b + 4, n - 12u) : easy_sync_crc32(b, n - 8u);
}
static int body_ok(const uint8_t *b, int kind, uint32_t n) { return get32(b + n - 8u) == crc_of(b, kind, n); }
static int committed(const uint8_t *b, uint32_t n) { return get32(b + n - 4u) == COMMIT; }
static void seal(uint8_t *b, int kind, uint32_t n)
{
    put(b + n - 8u, crc_of(b, kind, n), 4);
    put(b + n - 4u, COMMIT, 4);
}
/* The smallest power of two that holds seq, record, CRC and commit. */
static uint32_t slot_bytes(uint32_t record_bytes)
{
    uint32_t n = BLOCK;
    while (n < record_bytes + 16u) n *= 2u;
    return n;
}

/* Only killing a slot clears bits that a commit leaves at 1. With all of them at 0
 * the slot can never become valid, whatever the other bits do. */
static int is_dead(const uint8_t *b, uint32_t n) { return !(get32(b + n - 4u) & COMMIT); }

/* ---- flash ------------------------------------------------------------------ */
static uint8_t *block(ring_t *r) { return r->block + 16; }
static uint32_t size(const ring_t *r, int kind) { return kind == RECORD ? r->slot : BLOCK; }
static uint32_t slots(const ring_t *r) { return r->cfg.sector_bytes / r->slot; }       /* log, with the header */
static uint32_t marks(const ring_t *r) { return r->cfg.sector_bytes / BLOCK; }         /* meta */
static uint32_t base(const ring_t *r, uint32_t sector) { return sector * r->cfg.sector_bytes; }
static uint32_t slot_addr(const ring_t *r, uint32_t index, uint32_t slot)
{
    return base(r, r->cfg.log_first + index) + slot * r->slot;
}
static int in_log(const ring_t *r, uint32_t addr)
{
    return addr >= base(r, r->cfg.log_first) && addr < base(r, (uint32_t)r->cfg.log_first + r->cfg.log_sectors);
}
static void set_fault(ring_t *r, uint32_t addr)
{
    addr -= addr % size(r, in_log(r, addr) ? RECORD : META);
    if (!r->fault || r->fault_addr != addr) { r->fault_addr = addr; r->fault_tries = 0; }
    r->fault = 1;
}
static int raw_read(ring_t *r, uint32_t addr, uint8_t *out, uint32_t bytes)
{
    unsigned i;
    for (i = 0; i < TRIES; ++i)
        if (r->cfg.flash->read(r->cfg.flash_ctx, addr, out, bytes) == EASY_SYNC_NOR_OK) return 1;
    set_fault(r, addr);
    return 0;
}
/* Success is always judged by reading back. */
static void program(ring_t *r, uint32_t addr, const uint8_t *in, uint32_t bytes)
{
    (void)r->cfg.flash->program(r->cfg.flash_ctx, addr, in, bytes);
}
static void program_commit(ring_t *r, uint32_t addr, int kind, uint32_t value)
{
    uint8_t b[4];
    put(b, value, 4);
    program(r, addr + size(r, kind) - 4u, b, 4);
}
/* Reads one block until it is valid, or the same three times in a row. One valid
 * reading is enough: a CRC does not match by accident. Blank blocks are most of a new
 * journal. They are read as often as any other, only their CRC is not calculated. */
static int fetch(ring_t *r, uint32_t addr, int kind)
{
    uint8_t *b = block(r);
    uint32_t now, last = 0, n = size(r, kind);
    unsigned i, same = 0, failed = 0;
    r->seen = 0;
    r->seen_seq = 0;
    for (i = 0; i < 8; ++i) {
        int body, commit;
        if (r->cfg.flash->read(r->cfg.flash_ctx, addr, b, n) != EASY_SYNC_NOR_OK) {
            if (++failed < TRIES) continue;
            set_fault(r, addr);
            return FAILED;
        }
        if (all(b, 0xFF, n)) now = BLANK;
        else {
            body = body_ok(b, kind, n);
            commit = committed(b, n);
            if (body && commit) return VALID;
            if (body) { r->seen |= SEEN_BODY; r->seen_seq = get64(b); }
            if (commit) r->seen |= SEEN_COMMIT;
            now = is_dead(b, n) ? 0 : easy_sync_crc32(b, n);  /* the rest may be unstable for ever */
        }
        same = same && now == last ? same + 1u : 1u;
        last = now;
        if (same == 3) return STABLE;
    }
    return VARIES;
}
/* After a mark was programmed again: 1 valid every time, 0 not, -1 no answer. */
static int settled(ring_t *r, uint32_t addr, int kind)
{
    uint8_t *b = block(r);
    uint32_t n = size(r, kind);
    unsigned i, noise = 0;
    for (i = 0; i < REREADS; ++i) {
        if (!raw_read(r, addr, b, n)) return -1;
        if (!committed(b, n)) return 0;
        /* The body was stable before the commit was begun: once or twice is noise. */
        if (!body_ok(b, kind, n) && ++noise >= TRIES) return 0;
    }
    return 1;
}
/* 1 done, 0 the bits do not settle, -1 no answer. */
static int kill_slot(ring_t *r, uint32_t addr, int kind)
{
    uint8_t b[4];
    unsigned i;
    program_commit(r, addr, kind, 0);
    for (i = 0; i < REREADS; ++i) {
        if (!raw_read(r, addr + size(r, kind) - 4u, b, 4)) return -1;
        if (get32(b) & COMMIT) return 0;
    }
    return 1;
}
/* A record that did not read valid, but whose number may have been seen. The body is
 * written again as it read when its CRC was right, so that every later opening sees
 * the number too. 1: the commit can follow as for every last record, which finishes
 * an append that was cut. A torn commit never clears bits that belong at 1. If one is
 * at 0 the slot is damaged, 0: the number stays. If more are, its removal had begun
 * and shall be finished, 2. -1 no answer. */
static int revive(ring_t *r, uint32_t addr)
{
    uint8_t *b = block(r);
    uint32_t ones = 0, missing;
    unsigned i;
    int done = 0;
    for (i = 0; i < REREADS; ++i) {
        if (!raw_read(r, addr, b, r->slot)) return -1;
        ones |= get32(b + r->slot - 4u);
        if (done || !body_ok(b, RECORD, r->slot)) continue;
        program(r, addr, b, r->slot - 4u);
        done = 1;
    }
    missing = ~ones & COMMIT;
    if (!done || (missing & (missing - 1u))) return 2;
    return !missing;
}
/* Something known to be good still reads well, so a failure elsewhere is not
 * the bus or the supply. */
static int bus_ok(ring_t *r)
{
    uint8_t a[BLOCK];
    if (r->meta_addr && fetch(r, r->meta_addr, META) == VALID) return 1;
    if (r->has_tail && fetch(r, slot_addr(r, r->tail, 0), HEADER) == VALID) return 1;
    if (!r->meta_addr && !r->has_tail)
        return raw_read(r, base(r, r->cfg.log_first), a, BLOCK) &&
               raw_read(r, base(r, r->cfg.log_first), block(r), BLOCK) && !memcmp(a, block(r), BLOCK);
    set_fault(r, r->meta_addr ? r->meta_addr : slot_addr(r, r->tail, 0));
    return 0;
}

/* ---- slots that cannot be trusted --------------------------------------------- */
static int is_odd(const ring_t *r, uint32_t addr)
{
    unsigned i;
    for (i = 0; i < 4; ++i) if (r->odd[i] == addr) return 1;
    return 0;
}
static void add_odd(ring_t *r, uint32_t addr)
{
    if (is_odd(r, addr)) return;
    r->odd[r->odd_at] = addr;
    r->odd_at = (uint8_t)((r->odd_at + 1u) % 4u);
}
/* Tries again where the last hardware error was. If only that slot keeps
 * changing, it is the slot and not the hardware. */
static void probe(ring_t *r)
{
    int f;
    if (!r->fault) return;
    f = fetch(r, r->fault_addr, in_log(r, r->fault_addr) ? RECORD : META);
    if (f == VALID || f == STABLE) r->fault = 0;
    else if (f == VARIES && ++r->fault_tries >= TRIES) {
        uint32_t addr = r->fault_addr;
        r->fault_tries = 0;
        if (bus_ok(r)) { add_odd(r, addr); r->fault = 0; }
    }
}

/* ---- the ring of sectors -------------------------------------------------------- */
static int is_bad(const ring_t *r, uint32_t sector)
{
    unsigned i;
    for (i = 0; i < EASY_SYNC_NOR_BAD_MAX; ++i) if (r->bad[i] == sector) return 1;
    return 0;
}
static uint32_t count_bad(const ring_t *r, uint32_t first, uint32_t n)
{
    uint32_t i, found = 0;
    for (i = 0; i < EASY_SYNC_NOR_BAD_MAX; ++i)
        if (r->bad[i] != NO_SECTOR && r->bad[i] >= first && r->bad[i] < first + n) ++found;
    return found;
}
static uint16_t step(const ring_t *r, uint32_t i, int back)
{
    uint32_t n = r->cfg.log_sectors, k;
    for (k = 0; k < n; ++k) {
        i = back ? (i ? i - 1u : n - 1u) : (i + 1u < n ? i + 1u : 0u);
        if (!is_bad(r, r->cfg.log_first + i)) break;
    }
    return (uint16_t)i;
}
/* Sectors from i forward to the tail. */
static uint32_t distance(const ring_t *r, uint32_t i)
{
    uint32_t n = r->cfg.log_sectors;
    return (r->tail + n - i) % n;
}
/* The sector the ring moves into next. */
static uint16_t candidate(const ring_t *r)
{
    return r->has_tail || is_bad(r, (uint32_t)r->cfg.log_first + r->tail) ? step(r, r->tail, 0) : r->tail;
}

static uint8_t alien(const ring_t *r, const uint8_t *b, unsigned log_at, unsigned ids_at)
{
    if (b[4] != EASY_SYNC_NOR_FORMAT) return A_VERSION;
    if (get64(b + ids_at) != r->cfg.device_id) return A_FOREIGN;
    if ((uint32_t)1 << (b[5] & 31u) != r->cfg.sector_bytes || b[6] != r->cfg.record_bytes ||
        get16(b + log_at) != r->cfg.log_first || get16(b + log_at + 2) != r->cfg.log_sectors)
        return A_GEOMETRY;
    return r->journal_id && get64(b + ids_at + 8) != r->journal_id ? A_MIXED : 0;
}
static void look(ring_t *r, uint32_t index, sector_t *s)
{
    uint8_t *b = block(r);
    int f = fetch(r, slot_addr(r, index, 0), HEADER), other = 0, dead = 0;
    uint32_t i;
    memset(s, 0, sizeof *s);
    s->kind = S_FAILED;
    if (f == FAILED) return;
    if (f == VALID) {
        s->kind = S_DATA;
        s->alien = alien(r, b, 40, 8);
        s->first = get64(b + 24);
        s->lost_through = get64(b + 32);
        s->lost_count = get64(b + 44);
        return;
    }
    s->kind = S_FREE;
    if (f == STABLE) {
        if (all(b, 0xFF, BLOCK)) return;
        dead = is_dead(b, BLOCK);                         /* given up, or a removal was cut and it went on */
        if (get32(b) == ERASED && all(b + 4, 0xFF, BLOCK - 4u)) { s->kind = S_READY; return; }
    }
    /* Damaged header: the records know which journal they belong to. */
    s->derived = 1;
    for (i = 1; i < slots(r); ++i) {
        f = fetch(r, slot_addr(r, index, i), RECORD);
        if (f == FAILED) { s->kind = S_FAILED; return; }
        if (f == VALID) {
            s->kind = S_DATA;
            s->first = get64(b);
            s->lost_through = r->lost_through;
            s->lost_count = r->lost_count;
            return;
        }
        if (f == VARIES || !all(b, 0xFF, r->slot)) other = 1;
    }
    if (other && !dead) s->kind = S_UNKNOWN;
}
/* Next sector with data after i, up to the tail; NO_SECTOR when the flash did
 * not answer or there is none. */
static uint16_t next_data(ring_t *r, uint32_t i, int back, sector_t *s)
{
    uint32_t k;
    for (k = 1; k < r->cfg.log_sectors; ++k) {
        i = step(r, i, back);
        look(r, i, s);
        if (s->kind == S_DATA) return (uint16_t)i;
        if (s->kind == S_FAILED) break;
    }
    return NO_SECTOR;
}
/* Last sector whose first_seq is <= seq, between the oldest and the tail. */
static uint16_t locate(ring_t *r, uint64_t seq, uint64_t *first)
{
    uint32_t n = r->cfg.log_sectors, a = 1, z, mid, m;
    uint16_t found = r->oldest;
    sector_t s;
    *first = r->tail_first;
    if (seq >= r->tail_first) return r->tail;
    *first = r->oldest_first;
    z = distance(r, r->oldest);            /* the tail is excluded */
    while (a < z) {
        mid = a + (z - a) / 2u;
        for (m = mid;; --m) {
            uint32_t i = (r->oldest + m) % n;
            s.kind = S_FREE;
            if (!is_bad(r, r->cfg.log_first + i)) look(r, i, &s);
            if (s.kind == S_FAILED) return NO_SECTOR;
            if (s.kind == S_DATA || m == a) break;
        }
        if (s.kind != S_DATA) a = mid + 1u;
        else if (s.first <= seq) { found = (uint16_t)((r->oldest + m) % n); *first = s.first; a = mid + 1u; }
        else z = m;
    }
    return found;
}

/* ---- counters -------------------------------------------------------------------- */
static uint32_t clip(uint64_t v) { return v > UINT32_MAX - 1u ? UINT32_MAX - 1u : (uint32_t)v; }
static uint32_t slots_left(const ring_t *r)
{
    /* Behind a loss the next record opens a new sector. */
    if (!r->has_tail || r->newest > r->top || r->tail_slot >= slots(r)) return 0;
    return slots(r) - r->tail_slot - r->slot_suspect;
}
static void count_free(ring_t *r)
{
    uint32_t n = r->cfg.log_sectors, free_sectors = n - count_bad(r, r->cfg.log_first, n), i, d;
    if (r->has_tail) {
        d = distance(r, r->keep);
        free_sectors -= d + 1u;
        for (i = 0; i < EASY_SYNC_NOR_BAD_MAX; ++i)
            if (r->bad[i] >= r->cfg.log_first && r->bad[i] < r->cfg.log_first + n &&
                distance(r, (uint32_t)r->bad[i] - r->cfg.log_first) < d) ++free_sectors;
    }
    r->free_records = r->blocked ? 0 : slots_left(r) + free_sectors * (slots(r) - 1u);
}
/* After the ACK, the oldest or the last sector has changed. `keep` is the oldest
 * sector that may not be reclaimed. Without an answer the old values stay, they
 * are on the safe side. */
static void recount(ring_t *r)
{
    uint64_t from = r->acked, count, first;
    uint16_t at;
    sector_t s, n;
    r->blocked = 0;
    if (r->has_tail) {
        at = r->acked >= r->top ? r->tail : locate(r, r->acked + 1u, &first);
        if (at == NO_SECTOR) return;
        count = r->lost_count;
        if (from < r->oldest_first - 1u) from = r->oldest_first - 1u;     /* what is gone does not count */
        if (at != r->tail) {
            look(r, at, &s);
            if (s.kind != S_DATA || next_data(r, at, 0, &n) == NO_SECTOR) return;
            count = s.lost_count;
            /* The lost numbers lie just before n.first. */
            if (from + 1u >= n.first - (n.lost_count - s.lost_count)) {
                from = n.first - 1u;
                count = n.lost_count;
            }
        } else if (from < r->tail_first - 1u) from = r->tail_first - 1u;
        r->unacked = r->top > from ? clip(r->top - from - (r->lost_count - count)) : 0;
        r->keep = distance(r, at) > distance(r, r->last_sector) ? at : r->last_sector;
        look(r, r->oldest, &s);
        r->oldest_lost = s.kind == S_DATA ? s.lost_count : r->lost_count;
    }
    count_free(r);
}

/* ---- preparing a sector ------------------------------------------------------------ */
static int write_meta(ring_t *r, uint64_t acked);

/* What was wrong in there does not matter any more. */
static void forget(ring_t *r, uint32_t sector)
{
    unsigned i;
    for (i = 0; i < 4; ++i)
        if (r->odd[i] != UINT32_MAX && r->odd[i] / r->cfg.sector_bytes == sector) r->odd[i] = UINT32_MAX;
    if (r->ghost == sector) r->ghost = NO_SECTOR;
    if (r->fault && r->fault_addr / r->cfg.sector_bytes == sector) r->fault = 0;
}
/* Something went wrong with this sector, once more. Always an error. */
static int sector_failed(ring_t *r, uint32_t sector)
{
    uint32_t first = r->cfg.log_first, n = r->cfg.log_sectors;
    int is_log = sector >= first && sector < first + n;
    unsigned i;
    if (!bus_ok(r)) return EASY_SYNC_STORE_IO;
    if (r->try_sector != sector) { r->try_sector = (uint16_t)sector; r->tries = 0; }
    if (++r->tries < TRIES) return EASY_SYNC_STORE_IO;
    r->tries = TRIES - 1u;                         /* once more is enough next time */
    for (i = 0; i < EASY_SYNC_NOR_BAD_MAX && r->bad[i] != NO_SECTOR;) ++i;
    r->chip_fault = 1;
    if (i == EASY_SYNC_NOR_BAD_MAX || r->condemned >= 2) return EASY_SYNC_STORE_IO;
    if (is_log) {
        uint32_t at = sector - first;
        if (n - count_bad(r, first, n) <= 4u) return EASY_SYNC_STORE_IO;
        if (is_bad(r, first + (at + n - 1u) % n) && is_bad(r, first + (at + n - 2u) % n)) return EASY_SYNC_STORE_IO;
    } else if (r->creating || r->cfg.meta_sectors - count_bad(r, r->cfg.meta_first, r->cfg.meta_sectors) <= 2u)
        return EASY_SYNC_STORE_IO;
    r->chip_fault = 0;
    r->bad[i] = (uint16_t)sector;
    forget(r, sector);
    r->tries = 0;
    r->meta_next = 0;
    r->ready = 0;                                  /* counted without this one */
    ++r->condemned;
    r->list_dirty = 1;                             /* saved before the ring passes it */
    (void)write_meta(r, r->acked);
    recount(r);
    return EASY_SYNC_STORE_IO;
}
/* 0 blank, 1 blank with the ERASED mark, 2 anything else, -1 no answer. */
static int blankness(ring_t *r, uint32_t sector)
{
    uint8_t b[BLOCK];
    uint32_t i;
    int marked = 0;
    for (i = 0; i < marks(r); ++i) {
        if (!raw_read(r, base(r, sector) + i * BLOCK, b, BLOCK)) return -1;
        if (!i && get32(b) == ERASED) { marked = 1; memset(b, 0xFF, 4); }
        if (!all(b, 0xFF, BLOCK)) return 2;
    }
    return marked;
}
/* Header to 0, erase, look, mark. The one place that erases. */
static int prepare(ring_t *r, uint32_t sector)
{
    uint8_t b[BLOCK];
    uint32_t at = base(r, sector);
    unsigned i;
    if (!r->budget) return LATER;
    if (!raw_read(r, at, b, BLOCK)) return EASY_SYNC_STORE_IO;
    if (!all(b, 0xFF, BLOCK)) {
        memset(b, 0, BLOCK);
        program(r, at, b, BLOCK);
        /* Only a header that is as good as before stops the erase. Unstable bits do
         * not: nothing but an erase can cure them. */
        for (i = 0; i < TRIES; ++i) {
            if (!raw_read(r, at, b, BLOCK)) return EASY_SYNC_STORE_IO;
            if (!committed(b, BLOCK) || !body_ok(b, HEADER, BLOCK)) break;
        }
        /* The third time it is erased all the same: every record in it is ACKed, and
         * if the erase fails too the sector is condemned below. */
        if (i == TRIES && !(r->try_sector == sector && r->tries >= TRIES - 1u)) return sector_failed(r, sector);
    }
    r->budget = 0;
    (void)r->cfg.flash->erase(r->cfg.flash_ctx, at);
    if (blankness(r, sector) != 0) return sector_failed(r, sector);
    put(b, ERASED, 4);
    program(r, at, b, 4);
    if (!raw_read(r, at, b, 4)) return EASY_SYNC_STORE_IO;
    if (get32(b) != ERASED) return sector_failed(r, sector);
    forget(r, sector);
    r->tries = r->condemned = r->chip_fault = 0;
    r->try_sector = NO_SECTOR;
    return EASY_SYNC_STORE_OK;
}

/* ---- meta --------------------------------------------------------------------------- */
/* The meta sector to write after the current one, never the one that holds the
 * record in force. */
static uint32_t next_meta(const ring_t *r)
{
    uint32_t n = r->cfg.meta_sectors, i, s;
    for (i = 1; i <= n; ++i) {
        s = r->cfg.meta_first + (r->meta_sector + i) % n;
        if (!is_bad(r, s) && !(r->meta_addr && r->meta_addr / r->cfg.sector_bytes == s)) return s;
    }
    return NO_SECTOR;
}
/* Ready is only a sector erased since power up, as in the log. */
enum { NEXT_DIRTY, NEXT_READY };
static int ready_meta(ring_t *r, uint32_t sector)
{
    uint32_t i;
    int e;
    if (r->meta_next == NEXT_READY) return EASY_SYNC_STORE_OK;
    if (!r->budget) return LATER;
    /* A newer record that did not read valid could do so after a torn erase, in cells
     * that keep nothing. Also one that reads dead: its removal may have been cut. */
    for (i = 1; i < marks(r); ++i) {
        uint32_t addr = base(r, sector) + i * BLOCK;
        e = fetch(r, addr, META);
        if (e == FAILED) return EASY_SYNC_STORE_IO;
        if (e != VALID && (r->seen & SEEN_BODY) && kill_slot(r, addr, META) < 0) return EASY_SYNC_STORE_IO;
    }
    e = prepare(r, sector);
    if (e == EASY_SYNC_STORE_OK) r->meta_next = NEXT_READY;
    return e;
}
/* Appends a complete record. The one in force stays until this one is read back. */
static int write_meta(ring_t *r, uint64_t acked)
{
    uint8_t *b = block(r);
    uint32_t addr, sector, crc;
    unsigned i;
    int e;
    addr = base(r, (uint32_t)r->cfg.meta_first + r->meta_sector) + r->meta_slot * BLOCK;
    if (r->meta_torn && kill_slot(r, addr - BLOCK, META) < 0) return EASY_SYNC_STORE_IO;
    r->meta_torn = 0;
    if (r->meta_suspect && r->meta_slot < marks(r)) {
        if (kill_slot(r, addr, META) < 0) return EASY_SYNC_STORE_IO;
        ++r->meta_slot;
    }
    r->meta_suspect = 0;
    if (r->meta_slot >= marks(r)) {
        sector = next_meta(r);
        if (sector == NO_SECTOR) { r->ack_failed = 1; return EASY_SYNC_STORE_IO; }
        e = ready_meta(r, sector);
        if (e != EASY_SYNC_STORE_OK) return e;
        r->meta_sector = (uint16_t)(sector - r->cfg.meta_first);
        r->meta_slot = 1;
        r->meta_next = NEXT_DIRTY;
    }
    if (r->generation == UINT32_MAX) { r->ack_failed = 1; return EASY_SYNC_STORE_IO; }     /* a chip wears out long before */
    addr = base(r, (uint32_t)r->cfg.meta_first + r->meta_sector) + r->meta_slot * BLOCK;
    ++r->meta_slot;
    ++r->generation;                               /* a new one for every attempt */
    memset(b, 0, BLOCK);
    put(b, r->generation, 4);
    b[4] = EASY_SYNC_NOR_FORMAT;
    while ((uint32_t)1 << b[5] != r->cfg.sector_bytes) ++b[5];
    b[6] = r->cfg.record_bytes;
    b[7] = r->creating ? META_CREATING : META_ACTIVE;
    put(b + 8, r->cfg.device_id, 8);
    put(b + 16, r->journal_id, 8);
    put(b + 24, acked, 8);
    put(b + 32, r->cfg.log_first, 2);
    put(b + 34, r->cfg.log_sectors, 2);
    for (i = 0; i < EASY_SYNC_NOR_BAD_MAX; ++i) put(b + 36 + 2 * i, r->bad[i], 2);
    seal(b, META, BLOCK);
    crc = get32(b + 56);
    program(r, addr, b, 60);
    e = raw_read(r, addr, b, BLOCK);
    if (e && body_ok(b, META, BLOCK) && get32(b + 56) == crc) {
        program_commit(r, addr, META, COMMIT);
        if (fetch(r, addr, META) == VALID && get32(b + 56) == crc) {
            r->meta_addr = addr;
            r->meta_dirty = r->list_dirty = r->ack_failed = 0;
            return EASY_SYNC_STORE_OK;
        }
    }
    r->ack_failed = 1;
    return EASY_SYNC_STORE_IO;
}

/* ---- log sectors ---------------------------------------------------------------------- */
/* Makes sector i ready for use. FULL when its records are still needed. */
/* k: how many sectors behind the tail. Only what was erased since power up is
 * trusted: after several cuts any blank cell may be a torn one. */
static int ready_log(ring_t *r, uint16_t i, uint32_t k)
{
    sector_t s, n;
    uint16_t next;
    int e;
    if (r->list_dirty && (e = write_meta(r, r->acked)) != EASY_SYNC_STORE_OK) return e;
    look(r, i, &s);
    if (s.kind == S_FAILED) return EASY_SYNC_STORE_IO;
    if (s.kind == S_READY && k < r->ready) return EASY_SYNC_STORE_OK;
    if (r->has_tail && (s.kind == S_DATA || s.kind == S_UNKNOWN)) {
        if (i == r->tail || i == r->last_sector) return EASY_SYNC_STORE_FULL;
        next = next_data(r, i, 0, &n);
        if (next == NO_SECTOR) return EASY_SYNC_STORE_IO;
        if (n.first - 1u > r->acked) return EASY_SYNC_STORE_FULL;
        /* The ACK that allows this must itself be safe. */
        if (r->meta_dirty && (e = write_meta(r, r->acked)) != EASY_SYNC_STORE_OK) return e;
        if (!r->budget) return LATER;
        if (i == r->oldest) { r->oldest = next; r->oldest_first = n.first; r->oldest_lost = n.lost_count; }
    }
    e = prepare(r, (uint32_t)r->cfg.log_first + i);
    if (e == EASY_SYNC_STORE_OK) r->ready = (uint16_t)(k + 1u);
    return e;
}
static int zero_header(ring_t *r, uint16_t i)
{
    uint8_t *b = block(r);
    memset(b, 0, BLOCK);
    program(r, slot_addr(r, i, 0), b, BLOCK);
    return raw_read(r, slot_addr(r, i, 0), b, BLOCK) && is_dead(b, BLOCK);
}
static int step_back(ring_t *r);
/* The ring moves on; the next record gets newest + 1. */
static int open_sector(ring_t *r)
{
    uint8_t *b = block(r);
    uint16_t i = candidate(r);
    uint64_t lost_through = r->lost_through, lost_count = r->lost_count;
    uint32_t at = slot_addr(r, i, 0), crc;
    int e;
    /* All slots of the tail are dead. Two sectors must not begin with the same
     * number, so it goes back and is used again. */
    if (r->has_tail && r->newest == r->top && r->top == r->tail_first - 1u) {
        uint32_t sector = (uint32_t)r->cfg.log_first + r->tail;
        int erased = !zero_header(r, r->tail);
        if (erased) {                              /* only an erase can help */
            e = prepare(r, sector);
            if (is_bad(r, sector)) (void)step_back(r);
            if (e != EASY_SYNC_STORE_OK) return e;
        }
        if (!step_back(r)) return EASY_SYNC_STORE_IO;
        r->ready = erased ? 1 : 0;
        i = candidate(r);
        at = slot_addr(r, i, 0);
    }
    e = ready_log(r, i, 0);
    if (e != EASY_SYNC_STORE_OK) return e;
    if (r->newest > r->top) { lost_through = r->newest; lost_count += r->newest - r->top; }
    memset(b, 0, BLOCK);
    put(b, ERASED, 4);
    b[4] = EASY_SYNC_NOR_FORMAT;
    while ((uint32_t)1 << b[5] != r->cfg.sector_bytes) ++b[5];
    b[6] = r->cfg.record_bytes;
    put(b + 8, r->cfg.device_id, 8);
    put(b + 16, r->journal_id, 8);
    put(b + 24, r->newest + 1u, 8);
    put(b + 32, lost_through, 8);
    put(b + 40, r->cfg.log_first, 2);
    put(b + 42, r->cfg.log_sectors, 2);
    put(b + 44, lost_count, 8);
    seal(b, HEADER, BLOCK);
    crc = get32(b + 56);
    program(r, at, b, 60);                         /* with the ERASED mark, which is no use afterwards */
    if (raw_read(r, at, b, BLOCK) && body_ok(b, HEADER, BLOCK) && get32(b + 56) == crc) {
        program_commit(r, at, HEADER, COMMIT);
        if (fetch(r, at, HEADER) == VALID) {
            if (!r->has_tail) { r->oldest = i; r->oldest_first = r->newest + 1u; r->oldest_lost = lost_count; r->last_sector = r->keep = i; }
            r->has_tail = 1;
            r->tail = i;
            r->tail_first = r->newest + 1u;
            r->tail_slot = 1;
            r->slot_suspect = 0;
            --r->ready;
            r->slot_fails = 0;
            r->lost_through = lost_through;
            r->lost_count = lost_count;
            r->top = r->newest;
            return EASY_SYNC_STORE_OK;
        }
    }
    (void)zero_header(r, i);
    r->ready = 0;                                  /* only an erase can help */
    return sector_failed(r, (uint32_t)r->cfg.log_first + i);
}
/* The tail holds no record and is given up; the ring goes back to the sector
 * before it. */
static int step_back(ring_t *r)
{
    sector_t s;
    uint16_t i = r->tail, before = r->oldest == i ? i : next_data(r, i, 1, &s);
    if (before == NO_SECTOR) return 0;
    r->has_tail = before != i;
    if (r->has_tail) { r->tail = before; r->tail_first = s.first; }
    r->tail_slot = (uint16_t)slots(r);
    r->slot_suspect = 0;
    r->ready = 0;
    return 1;
}
static int drop_tail(ring_t *r) { return zero_header(r, r->tail) && step_back(r); }

/* ---- opening ------------------------------------------------------------------------------ */
static void reset(ring_t *r)
{
    easy_sync_nor_ring_config_t cfg = r->cfg;
    uint32_t erases = r->append_erases;
    memset(r, 0, sizeof *r);
    memset(r->bad, 0xFF, sizeof r->bad);
    memset(r->odd, 0xFF, sizeof r->odd);
    r->cfg = cfg;
    r->slot = (uint16_t)slot_bytes(cfg.record_bytes);
    r->append_erases = erases;
    r->state = EASY_SYNC_STORE_NOT_READY;
    r->info.result = EASY_SYNC_NOR_OPEN_RETRY;
    r->try_sector = r->hint_sector = r->ghost = NO_SECTOR;
    r->meta_slot = (uint16_t)marks(r);
}
static void use_journal(ring_t *r, uint64_t id)
{
    r->journal_id = r->info.journal_id = id;
    put(r->block, r->cfg.device_id, 8);
    put(r->block + 8, id, 8);
}
/* Finds the newest meta record of this device. The highest generation and `any_meta`
 * are over all valid ones, whoever wrote them. Returns 0 when the flash did not
 * answer. */
static int scan_meta(ring_t *r, uint8_t *strange, int *mixed)
{
    uint8_t *b = block(r);
    uint32_t s, i, last, k, best = 0, newest = 0;
    int f, here, torn;
    uint64_t id = 0;
    for (s = 0; s < r->cfg.meta_sectors; ++s) {
        last = 0;
        here = torn = 0;
        for (i = 1; i < marks(r); ++i) {
            uint32_t addr = base(r, r->cfg.meta_first + s) + i * BLOCK, generation;
            uint8_t a;
            f = fetch(r, addr, META);
            if (f == FAILED) return 0;
            if (f != STABLE || !all(b, 0xFF, BLOCK)) { last = i; torn = f != VALID; }
            generation = f == VALID ? get32(b) : (uint32_t)r->seen_seq;
            /* Never use a number again, not even one that did not read valid. */
            if ((f == VALID || (r->seen & SEEN_BODY)) && generation > r->generation) r->generation = generation;
            if (f != VALID) continue;
            if (!r->any_meta || generation >= newest) {
                newest = generation;
                r->any_meta = addr;
                r->other_id = b[4] == EASY_SYNC_NOR_FORMAT ? get64(b + 16) : 0;
            }
            a = alien(r, b, 32, 8);
            if (a) { *strange |= a; continue; }
            if (id && get64(b + 16) != id) *mixed = 1;
            id = get64(b + 16);
            if (r->meta_addr && generation < best) continue;
            best = generation;
            here = 1;
            r->meta_addr = addr;
            r->meta_sector = (uint16_t)s;
            r->creating = b[7] == META_CREATING;
            r->acked = get64(b + 24);
            for (k = 0; k < EASY_SYNC_NOR_BAD_MAX; ++k) r->bad[k] = (uint16_t)get16(b + 36 + 2 * k);
            r->info.journal_id = id;
        }
        if (here) { r->meta_slot = (uint16_t)(last + 1u); r->meta_torn = torn != 0; }
    }
    r->meta_suspect = r->meta_addr && r->meta_slot < marks(r);
    return 1;
}
static easy_sync_nor_open_t closed(ring_t *r, easy_sync_nor_open_t why)
{
    if (!r->info.journal_id) r->info.journal_id = r->other_id;
    r->state = why == EASY_SYNC_NOR_OPEN_RETRY ? EASY_SYNC_STORE_NOT_READY : EASY_SYNC_STORE_CLOSED;
    return r->info.result = why;
}
static easy_sync_nor_open_t reason(uint8_t strange)
{
    return strange & A_VERSION ? EASY_SYNC_NOR_OPEN_VERSION
         : strange & A_FOREIGN ? EASY_SYNC_NOR_OPEN_FOREIGN
         : strange & A_GEOMETRY ? EASY_SYNC_NOR_OPEN_GEOMETRY : EASY_SYNC_NOR_OPEN_MIXED;
}
/* A sector the ring has passed although its old header could not be removed, and
 * the list that said so is gone. */
static int drop_stale(ring_t *r)
{
    uint64_t highest = 0;
    uint32_t k, n = r->cfg.log_sectors;
    unsigned j;
    sector_t s;
    for (k = 1; k <= n; ++k) {
        uint32_t i = (r->tail + k) % n, sector = r->cfg.log_first + i;
        if (is_bad(r, sector)) continue;
        look(r, i, &s);
        if (s.kind == S_FAILED) return 0;
        if (s.kind != S_DATA) continue;
        if (!highest) { r->oldest = (uint16_t)i; r->oldest_first = s.first; }
        if (s.first >= highest) { highest = s.first; continue; }
        for (j = 0; j < EASY_SYNC_NOR_BAD_MAX && r->bad[j] != NO_SECTOR;) ++j;
        if (j < EASY_SYNC_NOR_BAD_MAX) { r->bad[j] = (uint16_t)sector; r->list_dirty = 1; }
        else r->chip_fault = 1;
    }
    return 1;
}
/* Decides about everything a power cut may have left in the tail. Nothing is
 * published before this is done, so it may be cut and repeated at will.
 * published: the highest number the app may have seen, if have_mark. */
static int settle_tail(ring_t *r, int derived, int have_mark, uint64_t published)
{
    uint8_t *b = block(r);
    uint64_t before = r->tail_first - 1u, top = before, seq, dropped = 0;
    uint32_t i, last = 0, dead = 0, newest_slot = 0, addr;
    int f, k, used = 0, header = 1;
    sector_t s;
    if (r->acked > published) published = r->acked;
    if (!derived) {
        program_commit(r, slot_addr(r, r->tail, 0), HEADER, COMMIT);
        header = settled(r, slot_addr(r, r->tail, 0), HEADER);
        if (header < 0) return 0;
    }
    for (i = 1; i < slots(r); ++i) {
        addr = slot_addr(r, r->tail, i);
        f = fetch(r, addr, RECORD);
        if (f == FAILED) return 0;
        if (f == STABLE && all(b, 0xFF, r->slot)) continue;
        last = i;
        if (f == VALID) {
            seq = get64(b);
            used = 1;
            if (seq > top) { before = top; top = seq; newest_slot = i; }
            continue;
        }
        if (f == STABLE && is_dead(b, r->slot)) {
            /* The removal of a complete record may have been cut. */
            if ((r->seen & SEEN_BODY) && kill_slot(r, addr, RECORD) < 0) return 0;
            dead = i;
            continue;
        }
        k = r->seen;
        seq = r->seen_seq;
        if (f == VARIES && !bus_ok(r)) return 0;
        if (k == SEEN_COMMIT) {                    /* damaged, its number is used */
            used = 1;
            ++top;
            newest_slot = 0;
            continue;
        }
        if (k && seq > top && !(have_mark && seq > published)) k = 1;
        else {
            f = kill_slot(r, addr, RECORD);
            if (f < 0) return 0;
            if (f && k && seq > top) dropped = seq;
            if (f) continue;
        }
        if (k && seq > top) {
            f = revive(r, addr);                   /* the next opening must see it too */
            if (f < 0) return 0;
            if (f == 1) { used = 1; before = top; top = seq; newest_slot = i; continue; }
            if (f == 2 && seq > published) {       /* never one that was published */
                f = kill_slot(r, addr, RECORD);
                if (f < 0) return 0;
                if (f) continue;
            }
        }
        add_odd(r, addr);
        if (!k) continue;                          /* torn body, never a record */
        if (seq > top) { used = 1; top = seq; newest_slot = 0; }
    }
    /* It may have been killed only half: it must not look blank next time. */
    if (dead && dead == last && kill_slot(r, slot_addr(r, r->tail, dead), RECORD) < 0) return 0;
    if (newest_slot) {
        addr = slot_addr(r, r->tail, newest_slot);
        program_commit(r, addr, RECORD, COMMIT);
        f = settled(r, addr, RECORD);
        if (f < 0) return 0;
        if (!f) {
            if (!bus_ok(r)) return 0;
            k = have_mark && top > published ? kill_slot(r, addr, RECORD) : 0;
            if (k < 0) return 0;
            if (k) { dropped = top; top = before; if (before == r->tail_first - 1u) used = 0; }
            else add_odd(r, addr);
        }
    }
    r->top = top;
    r->info.discarded_seq = dropped > top ? dropped : 0;
    r->tail_slot = (uint16_t)(last + 1u);
    r->slot_suspect = r->tail_slot < slots(r);
    r->last_sector = r->tail;
    if (!used && r->oldest != r->tail) {
        r->last_sector = next_data(r, r->tail, 1, &s);
        if (r->last_sector == NO_SECTOR) return 0;
    }
    if (!header && !used && !drop_tail(r)) {       /* nothing may be written behind that header */
        if (r->fault) return 0;
        r->tail_slot = (uint16_t)slots(r);
        r->slot_suspect = 0;
    }
    return 1;
}
/* The header behind the tail may have been cut. If records went on in the tail, it
 * could come alive later with the number of the first of them and hide them all. So
 * it is made 0 first, or, where that does not hold, the sector is erased before the
 * next append. Returns 0 when the flash did not answer. */
static int drop_ghost(ring_t *r)
{
    uint16_t i = candidate(r);
    uint8_t *b = block(r);
    uint32_t at = slot_addr(r, i, 0);
    sector_t s;
    unsigned k;
    if (!r->has_tail || i == r->tail) return 1;
    look(r, i, &s);
    if (s.kind == S_FAILED) return 0;
    /* It may read valid by now. A sector really in use there begins with old numbers. */
    if (s.kind == S_READY || s.kind == S_UNKNOWN || (s.kind == S_DATA && s.first <= r->top)) return 1;
    if (!raw_read(r, at, b, BLOCK)) return 0;
    if (all(b, 0xFF, BLOCK)) return 1;
    (void)zero_header(r, i);
    for (k = 0; k < REREADS; ++k) {
        if (!raw_read(r, at, b, BLOCK)) return 0;
        if (!is_dead(b, BLOCK)) { r->ghost = (uint16_t)(r->cfg.log_first + i); break; }
    }
    return 1;
}
/* Creation ends before the first append. So a record of the new journal proves that
 * it was finished, whatever the newest meta record says: that one is then left over
 * and the one after it was damaged. 1 yes, 0 no, -1 no answer. */
static int has_records(ring_t *r)
{
    uint32_t i, k;
    sector_t s;
    int f;
    for (i = 0; i < r->cfg.log_sectors; ++i) {
        look(r, i, &s);
        if (s.kind == S_FAILED) return -1;
        if (s.kind != S_DATA || s.alien) continue;
        if (s.derived) return 1;
        for (k = 1; k < slots(r); ++k) {
            f = fetch(r, slot_addr(r, i, k), RECORD);
            if (f == FAILED) return -1;
            if (f == VALID) return 1;
        }
    }
    return 0;
}
static int find(ring_t *r, uint64_t seq);

easy_sync_nor_open_t easy_sync_nor_ring_open(ring_t *r, const easy_sync_nor_mark_t *marks, unsigned count)
{
    uint8_t *b = block(r), strange = 0;
    uint64_t mark = 0, previous = 0, first_data = 0;
    uint32_t i, k, falls = 0;
    int have_mark = 0, any_mark = 0, mixed = 0, derived = 0, f;
    sector_t s;
    if (!r->cfg.flash) return EASY_SYNC_NOR_OPEN_NEVER;
    reset(r);
    if (!scan_meta(r, &strange, &mixed)) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
    if (strange & A_VERSION) return closed(r, EASY_SYNC_NOR_OPEN_VERSION);
    if (r->creating) {
        r->info.floor = r->acked;
        r->acked = 0;
        use_journal(r, r->info.journal_id);
        f = has_records(r);
        if (f < 0) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
        if (!f) return closed(r, EASY_SYNC_NOR_OPEN_CREATING);
        r->creating = 0;
        r->info.floor = 0;
    }
    if (mixed) strange |= A_MIXED;
    if (r->meta_addr) use_journal(r, r->info.journal_id);
    for (i = 0; !r->meta_addr && !r->journal_id && i < r->cfg.log_sectors; ++i) {
        f = fetch(r, slot_addr(r, i, 0), HEADER);
        if (f == FAILED) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
        if (f != VALID) continue;
        k = alien(r, b, 40, 8);
        if (k && !r->other_id && b[4] == EASY_SYNC_NOR_FORMAT) r->other_id = get64(b + 16);
        if (k) strange |= (uint8_t)k;
        else use_journal(r, get64(b + 16));
    }
    if (!r->journal_id && strange) return closed(r, reason(strange));
    for (i = 0; i < count && marks; ++i) {
        if (!marks[i].journal_id) continue;
        any_mark = 1;
        if (marks[i].journal_id != r->journal_id) continue;
        have_mark = 1;
        if (marks[i].seq > mark) mark = marks[i].seq;
    }
    if (!r->journal_id) {
        for (i = 0; i < (uint32_t)r->cfg.meta_sectors + r->cfg.log_sectors; ++i) {
            f = blankness(r, i < r->cfg.meta_sectors ? r->cfg.meta_first + i
                                                     : r->cfg.log_first + (i - r->cfg.meta_sectors));
            if (f < 0) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
            if (f) return closed(r, EASY_SYNC_NOR_OPEN_UNKNOWN);
        }
        return closed(r, any_mark ? EASY_SYNC_NOR_OPEN_LOST : EASY_SYNC_NOR_OPEN_EMPTY);
    }
    for (i = 0; i < r->cfg.log_sectors; ++i) {
        if (is_bad(r, r->cfg.log_first + i)) continue;
        look(r, i, &s);
        if (s.kind == S_FAILED) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
        strange |= s.alien;
        if (s.kind != S_DATA || s.alien) continue;
        if (!r->has_tail) first_data = r->oldest_first = s.first;
        if (r->has_tail && s.first < previous) ++falls;
        previous = s.first;
        if (!r->has_tail || s.first >= r->tail_first) {
            r->tail = (uint16_t)i;
            r->tail_first = s.first;
            derived = s.derived;
        }
        if (!r->has_tail || s.first < r->oldest_first) { r->oldest = (uint16_t)i; r->oldest_first = s.first; }
        r->has_tail = 1;
        if (!s.derived && s.lost_through > r->lost_through) r->lost_through = s.lost_through;
        if (!s.derived && s.lost_count > r->lost_count) r->lost_count = s.lost_count;
    }
    if (strange) return closed(r, reason(strange));
    r->newest = mark > r->acked ? mark : r->acked;
    if (!r->has_tail && r->newest) return closed(r, EASY_SYNC_NOR_OPEN_LOST);
    if (previous > first_data) ++falls;            /* from the last back to the first */
    if (falls > 1 && !drop_stale(r)) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);

    /* The journal is ours and usable. Only now the flash is written. The mark in force
     * may still be one that decays, so it is written anew before anything relies on it. */
    r->meta_dirty = 1;
    if (r->meta_addr) {
        program_commit(r, r->meta_addr, META, COMMIT);
        if (settled(r, r->meta_addr, META) < 0) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
    }
    if (r->has_tail && (!settle_tail(r, derived, have_mark, mark) || !drop_ghost(r))) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
    if (r->top > r->newest) r->newest = r->top;
    /* Half erased and all ACKed: not worth keeping. */
    look(r, r->oldest, &s);
    if (r->has_tail && s.derived && r->oldest != r->tail && r->oldest != r->last_sector) {
        uint16_t next = next_data(r, r->oldest, 0, &s);
        if (next != NO_SECTOR && s.first - 1u <= r->acked) { r->oldest = next; r->oldest_first = s.first; }
    }
    recount(r);
    if (r->newest && r->newest == r->top && r->has_tail) {
        f = find(r, r->newest);
        for (i = 0; i < 4 && f == EASY_SYNC_STORE_IO; ++i) {   /* a slot, or the hardware? */
            uint32_t addr = r->fault_addr;
            int again = fetch(r, addr, RECORD);
            if (again == FAILED || (again == VARIES && !bus_ok(r))) break;
            if (again == VARIES) add_odd(r, addr);
            r->fault = 0;
            f = find(r, r->newest);
        }
        r->info.last_state = f == EASY_SYNC_STORE_OK ? EASY_SYNC_NOR_LAST_OK : EASY_SYNC_NOR_LAST_UNREADABLE;
    }
    if (r->fault) return closed(r, EASY_SYNC_NOR_OPEN_RETRY);
    r->budget = 1;
    if (r->acked) (void)write_meta(r, r->acked);   /* on failure it stays to be done */
    r->state = EASY_SYNC_STORE_OK;
    return r->info.result = EASY_SYNC_NOR_OPEN_OK;
}

/* ---- store ---------------------------------------------------------------------------------- */
static int is_record(ring_t *r, uint32_t addr, uint64_t seq)
{
    uint8_t *b = block(r);
    return r->cfg.flash->read(r->cfg.flash_ctx, addr, b, r->slot) == EASY_SYNC_NOR_OK &&
           committed(b, r->slot) && get64(b) == seq && body_ok(b, RECORD, r->slot);
}
/* A blank slot is not the end: a torn one may read blank with records behind it. */
static uint32_t slots_used(const ring_t *r, uint16_t at)
{
    return at == r->tail && r->tail_slot < slots(r) ? r->tail_slot : slots(r);
}
/* On OK the block buffer holds the record. */
static int find(ring_t *r, uint64_t seq)
{
    uint8_t *b = block(r);
    uint64_t first;
    uint32_t i, addr = 0, trouble = 0, end = slots(r);
    uint16_t at;
    int f;
    if (!r->has_tail || seq < r->oldest_first || seq > r->top)
        return r->has_tail && seq < r->oldest_first && seq <= r->acked ? EASY_SYNC_STORE_GONE : EASY_SYNC_STORE_BAD;
    if (r->hint_sector != NO_SECTOR && r->hint_slot < slots(r)) {  /* in sequence */
        addr = slot_addr(r, r->hint_sector, r->hint_slot);
        if (is_record(r, addr, seq)) {
            if (is_odd(r, addr)) return EASY_SYNC_STORE_BAD;
            ++r->hint_slot;
            return EASY_SYNC_STORE_OK;
        }
    }
    at = locate(r, seq, &first);
    if (at == NO_SECTOR) return EASY_SYNC_STORE_IO;
    i = seq - first < slots(r) - 1u ? (uint32_t)(seq - first) + 1u : 0;
    if (!i || !is_record(r, slot_addr(r, at, i), seq))
        for (i = 1; i < (end = slots_used(r, at)); ++i) {
            addr = slot_addr(r, at, i);
            f = fetch(r, addr, RECORD);
            if (f == VALID && get64(b) == seq) break;
            if (f == FAILED) return EASY_SYNC_STORE_IO;
            if (f == VARIES && !is_odd(r, addr)) trouble = addr;
        }
    if (i < end) {
        r->hint_sector = at;
        r->hint_slot = (uint16_t)(i + 1u);
        return is_odd(r, slot_addr(r, at, i)) ? EASY_SYNC_STORE_BAD : EASY_SYNC_STORE_OK;
    }
    if (!trouble) return EASY_SYNC_STORE_BAD;
    set_fault(r, trouble);
    return EASY_SYNC_STORE_IO;
}
/* Why flag bit 0 is on: EASY_SYNC_NOR_FAULT_*. */
static unsigned faults(const ring_t *r)
{
    return (r->fault ? EASY_SYNC_NOR_FAULT_READ : 0u) | (r->locked ? EASY_SYNC_NOR_FAULT_UNSURE : 0u) |
           (r->ack_failed ? EASY_SYNC_NOR_FAULT_ACK : 0u) | (r->chip_fault ? EASY_SYNC_NOR_FAULT_CHIP : 0u) |
           (r->bad[EASY_SYNC_NOR_BAD_MAX - 1u] != NO_SECTOR ? EASY_SYNC_NOR_FAULT_LIST : 0u) |
           (r->cfg.meta_sectors - count_bad(r, r->cfg.meta_first, r->cfg.meta_sectors) < 2u ? EASY_SYNC_NOR_FAULT_META : 0u);
}
/* Whether the next append can be expected to work. A record that cannot be read has no
 * say in it; an erase that keeps failing has, once there is no erased place left. */
static int can_append(const ring_t *r)
{
    if (r->state != EASY_SYNC_STORE_OK || r->locked || r->newest == UINT64_MAX || !r->free_records) return 0;
    if (slots_left(r) && (r->ghost == NO_SECTOR || !r->chip_fault)) return 1;
    if (r->list_dirty && r->ack_failed) return 0;
    return r->ready || !r->chip_fault;
}
static int get_status(void *ctx, easy_sync_store_status_t *out)
{
    const ring_t *r = ctx;
    easy_sync_nor_ring_stats_t n;
    unsigned flags = 0;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    easy_sync_nor_ring_stats(r, &n);
    memset(out, 0, sizeof *out);
    out->journal_id = r->journal_id;
    out->oldest_seq = n.stored ? r->oldest_first : 0;
    out->newest_seq = r->newest;
    out->acked_seq = r->acked;
    out->free_records = r->free_records;
    out->record_bytes = r->cfg.record_bytes;
    if (faults(r)) flags |= EASY_SYNC_FLAG_STORAGE_ERROR;
    if (r->free_records <= r->cfg.nearly_full_records) flags |= EASY_SYNC_FLAG_NEARLY_FULL;
    if (!r->free_records) flags |= EASY_SYNC_FLAG_FULL;
    if (r->acked < r->lost_through || (r->newest > r->top && r->acked < r->newest) ||
        (n.stored && r->acked < r->oldest_first - 1u))
        flags |= EASY_SYNC_FLAG_SEQ_LOST;
    out->flags = (uint16_t)flags;
    return EASY_SYNC_STORE_OK;
}
/* The body was not written well, so the record does not exist. */
static int slot_failed(ring_t *r)
{
    if (++r->slot_fails >= 4u) {
        r->slot_fails = 0;
        if (r->top == r->tail_first - 1u) {
            uint32_t sector = (uint32_t)r->cfg.log_first + r->tail;
            if (drop_tail(r)) (void)sector_failed(r, sector);
        } else r->tail_slot = (uint16_t)slots(r);
    }
    count_free(r);
    return EASY_SYNC_STORE_IO;
}
static int append(void *ctx, const uint8_t *record, uint64_t *seq_out)
{
    ring_t *r = ctx;
    uint8_t *b = block(r);
    uint32_t addr, crc;
    unsigned i;
    int e;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    if (r->locked) return EASY_SYNC_STORE_IO;
    if (r->newest == UINT64_MAX) return EASY_SYNC_STORE_FULL;
    probe(r);
    r->budget = 1;
    if (r->slot_suspect && r->newest == r->top) {  /* looks blank, may be half written */
        if (kill_slot(r, slot_addr(r, r->tail, r->tail_slot), RECORD) < 0) return EASY_SYNC_STORE_IO;
        ++r->tail_slot;
        r->slot_suspect = 0;
    }
    if (r->ghost != NO_SECTOR) {
        e = prepare(r, r->ghost);
        if (!r->budget) ++r->append_erases;
        if (e != EASY_SYNC_STORE_OK) return EASY_SYNC_STORE_IO;
        r->ready = 1;                              /* it is the next one */
    }
    if (!slots_left(r)) {
        e = open_sector(r);
        if (!r->budget) ++r->append_erases;
        if (e == EASY_SYNC_STORE_FULL) r->blocked = 1;
        if (e != EASY_SYNC_STORE_OK) {
            count_free(r);
            return e == EASY_SYNC_STORE_FULL ? e : EASY_SYNC_STORE_IO;
        }
        recount(r);
    }
    addr = slot_addr(r, r->tail, r->tail_slot++);
    put(b, r->newest + 1u, 8);
    memset(b + 8, 0, r->slot - 16u);
    memcpy(b + 8, record, r->cfg.record_bytes);
    seal(b, RECORD, r->slot);
    crc = get32(b + r->slot - 8u);
    program(r, addr, b, r->slot - 4u);
    if (!raw_read(r, addr, b, r->slot) || !body_ok(b, RECORD, r->slot) || get32(b + r->slot - 8u) != crc) {
        (void)kill_slot(r, addr, RECORD);
        return slot_failed(r);
    }
    for (i = 0; i < 2; ++i) {
        program_commit(r, addr, RECORD, COMMIT);
        if (fetch(r, addr, RECORD) == VALID) break;
    }
    if (i == 2) { r->locked = 1; count_free(r); return EASY_SYNC_STORE_UNSURE; }
    r->slot_fails = 0;
    r->last_sector = r->tail;
    r->top = ++r->newest;
    if (r->newest > r->acked) ++r->unacked;
    count_free(r);
    *seq_out = r->newest;
    return EASY_SYNC_STORE_OK;
}
static int read_record(void *ctx, uint64_t seq, uint8_t *record)
{
    ring_t *r = ctx;
    int e;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    probe(r);
    e = find(r, seq);
    if (e == EASY_SYNC_STORE_OK) memcpy(record, block(r) + 8, r->cfg.record_bytes);
    return e;
}
static int next_readable(void *ctx, uint64_t from, uint64_t *seq_out)
{
    ring_t *r = ctx;
    uint8_t *b = block(r);
    uint64_t first;
    uint32_t i, addr;
    uint16_t at;
    sector_t s;
    int f;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    probe(r);
    if (!r->has_tail || from > r->top) return EASY_SYNC_STORE_NONE;
    if (from < r->oldest_first) from = r->oldest_first;
    f = find(r, from);
    if (f == EASY_SYNC_STORE_IO) return f;
    if (f == EASY_SYNC_STORE_OK) { --r->hint_slot; *seq_out = from; return f; }    /* will be read next */
    for (at = locate(r, from, &first); at != NO_SECTOR; at = next_data(r, at, 0, &s)) {
        for (i = 1; i < slots_used(r, at); ++i) {
            addr = slot_addr(r, at, i);
            f = fetch(r, addr, RECORD);
            if (f == FAILED) return EASY_SYNC_STORE_IO;
            if (is_odd(r, addr)) continue;
            if (f == VARIES) { set_fault(r, addr); return EASY_SYNC_STORE_IO; }
            if (f != VALID || get64(b) < from) continue;
            *seq_out = get64(b);
            r->hint_sector = at;
            r->hint_slot = (uint16_t)i;
            return EASY_SYNC_STORE_OK;
        }
        if (at == r->tail) return EASY_SYNC_STORE_NONE;
    }
    return EASY_SYNC_STORE_IO;
}
static int persist_ack(void *ctx, uint64_t seq)
{
    ring_t *r = ctx;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    if (!seq || (seq <= r->acked && !r->meta_dirty)) return EASY_SYNC_STORE_OK;
    if (seq < r->acked) seq = r->acked;
    if (seq > r->newest) return EASY_SYNC_STORE_IO;
    probe(r);
    r->budget = 1;
    if (write_meta(r, seq) != EASY_SYNC_STORE_OK) { r->ack_failed = 1; return EASY_SYNC_STORE_IO; }
    r->acked = seq;
    recount(r);
    return EASY_SYNC_STORE_OK;
}
static int maintain(void *ctx)
{
    ring_t *r = ctx;
    uint32_t sector, k, n = r->cfg.log_sectors;
    uint16_t i;
    int e = EASY_SYNC_STORE_OK;
    if (r->state != EASY_SYNC_STORE_OK) return r->state;
    if (r->locked) return EASY_SYNC_STORE_IO;
    probe(r);
    r->budget = 1;
    if (r->meta_dirty && r->acked) {
        e = write_meta(r, r->acked);
        if (e != EASY_SYNC_STORE_OK || !r->budget) return e == LATER ? EASY_SYNC_STORE_OK : e;
    }
    sector = next_meta(r);                         /* the record in force is safe elsewhere */
    if (sector != NO_SECTOR) {
        e = ready_meta(r, sector);
        if (e != EASY_SYNC_STORE_OK || !r->budget) return e;
    }
    i = candidate(r);
    for (k = 0; k < r->cfg.ready_sectors && k < n && r->budget; ++k, i = step(r, i, 0)) {
        if (r->has_tail && i == r->tail) break;
        e = ready_log(r, i, k);
        if (e != EASY_SYNC_STORE_OK) break;
    }
    recount(r);
    return e == EASY_SYNC_STORE_FULL || e == LATER ? EASY_SYNC_STORE_OK : e;
}
const easy_sync_store_t easy_sync_nor_ring_store = {get_status, append, read_record, next_readable, persist_ack, maintain};

/* ---- creating and declaring lost ---------------------------------------------------------------- */
/* What open found decides whether something could be lost. */
static int may_create(const ring_t *r, uint64_t journal_id, uint64_t floor, uint64_t destroy)
{
    uint64_t old = r->info.journal_id;
    switch (r->info.result) {
    case EASY_SYNC_NOR_OPEN_EMPTY: case EASY_SYNC_NOR_OPEN_LOST:
        return 1;                                  /* no records */
    case EASY_SYNC_NOR_OPEN_CREATING:
        if (journal_id == old && floor == r->info.floor) return 1;         /* go on */
        break;
    case EASY_SYNC_NOR_OPEN_OK:
        /* The same id again: a cut would leave old records that look like new ones. */
        if (r->locked || (r->has_tail && journal_id == old)) return 0;
        if (r->newest <= r->acked) return 1;
        break;
    case EASY_SYNC_NOR_OPEN_FOREIGN: case EASY_SYNC_NOR_OPEN_GEOMETRY: case EASY_SYNC_NOR_OPEN_MIXED:
    case EASY_SYNC_NOR_OPEN_UNKNOWN: case EASY_SYNC_NOR_OPEN_VERSION:
        if (journal_id == old) return 0;
        break;
    default:                                       /* not opened yet, or no answer */
        return 0;
    }
    return destroy && destroy == (old ? old : EASY_SYNC_NOR_DESTROY_UNKNOWN);
}
int easy_sync_nor_ring_create_begin(ring_t *r, uint64_t journal_id, uint64_t floor, uint64_t destroy)
{
    uint8_t strange = 0;
    int mixed = 0, same;
    if (!r->cfg.flash || !journal_id || journal_id == EASY_SYNC_NOR_DESTROY_UNKNOWN || floor == UINT64_MAX ||
        !may_create(r, journal_id, floor, destroy)) return EASY_SYNC_STORE_CLOSED;
    reset(r);
    if (!scan_meta(r, &strange, &mixed)) return EASY_SYNC_STORE_IO;
    same = r->creating && r->info.journal_id == journal_id && r->acked == floor;
    if (!same) {
        memset(r->bad, 0xFF, sizeof r->bad);       /* every sector gets a new chance */
        /* The intention goes into a sector of its own, never into the one with the
         * newest record, whoever wrote that. */
        r->meta_slot = (uint16_t)marks(r);
        r->meta_next = NEXT_DIRTY;
        r->meta_addr = r->any_meta;
        if (r->any_meta) r->meta_sector = (uint16_t)(r->any_meta / r->cfg.sector_bytes - r->cfg.meta_first);
    }
    r->meta_suspect = same && r->meta_slot < marks(r);
    use_journal(r, journal_id);
    r->state = EASY_SYNC_STORE_CLOSED;
    r->info.result = EASY_SYNC_NOR_OPEN_CREATING;
    r->info.floor = r->acked = floor;
    r->creating = 1;                               /* said again when going on: the old one may decay */
    return EASY_SYNC_STORE_OK;
}
int easy_sync_nor_ring_create_step(ring_t *r)
{
    easy_sync_nor_mark_t mark;
    uint32_t sector;
    int e;
    if (!r->creating || r->state != EASY_SYNC_STORE_CLOSED) return EASY_SYNC_STORE_CLOSED;
    r->budget = 1;
    if (r->list_dirty && (e = write_meta(r, r->info.floor)) != EASY_SYNC_STORE_OK)
        return e == LATER ? EASY_SYNC_STORE_NOT_READY : EASY_SYNC_STORE_IO;
    switch (r->creating) {
    case 1:                                        /* say what is going to happen */
        e = write_meta(r, r->info.floor);
        if (e != EASY_SYNC_STORE_OK) return EASY_SYNC_STORE_IO;
        r->creating = 2;
        break;
    case 2: case 3:                                /* the other meta sectors, then the log */
        if (r->create_at >= (r->creating == 2 ? r->cfg.meta_sectors : r->cfg.log_sectors)) {
            r->create_at = 0;
            ++r->creating;
            break;
        }
        sector = (uint32_t)(r->creating == 2 ? r->cfg.meta_first : r->cfg.log_first) + r->create_at;
        if (!is_bad(r, sector) && (r->creating == 3 || sector != r->meta_addr / r->cfg.sector_bytes)) {
            e = blankness(r, sector);
            if (e < 0) return EASY_SYNC_STORE_IO;
            if (e == 2) {
                r->meta_next = NEXT_DIRTY;
                if (prepare(r, sector) != EASY_SYNC_STORE_OK) return EASY_SYNC_STORE_IO;
            }
        }
        ++r->create_at;
        break;
    case 4:                                        /* the floor, in the first header */
        if (r->info.floor && !r->has_tail) {
            r->newest = r->info.floor;
            if (open_sector(r) != EASY_SYNC_STORE_OK) return EASY_SYNC_STORE_IO;
        }
        r->creating = 5;
        break;
    default:
        r->creating = 0;
        if (write_meta(r, 0) != EASY_SYNC_STORE_OK) { r->creating = 5; return EASY_SYNC_STORE_IO; }
        mark.journal_id = r->journal_id;
        mark.seq = r->info.floor;
        (void)easy_sync_nor_ring_open(r, &mark, 1);
        return r->state == EASY_SYNC_STORE_OK ? EASY_SYNC_STORE_OK : EASY_SYNC_STORE_IO;
    }
    return EASY_SYNC_STORE_NOT_READY;
}
int easy_sync_nor_ring_confirm_loss(ring_t *r)
{
    if (r->info.result != EASY_SYNC_NOR_OPEN_LOST || !r->journal_id) return EASY_SYNC_STORE_CLOSED;
    if (r->newest == UINT64_MAX) return EASY_SYNC_STORE_FULL;
    r->budget = 1;
    if (!r->meta_addr) r->meta_dirty = 1;
    if (open_sector(r) != EASY_SYNC_STORE_OK) return EASY_SYNC_STORE_IO;
    recount(r);
    r->state = EASY_SYNC_STORE_OK;
    r->info.result = EASY_SYNC_NOR_OPEN_OK;
    return EASY_SYNC_STORE_OK;
}

/* ---- setup and reports ----------------------------------------------------------------------------- */
int easy_sync_nor_ring_init(ring_t *r, const easy_sync_nor_ring_config_t *cfg)
{
    uint32_t meta_end, log_end;
    if (!r) return EASY_SYNC_ERR_ARG;
    memset(r, 0, sizeof *r);
    r->state = EASY_SYNC_STORE_NOT_READY;
    r->info.result = EASY_SYNC_NOR_OPEN_NEVER;
    if (!cfg || !cfg->flash || !cfg->flash->read || !cfg->flash->program || !cfg->flash->erase || !cfg->device_id ||
        !cfg->record_bytes || cfg->record_bytes > EASY_SYNC_NOR_RECORD_MAX ||
        cfg->sector_bytes < 4u * slot_bytes(cfg->record_bytes) || cfg->sector_bytes > 32768u || (cfg->sector_bytes & (cfg->sector_bytes - 1u)) || cfg->meta_sectors < 2u || cfg->log_sectors < 4u)
        return EASY_SYNC_ERR_ARG;
    meta_end = (uint32_t)cfg->meta_first + cfg->meta_sectors;
    log_end = (uint32_t)cfg->log_first + cfg->log_sectors;
    if (meta_end > NO_SECTOR || log_end > NO_SECTOR || (cfg->meta_first < log_end && cfg->log_first < meta_end))
        return EASY_SYNC_ERR_ARG;
    r->cfg = *cfg;
    r->slot = (uint16_t)slot_bytes(cfg->record_bytes);
    if (!r->cfg.ready_sectors) r->cfg.ready_sectors = 1;
    return EASY_SYNC_OK;
}
void easy_sync_nor_ring_info(const ring_t *r, easy_sync_nor_ring_info_t *out)
{
    *out = r->info;
    out->append_ok = (uint8_t)can_append(r);
    out->faults = (uint8_t)(r->state == EASY_SYNC_STORE_OK ? faults(r) : 0u);
}
void easy_sync_nor_ring_stats(const ring_t *r, easy_sync_nor_ring_stats_t *out)
{
    memset(out, 0, sizeof *out);
    out->append_erases = r->append_erases;
    if (r->state != EASY_SYNC_STORE_OK) return;
    if (r->has_tail && r->top >= r->oldest_first)
        out->stored = clip(r->top - r->oldest_first + 1u - (r->lost_count - r->oldest_lost));
    out->unacked = r->unacked;
    out->free_records = r->free_records;
    out->bad_sectors = (uint16_t)count_bad(r, 0, NO_SECTOR);
}

/* ---- reading without opening -------------------------------------------------------------------------- */
static int export_read(easy_sync_nor_export_t *e, uint32_t addr, int kind, uint32_t n)
{
    uint8_t *b = e->block + 16;
    unsigned i, failed = 0;
    for (i = 0; i < 3; ++i) {
        if (e->read(e->ctx, addr, b, n) != EASY_SYNC_NOR_OK) { ++failed; continue; }
        if (committed(b, n) && body_ok(b, kind, n)) return VALID;
        if (all(b, 0xFF, n)) break;
    }
    return failed ? FAILED : STABLE;
}
/* A header or meta record: 0 when it cannot be interpreted. */
static int known(const easy_sync_nor_export_t *e, const uint8_t *b)
{
    return b[4] == EASY_SYNC_NOR_FORMAT && b[6] && b[6] <= EASY_SYNC_NOR_RECORD_MAX &&
           4u * slot_bytes(b[6]) <= e->sector_bytes;
}
static void remember_ids(easy_sync_nor_export_t *e, const uint8_t *b)
{
    unsigned i;
    if (!known(e, b)) return;
    for (i = 0; i < e->id_count; ++i) if (!memcmp(e->ids[i], b + 8, 16) && e->sizes[i] == b[6]) return;
    if (e->id_count == 4) return;
    e->sizes[e->id_count] = b[6];
    memcpy(e->ids[e->id_count++], b + 8, 16);
}
int easy_sync_nor_export_begin(easy_sync_nor_export_t *e)
{
    uint8_t *b = e->block + 16;
    uint32_t i, k, per;
    int f, failed = 0;
    e->id_count = 0;
    e->next = 0;
    if (!e->read || e->sector_bytes < 256u || e->sector_bytes > 32768u || (e->sector_bytes & (e->sector_bytes - 1u)) || !e->log_sectors)
        return EASY_SYNC_STORE_CLOSED;
    per = e->sector_bytes / BLOCK;
    for (i = 0; i < e->meta_sectors; ++i)
        for (k = 1; k < per; ++k) {
            f = export_read(e, (e->meta_first + i) * e->sector_bytes + k * BLOCK, META, BLOCK);
            if (f == VALID) remember_ids(e, b);
            failed |= f == FAILED;
        }
    for (i = 0; i < e->log_sectors; ++i) {
        f = export_read(e, (e->log_first + i) * e->sector_bytes, HEADER, BLOCK);
        if (f == VALID) remember_ids(e, b);
        failed |= f == FAILED;
    }
    return failed ? EASY_SYNC_STORE_IO : EASY_SYNC_STORE_OK;
}
/* e->next counts places of 64 bytes. */
int easy_sync_nor_export_next(easy_sync_nor_export_t *e, easy_sync_nor_export_record_t *out)
{
    uint8_t *b = e->block + 16;
    uint32_t per = e->sector_bytes / BLOCK, addr, at, n;
    unsigned i;
    int f;
    while (e->next < e->log_sectors * per) {
        at = e->next % per * BLOCK;
        addr = e->log_first * e->sector_bytes + e->next * BLOCK;
        if (!at) {                                 /* which journal is this sector from */
            f = export_read(e, addr, HEADER, BLOCK);
            e->size_only = 0;
            if (f == VALID && !known(e, b)) { e->next += per; continue; }
            if (f == VALID) { memcpy(e->block, b + 8, 16); e->size_only = b[6]; }
            ++e->next;
        } else {
            ++e->next;
            f = STABLE;
            for (i = 0; i < (e->size_only ? 1u : e->id_count) && f == STABLE; ++i) {
                out->record_bytes = e->size_only ? e->size_only : e->sizes[i];
                n = slot_bytes(out->record_bytes);
                if (at % n) continue;
                if (!e->size_only) memcpy(e->block, e->ids[i], 16);
                f = export_read(e, addr, RECORD, n);
            }
            if (f == VALID) {
                e->next += slot_bytes(out->record_bytes) / BLOCK - 1u;
                out->device_id = get64(e->block);
                out->journal_id = get64(e->block + 8);
                out->seq = get64(b);
                out->sector = (uint16_t)(addr / e->sector_bytes);
                memcpy(out->record, b + 8, out->record_bytes);
                return EASY_SYNC_STORE_OK;
            }
        }
        if (f == FAILED) return EASY_SYNC_STORE_IO;
    }
    return EASY_SYNC_STORE_NONE;
}
