/* The NOR journal: format, opening, ACK marks, wrapping, bad sectors, hardware
 * errors and reading without opening. Power cuts are in test_nor_power.c. */
#include "nor_store.h"
#include "check.h"
#include <string.h>

#define store easy_sync_nor_ring_store
#define IO    EASY_SYNC_STORE_IO
#define OK    EASY_SYNC_STORE_OK
#define COMMIT 0xA5C35A3Cu
#define NOT(x) (EASY_SYNC_NOR_OPEN_##x)

static uint8_t rec[202], got[202];
static uint8_t *image;
static void busy_until(uint64_t to);
static unsigned export_all(uint64_t device, uint64_t journal, uint64_t *seen);

static void make(uint8_t *p, uint64_t id)
{
    unsigned i;
    for (i = 0; i < ring_record_bytes; ++i) p[i] = (uint8_t)(id >> i % 8u * 8u) ^ (uint8_t)(i * 7u);
}
static int append(uint64_t id)
{
    unsigned long before = nor.erases;
    uint64_t seq = 0;
    int e, expected;
    make(rec, id);
    expected = ring_info().append_ok;
    e = store.append(&ring, rec, &seq);
    CHECK(nor.erases - before <= 1);
    if (!nor.fault && expected) CHECK(e == OK);
    if (!e) CHECK(seq == ring_status().newest_seq);
    return e;
}
static int ack(uint64_t seq) { return store.persist_ack(&ring, seq); }
static int maintain(void)
{
    unsigned long before = nor.erases;
    int e = store.maintain(&ring);
    CHECK(nor.erases - before <= 1);
    return e;
}
static int holds(uint64_t seq, uint64_t id)
{
    make(rec, id);
    return store.read(&ring, seq, got) == OK && !memcmp(got, rec, ring_record_bytes);
}
static void fill(uint64_t from, uint64_t to) { for (; from <= to; ++from) CHECK(append(from) == OK); }
static uint32_t find(uint64_t seq) { return nor_find(NOR_DEVICE, NOR_JOURNAL, seq); }
static uint32_t log_sector(uint32_t i) { return (nor.log_first + i) * nor.sector_bytes; }
static void small(void) { ring_new(256, 4, 4); ring_create(NOR_JOURNAL, 0); }      /* 3 records a sector */
static void keep(void) { free(image); image = malloc(nor_image_size()); CHECK(image); nor_save(image); }
static void back(void) { nor_load(image); nor.fault = NULL; ring_init(); }
static void put(uint32_t a, uint64_t v, unsigned n) { for (; n; --n, v >>= 8) *nor_raw(a++) = (uint8_t)v; }
static void reseal(uint32_t a, int header)
{
    put(a + 56, header ? easy_sync_crc32(nor_raw(a) + 4, 52) : easy_sync_crc32(nor_raw(a), 56), 4);
}

