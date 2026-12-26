#include "nor_store.h"
#include "check.h"
#include <string.h>

easy_sync_nor_ring_t ring;
easy_sync_nor_ring_config_t ring_cfg;
uint8_t ring_record_bytes = 48;
unsigned fx_calls, fx_writes;
void (*fx_on_write)(void);

/* ---- the ring --------------------------------------------------------------- */
void ring_new(uint32_t sector_bytes, uint16_t meta_sectors, uint16_t log_sectors)
{
    uint16_t log_first = (uint16_t)(meta_sectors + 2u);
    nor_new(sector_bytes, (uint16_t)(log_first + log_sectors + 1u), 1, meta_sectors, log_first, log_sectors);
    nor.slot_bytes = ring_record_bytes <= 48 ? 64 : ring_record_bytes <= 112 ? 128 : 256;
    memset(&ring_cfg, 0, sizeof ring_cfg);
    ring_cfg.flash = &nor_flash;
    ring_cfg.flash_ctx = &nor;
    ring_cfg.device_id = NOR_DEVICE;
    ring_cfg.sector_bytes = sector_bytes;
    ring_cfg.meta_first = 1;
    ring_cfg.meta_sectors = meta_sectors;
    ring_cfg.log_first = log_first;
    ring_cfg.log_sectors = log_sectors;
    ring_cfg.record_bytes = ring_record_bytes;
    ring_cfg.nearly_full_records = sector_bytes / nor.slot_bytes - 1u;
    ring_init();
}
void ring_init(void)
{
    nor_power_up();
    memset(&ring, 0xA5, sizeof ring);
    CHECK(easy_sync_nor_ring_init(&ring, &ring_cfg) == EASY_SYNC_OK);
}
void ring_create(uint64_t journal_id, uint64_t floor)
{
    int e;
    unsigned long erases;
    uint64_t old;
    CHECK(easy_sync_nor_ring_open(&ring, NULL, 0) != EASY_SYNC_NOR_OPEN_RETRY);
    old = ring_info().journal_id;
    if (ring_info().result == EASY_SYNC_NOR_OPEN_OK && old == journal_id && ring_status().newest_seq == floor) return;    /* was finished */
    nor.may_destroy = 1;
    CHECK(easy_sync_nor_ring_create_begin(&ring, journal_id, floor, old ? old : EASY_SYNC_NOR_DESTROY_UNKNOWN) == EASY_SYNC_STORE_OK);
    do {
        erases = nor.erases;
        e = easy_sync_nor_ring_create_step(&ring);
        CHECK(nor.erases - erases <= 1);
    } while (e == EASY_SYNC_STORE_NOT_READY);
    CHECK(e == EASY_SYNC_STORE_OK);
    nor.may_destroy = 0;
}
easy_sync_nor_open_t ring_open(uint64_t mark)
{
    easy_sync_nor_mark_t m;
    m.journal_id = NOR_JOURNAL;
    m.seq = mark;
    return easy_sync_nor_ring_open(&ring, &m, 1);
}
easy_sync_nor_open_t ring_open_unmarked(void) { return easy_sync_nor_ring_open(&ring, NULL, 0); }
easy_sync_store_status_t ring_status(void)
{
    easy_sync_store_status_t s;
    CHECK(easy_sync_nor_ring_store.get_status(&ring, &s) == EASY_SYNC_STORE_OK);
    return s;
}
easy_sync_nor_ring_info_t ring_info(void)
{
    easy_sync_nor_ring_info_t i;
    easy_sync_nor_ring_info(&ring, &i);
    return i;
}
easy_sync_nor_ring_stats_t ring_stats(void)
{
    easy_sync_nor_ring_stats_t s;
    easy_sync_nor_ring_stats(&ring, &s);
    return s;
}

/* ---- store_fixture.h ---------------------------------------------------------- */
static uint64_t journal;
static fx_fault_t fault;
static unsigned fault_step;
static int in_call;                /* faults hit append and ACK only, as in ram_store.c */

/* Turns the faults of the fixture into flash faults. */
static nor_fault_t inject(nor_op_t op, uint32_t addr)
{
    if (op != NOR_PROGRAM || fault == FAULT_NONE) return NOR_FINE;
    if (addr / nor.sector_bytes < nor.log_first) {
        if (fault != FAULT_ACK || addr % 64 || addr % nor.sector_bytes < 64) return NOR_FINE;   /* a record */
        fault = FAULT_NONE;
        return NOR_ERROR;
    }
    if (fault == FAULT_ACK || addr % nor.sector_bytes < 64) return NOR_FINE;
    if (addr % 64 == 0) {                          /* a body */
        fault_step = 1;
        if (fault != FAULT_BODY) return NOR_FINE;
        fault = FAULT_NONE;
        return NOR_SILENT;
    }
    if (fault == FAULT_BODY || !fault_step) return NOR_FINE;       /* a dead slot */
    /* Two commits in a row: append tries it twice. Written: the chip did it but
     * reading back fails, see inject_read. */
    if (fault == FAULT_UNSURE_NOT_WRITTEN) {
        if (++fault_step == 3) { fault = FAULT_NONE; fault_step = 0; }
        return NOR_ERROR;
    }
    if (fault_step < 100) fault_step = 100;        /* the second commit goes on counting */
    return NOR_FINE;
}
static nor_fault_t inject_any(nor_op_t op, uint32_t addr)
{
    if (!in_call) return NOR_FINE;
    if (op == NOR_READ && fault == FAULT_UNSURE_WRITTEN && fault_step >= 100) {
        if (++fault_step == 106) { fault = FAULT_NONE; fault_step = 0; }           /* 2 x 3 readings */
        return NOR_ERROR;
    }
    return inject(op, addr);
}

