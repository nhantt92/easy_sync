/* RAM journal for tests. `medium` survives a power cut, `ram` does not and is
 * rebuilt only by scanning `medium`. Every change of `medium` goes through
 * put(), where power can fail before, halfway through, or after the write. */
#include "store_fixture.h"
#include "check.h"
#include <string.h>

#define COMMIT 0xA5C35A3Cu
#define USED   0x55534544u

typedef struct { uint64_t seq; uint8_t record[FX_RECORD_BYTES]; uint32_t crc; } body_t;
typedef struct { body_t body; uint32_t commit; } slot_t;
typedef struct { uint64_t first_seq; uint32_t state; uint32_t crc; } header_t;
typedef struct { header_t header; slot_t slot[FX_SLOTS]; } sector_t;
typedef struct { uint64_t seq; uint32_t crc; } mark_t;

static struct {
    uint64_t journal_id;
    uint32_t foreign;
    sector_t sector[FX_SECTORS];
    mark_t mark[2];
} medium;

static struct {
    int state;                     /* easy_sync_store_err_t of get_status */
    int append_locked;
    int ack_failed;
    uint64_t newest, acked;
} ram;

static fx_fault_t fault;
unsigned fx_calls, fx_writes;
void (*fx_on_write)(void);

/* ---- power --------------------------------------------------------------- */
jmp_buf power_env;
int power_cut_was_write, power_locked, power_in_callback;
static long cut_at = -1, points;
static cut_mode_t cut_mode;

void power_arm(long point, cut_mode_t mode) { cut_at = point; cut_mode = mode; points = 0; }
void power_disarm(void) { cut_at = -1; points = 0; }
long power_points(void) { return points; }

static void die(int was_write)
{
    power_cut_was_write = was_write;
    power_disarm();
    power_locked = power_in_callback = 0;
    longjmp(power_env, 1);
}

void power_point(void)
{
    if (points++ == cut_at) die(0);
}

static void put(void *to, const void *from, size_t bytes)
{
    int cut = points++ == cut_at;
    ++fx_writes;
    if (fx_on_write) fx_on_write();
    if (!cut || cut_mode == CUT_AFTER) memcpy(to, from, bytes);
    else if (cut_mode == CUT_TORN) memcpy(to, from, bytes / 2);
    if (cut) die(1);
}

/* ---- medium -------------------------------------------------------------- */
static uint32_t body_crc(const body_t *b) { return easy_sync_crc32(b, offsetof(body_t, crc)); }
static uint32_t header_crc(const header_t *h) { return easy_sync_crc32(h, offsetof(header_t, crc)); }
static uint32_t mark_crc(const mark_t *m) { return easy_sync_crc32(m, offsetof(mark_t, crc)); }

static int is_blank(const void *p, size_t bytes)
{
    const uint8_t *b = p;
    size_t i;
    for (i = 0; i < bytes; ++i) if (b[i] != 0xFF) return 0;
    return 1;
}
static int is_used(const sector_t *s)
{
    return s->header.state == USED && s->header.crc == header_crc(&s->header);
}
static int is_readable(const slot_t *s)
{
    return s->commit == COMMIT && s->body.crc == body_crc(&s->body);
}
static uint64_t last_seq(const sector_t *s)
{
    uint64_t last = s->header.first_seq - 1u;
    unsigned i;
    for (i = 0; i < FX_SLOTS; ++i)
        if (s->slot[i].commit == COMMIT && s->slot[i].body.seq > last) last = s->slot[i].body.seq;
    return last;
}
static sector_t *active(void)
{
    sector_t *best = NULL;
    unsigned i;
    for (i = 0; i < FX_SECTORS; ++i) {
        sector_t *s = &medium.sector[i];
        if (is_used(s) && (!best || s->header.first_seq > best->header.first_seq)) best = s;
    }
    return best;
}
static slot_t *find(uint64_t seq)
{
    unsigned i, j;
    for (i = 0; i < FX_SECTORS; ++i)
        for (j = 0; is_used(&medium.sector[i]) && j < FX_SLOTS; ++j) {
            slot_t *s = &medium.sector[i].slot[j];
            if (s->commit == COMMIT && s->body.seq == seq) return s;
        }
    return NULL;
}
static slot_t *free_slot(sector_t *s)
{
    slot_t *found = NULL;
    unsigned i;
    /* Only behind the last touched slot. */
    for (i = FX_SLOTS; s && i-- > 0 && is_blank(&s->slot[i], sizeof(slot_t));) found = &s->slot[i];
    return found;
}
/* The newest record stays even when it is ACKed: after a reset the app compares
 * it with the interrupted one. It need not be in the active sector, which may
 * have been opened without getting a record. */