/* ---- setup and format --------------------------------------------------------- */
static void test_init(void)
{
    easy_sync_nor_ring_t r;
    easy_sync_nor_ring_config_t c;
    easy_sync_nor_flash_t f = nor_flash;
    ring_new(256, 4, 4);
    CHECK(sizeof(easy_sync_nor_ring_t) <= 640);
#define BAD_CFG(change) do { c = ring_cfg; change; CHECK(easy_sync_nor_ring_init(&r, &c)); \
        CHECK(easy_sync_nor_ring_open(&r, NULL, 0) == NOT(NEVER)); } while (0)
    BAD_CFG(c.record_bytes = 203; c.sector_bytes = 4096);
    BAD_CFG(c.record_bytes = 255; c.sector_bytes = 4096);
    BAD_CFG(c.record_bytes = 49);                  /* 4 slots of 128 do not fit into 256 */
    BAD_CFG(c.record_bytes = 0);
    BAD_CFG(c.device_id = 0);
    BAD_CFG(c.flash = NULL);
    BAD_CFG(f.erase = NULL; c.flash = &f);
    BAD_CFG(c.sector_bytes = 128);
    BAD_CFG(c.sector_bytes = 4095);
    BAD_CFG(c.sector_bytes = 65536);
    BAD_CFG(c.meta_sectors = 1);
    BAD_CFG(c.log_sectors = 3);
    BAD_CFG(c.log_first = 4);                      /* meta is 1..4 */
    BAD_CFG(c.meta_first = 9);
    CHECK(easy_sync_nor_ring_init(NULL, &ring_cfg) && easy_sync_nor_ring_init(&r, NULL));
    CHECK(!easy_sync_nor_ring_init(&r, &ring_cfg));
    CHECK(append(1) == EASY_SYNC_STORE_NOT_READY && ack(1) == EASY_SYNC_STORE_NOT_READY);
}
/* Every byte on the flash, written down by hand from the specification. */
static void test_format(void)
{
    static const uint8_t header[64] = {
        0x53, 0x41, 0x52, 0x45, 1, 8, 48, 0, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
        0xA8, 0xA7, 0xA6, 0xA5, 0xA4, 0xA3, 0xA2, 0xA1, 1, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 4, 0};
    static const uint8_t meta[56] = {
        3, 0, 0, 0, 1, 8, 48, 2, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
        0xA8, 0xA7, 0xA6, 0xA5, 0xA4, 0xA3, 0xA2, 0xA1, 1, 0, 0, 0, 0, 0, 0, 0,
        6, 0, 4, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t ids[72];
    uint32_t a;
    small();
    CHECK(append(77) == OK && ack(1) == OK);
    a = find(1);
    CHECK(a == log_sector(0) + 64);
    CHECK(!memcmp(nor_raw(log_sector(0)), header, 56));
    CHECK(nor_get32(nor_raw(log_sector(0) + 56)) == easy_sync_crc32(nor_raw(log_sector(0) + 4), 52));
    CHECK(nor_get32(nor_raw(log_sector(0) + 60)) == COMMIT);
    make(rec, 77);
    CHECK(nor_get64(nor_raw(a)) == 1 && !memcmp(nor_raw(a + 8), rec, 48));
    memcpy(ids, header + 8, 16);                   /* device, journal, then the slot */
    memcpy(ids + 16, nor_raw(a), 56);
    CHECK(nor_get32(nor_raw(a + 56)) == easy_sync_crc32(ids, 72) && nor_get32(nor_raw(a + 60)) == COMMIT);
    CHECK(nor_meta(&a) && !memcmp(nor_raw(a), meta, 56));
    CHECK(nor_get32(nor_raw(a + 56)) == easy_sync_crc32(nor_raw(a), 56));
}

/* ---- opening -------------------------------------------------------------------- */
static void refused(easy_sync_nor_open_t why, uint64_t mark)
{
    easy_sync_store_status_t s;
    uint64_t seq;
    nor.read_only = 1;
    ring_init();
    CHECK(ring_open(mark) == why && ring_info().result == why);
    CHECK(store.get_status(&ring, &s) == EASY_SYNC_STORE_CLOSED);
    CHECK(append(1) == EASY_SYNC_STORE_CLOSED && ack(1) == EASY_SYNC_STORE_CLOSED);
    CHECK(maintain() == EASY_SYNC_STORE_CLOSED && store.read(&ring, 1, got) == EASY_SYNC_STORE_CLOSED);
    CHECK(store.next_readable(&ring, 1, &seq) == EASY_SYNC_STORE_CLOSED);
    CHECK(ring_stats().stored == 0 && ring_stats().free_records == 0);
    nor.read_only = 0;
}
static void test_open_results(void)
{
    uint32_t a;
    /* Blank chip. */
    ring_new(256, 4, 4);
    nor.read_only = 1;
    CHECK(ring_open_unmarked() == NOT(EMPTY) && ring_info().journal_id == 0);
    refused(NOT(LOST), 0);                         /* any mark is a trace */
    CHECK(easy_sync_nor_ring_confirm_loss(&ring) == EASY_SYNC_STORE_CLOSED);
    /* The old journal goes on: same id, numbers behind the mark. */
    ring_create(NOR_JOURNAL, 20);
    CHECK(ring_status().newest_seq == 20 && ring_status().journal_id == NOR_JOURNAL);
    CHECK(ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST);
    ring_init();
    CHECK(ring_open_unmarked() == NOT(OK) && ring_status().newest_seq == 20 && ring_status().oldest_seq == 0);
    CHECK(append(21) == OK && holds(21, 21) && ring_status().oldest_seq == 21);
    CHECK(ring_stats().stored == 1 && ring_stats().unacked == 1);
    CHECK(ack(20) == OK && !(ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));

    /* New journal, nothing in it: usable without a mark and with mark 0. */
    small();
    CHECK(ring_open_unmarked() == NOT(OK) && ring_status().newest_seq == 0);
    CHECK(ring_open(0) == NOT(OK) && ring_status().free_records == 12);
    refused(NOT(LOST), 3);

    /* Log gone, meta there. */
    small();
    fill(1, 5);
    CHECK(ack(4) == OK);
    memset(nor_raw(log_sector(0)), 0xFF, 4 * 256);
    refused(NOT(LOST), 0);
    CHECK(ring_info().journal_id == NOR_JOURNAL);
    refused(NOT(LOST), 5);
    CHECK(easy_sync_nor_ring_confirm_loss(&ring) == OK);
    CHECK(ring_status().newest_seq == 5 && ring_status().acked_seq == 4 && (ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
    ring_init();
    CHECK(ring_open_unmarked() == NOT(OK) && ring_status().newest_seq == 5);      /* not asked again */
    CHECK(easy_sync_nor_ring_confirm_loss(&ring) == EASY_SYNC_STORE_CLOSED);
    CHECK(append(6) == OK && holds(6, 6) && ack(5) == OK && !(ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));

    /* Meta gone, log there. */
    small();
    fill(1, 5);
    CHECK(ack(4) == OK);
    memset(nor_raw(256), 0xFF, 4 * 256);
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 0 && ring_status().newest_seq == 5);
    CHECK(ring_status().journal_id == NOR_JOURNAL && holds(5, 5));
    CHECK(ack(4) == OK);
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 4);

    /* Strangers: nothing is written, whatever is found. */
    small();
    fill(1, 5);
    keep();
    ring_cfg.device_id ^= 1u;
    refused(NOT(FOREIGN), 0);
    memset(nor_raw(256), 0xFF, 4 * 256);           /* also from the log alone */
    refused(NOT(FOREIGN), 0);
    ring_cfg.device_id ^= 1u;
    back();
    ring_cfg.log_sectors = 5; nor.log_sectors = 5; /* a larger chip, a smaller one */
    refused(NOT(GEOMETRY), 0);
    ring_cfg.log_sectors = 4; nor.log_sectors = 4;
    ring_init();
    CHECK(ring_open(5) == NOT(OK));
    back();
    CHECK(nor_meta(&a));
    put(a + 4, 2, 1); reseal(a, 0);
    refused(NOT(VERSION), 5);
    CHECK(easy_sync_nor_ring_open(&ring, NULL, 0) == NOT(VERSION));
    back();
    put(log_sector(1) + 4, 9, 1); reseal(log_sector(1), 1);
    refused(NOT(VERSION), 5);
    back();
    put(log_sector(1) + 16, 5, 8); reseal(log_sector(1), 1);
    refused(NOT(MIXED), 5);
    memset(nor_raw(256), 0xFF, 4 * 256);
    refused(NOT(MIXED), 5);
    back();
    memset(nor_raw(256), 0x37, 8 * 256);
    refused(NOT(UNKNOWN), 0);
    ring_create(NOR_JOURNAL + 1u, 0);
    CHECK(ring_status().journal_id == NOR_JOURNAL + 1u && ring_status().newest_seq == 0 && append(1) == OK);
}
static void test_append(void)
{
    uint64_t seq, next;
    small();
    CHECK(ring_status().flags == 0 && ring_status().free_records == 12);
    fill(1, 7);
    for (seq = 1; seq <= 7; ++seq) CHECK(holds(seq, seq));
    for (seq = 7; seq; --seq) CHECK(holds(seq, seq));
    CHECK(store.next_readable(&ring, 1, &next) == OK && next == 1);
    CHECK(store.next_readable(&ring, 8, &next) == EASY_SYNC_STORE_NONE);
    CHECK(ring_stats().stored == 7 && ring_stats().unacked == 7 && ring_stats().free_records == 5);
    /* Closing and opening changes nothing but one slot. */
    ring_init();
    CHECK(ring_open(7) == NOT(OK) && ring_info().last_state == EASY_SYNC_NOR_LAST_OK && !ring_info().discarded_seq);
    CHECK(ring_status().newest_seq == 7 && ring_status().oldest_seq == 1 && ring_stats().free_records == 4);
    fill(8, 11);
    CHECK(append(12) == EASY_SYNC_STORE_FULL && ring_status().free_records == 0);
    CHECK(ring_status().flags == (EASY_SYNC_FLAG_FULL | EASY_SYNC_FLAG_NEARLY_FULL));
    for (seq = 1; seq <= 11; ++seq) CHECK(holds(seq, seq));
    /* Many resets without an append cost nothing. */
    small();
    fill(1, 1);
    for (seq = 0; seq < 50; ++seq) { ring_init(); CHECK(ring_open(1) == NOT(OK)); }
    CHECK(ring_status().free_records == 10);
    /* Lost tail: a new sector says so, also after the next reset. */
    small();
    fill(1, 4);
    ring_init();
    CHECK(ring_open(9) == NOT(OK) && ring_status().newest_seq == 9 && ring_info().last_state == EASY_SYNC_NOR_LAST_NONE);
    CHECK(ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST);
    CHECK(append(10) == OK && holds(10, 10) && holds(4, 4) && store.read(&ring, 7, got) == EASY_SYNC_STORE_BAD);
    CHECK(store.next_readable(&ring, 5, &next) == OK && next == 10);
    CHECK(ring_stats().stored == 5 && ring_stats().unacked == 5);
    ring_init();
    CHECK(ring_open_unmarked() == NOT(OK) && (ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
    CHECK(ring_stats().stored == 5 && ring_stats().unacked == 5);
    CHECK(ack(6) == OK && ring_stats().unacked == 1 && (ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
    CHECK(ack(9) == OK && ring_stats().unacked == 1 && !(ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
}

/* ---- the last record after a cut ------------------------------------------------ */
static void last_is(uint64_t mark, int marked, uint64_t newest, easy_sync_nor_last_t state, uint64_t discarded)
{
    ring_init();
    CHECK((marked ? ring_open(mark) : ring_open_unmarked()) == NOT(OK));
    CHECK(ring_status().newest_seq == newest);
    CHECK(ring_info().last_state == state && ring_info().discarded_seq == discarded);
}
/* Where programming again does settle a bit, opening has to do it: readings that
 * are right today prove nothing about tomorrow. */
static void test_settles(void)
{
    uint32_t a, header;
    unsigned i;
    small();
    fill(1, 5);
    a = find(5);
    header = a - a % 256u;
    nor.policy = NOR_FLIPS_LATER;
    nor.flip_after = 40;
    nor_loosen(a + 60, 4);
    nor_loosen(header + 60, 4);
    last_is(5, 1, 5, EASY_SYNC_NOR_LAST_OK, 0);
    CHECK(!nor_unstable(a + 60, 4) && !nor_unstable(header + 60, 4));
    for (i = 0; i < 100; ++i) CHECK(holds(5, 5));
}
static void test_unstable_last(void)
{
    unsigned p;
    uint32_t a;
    small();
    fill(1, 5);
    keep();
    for (p = 0; p < NOR_POLICIES; ++p) {
        /* Its commit does not settle. */
#define LOOSE() do { back(); nor.policy = (nor_policy_t)p; nor.resettles = 0; nor.flip_after = 10; \
                     a = find(5); nor_loosen(a + 60, 4); } while (0)
        if (p == NOR_RANDOM || p == NOR_ALTERNATE || p == NOR_FLIPS_LATER) {
            /* NOR_RANDOM and NOR_ALTERNATE: never a whole commit. */
            LOOSE();
            last_is(4, 1, 4, EASY_SYNC_NOR_LAST_OK, 5);            /* never published */
            CHECK(append(55) == OK && holds(5, 55));               /* the number is used again */
            ring_init();
            CHECK(ring_open(5) == NOT(OK) && holds(5, 55));
            LOOSE();
            last_is(5, 1, 5, EASY_SYNC_NOR_LAST_UNREADABLE, 0);    /* published */
            CHECK(store.read(&ring, 5, got) == EASY_SYNC_STORE_BAD);
            CHECK(append(6) == OK && ring_status().newest_seq == 6 && holds(6, 6));
            LOOSE();
            last_is(0, 0, 5, EASY_SYNC_NOR_LAST_UNREADABLE, 0);    /* nobody knows */
            CHECK(append(6) == OK && ring_status().newest_seq == 6);
            CHECK(ring_status().flags == 0);
        }
        /* Good while opening, bad afterwards: reported, and the number stays used. */
        if (p != NOR_FLIPS_LATER) continue;
        LOOSE();
        nor.flip_after = 40;
        last_is(4, 1, 5, EASY_SYNC_NOR_LAST_OK, 0);
        CHECK(append(6) == OK && holds(6, 6));
        while (store.read(&ring, 5, got) == OK) {}
        CHECK(store.read(&ring, 5, got) == EASY_SYNC_STORE_BAD);
        CHECK(ring_status().newest_seq == 6);
        ring_init();
        nor.flip_after = 0;
        CHECK(ring_open_unmarked() == NOT(OK) && ring_status().newest_seq == 6 && holds(6, 6));
        LOOSE();
        nor.flip_after = 0;                        /* published earlier, bad from the start */
        last_is(5, 1, 5, EASY_SYNC_NOR_LAST_UNREADABLE, 0);
        last_is(0, 0, 5, EASY_SYNC_NOR_LAST_UNREADABLE, 0);
        CHECK(append(6) == OK && ring_status().newest_seq == 6);
    }
    /* Commit right, record wrong: damaged, not dead. */
    back();
    nor_raw(find(5))[20] ^= 4u;
    last_is(4, 1, 5, EASY_SYNC_NOR_LAST_UNREADABLE, 0);
    CHECK(append(6) == OK && ring_status().newest_seq == 6);
    /* The header of a new, empty tail does not settle. */
    small();
    fill(1, 3);
    CHECK(append(4) == OK);
    memset(nor_raw(find(4)), 0xFF, 64);
    nor.policy = NOR_FLIPS_LATER;
    nor.flip_after = 10;
    nor.resettles = 0;
    nor_loosen(log_sector(1) + 60, 4);
    last_is(3, 1, 3, EASY_SYNC_NOR_LAST_OK, 0);
    CHECK(append(4) == OK && append(5) == OK && holds(4, 4) && holds(5, 5) && holds(3, 3));
    /* The newest ACK mark does not settle: it counts, and is written again before
     * anything is erased because of it. */
    small();
    fill(1, 9);
    CHECK(ack(9) == OK && nor_meta(&a));
    nor.policy = NOR_FLIPS_LATER;
    nor.flip_after = 10;
    nor.resettles = 0;
    nor_loosen(a + 60, 4);
    ring_init();
    CHECK(ring_open(9) == NOT(OK) && ring_status().acked_seq == 9);
    fill(10, 14);
    CHECK(nor_meta(&a) && !nor_unstable(a, 64) && nor_acked() == 9);
}

/* ---- ACK marks and meta ------------------------------------------------------------ */
static void test_ack(void)
{
    uint64_t seq;
    uint32_t a;
    unsigned long programs;
    unsigned i;
    small();
    fill(1, 9);
    programs = nor.programs;
    CHECK(ack(0) == OK && ack(10) == IO && ack(UINT64_MAX) == IO && nor.programs == programs);
    for (seq = 1; seq <= 9; ++seq) {               /* through several meta sectors */
        CHECK(ack(seq) == OK && ring_status().acked_seq == seq && nor_acked() == seq);
        programs = nor.programs;
        CHECK(ack(seq) == OK && ack(seq - 1) == OK && nor.programs == programs);
        CHECK(ring_stats().unacked == 9 - seq);
        if (seq % 4 == 0) { ring_init(); CHECK(ring_open(9) == NOT(OK) && ring_status().acked_seq == seq); }
    }
    /* A failed mark: the old one stays, the error shows, the next one clears it. */
    small();
    fill(1, 5);
    CHECK(ack(2) == OK && nor_meta(&a));
    keep();
    nor_raw(a)[0] ^= 1u;                           /* newest gone: the one before counts */
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 0);
    CHECK(ack(3) == OK && ring_status().acked_seq == 3);
    /* The list of bad sectors moves along through all meta sectors and resets. */
    back();
    CHECK(ring_open(5) == NOT(OK));
    ring.bad[0] = 9;
    for (i = 0; i < 40; ++i) {
        CHECK(append(100 + i) == OK && ack(ring_status().newest_seq) == OK);
        if (i % 7 == 0) { seq = ring_status().newest_seq; ring_init(); CHECK(ring_open(seq) == NOT(OK) && maintain() == OK && maintain() == OK); }
        CHECK(ring_stats().bad_sectors == 1 && nor_meta(&a) && nor_get32(nor_raw(a + 36)) == 0xFFFF0009u);
    }
    for (i = 1; i <= 4; ++i) CHECK(nor_sector_erases((uint16_t)i) >= 3);
}
static nor_op_t fail_op;
static uint32_t fail_from, fail_to;
static nor_fault_t fail_kind;
static long fail_count = -1;       /* -1: for ever */
static nor_fault_t fail_there(nor_op_t op, uint32_t addr)
{
    if (op != fail_op || addr < fail_from || addr >= fail_to || !fail_count) return NOR_FINE;
    if (fail_count > 0) --fail_count;
    return fail_kind;
}
static void fail(nor_op_t op, uint32_t sector, uint32_t sectors, nor_fault_t kind, long count)
{
    fail_op = op;
    fail_from = sector * nor.sector_bytes;
    fail_to = (sector + sectors) * nor.sector_bytes;
    fail_kind = kind;
    fail_count = count;
    nor.fault = fail_there;
}
static void test_ack_faults(void)
{
    int kind, n;
    for (kind = NOR_ERROR; kind <= NOR_SILENT; ++kind)
        for (n = 1; n <= 6; ++n) {
            small();
            fill(1, 5);
            CHECK(ack(2) == OK);
            fail(NOR_PROGRAM, 1, 4, (nor_fault_t)kind, n);
            while (ack(4) != OK) {
                CHECK(ring_status().acked_seq == 2 && (ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
                CHECK(holds(5, 5) && append(9) == OK);             /* the log still works */
                CHECK(--n > -20);
                if (n < 0) n = 0;
            }
            CHECK(ring_status().acked_seq == 4 && !ring_status().flags);
            ring_init();
            CHECK(ring_open_unmarked() == NOT(OK) && ring_status().acked_seq == 4);
            n = n < 1 ? 7 : n;
        }
}

/* ---- going round -------------------------------------------------------------------- */
static void go_round(uint32_t sector_bytes, uint16_t sectors, unsigned laps, unsigned ack_every)
{
    uint64_t seq, total, next;
    uint32_t per = sector_bytes / (ring_record_bytes <= 48 ? 64u : ring_record_bytes <= 112 ? 128u : 256u) - 1u, i, low = UINT32_MAX, high = 0;
    easy_sync_nor_ring_stats_t s;
    ring_new(sector_bytes, 4, sectors);
    ring_create(NOR_JOURNAL, 0);
    total = (uint64_t)per * sectors * laps + per / 2u + 1u;
    for (seq = 1; seq <= total; ++seq) {
        CHECK(append(seq) == OK);
        if (seq % ack_every == 0) {
            CHECK(ack(seq - ack_every / 2u) == OK);
            CHECK(maintain() == OK && maintain() == OK);
            s = ring_stats();
            CHECK(s.unacked == ack_every / 2u && s.stored >= s.unacked && s.stored <= per * sectors);
            CHECK(holds(seq, seq) && holds(seq - ack_every / 2u + 1u, seq - ack_every / 2u + 1u));
            CHECK(ring_status().oldest_seq == seq - s.stored + 1u);
        }
    }
    seq = ring_status().newest_seq;
    CHECK(seq == total);
    ring_init();
    nor.reads = 0;
    CHECK(ring_open(seq) == NOT(OK) && ring_status().newest_seq == seq);
    CHECK(ring_status().flags == 0);
    printf("  %u x %u: %u laps, %lu erases, %u by append, open %lu reads\n", (unsigned)sectors, (unsigned)sector_bytes,
           laps, nor.erases, (unsigned)ring_stats().append_erases, nor.reads);
    next = ring_status().oldest_seq;
    CHECK(store.read(&ring, next - 1u, got) == EASY_SYNC_STORE_GONE);
    for (; next <= seq; next += per / 2u + 1u) CHECK(holds(next, next));
    for (i = 0; i < sectors; ++i) {
        uint32_t e = nor_sector_erases((uint16_t)(nor.log_first + i));
        if (e < low) low = e;
        if (e > high) high = e;
    }
    CHECK(low + 1u >= laps && high - low <= 1);    /* even wear */
}
static void test_wrap(void)
{
    go_round(256, 4, 20, 2);
    go_round(256, 5, 9, 4);
    go_round(4096, 8, 3, 100);
}
/* Behind an old mark everything fills up, then one ACK frees it. */
static void test_full(void)
{
    uint64_t seq, cap, first;
    unsigned lap;
    small();
    seq = 0;
    for (lap = 0; lap < 5; ++lap) {
        cap = ring_status().free_records;
        first = seq;
        while (append(seq + 1) == OK) ++seq;
        /* The sector of the last record comes free as soon as there is a newer one. */
        CHECK(seq - first == cap + (lap ? 3u : 0u) && ring_status().free_records == 0 && ring_stats().unacked >= 9);
        CHECK(append(1) == EASY_SYNC_STORE_FULL && maintain() == OK && append(1) == EASY_SYNC_STORE_FULL);
        CHECK(ack(seq - 10) == OK || seq < 12);
        CHECK(ack(seq) == OK && ring_stats().unacked == 0 && ring_status().free_records == 9);
        CHECK(holds(seq, seq) && maintain() == OK && holds(seq, seq));
    }
    CHECK(ring_stats().append_erases >= 5);
}
/* Dead slots everywhere: numbers stay contiguous. */
/* Each of these keeps one rule that random power cuts hardly ever need. */
static uint32_t no_commit_from, no_commit_to;
static nor_fault_t no_commit(nor_op_t op, uint32_t addr)
{
    return op == NOR_PROGRAM && addr % 64u == 60u && addr >= no_commit_from && addr < no_commit_to ? NOR_SILENT : NOR_FINE;
}
static nor_fault_t no_first_record(nor_op_t op, uint32_t addr)
{
    return op == NOR_PROGRAM && addr == log_sector(1) + 64u ? NOR_SILENT : NOR_FINE;
}
static void test_single_rules(void)
{
    uint32_t a, b;
    unsigned i;
    /* A commit that did not arrive: UNSURE, then nothing more until it is opened again. */
    small();
    fill(1, 4);
    no_commit_from = log_sector(0);
    no_commit_to = log_sector(4);
    nor.fault = no_commit;
    CHECK(append(5) == EASY_SYNC_STORE_UNSURE);
    nor.fault = NULL;
    i = (unsigned)nor.programs;
    CHECK(append(5) == IO && maintain() == IO && nor.programs == i && ring_status().newest_seq == 4);
    CHECK(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
    ring_init();
    CHECK(ring_open(4) == NOT(OK) && ring_status().newest_seq == 4 && ring_info().discarded_seq == 5);
    CHECK(append(55) == OK && holds(5, 55) && !ring_status().flags);

    /* All ACKed, and the tail is still empty: the last record is in another sector,
     * which has to stay. */
    small();
    ring_cfg.ready_sectors = 4;
    ring_init();
    CHECK(ring_open(0) == NOT(OK));
    fill(1, 3);
    CHECK(ack(3) == OK);
    for (i = 0; i < 10; ++i) CHECK(maintain() == OK);
    nor.fault = no_first_record;
    CHECK(append(999) == IO);
    nor.fault = NULL;
    for (i = 0; i < 10; ++i) CHECK(maintain() == OK && holds(3, 3));
    CHECK(append(4) == OK && holds(4, 4));

    /* No ACK can be written: the one in force survives, however often it is tried. */
    small();
    fill(1, 5);
    CHECK(ack(2) == OK && nor_meta(&a));
    no_commit_from = 256u;
    no_commit_to = 5 * 256u;
    nor.fault = no_commit;
    for (i = 0; i < 60; ++i) CHECK(ack(4) == IO && nor_meta(&b) && a == b);
    nor.fault = NULL;
    CHECK(ack(4) == OK && nor_acked() == 4);

    /* The ACK in force read well while opening and goes bad later. */
    small();
    fill(1, 5);
    CHECK(ack(4) == OK && nor_meta(&a));
    nor.policy = NOR_FLIPS_LATER;
    nor.resettles = 0;
    nor.flip_after = 40;
    nor_loosen(a + 60, 4);
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 4 && nor_meta(&b) && a != b);
    CHECK(!nor_unstable(b, 64));
    nor.flip_after = 0;
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 4);

    /* It could not be written again while opening: the next ACK does it, even one that
     * is not new. */
    small();
    fill(1, 5);
    CHECK(ack(4) == OK && nor_meta(&a));
    ring_init();
    fail(NOR_PROGRAM, 1, 4, NOR_ERROR, -1);
    CHECK(ring_open(5) == NOT(OK) && ring_status().acked_seq == 4);
    CHECK(ack(4) == IO && nor_meta(&b) && a == b);
    nor.fault = NULL;
    CHECK(ack(4) == OK && nor_meta(&b) && a != b);

    /* A header that was given up, with records behind it. */
    small();
    fill(1, 5);
    memset(nor_raw(log_sector(1)), 0, 64);
    ring_init();
    CHECK(ring_open(5) == NOT(OK) && ring_status().newest_seq == 5 && ring_info().last_state == EASY_SYNC_NOR_LAST_OK);
    for (i = 1; i <= 5; ++i) CHECK(holds(i, i));
    CHECK(append(6) == OK && holds(6, 6));
}
/* The ERASED mark says nothing about a sector that holds data. */
static void test_erased_mark(void)
{
    unsigned p, s;
    unsigned long erases;
    uint64_t seq;
    small();
    /* It is written once more together with the header. */
    fill(1, 3);
    CHECK(maintain() == OK && maintain() == OK);
    CHECK(nor_get32(nor_raw(log_sector(1))) == 0x45524153u);
    nor_loosen(log_sector(1), 4);
    nor.policy = NOR_FLIPS_LATER;                  /* it still reads right */
    nor.flip_after = 1000;
    erases = nor.erases;
    fill(4, 5);
    CHECK(nor.erases == erases && nor_find(NOR_DEVICE, NOR_JOURNAL, 4) == log_sector(1) + 64);
    CHECK(!nor_unstable(log_sector(1), 64));
    for (p = 0; p <= NOR_POLICIES; ++p)
        for (s = 0; s < 4; ++s) {
            small();
            fill(1, 11);
            CHECK(ack(5) == OK);
            if (p == NOR_POLICIES) memset(nor_raw(log_sector(s)), 0, 4);
            else {
                nor.policy = (nor_policy_t)p;
                nor.flip_after = 20;
                nor_make_unstable(log_sector(s), 4);
            }
            ring_init();
            CHECK(ring_open(11) == NOT(OK) && ring_status().newest_seq == 11 && ring_status().oldest_seq == 1);
            CHECK(!ring_status().flags || ring_status().flags == EASY_SYNC_FLAG_NEARLY_FULL || ring_status().flags == (EASY_SYNC_FLAG_NEARLY_FULL | EASY_SYNC_FLAG_FULL));
            for (seq = 1; seq <= 11; ++seq) CHECK(holds(seq, seq));
            for (seq = 12; seq <= 60; ++seq) {     /* and the sector is used again */
                CHECK(append(seq) == OK && holds(seq, seq) && holds(seq - 1, seq - 1) && ack(seq - 1) == OK);
                if (seq % 5 == 0) CHECK(maintain() == OK);
            }
        }
}
/* A header behind the tail that was cut must be gone for good before the tail is used
 * on: it carries the number of the next record. Here: one record in sector 0, and
 * sector 1 was being opened for record 2. */
static void cut_header(void)
{
    small();
    fill(1, 1);
    memcpy(nor_raw(log_sector(1)), nor_raw(log_sector(0)), 64);
    put(log_sector(1) + 24, 2, 8);
    reseal(log_sector(1), 1);
}
static void test_cut_header(void)
{
    unsigned kind, before, k;
    uint64_t seq;
    for (kind = 0; kind < 3; ++kind) {
        cut_header();
        if (kind == 0) memset(nor_raw(log_sector(1) + 60), 0xFF, 4);       /* no commit yet */
        else nor_make_unstable(log_sector(1), 64);
        nor.policy = NOR_RANDOM;
        nor.resettles = kind != 2;                 /* 2: zeros do not hold */
        ring_init();
        CHECK(ring_open(1) == NOT(OK) && ring_status().newest_seq == 1 && ring.tail == 0);
        before = nor_sector_erases((uint16_t)(nor.log_first + 1));
        if (kind != 2) {
            for (k = 0; k < 64; ++k) CHECK(*nor_raw(log_sector(1) + k) == 0);
            CHECK(!nor_unstable(log_sector(1), 64));
        }
        CHECK(append(2) == OK && holds(2, 2) && find(2) == log_sector(0) + 192);
        CHECK(nor_sector_erases((uint16_t)(nor.log_first + 1)) == before + (kind == 2));
        CHECK(!nor_unstable(log_sector(1), 64));
        for (seq = 3; seq <= 8; ++seq) CHECK(append(seq) == OK);
        ring_init();
        CHECK(ring_open(8) == NOT(OK));
        for (seq = 1; seq <= 8; ++seq) CHECK(holds(seq, seq));
    }
    /* The commit starts to read right after k readings, whenever that is. */
    for (k = 0; k <= 60; ++k) {
        cut_header();
        nor_loosen(log_sector(1) + 60, 4);
        memset(nor_raw(log_sector(1) + 60), 0xFF, 4);
        nor.policy = NOR_FLIPS_LATER;
        nor.flip_after = k;
        ring_init();
        CHECK(ring_open(1) == NOT(OK) && ring_status().newest_seq == 1 && append(2) == OK);
        nor.flip_after = 0;                        /* now it always does */
        ring_init();
        CHECK(ring_open(2) == NOT(OK) && ring_status().newest_seq == 2 && holds(1, 1) && holds(2, 2));
    }
}
/* What becomes of a slot in the tail whose record is good and whose commit is not.
 * The table in design_s4.md, section 3.6. */
static void test_commit_table(void)
{
    enum { DROP, SAVE, KEEP };                     /* number used again; record good again; number kept */
    static const struct { uint32_t commit; int never, may_be, published; } row[] = {
        {0xFFFFFFFFu, DROP, SAVE, SAVE},           /* not begun */
        {COMMIT | 0x00000F0Fu, DROP, SAVE, SAVE},  /* cut */
        {COMMIT & ~0x04u, DROP, KEEP, KEEP},       /* a bit has failed */
        {COMMIT & 0xFFFF0000u, DROP, DROP, KEEP},  /* removal cut */
        {COMMIT & ~0x0Cu, DROP, DROP, KEEP},
        {0, DROP, DROP, KEEP}};                    /* removed */
    static const struct { int marked; uint64_t mark, acked; int column; } col[] = {
        {1, 4, 0, 0}, {1, 4, 4, 0}, {1, 0, 0, 0},
        {0, 0, 0, 1}, {0, 0, 4, 1},
        {1, 5, 0, 2}, {1, 5, 5, 2}, {1, 4, 5, 2}, {0, 0, 5, 2}};
    unsigned i, k, again;
    uint32_t a;
    int want;
    for (i = 0; i < sizeof row / sizeof *row; ++i)
        for (k = 0; k < sizeof col / sizeof *col; ++k) {
            want = col[k].column == 0 ? row[i].never : col[k].column == 1 ? row[i].may_be : row[i].published;
            small();
            fill(1, 5);
            if (col[k].acked) CHECK(ack(col[k].acked) == OK);
            a = find(5);
            put(a + 60, row[i].commit, 4);
            for (again = 0; again < 3; ++again) {  /* every later opening agrees */
                ring_init();
                CHECK((col[k].marked ? ring_open(col[k].mark) : ring_open_unmarked()) == NOT(OK));
                CHECK(ring_status().newest_seq == (want == DROP ? 4 : 5));
                if (want == SAVE) CHECK(holds(5, 5) && ring_info().last_state == EASY_SYNC_NOR_LAST_OK);
                if (want == KEEP) CHECK(store.read(&ring, 5, got) == EASY_SYNC_STORE_BAD && ring_info().last_state != EASY_SYNC_NOR_LAST_OK);
                if (want == KEEP && row[i].commit) CHECK(nor_get32(nor_raw(a + 60)) & COMMIT);       /* not killed */
                if (want == DROP) CHECK(!(nor_get32(nor_raw(a + 60)) & COMMIT));
            }
            CHECK(append(66) == OK && ring_status().newest_seq == (want == DROP ? 5 : 6));
            CHECK(holds(ring_status().newest_seq, 66) && holds(4, 4));
        }
}
/* A record that cannot be read: the flag and its reason show, append goes on. */
static uint32_t dumb_at;
static nor_fault_t dumb(nor_op_t op, uint32_t addr) { return op == NOR_READ && addr - addr % 64u == dumb_at ? NOR_ERROR : NOR_FINE; }
static void test_fault_reasons(void)
{
    uint64_t seq;
    unsigned i, kind;
    for (kind = 0; kind < 2; ++kind) {
        ring_new(256, 4, 8);
        ring_create(NOR_JOURNAL, 0);
        fill(1, 8);
        CHECK(ring_info().faults == 0 && ring_info().append_ok);
        if (kind) nor_make_unstable(find(2), 64);
        else { dumb_at = find(2); nor.fault = dumb; }
        CHECK(store.read(&ring, 2, got) == IO);
        CHECK(ring_status().flags == EASY_SYNC_FLAG_STORAGE_ERROR && ring_info().faults == EASY_SYNC_NOR_FAULT_READ && ring_info().append_ok);
        for (seq = 9; seq <= 24; ++seq) {
            CHECK(ring_info().append_ok && append(seq) == OK && holds(seq, seq));
            if (seq < 24) (void)store.read(&ring, 2, got);
            if (!kind) CHECK(ring_info().faults == EASY_SYNC_NOR_FAULT_READ && (ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
        }
        CHECK(append(25) == EASY_SYNC_STORE_FULL && !ring_info().append_ok);
        CHECK(ack(23) == OK && ring_info().append_ok);
        busy_until(100);                           /* goes past it, or gives the sector up */
        CHECK(ring_info().append_ok && !ring_status().flags);
    }
    /* The other reasons. */
    small();
    fill(1, 4);
    no_commit_from = log_sector(0);
    no_commit_to = log_sector(4);
    nor.fault = no_commit;
    CHECK(append(5) == EASY_SYNC_STORE_UNSURE && ring_info().faults == EASY_SYNC_NOR_FAULT_UNSURE && !ring_info().append_ok);
    small();
    fill(1, 4);
    fail(NOR_PROGRAM, 1, 4, NOR_ERROR, -1);
    CHECK(ack(2) == IO && ring_info().faults == EASY_SYNC_NOR_FAULT_ACK && ring_info().append_ok && append(5) == OK);
    small();
    for (i = 0; i < 10; ++i) ring.bad[i] = (uint16_t)(100 + i);
    CHECK(ring_info().faults == EASY_SYNC_NOR_FAULT_LIST && ring_info().append_ok);
    small();
    ring.bad[0] = 1; ring.bad[1] = 2; ring.bad[2] = 3;
    CHECK(ring_info().faults == EASY_SYNC_NOR_FAULT_META && ring_info().append_ok);
    ring_new(256, 4, 24);                          /* nothing can be erased: good until the space is used */
    ring_create(NOR_JOURNAL, 0);
    busy_until(100);
    fail(NOR_ERASE, 0, nor.sectors, NOR_ERROR, -1);
    for (i = 0; i < 60; ++i) {
        int ok = ring_info().append_ok, e = append(ring_status().newest_seq + 1);
        if (i > 40) CHECK(!ok && e == IO && (ring_info().faults & EASY_SYNC_NOR_FAULT_CHIP));
    }
    nor.fault = NULL;
    for (i = 0; i < 10 && !ring_info().append_ok; ++i) (void)maintain();
    CHECK(ring_info().append_ok);
    ring_init();
    CHECK(!ring_info().append_ok && !ring_info().faults);
}
/* Restarting for ever wears nothing in the log, and meta only a little. */
static void test_restarts(void)
{
    unsigned long log, all_erases;
    unsigned i, s, meta;
    ring_new(4096, 4, 6);
    ring_create(NOR_JOURNAL, 0);
    fill(1, 150);
    CHECK(ack(140) == OK);
    for (i = 0; i < 4; ++i) CHECK(maintain() == OK);
    for (s = 0, log = 0; s < 6; ++s) log += nor_sector_erases((uint16_t)(nor.log_first + s));
    all_erases = nor.erases;
    for (i = 0; i < 1000; ++i) { ring_init(); CHECK(ring_open(150) == NOT(OK) && ring_status().newest_seq == 150); }
    meta = (unsigned)(nor.erases - all_erases);
    for (s = 0; s < 6; ++s) log -= nor_sector_erases((uint16_t)(nor.log_first + s));
    CHECK(log == 0 && meta <= 1000 / 31 + 1);     /* two of 63 places each time: one is not trusted, one is written */
    printf("  1000 restarts: 0 log erases, %u meta erases\n", meta);
    CHECK(append(151) == OK && holds(151, 151) && holds(150, 150));
    /* append still helps itself, without maintain. */
    small();
    for (i = 1; i <= 100; ++i) {
        CHECK(append(i) == OK && ack(i) == OK);
        meta = ring_stats().append_erases;
        if (i % 10 == 0) { CHECK(i < 20 || meta > 0); ring_init(); CHECK(ring_open(i) == NOT(OK)); }
    }
}
/* Every size of record, down to the byte. */
static void test_sizes(void)
{
    static const struct { uint8_t record; uint32_t slot; } size[] = {{1, 64}, {48, 64}, {49, 128}, {112, 128}, {113, 256}, {202, 256}};
    uint8_t b[16 + 256];
    unsigned i, k, n;
    uint32_t a;
    uint64_t seq, seen, next;
    for (i = 0; i < sizeof size / sizeof *size; ++i) {
        n = size[i].slot;
        ring_record_bytes = size[i].record;
        ring_new(n * 4u, 4, 5);
        CHECK(nor.slot_bytes == n);
        ring_create(NOR_JOURNAL, 0);
        fill(1, 3);
        /* seq, record, zeros, CRC, commit; the header takes the first slot. */
        a = log_sector(0) + n;
        make(rec, 1);
        CHECK(nor_get64(nor_raw(a)) == 1 && !memcmp(nor_raw(a + 8), rec, ring_record_bytes));
        for (k = 8u + ring_record_bytes; k < n - 8; ++k) CHECK(*nor_raw(a + k) == 0);
        put(log_sector(4) + n, NOR_DEVICE, 8);     /* scratch */
        for (k = 0; k < 8; ++k) { b[k] = (uint8_t)((uint64_t)NOR_DEVICE >> 8 * k); b[8 + k] = (uint8_t)((uint64_t)NOR_JOURNAL >> 8 * k); }
        memset(nor_raw(log_sector(4) + n), 0xFF, 8);
        memcpy(b + 16, nor_raw(a), n - 8);
        CHECK(nor_get32(nor_raw(a + n - 8)) == easy_sync_crc32(b, n + 8) && nor_get32(nor_raw(a + n - 4)) == COMMIT);
        CHECK(nor_raw(log_sector(0))[6] == size[i].record && nor_get32(nor_raw(log_sector(0) + 60)) == COMMIT);
        CHECK(nor_get32(nor_raw(log_sector(0) + 56)) == easy_sync_crc32(nor_raw(log_sector(0) + 4), 52));
        for (k = 64; k < n; ++k) CHECK(*nor_raw(log_sector(0) + k) == 0xFF);
        CHECK(nor_meta(&a) && nor_raw(a)[6] == size[i].record && a % 64 == 0);
        /* Full, opened again, damaged, a dead slot, read from outside. */
        CHECK(ring_status().record_bytes == size[i].record && ring_status().free_records == 12);
        fill(4, 15);
        CHECK(append(16) == EASY_SYNC_STORE_FULL);
        CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 15 && seen == 0xFFFE);
        keep();
        nor_raw(log_sector(1))[9] ^= 1u;           /* no header */
        nor_raw(find(8))[7 + ring_record_bytes] ^= 0x80u;      /* the last byte of a record */
        ring_init();
        CHECK(ring_open(15) == NOT(OK) && store.read(&ring, 8, got) == EASY_SYNC_STORE_BAD && ring_status().flags != 0);
        CHECK(store.next_readable(&ring, 8, &next) == OK && next == 9);
        for (seq = 1; seq <= 15; ++seq) if (seq != 8) CHECK(holds(seq, seq));
        CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 14 && seen == 0xFEFE);
        back();
        CHECK(ring_open(15) == NOT(OK) && ack(8) == OK);
        fail(NOR_PROGRAM, nor.log_first, nor.log_sectors, NOR_SILENT, 1);
        (void)append(999);
        nor.fault = NULL;
        while (ring_status().newest_seq < 18) CHECK(append(ring_status().newest_seq + 1) == OK || ack(ring_status().newest_seq) == OK);
        CHECK(holds(18, 18) && holds(17, 17));
        /* The last record cut before its commit. */
        a = find(18);
        memset(nor_raw(a + n - 4), 0xFF, 4);
        ring_init();
        CHECK(ring_open(18) == NOT(OK) && holds(18, 18));
        memset(nor_raw(a + n - 4), 0xFF, 4);
        ring_init();
        CHECK(ring_open(17) == NOT(OK) && ring_status().newest_seq == 17 && ring_info().discarded_seq == 18);
        CHECK(append(77) == OK && holds(18, 77));
        /* Another size of the same slot is another geometry. */
        ring_cfg.record_bytes = (uint8_t)(size[i].record == 1 ? 2 : size[i].record - 1);
        if (size[i].record != 49 && size[i].record != 113) { refused(NOT(GEOMETRY), 18); CHECK(ring_info().journal_id == NOR_JOURNAL); }
        go_round(n * 4u, 4, 6, 2);
        go_round(4096, 6, 3, 10);
    }
    ring_record_bytes = 48;
}
/* What may be destroyed, and with which permission. */
static int begin_create(uint64_t id, uint64_t floor, uint64_t destroy)
{
    unsigned long programs = nor.programs, erases = nor.erases;
    int e = easy_sync_nor_ring_create_begin(&ring, id, floor, destroy);
    CHECK(nor.programs == programs && nor.erases == erases && (e == OK || e == EASY_SYNC_STORE_CLOSED));
    return e == OK;
}
#define ANY EASY_SYNC_NOR_DESTROY_UNKNOWN
static void needs(easy_sync_nor_open_t why, uint64_t permission)
{
    ring_init();
    CHECK(!begin_create(7, 0, permission));        /* not opened */
    CHECK(ring_open_unmarked() == why && ring_info().journal_id == (permission == ANY ? 0 : permission));
    CHECK(!begin_create(7, 0, 0) && !begin_create(7, 0, 99) && !begin_create(7, 0, permission == ANY ? NOR_JOURNAL : ANY));
    CHECK(ring_info().result == why);
    if (permission != ANY) CHECK(!begin_create(permission, 0, permission));        /* not the same id again */
    CHECK(begin_create(7, 0, permission));
}
static void test_create_guard(void)
{
    uint32_t a, b;
    unsigned i;
    int e;
    /* Records without ACK. */
    small();
    fill(1, 5);
    CHECK(ack(4) == OK && !begin_create(7, 0, 0) && !begin_create(7, 0, 99) && !begin_create(7, 0, ANY));
    CHECK(holds(5, 5) && append(6) == OK);         /* refused: the journal goes on */
    CHECK(!begin_create(NOR_JOURNAL, 6, NOR_JOURNAL) && !begin_create(ANY, 0, NOR_JOURNAL));
    CHECK(begin_create(7, 0, NOR_JOURNAL));
    /* All of them ACKed, or none yet. */
    small();
    CHECK(begin_create(7, 0, 0));
    small();
    fill(1, 5);
    CHECK(ack(5) == OK && !begin_create(NOR_JOURNAL, 0, 0) && begin_create(7, 0, 0));
    /* UNSURE: open again first. */
    small();
    CHECK(append(1) == OK && ack(1) == OK);
    no_commit_from = log_sector(0);
    no_commit_to = log_sector(4);
    nor.fault = no_commit;
    CHECK(append(2) == EASY_SYNC_STORE_UNSURE && !begin_create(7, 0, 0) && !begin_create(7, 0, NOR_JOURNAL));
    nor.fault = NULL;
    /* Everything that is not ours or not understood. */
    small();
    fill(1, 5);
    CHECK(ack(5) == OK);
    keep();
    ring_cfg.device_id ^= 1u;
    needs(NOT(FOREIGN), NOR_JOURNAL);
    memset(nor_raw(256), 0xFF, 4 * 256);           /* its id from a header */
    needs(NOT(FOREIGN), NOR_JOURNAL);
    ring_cfg.device_id ^= 1u;
    back();
    ring_cfg.log_sectors = 5; nor.log_sectors = 5;
    needs(NOT(GEOMETRY), NOR_JOURNAL);
    ring_cfg.log_sectors = 4; nor.log_sectors = 4;
    back();
    put(log_sector(1) + 16, 5, 8); reseal(log_sector(1), 1);
    needs(NOT(MIXED), NOR_JOURNAL);
    back();
    for (a = 256; a < 5 * 256; a += 64) if (nor_get32(nor_raw(a + 60)) == COMMIT) { put(a + 4, 2, 1); reseal(a, 0); }
    needs(NOT(VERSION), ANY);
    memset(nor_raw(256), 0x37, 8 * 256);
    memset(nor_raw(log_sector(0)), 0x37, 4 * 256);
    needs(NOT(UNKNOWN), ANY);
    /* RETRY: never. */
    back();
    fail(NOR_READ, 0, nor.sectors, NOR_ERROR, -1);
    CHECK(ring_open(5) == NOT(RETRY));
    nor.fault = NULL;
    CHECK(!begin_create(7, 0, NOR_JOURNAL) && !begin_create(7, 0, ANY) && !begin_create(7, 0, 0));
    /* An interrupted creation goes on without; another one instead of it does not. */
    back();
    CHECK(ring_open(5) == NOT(OK) && begin_create(7, 30, 0));
    nor.may_destroy = 1;
    CHECK(easy_sync_nor_ring_create_step(&ring) == EASY_SYNC_STORE_NOT_READY);
    ring_init();
    CHECK(ring_open_unmarked() == NOT(CREATING) && !begin_create(8, 0, 0) && !begin_create(7, 31, 0) && begin_create(7, 30, 0));
    CHECK(!begin_create(8, 0, 0) && begin_create(8, 0, 7));
    /* A stranger's newest record is in force until the intention is there, and has the
     * higher number, wherever it lies. */
    for (i = 1; i <= 12; ++i) {
        small();
        fill(1, 5);
        for (a = 0; a < i; ++a) CHECK(ack(1 + a % 5u) == OK || a >= 5);
        for (; ring.generation < 2u + i;) { ring.meta_dirty = 1; CHECK(ack(1) == OK); }
        ring_cfg.device_id ^= 1u;
        ring_init();
        CHECK(nor_meta(&a) && ring_open_unmarked() == NOT(FOREIGN) && begin_create(7, 0, NOR_JOURNAL));
        nor.may_destroy = 1;
        do {
            e = easy_sync_nor_ring_create_step(&ring);
            CHECK(nor_meta(&b));
        } while (a == b && e == EASY_SYNC_STORE_NOT_READY);
        CHECK(e == EASY_SYNC_STORE_NOT_READY && nor_raw(b)[7] == 1 && nor_get64(nor_raw(b + 16)) == 7);
        CHECK(a / 256 != b / 256 && nor_get32(nor_raw(b)) > nor_get32(nor_raw(a)));   /* both are there */
        while (e == EASY_SYNC_STORE_NOT_READY) e = easy_sync_nor_ring_create_step(&ring);
        CHECK(e == OK && ring_status().journal_id == 7);
        ring_cfg.device_id ^= 1u;
    }
    /* Going on with an interrupted creation says so again before anything else goes: the
     * first intention may only happen to read right. */
    small();
    CHECK(begin_create(7, 30, 0));
    nor.may_destroy = 1;
    CHECK(easy_sync_nor_ring_create_step(&ring) == EASY_SYNC_STORE_NOT_READY && nor_meta(&a) && nor_raw(a)[7] == 1);
    ring_init();
    CHECK(ring_open_unmarked() == NOT(CREATING) && begin_create(7, 30, 0));
    CHECK(easy_sync_nor_ring_create_step(&ring) == EASY_SYNC_STORE_NOT_READY && nor_meta(&b));
    CHECK(nor_raw(b)[7] == 1 && nor_get64(nor_raw(b + 16)) == 7 && nor_get32(nor_raw(b)) > nor_get32(nor_raw(a)));
    /* No other meta sector can be erased: the creation fails, the stranger's journal stays. */
    small();
    fill(1, 5);
    CHECK(ack(3) == OK);
    while (ring.generation < 15) { ring.meta_dirty = 1; CHECK(ack(3) == OK); }     /* none is blank */
    CHECK(nor_meta(&a));
    ring_cfg.device_id ^= 1u;
    ring_init();
    CHECK(ring_open_unmarked() == NOT(FOREIGN) && begin_create(7, 0, NOR_JOURNAL));
    fail(NOR_ERASE, nor.meta_first, nor.meta_sectors, NOR_ERROR, -1);
    for (i = 0; i < 40; ++i) CHECK(easy_sync_nor_ring_create_step(&ring) == IO);
    nor.fault = NULL;
    ring_cfg.device_id ^= 1u;
    ring_init();
    CHECK(nor_meta(&b) && a == b && ring_open(5) == NOT(OK) && ring_status().acked_seq == 3);
    for (i = 1; i <= 5; ++i) CHECK(holds(i, i));
}
static void test_dead_slots(void)
{
    unsigned i, j;
    uint64_t seq = 0;
    small();
    for (i = 0; i < 200; ++i) {
        for (j = 0; j < i % 4u; ++j) {
            fail(NOR_PROGRAM, nor.log_first, nor.log_sectors, NOR_SILENT, 1);
            CHECK(append(999) == IO);
        }
        nor.fault = NULL;
        CHECK(append(seq + 1) == OK && ++seq == ring_status().newest_seq && holds(seq, seq));
        if (seq > 1) CHECK(holds(seq - 1, seq - 1) && ack(seq - 1) == OK);
        CHECK(!ring_status().flags || ring_status().flags == EASY_SYNC_FLAG_NEARLY_FULL);
    }
}

/* ---- damage ----------------------------------------------------------------------------- */
static void test_damage(void)
{
    uint64_t seq, next;
    unsigned m, i;
    uint32_t a;
    /* Any set of damaged headers: every record is still found. */
    for (m = 1; m < 256; ++m) {
        ring_new(256, 4, 8);
        ring_create(NOR_JOURNAL, 0);
        fill(1, 20);
        CHECK(ack(6) == OK);
        fill(21, 26);                              /* wraps */
        seq = 26;
        for (i = 0; i < 8; ++i) if (m >> i & 1u) nor_raw(log_sector(i))[24 + m % 30u] ^= 0x55u;
        ring_init();
        CHECK(ring_open(seq) == NOT(OK) && ring_status().newest_seq == seq);
        for (next = 7; next <= seq; ++next) CHECK(holds(next, next));
        CHECK(ack(12) == OK && append(seq + 1) == OK && holds(seq + 1, seq + 1) && holds(13, 13));
    }
    /* Damaged records: BAD, no storage error, and next_readable goes past them. */
    small();
    fill(1, 11);
    for (seq = 4; seq <= 7; ++seq) nor_raw(find(seq))[30] ^= 0x10u;
    CHECK(store.read(&ring, 4, got) == EASY_SYNC_STORE_BAD && store.read(&ring, 7, got) == EASY_SYNC_STORE_BAD);
    CHECK(store.next_readable(&ring, 4, &next) == OK && next == 8 && holds(3, 3) && holds(8, 8));
    CHECK(ring_status().flags == EASY_SYNC_FLAG_NEARLY_FULL && ring_stats().stored == 11);
    ring_init();
    CHECK(ring_open(11) == NOT(OK) && store.read(&ring, 5, got) == EASY_SYNC_STORE_BAD && holds(8, 8));
    CHECK(ack(7) == OK && ring_stats().unacked == 4 && append(12) == OK && holds(8, 8));
    /* A whole sector of rubbish between good ones. */
    small();
    fill(1, 11);
    for (a = log_sector(1); a < log_sector(2); ++a) *nor_raw(a) = (uint8_t)(a * 37u);
    ring_init();
    CHECK(ring_open(11) == NOT(OK) && ring_status().newest_seq == 11);
    for (seq = 1; seq <= 11; ++seq)
        CHECK(seq >= 4 && seq <= 6 ? store.read(&ring, seq, got) == EASY_SYNC_STORE_BAD : holds(seq, seq));
    CHECK(append(12) == OK || ring_status().free_records == 0);
    CHECK(ack(6) == OK && append(12) == OK);
    fill(13, 14);
    for (seq = 7; seq <= 14; ++seq) CHECK(holds(seq, seq));
}

/* ---- bad sectors ------------------------------------------------------------------------- */
static void busy_until(uint64_t to)
{
    uint64_t seq = ring_status().newest_seq;
    unsigned errors = 0;
    while (seq < to) {
        int e = append(seq + 1);
        if (e == OK) {
            ++seq;
            errors = 0;
            CHECK(holds(seq, seq));
            while (ack(seq - 1) != OK) CHECK(++errors < 30);
        } else {
            CHECK(e == IO && ++errors < 30);
            CHECK(holds(seq, seq));
        }
    }
}
static void test_bad_sector(void)
{
    static const nor_op_t ops[] = {NOR_ERASE, NOR_PROGRAM};
    unsigned o, kind, i, meta;
    uint64_t seq;
    for (meta = 0; meta < 2; ++meta)
        for (o = 0; o < 2; ++o)
            for (kind = NOR_ERROR; kind <= NOR_SILENT; ++kind) {
                uint32_t bad;
                ring_new(256, 4, 8);
                ring_create(NOR_JOURNAL, 0);
                bad = meta ? 3 : (uint32_t)nor.log_first + 2u;
                busy_until(20);
                fail(ops[o], bad, 1, (nor_fault_t)kind, -1);
                busy_until(100);                   /* passes it several times */
                CHECK(ring_stats().bad_sectors == 1 && ring.bad[0] == bad);
                CHECK(!(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
                i = nor_sector_erases((uint16_t)bad);
                CHECK(i <= 8);
                busy_until(200);
                CHECK(nor_sector_erases((uint16_t)bad) == i);      /* left alone */
                ring_init();
                seq = 200;
                CHECK(ring_open(seq) == NOT(OK) && ring_stats().bad_sectors == 1 && holds(200, 200) && holds(199, 199));
                busy_until(260);
                CHECK(ring_stats().free_records <= 21);
                if (meta) continue;
                /* Without the list the stuck sector is found by its old numbers. */
                memset(nor_raw(256), 0xFF, 4 * 256);
                ring_init();
                CHECK(ring_open(260) == NOT(OK) && holds(260, 260) && holds(259, 259));
                nor.fault = NULL;
                CHECK(ack(259) == OK);
                fail(ops[o], bad, 1, (nor_fault_t)kind, -1);
                busy_until(400);
            }
    /* One or two errors do not condemn a sector. */
    small();
    busy_until(20);
    for (i = 1; i <= 2; ++i) {
        fail(NOR_ERASE, nor.log_first, nor.log_sectors, NOR_ERROR, (long)i);
        busy_until(20 + 30 * i);
        CHECK(ring_stats().bad_sectors == 0 && !ring_status().flags);
    }
}
/* The supply gives way in the middle of an erase: for the rest of that call nothing
 * answers. */
static int down;
static nor_fault_t brown_out(nor_op_t op, uint32_t addr)
{
    (void)addr;
    if (op == NOR_ERASE) down = 1;
    return down ? NOR_ERROR : NOR_FINE;
}
static void test_brown_out(void)
{
    unsigned i;
    int e;
    ring_new(256, 4, 8);
    ring_create(NOR_JOURNAL, 0);
    busy_until(100);
    ring_init();
    CHECK(ring_open(100) == NOT(OK));
    for (i = 0; i < 20; ++i) {
        down = 0;
        nor.fault = brown_out;
        e = maintain();
        CHECK(e == IO || !down);
        nor.fault = NULL;
        CHECK(holds(100, 100) && ring_stats().bad_sectors == 0);
    }
    CHECK(down);
    busy_until(200);
    CHECK(ring_stats().bad_sectors == 0 && !ring_status().flags);
}
static void test_chip_fault(void)
{
    unsigned i, boots;
    uint64_t seq;
    /* Nothing can be erased any more, with resets in between: that is the chip, the
     * list does not fill up and all is well when erasing works again. */
    ring_new(256, 4, 24);
    ring_create(NOR_JOURNAL, 0);
    busy_until(100);
    seq = 100;
    fail(NOR_ERASE, 0, nor.sectors, NOR_ERROR, -1);
    for (boots = 0; boots < 30; ++boots) {
        for (i = 0; i < 30; ++i) {
            if (append(seq + 1) == OK) ++seq;
            (void)ack(seq);
            (void)maintain();
            CHECK(holds(seq, seq));
        }
        CHECK(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
        CHECK(ring_stats().bad_sectors <= (boots ? 4 : 2));    /* no more than two without one good erase */
        ring_init();
        CHECK(ring_open(seq) == NOT(OK) && holds(seq, seq));
    }
    CHECK(append(1) == IO);
    nor.fault = NULL;
    CHECK(maintain() == OK);                       /* as after every opening: the mark first */
    CHECK(append(seq + 1) == OK && ack(seq + 1) == OK && maintain() == OK && maintain() == OK);
    CHECK(!(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
    busy_until(seq + 200);
    /* No more than two without one good erase, whichever area they are in: first the
     * log, then meta, which still has room for the list. */
    ring_new(1024, 4, 24);
    ring_create(NOR_JOURNAL, 0);
    busy_until(500);
    fail(NOR_ERASE, 0, nor.sectors, NOR_ERROR, -1);
    for (i = 0; i < 60; ++i) (void)append(ring_status().newest_seq + 1);
    CHECK(ring_stats().bad_sectors == 2);
    ring.meta_next = 0;                            /* as if meta had just moved on */
    for (i = 0; i < 20; ++i) (void)maintain();
    CHECK(ring_stats().bad_sectors == 2 && (ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
    /* Supply too low: nothing is written and nothing can be read. No sector is
     * blamed. */
    small();
    busy_until(20);
    fail(NOR_ERASE, 0, nor.sectors, NOR_ERROR, -1);
    for (i = 0; i < 20; ++i) {
        fail(NOR_ERASE, 0, nor.sectors, NOR_ERROR, -1);
        CHECK(append(1) == IO || ring_status().newest_seq < 30);
        fail(NOR_READ, 0, nor.sectors, NOR_ERROR, -1);
        CHECK(append(1) == IO && ring_stats().bad_sectors <= 1);
    }
    /* A full list: storage error, records go on. */
    small();
    ring_new(256, 4, 40);
    ring_create(NOR_JOURNAL, 0);
    for (i = 0; i < 9; ++i) ring.bad[i] = (uint16_t)(nor.log_first + 3u * i + 1u);
    CHECK(append(1) == OK && ack(1) == OK && !ring_status().flags && ring_stats().bad_sectors == 9);
    busy_until(300);
    CHECK(!ring_status().flags);
    ring.bad[9] = (uint16_t)(nor.log_first + 30u);
    CHECK(ring_status().flags == EASY_SYNC_FLAG_STORAGE_ERROR);
    busy_until(600);
    ring_init();
    CHECK(ring_open(600) == NOT(OK) && ring_stats().bad_sectors == 10 && ring_status().flags == EASY_SYNC_FLAG_STORAGE_ERROR);
    /* Meta needs two good sectors. */
    ring_new(256, 2, 4);
    ring_create(NOR_JOURNAL, 0);
    busy_until(100);
    CHECK(!ring_status().flags);
    fail(NOR_ERASE, 1, 2, NOR_ERROR, -1);
    for (i = 0; i < 30; ++i) { (void)append(1); (void)ack(ring_status().newest_seq); (void)maintain(); }
    CHECK(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
    CHECK(ring_stats().bad_sectors == 0 && nor_meta(NULL));        /* the record in force is there */
    nor.fault = NULL;
    CHECK(ack(ring_status().newest_seq) == OK);
    busy_until(ring_status().newest_seq + 50);
    CHECK(!ring_status().flags);
}

/* ---- errors while reading -------------------------------------------------------------------- */
static long nth;
static nor_fault_t nth_kind;
static int in_row;
static nor_fault_t fail_nth(nor_op_t op, uint32_t addr)
{
    (void)addr;
    if (op != NOR_READ) return NOR_FINE;
    --nth;
    return nth < 0 && nth >= -in_row ? nth_kind : NOR_FINE;
}
/* One or a few failed readings at every place of every operation. */
static unsigned word_reads;
static nor_fault_t fail_words(nor_op_t op, uint32_t addr)
{
    return op == NOR_READ && addr % 64u == 60u && ++word_reads <= 3 ? NOR_ERROR : NOR_FINE;
}
static void test_failed_word(void)
{
    small();                                       /* the slot is remembered, not the word in it */
    fill(1, 2);
    ring_init();
    CHECK(ring_open(2) == NOT(OK));
    word_reads = 0;
    nor.fault = fail_words;
    CHECK(append(3) == IO && word_reads == 3);
    CHECK(append(3) == OK && holds(3, 3) && !ring_status().flags);
}
static void test_read_errors(void)
{
    static const long bits[] = {3, 100, 60 * 8 + 2, 60 * 8, 63 * 8 + 7};   /* seq, record, commit at 1, at 0, at 1 */
    unsigned kind, w;
    int stop;
    long at;
    uint64_t seq, next;
    for (kind = NOR_ERROR; kind <= NOR_SILENT; ++kind)
        for (w = 0; w < (kind == NOR_ERROR ? 2u : 5u); ++w) {
            /* A commit bit that reads wrong while the last record is checked cannot be
             * told from an unstable one: that record may be reported unreadable. */
            int doubtful = kind == NOR_SILENT && bits[w] >= 60 * 8;
            in_row = kind == NOR_ERROR && w ? 4 : 1;
            small();
            fill(1, 8);
            CHECK(ack(4) == OK);
            CHECK(append(9) == OK && append(10) == OK);
            keep();
            for (at = 0, stop = 0; !stop; ++at) {
                unsigned dead = 0, i;
                easy_sync_nor_open_t o;
                back();
                nor.wrong_bit = bits[w];
                nth_kind = (nor_fault_t)kind;
                nth = at;
                nor.fault = fail_nth;
                o = ring_open(10);
                stop = nth >= 0;
                CHECK(o == NOT(OK) || o == NOT(RETRY));
                if (o == NOT(RETRY)) {
                    easy_sync_store_status_t s;
                    CHECK(store.get_status(&ring, &s) == EASY_SYNC_STORE_NOT_READY);
                    nor.fault = NULL;
                    CHECK(ring_open(10) == NOT(OK));
                }
                nor.fault = NULL;
                CHECK(ring_status().newest_seq == 10 && (doubtful || ring_info().last_state == EASY_SYNC_NOR_LAST_OK));
                CHECK(!ring_info().discarded_seq && ring_status().acked_seq == 4);
                for (seq = 5; seq <= 9; ++seq) CHECK(holds(seq, seq));
                CHECK(holds(10, 10) || (doubtful && ring_info().last_state == EASY_SYNC_NOR_LAST_UNREADABLE));
                for (i = nor.log_first * 256u; i < (uint32_t)(nor.log_first + 4) * 256u; i += 64)
                    if (nor_get32(nor_raw(i + 60)) == 0) ++dead;
                CHECK(dead <= 1);
            }
            for (at = 0, stop = 0; !stop; ++at) {
                int e;
                back();
                CHECK(ring_open(10) == NOT(OK));
                nth = at;
                nor.fault = fail_nth;
                e = store.read(&ring, 6, got);
                if (e != OK) CHECK(e == IO && (ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
                e = store.next_readable(&ring, 7, &next);
                if (e != OK) CHECK(e == IO); else CHECK(next == 7);
                e = append(11);
                if (e == IO || e == EASY_SYNC_STORE_UNSURE) {
                    nor.fault = NULL;
                    ring_init();
                    CHECK(ring_open(10) == NOT(OK));
                    if (ring_status().newest_seq == 10) CHECK(append(11) == OK);
                } else CHECK(e == OK);
                e = ack(8);
                CHECK(e == OK || e == IO);
                CHECK(maintain() == OK || nth < 0);
                stop = nth >= 0;
                nor.fault = NULL;
                CHECK(ring_status().newest_seq == 11 && ring_stats().bad_sectors == 0);
                for (seq = 9; seq <= 11; ++seq) CHECK(holds(seq, seq));
                CHECK(ack(9) == OK && !(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
                CHECK(append(12) == OK && holds(12, 12));
            }
        }
    /* The bus is dead for a while: IO and flag bit 0, not BAD, then all is well. */
    small();
    fill(1, 5);
    fail(NOR_READ, 0, nor.sectors, NOR_ERROR, -1);
    CHECK(store.read(&ring, 3, got) == IO && store.read(&ring, 3, got) == IO);
    CHECK(store.next_readable(&ring, 1, &next) == IO && append(6) == IO);
    CHECK(ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
    CHECK(ring_open(5) == NOT(RETRY));
    nor.fault = NULL;
    CHECK(ring_open(5) == NOT(OK) && holds(3, 3) && !ring_status().flags);
    /* One slot that never reads the same: a hardware error at first, then it is
     * the record that is bad and the flag goes away. */
    nor_make_unstable(find(2), 64);
    CHECK(store.read(&ring, 2, got) == IO && (ring_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
    CHECK(store.next_readable(&ring, 2, &next) == IO);
    for (at = 0; at < 4; ++at) (void)store.read(&ring, 2, got);
    CHECK(store.read(&ring, 2, got) == EASY_SYNC_STORE_BAD && !ring_status().flags);
    CHECK(store.next_readable(&ring, 2, &next) == OK && next == 3);
}

/* ---- creating ----------------------------------------------------------------------------------- */
static void test_create(void)
{
    uint64_t floor;
    uint32_t a;
    small();
    fill(1, 11);
    CHECK(easy_sync_nor_ring_create_begin(&ring, 0, 0, NOR_JOURNAL) == EASY_SYNC_STORE_CLOSED);
    ring_create(5, 0);
    CHECK(ring_status().journal_id == 5 && ring_status().newest_seq == 0 && ring_status().free_records == 12);
    CHECK(!find(1) && append(1) == OK && nor_find(NOR_DEVICE, 5, 1));
    ring_init();
    CHECK(ring_open_unmarked() == NOT(OK) && holds(1, 1));
    /* Half done: opening says so, and only the same call finishes it. */
    small();
    fill(1, 11);
    ring_init();
    CHECK(ring_open(11) == NOT(OK));
    nor.may_destroy = 1;
    CHECK(easy_sync_nor_ring_create_step(&ring) == EASY_SYNC_STORE_CLOSED);
    CHECK(easy_sync_nor_ring_create_begin(&ring, 7, 30, NOR_JOURNAL) == OK);
    CHECK(easy_sync_nor_ring_create_step(&ring) == EASY_SYNC_STORE_NOT_READY);
    refused(NOT(CREATING), 11);
    CHECK(ring_info().journal_id == 7 && ring_info().floor == 30 && find(11));
    ring_create(7, 30);
    CHECK(ring_status().newest_seq == 30 && ring_status().journal_id == 7);
    CHECK(append(31) == OK && ring_status().newest_seq == 31);
    /* Finished, used, and then the ACTIVE record is damaged: the CREATING record
     * before it must not lead to the records being erased. */
    for (floor = 0; floor < 20; floor += 10) {
        ring_new(256, 4, 4);
        ring_create(NOR_JOURNAL, floor);
        fill(floor + 1, floor + 2);
        CHECK(nor_meta(&a));
        nor_raw(a)[30] ^= 1u;
        CHECK(nor_meta(&a) && nor_raw(a)[7] == 1);
        ring_init();
        CHECK(ring_open(floor + 2) == NOT(OK) && ring_status().acked_seq == 0 && holds(floor + 1, floor + 1));
        CHECK(ack(floor + 2) == OK && nor_acked() == floor + 2);
    }
    /* A log sector that cannot be erased is put on the list. */
    small();
    fill(1, 11);
    ring_new(256, 4, 8);
    ring_create(NOR_JOURNAL, 0);
    fill(1, 23);
    fail(NOR_ERASE, (uint32_t)nor.log_first + 3u, 1, NOR_SILENT, -1);
    nor.may_destroy = 1;
    CHECK(easy_sync_nor_ring_create_begin(&ring, 8, 0, NOR_JOURNAL) == OK);
    {
        int e, errors = 0;
        while ((e = easy_sync_nor_ring_create_step(&ring)) != OK) CHECK(e == EASY_SYNC_STORE_NOT_READY || ++errors < 5);
    }
    nor.may_destroy = 0;
    CHECK(ring_stats().bad_sectors == 1 && ring_status().free_records == 21);
    ring_init();
    CHECK(ring_open_unmarked() == NOT(OK) && ring_stats().bad_sectors == 1);
}

/* ---- reading without opening ------------------------------------------------------------------------ */
static unsigned export_all(uint64_t device, uint64_t journal, uint64_t *seen)
{
    easy_sync_nor_export_t e;
    easy_sync_nor_export_record_t r;
    unsigned n = 0;
    int c;
    memset(&e, 0xA5, sizeof e);
    e.read = nor_flash.read;
    e.ctx = &nor;
    e.sector_bytes = nor.sector_bytes;
    e.meta_first = nor.meta_first;
    e.meta_sectors = nor.meta_sectors;
    e.log_first = nor.log_first;
    e.log_sectors = nor.log_sectors;
    nor.read_only = 1;
    *seen = 0;
    c = easy_sync_nor_export_begin(&e);
    CHECK(c == OK || c == IO);
    while ((c = easy_sync_nor_export_next(&e, &r)) != EASY_SYNC_STORE_NONE) {
        if (c == IO) continue;
        CHECK(c == OK && r.device_id == device && r.journal_id == journal && r.seq < 64);
        make(rec, r.seq);
        CHECK(!memcmp(r.record, rec, ring_record_bytes) && r.record_bytes == ring_record_bytes && r.sector >= nor.log_first);
        CHECK(!(*seen >> r.seq & 1u));
        *seen |= (uint64_t)1 << r.seq;
        ++n;
    }
    nor.read_only = 0;
    return n;
}
static void test_export(void)
{
    uint64_t seen;
    unsigned i;
    small();
    fill(1, 11);
    keep();
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 11 && seen == 0xFFE);
    /* Another device, more sectors than the journal knows, no meta. */
    ring_cfg.device_id ^= 2u;
    ring_init();
    CHECK(ring_open(11) == NOT(FOREIGN) && export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 11);
    ring_cfg.device_id ^= 2u;
    ring_init();
    nor.log_sectors = 5;
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 11);
    nor.log_sectors = 4;
    memset(nor_raw(256), 0x12, 4 * 256);
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 11);
    for (i = 0; i < 3; ++i) nor_raw(log_sector(i))[9] ^= 1u;      /* one header is enough */
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 11);
    back();
    for (i = 0; i < 4; ++i) nor_raw(log_sector(i))[9] ^= 1u;      /* or one meta record */
    nor_raw(find(4))[12] ^= 1u;
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 10 && seen == 0xFEE);
    back();
    CHECK(ring_open(11) == NOT(OK));
    memset(nor_raw(256), 0xFF, 4 * 256);
    for (i = 0; i < 4; ++i) nor_raw(log_sector(i))[9] ^= 1u;
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 0);       /* no id left */
    /* Reading errors skip a block, not the rest. */
    back();
    fail(NOR_READ, nor.log_first + 1u, 1, NOR_ERROR, 6);
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) >= 9);
    /* An unknown version is not interpreted. */
    back();
    put(log_sector(0) + 4, 2, 1); reseal(log_sector(0), 1);
    CHECK(export_all(NOR_DEVICE, NOR_JOURNAL, &seen) == 8);
}

/* ---- blank blocks ------------------------------------------------------------------------------------ */
static uint32_t watched;
static unsigned watched_reads, wrong_read;
static nor_fault_t watch(nor_op_t op, uint32_t addr)
{
    if (op != NOR_READ || addr != watched) return NOR_FINE;
    return ++watched_reads == wrong_read ? NOR_SILENT : NOR_FINE;
}
/* Readings of the block at a while opening. */
static unsigned reads_at(uint32_t a, unsigned wrong)
{
    watched = a;
    watched_reads = 0;
    wrong_read = wrong;
    ring_init();
    nor.fault = watch;
    CHECK(ring_open(5) == NOT(OK) && ring_status().newest_seq == 5);
    nor.fault = NULL;
    return watched_reads;
}
/* Their CRC is not calculated, but one reading is never enough. */
static void test_blank(void)
{
    static const unsigned bytes[] = {0, 1, 31, 55, 56, 59, 60, 63};
    uint32_t header, mark;
    unsigned i;
    ring_new(256, 4, 8);
    ring_create(NOR_JOURNAL, 0);
    fill(1, 5);
    header = log_sector(5);                        /* far from the tail */
    mark = 3u * 256u + 128u;                       /* in a meta sector not used yet */
    keep();
    CHECK(reads_at(header, 0) == 3 && reads_at(mark, 0) == 3);
    for (i = 1; i <= 3; ++i) {                     /* three times in a row */
        back();
        nor.wrong_bit = (long)(i * 100u);
        CHECK(reads_at(header, i) == i + 3u && reads_at(mark, i) == i + 3u);
    }
    nor.wrong_bit = -1;
    for (i = 0; i < sizeof bytes / sizeof *bytes; ++i) {   /* blank and not blank in turn, wherever the bit is */
        back();
        nor.policy = NOR_ALTERNATE;
        nor_make_unstable(mark + bytes[i], 1);
        CHECK(reads_at(mark, 0) == 8);
    }
    back();
    nor.policy = NOR_ALTERNATE;
    nor_make_unstable(mark + 60u, 4);              /* blank and dead in turn */
    CHECK(reads_at(mark, 0) == 8);
    back();
    nor.policy = NOR_ALTERNATE;
    memset(nor_raw(mark), 0, 64);                  /* dead, whatever the rest reads */
    nor_make_unstable(mark + 5u, 1);
    CHECK(reads_at(mark, 0) == 3);
    /* A blank block holds no body to remove: one erase and its mark, no more. */
    back();
    CHECK(ring_open(5) == NOT(OK));
    {
        unsigned long programs = nor.programs, erases = nor.erases;
        CHECK(store.maintain(&ring) == OK && nor.erases == erases + 1u && nor.programs == programs + 1u);
    }
    /* Larger slots to their end. */
    ring_record_bytes = 202;
    ring_new(1024, 4, 4);
    ring_create(NOR_JOURNAL, 0);
    fill(1, 5);
    keep();
    for (i = 0; i < 3; ++i) {
        uint32_t slot = find(5) + 256u;            /* the first blank one of the tail */
        back();
        nor.policy = NOR_ALTERNATE;
        nor_make_unstable(slot + 64u + i * 90u, 1);
        CHECK(reads_at(slot, 0) == 8);
    }
    ring_record_bytes = 48;
    nor.policy = NOR_RANDOM;
}

/* test_nor_ring [large] */
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "large")) {
        go_round(4096, (uint16_t)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0), 1000);
        puts("nor ring large: ok");
        return 0;
    }
#define RUN(t) do { t(); puts("  " #t); fflush(stdout); } while (0)
    RUN(test_init); RUN(test_format); RUN(test_open_results); RUN(test_append); RUN(test_settles); RUN(test_unstable_last);
    RUN(test_ack); RUN(test_ack_faults); RUN(test_single_rules);
    RUN(test_wrap); RUN(test_full); RUN(test_dead_slots); RUN(test_damage);
    RUN(test_bad_sector); RUN(test_brown_out); RUN(test_chip_fault); RUN(test_failed_word); RUN(test_read_errors);
    RUN(test_create); RUN(test_create_guard); RUN(test_export);
    RUN(test_erased_mark); RUN(test_cut_header); RUN(test_commit_table); RUN(test_fault_reasons); RUN(test_restarts); RUN(test_sizes); RUN(test_blank);
    puts("nor ring: ok");
    return 0;
}