static void enter(void)
{
    CHECK(!power_locked && !power_in_callback);
    CHECK(ring.state == EASY_SYNC_STORE_OK);
    ++fx_calls;
}
static int x_status(void *ctx, easy_sync_store_status_t *s)
{
    (void)ctx;
    CHECK(!power_locked && !power_in_callback);
    return easy_sync_nor_ring_store.get_status(&ring, s);
}
static int x_append(void *ctx, const uint8_t *rec, uint64_t *seq)
{
    unsigned long before = nor.erases;
    int e;
    (void)ctx;
    enter();
    fault_step = 0;
    in_call = 1;
    e = easy_sync_nor_ring_store.append(&ring, rec, seq);
    in_call = 0;
    CHECK(nor.erases - before <= 1);
    return e;
}
static int x_read(void *ctx, uint64_t seq, uint8_t *rec)
{
    (void)ctx;
    enter();
    return easy_sync_nor_ring_store.read(&ring, seq, rec);
}
static int x_next(void *ctx, uint64_t from, uint64_t *seq)
{
    (void)ctx;
    enter();
    return easy_sync_nor_ring_store.next_readable(&ring, from, seq);
}
static int x_ack(void *ctx, uint64_t seq)
{
    int e;
    (void)ctx;
    enter();
    in_call = 1;
    e = easy_sync_nor_ring_store.persist_ack(&ring, seq);
    in_call = 0;
    return e;
}
/* The RAM store erases everything it can in one call. */
static int x_maintain(void *ctx)
{
    unsigned long before;
    int e;
    (void)ctx;
    enter();
    do {
        before = nor.erases;
        e = easy_sync_nor_ring_store.maintain(&ring);
        CHECK(nor.erases - before <= 1);
    } while (e == EASY_SYNC_STORE_OK && nor.erases != before);
    return e;
}
const easy_sync_store_t fx_store = {x_status, x_append, x_read, x_next, x_ack, x_maintain};

void fx_format(uint64_t journal_id)
{
    ring_new((FX_SLOTS + 1u) * 64u, 4, FX_SECTORS);
    ring_cfg.ready_sectors = FX_SECTORS;
    ring_init();
    fault = FAULT_NONE;
    fx_on_write = NULL;
    journal = journal_id;
    ring_create(journal_id, 0);
    nor.fault = inject_any;
    fx_close();
}
void fx_close(void) { in_call = 0; ring_init(); }
int fx_open(uint64_t high_water)
{
    easy_sync_nor_mark_t m;
    fx_close();
    m.journal_id = journal;
    m.seq = high_water;
    return easy_sync_nor_ring_open(&ring, &m, 1) == EASY_SYNC_NOR_OPEN_OK ? EASY_SYNC_STORE_OK : ring.state;
}
int fx_confirm_loss(uint64_t high_water)
{
    CHECK(ring_info().result == EASY_SYNC_NOR_OPEN_LOST && ring.newest >= high_water);
    return easy_sync_nor_ring_confirm_loss(&ring);
}
void fx_fault(fx_fault_t f) { fault = f; }
void fx_make_foreign(void) { ring_cfg.device_id = NOR_DEVICE + 1u; }
static uint32_t where(uint64_t seq) { return nor_find(NOR_DEVICE, journal, seq); }
int fx_is_durable(uint64_t seq) { return where(seq) != 0; }
void fx_damage(uint64_t seq)
{
    CHECK(where(seq));
    nor_raw(where(seq))[11] ^= 1u;
}
void fx_lose_from(uint64_t seq)
{
    uint32_t s, i, a;
    for (s = nor.log_first; s < (uint32_t)nor.log_first + nor.log_sectors; ++s) {
        a = s * nor.sector_bytes;
        if (nor_get32(nor_raw(a + 60)) != 0xA5C35A3Cu) continue;
        if (nor_get64(nor_raw(a + 24)) >= seq) { memset(nor_raw(a), 0xFF, nor.sector_bytes); continue; }
        for (i = 64; i < nor.sector_bytes; i += 64)
            if (nor_get64(nor_raw(a + i)) >= seq) memset(nor_raw(a + i), 0xFF, 64);
    }
}
void fx_lose_ack(int copies)
{
    uint32_t a;
    /* A mark is an ACK: the record that says which journal this is stays. */
    while (nor_meta(&a) && nor_get64(nor_raw(a + 24))) {
        nor_raw(a)[24] ^= 1u;
        if (--copies == 0) break;
        copies = 2;                                /* all */
    }
}
size_t fx_medium_size(void) { return nor_image_size(); }
void fx_medium_save(void *to) { nor_save(to); }
void fx_medium_load(const void *from) { nor_load(from); fx_close(); }