static int holds_newest(const sector_t *s)
{
    unsigned i;
    for (i = 0; i < FX_SLOTS; ++i)
        if (s->slot[i].commit == COMMIT && s->slot[i].body.seq == ram.newest) return 1;
    return 0;
}
static int reclaimable(const sector_t *s)
{
    return is_used(s) && s != active() && last_seq(s) <= ram.acked && !holds_newest(s);
}
/* Oldest first, also across a power cut: a hole inside the retained area would
 * look like lost records. */
static sector_t *oldest_reclaimable(void)
{
    sector_t *best = NULL;
    unsigned i;
    for (i = 0; i < FX_SECTORS; ++i) {
        sector_t *s = &medium.sector[i];
        if (reclaimable(s) && (!best || s->header.first_seq < best->header.first_seq)) best = s;
    }
    return best;
}

static void erase(sector_t *s)
{
    sector_t blank;
    header_t dead;
    memset(&blank, 0xFF, sizeof blank);
    memset(&dead, 0, sizeof dead);
    if (is_used(s)) put(&s->header, &dead, sizeof dead);
    put(s, &blank, sizeof blank);
}

/* A blank sector becomes the active one; erases if needed and allowed. */
static sector_t *open_sector(uint64_t first_seq)
{
    sector_t *s = NULL;
    header_t h;
    unsigned i;
    for (i = 0; i < FX_SECTORS && !s; ++i)
        if (is_blank(&medium.sector[i], sizeof(sector_t))) s = &medium.sector[i];
    if (!s) {
        for (i = 0; i < FX_SECTORS && !s; ++i)
            if (!is_used(&medium.sector[i])) s = &medium.sector[i];
        if (!s) s = oldest_reclaimable();
        if (!s) return NULL;
        erase(s);
    }
    memset(&h, 0, sizeof h);
    h.first_seq = first_seq;
    h.state = USED;
    h.crc = header_crc(&h);
    put(&s->header, &h, sizeof h);
    return s;
}

/* ---- opening ------------------------------------------------------------- */
void fx_format(uint64_t journal_id)
{
    memset(&medium, 0xFF, sizeof medium);
    medium.journal_id = journal_id;
    medium.foreign = 0;
    fault = FAULT_NONE;
    fx_on_write = NULL;
    fx_close();
}

void fx_close(void)
{
    memset(&ram, 0, sizeof ram);
    ram.state = EASY_SYNC_STORE_NOT_READY;
}

static uint64_t max3(uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t m = a > b ? a : b;
    return m > c ? m : c;
}

int fx_open(uint64_t high_water)
{
    static const uint32_t dead = 0;
    uint64_t scanned = 0;
    unsigned i, j;
    fx_close();
    if (medium.foreign) return ram.state = EASY_SYNC_STORE_CLOSED;
    for (i = 0; i < 2; ++i)
        if (medium.mark[i].crc == mark_crc(&medium.mark[i]) && medium.mark[i].seq > ram.acked)
            ram.acked = medium.mark[i].seq;
    if (!active() && high_water) return ram.state = EASY_SYNC_STORE_CLOSED;
    for (i = 0; i < FX_SECTORS; ++i) {
        sector_t *s = &medium.sector[i];
        if (!is_used(s)) continue;
        if (last_seq(s) > scanned) scanned = last_seq(s);
        for (j = 0; j < FX_SLOTS; ++j)     /* a torn slot must never come alive */
            if (s->slot[j].commit != COMMIT && s->slot[j].commit != 0 &&
                !is_blank(&s->slot[j], sizeof(slot_t)))
                put(&s->slot[j].commit, &dead, sizeof dead);
    }
    ram.newest = max3(scanned, high_water, ram.acked);
    return ram.state = EASY_SYNC_STORE_OK;
}

int fx_confirm_loss(uint64_t high_water)
{
    CHECK(ram.state == EASY_SYNC_STORE_CLOSED && !medium.foreign);
    ram.newest = max3(0, high_water, ram.acked);
    CHECK(open_sector(ram.newest + 1u));
    return ram.state = EASY_SYNC_STORE_OK;
}

/* ---- store --------------------------------------------------------------- */
static void enter(void)
{
    CHECK(!power_locked);
    CHECK(!power_in_callback);
    CHECK(ram.state == EASY_SYNC_STORE_OK);
    ++fx_calls;
}

static int next_readable(void *ctx, uint64_t from, uint64_t *seq_out)
{
    uint64_t best = 0;
    unsigned i, j;
    (void)ctx;
    enter();
    for (i = 0; i < FX_SECTORS; ++i)
        for (j = 0; is_used(&medium.sector[i]) && j < FX_SLOTS; ++j) {
            const slot_t *s = &medium.sector[i].slot[j];
            if (is_readable(s) && s->body.seq >= from && (!best || s->body.seq < best))
                best = s->body.seq;
        }
    if (!best) return EASY_SYNC_STORE_NONE;
    *seq_out = best;
    return EASY_SYNC_STORE_OK;
}

static int get_status(void *ctx, easy_sync_store_status_t *out)
{
    uint64_t oldest = 0, unacked = 0;
    unsigned i, j, free_records = 0;
    const sector_t *last;
    (void)ctx;
    CHECK(!power_locked);
    CHECK(!power_in_callback);
    if (ram.state != EASY_SYNC_STORE_OK) return ram.state;
    last = active();
    for (i = 0; i < FX_SECTORS; ++i) {
        const sector_t *s = &medium.sector[i];
        int used = is_used(s);
        if (!used || reclaimable(s)) free_records += FX_SLOTS;
        for (j = 0; used && j < FX_SLOTS; ++j) {
            const slot_t *r = &s->slot[j];
            if (s == last && is_blank(r, sizeof *r)) ++free_records;
            if (r->commit != COMMIT || r->body.seq > ram.newest) continue;
            if (r->body.seq > ram.acked) ++unacked;
            if ((!oldest || r->body.seq < oldest) && is_readable(r)) oldest = r->body.seq;
        }
    }
    memset(out, 0, sizeof *out);
    out->journal_id = medium.journal_id;
    out->oldest_seq = oldest;
    out->newest_seq = ram.newest;
    out->acked_seq = ram.acked;
    out->free_records = free_records;
    out->record_bytes = FX_RECORD_BYTES;
    if (ram.append_locked || ram.ack_failed) out->flags |= EASY_SYNC_FLAG_STORAGE_ERROR;
    if (free_records <= FX_SLOTS) out->flags |= EASY_SYNC_FLAG_NEARLY_FULL;
    if (!free_records) out->flags |= EASY_SYNC_FLAG_FULL;
    if (ram.newest - ram.acked > unacked) out->flags |= EASY_SYNC_FLAG_SEQ_LOST;
    return EASY_SYNC_STORE_OK;
}

static int append(void *ctx, const uint8_t *record, uint64_t *seq_out)
{
    static const uint32_t commit = COMMIT, dead = 0;
    fx_fault_t now = fault;
    slot_t *s;
    body_t b;
    (void)ctx;
    enter();
    if (ram.append_locked) return EASY_SYNC_STORE_IO;
    if (ram.newest == UINT64_MAX) return EASY_SYNC_STORE_FULL;
    s = free_slot(active());
    if (!s) s = free_slot(open_sector(ram.newest + 1u));
    if (!s) return EASY_SYNC_STORE_FULL;
    memset(&b, 0, sizeof b);
    b.seq = ram.newest + 1u;
    memcpy(b.record, record, sizeof b.record);
    b.crc = body_crc(&b);
    if (now != FAULT_NONE && now != FAULT_ACK) fault = FAULT_NONE;
    if (now == FAULT_BODY) b.record[7] ^= 0x10u;       /* the chip wrote it wrong */
    put(&s->body, &b, sizeof b);
    if (s->body.crc != body_crc(&s->body)) {
        put(&s->commit, &dead, sizeof dead);
        return EASY_SYNC_STORE_IO;
    }
    if (now != FAULT_UNSURE_NOT_WRITTEN) put(&s->commit, &commit, sizeof commit);
    if (now == FAULT_UNSURE_WRITTEN || now == FAULT_UNSURE_NOT_WRITTEN) {
        ram.append_locked = 1;                          /* the chip stopped answering */
        return EASY_SYNC_STORE_UNSURE;
    }
    CHECK(is_readable(s));
    *seq_out = ++ram.newest;
    return EASY_SYNC_STORE_OK;
}

static int read_record(void *ctx, uint64_t seq, uint8_t *record)
{
    const slot_t *s = find(seq);
    uint64_t first = UINT64_MAX;
    unsigned i;
    (void)ctx;
    enter();
    CHECK(seq >= 1 && seq <= ram.newest);
    if (s && is_readable(s)) {
        memcpy(record, s->body.record, sizeof s->body.record);
        return EASY_SYNC_STORE_OK;
    }
    for (i = 0; i < FX_SECTORS; ++i)
        if (is_used(&medium.sector[i]) && medium.sector[i].header.first_seq < first)
            first = medium.sector[i].header.first_seq;
    return seq < first && seq <= ram.acked ? EASY_SYNC_STORE_GONE : EASY_SYNC_STORE_BAD;
}

static int persist_ack(void *ctx, uint64_t seq)
{
    mark_t m;
    unsigned at;
    (void)ctx;
    enter();
    CHECK(seq > ram.acked && seq <= ram.newest);
    if (fault == FAULT_ACK) {
        fault = FAULT_NONE;
        ram.ack_failed = 1;
        return EASY_SYNC_STORE_IO;
    }
    /* Never overwrite the mark in force. */
    at = medium.mark[0].crc == mark_crc(&medium.mark[0]) && medium.mark[0].seq == ram.acked;
    memset(&m, 0, sizeof m);
    m.seq = seq;
    m.crc = mark_crc(&m);
    put(&medium.mark[at], &m, sizeof m);
    ram.acked = seq;
    ram.ack_failed = 0;
    return EASY_SYNC_STORE_OK;
}

static int maintain(void *ctx)
{
    sector_t *s;
    unsigned i;
    (void)ctx;
    enter();
    for (i = 0; i < FX_SECTORS; ++i) {
        s = &medium.sector[i];
        if (!is_used(s) && !is_blank(s, sizeof *s)) erase(s);
    }
    while ((s = oldest_reclaimable()) != NULL) erase(s);
    return EASY_SYNC_STORE_OK;
}

const easy_sync_store_t fx_store = {get_status, append, read_record, next_readable, persist_ack, maintain};

/* ---- damage -------------------------------------------------------------- */
void fx_fault(fx_fault_t f) { fault = f; }
void fx_make_foreign(void) { medium.foreign = 1; }
int fx_is_durable(uint64_t seq) { const slot_t *s = find(seq); return s && is_readable(s); }

void fx_damage(uint64_t seq)
{
    slot_t *s = find(seq);
    CHECK(s);
    s->body.record[3] ^= 1u;
}
void fx_lose_from(uint64_t seq)
{
    unsigned i, j;
    for (i = 0; i < FX_SECTORS; ++i) {
        sector_t *s = &medium.sector[i];
        if (!is_used(s)) continue;
        for (j = 0; j < FX_SLOTS; ++j)
            if (s->slot[j].body.seq >= seq) memset(&s->slot[j], 0xFF, sizeof(slot_t));
        if (s->header.first_seq >= seq) memset(s, 0xFF, sizeof *s);
    }
}
void fx_lose_ack(int copies)
{
    unsigned newest = medium.mark[1].crc == mark_crc(&medium.mark[1]) &&
                      (medium.mark[0].crc != mark_crc(&medium.mark[0]) ||
                       medium.mark[1].seq > medium.mark[0].seq);
    memset(&medium.mark[newest], 0xFF, sizeof(mark_t));
    if (copies > 1) memset(medium.mark, 0xFF, sizeof medium.mark);
}
size_t fx_medium_size(void) { return sizeof medium; }
void fx_medium_save(void *to) { memcpy(to, &medium, sizeof medium); }
void fx_medium_load(const void *from) { memcpy(&medium, from, sizeof medium); fx_close(); }
