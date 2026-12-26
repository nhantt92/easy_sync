/* Power cuts at every program and erase of the NOR journal: once, again during the
 * recovery, and a third time, with every way a torn write can look.
 *
 * The app sells things. What it has in backup SRAM is the newest number it has seen
 * and the sale in progress; the ledger beside it knows what was promised to whom. */
#include "nor_store.h"
#include "check.h"
#include <string.h>

#define store easy_sync_nor_ring_store
#define OK    EASY_SYNC_STORE_OK
#define SEQS  2048u

static struct {
    /* backup SRAM */
    uint64_t high_water, base, sale;
    int pending, repeat;           /* repeat: this sale may already be stored */
    /* ledger */
    uint64_t id[SEQS];             /* what a number holds, 0: not known */
    uint64_t sales;                /* finished */
    uint64_t acked, asked;         /* highest mark confirmed, and asked for */
    uint64_t first;                /* numbers before it are not checked */
    uint64_t excused;              /* the last record of some opening */
    uint8_t weak[SEQS], doubt[SEQS];  /* doubt: removal was cut, then it read well again */
} w;
static unsigned long cuts, cuts2, cuts3, runs, dropped, unreadable, repeats, retries;
static unsigned long seed, at1 = 99999, at2 = 99999, at3 = 99999;
static int marked = 1;             /* backup SRAM survives */
static int finished;

static void report(void)
{
    if (!finished) fprintf(stderr, "seed %lu, cuts at %lu %lu %lu, torn %d policy %d resettles %d\n", seed, at1, at2, at3,
                           (int)nor.torn, (int)nor.policy, nor.resettles);
}
static void make(uint8_t *p, uint64_t id)
{
    unsigned i;
    for (i = 0; i < ring_record_bytes; ++i) p[i] = (uint8_t)(id * 2654435761u >> i % 4u * 8u) ^ (uint8_t)(i * 7u) ^ (uint8_t)id;
}
static void stored(uint64_t seq)
{
    CHECK(seq < SEQS);
    if (w.id[seq]) CHECK(w.id[seq] == w.sale);     /* one number, one content */
    w.id[seq] = w.sale;
    power_point();
    if (seq > w.high_water) w.high_water = seq;    /* on_committed */
    power_point();
    w.pending = w.repeat = 0;
    ++w.sales;
}
static void upkeep(void)
{
    int tries = 0;
    while (store.maintain(&ring) != OK) CHECK(!nor.resettles && ++tries < 5);
}
static void ack(uint64_t seq);
static void recover(void);
static void sell(void)
{
    uint8_t r[202];
    uint64_t seq = 0;
    int e, tries = 0;
    if (!w.pending) { w.sale = w.sales + 1000u; w.base = ring_status().newest_seq; w.pending = 1; }
    power_point();
    make(r, w.sale);
    while ((e = store.append(&ring, r, &seq)) != OK) {
        CHECK(++tries < 5);
        if (e == EASY_SYNC_STORE_FULL) {
            CHECK(ring_status().acked_seq < ring_status().newest_seq && !ring_status().free_records);
            ack(ring_status().newest_seq);
        }
        if (e != EASY_SYNC_STORE_UNSURE) continue;
        CHECK(!nor.resettles);                     /* open again and look */
        recover();
        if (!w.pending) return;
    }
    stored(seq);
}
static void ack(uint64_t seq)
{
    int tries = 0;
    if (seq > w.asked) w.asked = seq;
    while (store.persist_ack(&ring, seq) != OK) CHECK(++tries < 5);
    if (seq > w.acked) w.acked = seq;
}
static int killed_half(uint64_t seq)
{
    uint32_t a;
    for (a = nor.log_first * nor.sector_bytes; a < (uint32_t)(nor.log_first + nor.log_sectors) * nor.sector_bytes; a += nor.slot_bytes)
        if (a % nor.sector_bytes && nor_get64(nor_raw(a)) == seq && nor_unstable(a + nor.slot_bytes - 4u, 4)) return 1;
    return 0;
}
/* Everything that was promised is there and nothing else is. */
static void check_all(void)
{
    easy_sync_store_status_t s = ring_status();
    uint8_t got[202], want[202];
    uint64_t seq;
    int e;
    CHECK(s.newest_seq >= (marked ? w.high_water : 0) && s.acked_seq <= w.asked);
    if (nor.resettles) CHECK(s.acked_seq >= w.acked);
    for (seq = w.first; seq <= s.newest_seq; ++seq) {
        e = store.read(&ring, seq, got);
        if (e == EASY_SYNC_STORE_IO && !nor.resettles) { ++retries; continue; }
        if (e == OK && w.id[seq]) {
            make(want, w.id[seq]);
            CHECK(!memcmp(got, want, ring_record_bytes));
        }
        if (w.id[seq] && e != OK && seq > w.asked) {
            /* Only a record that was the last one at a cut. Where bits settle, only one
             * whose removal was cut and that looked good 16 times after that. */
            if (!w.weak[seq] || (nor.resettles && !w.doubt[seq])) {
                fprintf(stderr, "seq %lu err %d\n", (unsigned long)seq, e);
                { fprintf(stderr, "record lost\n"); CHECK(0); }
            }
            ++unreadable;
        }
    }
    CHECK(s.newest_seq + 1u >= SEQS || !w.id[s.newest_seq + 1u]);  /* never a number twice */
}
static void recover(void)
{
    easy_sync_nor_mark_t m[2];
    easy_sync_nor_ring_info_t i;
    uint8_t got[202], want[202];
    uint64_t newest;
    easy_sync_nor_open_t o;
    int tries = 0;
    ring_init();
    m[0].journal_id = m[1].journal_id = NOR_JOURNAL;
    m[0].seq = w.high_water;
    m[1].seq = w.base;
    while ((o = easy_sync_nor_ring_open(&ring, m, marked ? (w.pending ? 2 : 1) : 0)) != EASY_SYNC_NOR_OPEN_OK) {
        /* Where nothing settles, the places that prove the bus good may be bad too. */
        CHECK((o == EASY_SYNC_NOR_OPEN_RETRY || o == EASY_SYNC_NOR_OPEN_LOST) && !nor.resettles && ++tries < 12);
        if (tries == 10) { nor.policy = NOR_FLIPS_LATER; nor.flip_after = 255; }  /* it reads well some day */
        ring_init();
    }
    i = ring_info();
    newest = ring_status().newest_seq;
    CHECK(newest < SEQS);
    w.weak[newest] = 1;
    if (i.discarded_seq) {
        ++dropped;
        CHECK(marked && i.discarded_seq == newest + 1u && i.discarded_seq > w.high_water && !w.id[i.discarded_seq]);
    }
    if (killed_half(newest)) w.doubt[newest] = 1;
    if (nor.resettles && w.id[newest] && !w.doubt[newest]) CHECK(i.last_state == EASY_SYNC_NOR_LAST_OK);
    power_point();
    if (newest > w.high_water) w.high_water = newest;          /* before anybody is told */
    power_point();
    if (!w.pending) return;
    CHECK(newest >= w.base);
    if (newest == w.base) return;                  /* never published: sell again */
    CHECK(newest == w.base + 1u || w.repeat || !marked);
    make(want, w.sale);
    if (store.read(&ring, newest, got) == OK && !memcmp(got, want, ring_record_bytes)) { stored(newest); return; }
    w.base = newest;
    w.repeat = 1;                                  /* "possible duplicate" */
    ++repeats;
}

/* ---- the ways to fail --------------------------------------------------------- */
/* 0 before, 1 after, then every kind of torn write with every reading of it. */
#define MODES (2u + 1u + 3u * (unsigned)NOR_POLICIES)
static cut_mode_t set_mode(unsigned m)
{
    if (m < 2) return m ? CUT_AFTER : CUT_BEFORE;
    if (m == 2) { nor.torn = NOR_SUBSET; return CUT_TORN; }
    nor.torn = (nor_torn_t)(1u + (m - 3u) / (unsigned)NOR_POLICIES);
    nor.policy = (nor_policy_t)((m - 3u) % (unsigned)NOR_POLICIES);
    nor.flip_after = 4u + (unsigned)rand() % 40u;
    return CUT_TORN;
}
static int cut(void (*body)(void), unsigned long point, unsigned mode)
{
    if (setjmp(power_env)) return 1;
    nor_seed((uint32_t)(++seed));
    power_arm((long)point, set_mode(mode));
    body();
    power_disarm();
    return 0;
}

static unsigned work_kind;
static void work(void)
{
    uint64_t n;
    sell();
    n = ring_status().newest_seq;
    if (work_kind & 1u) ack(n - (work_kind >> 1 & 1u));
    upkeep();
    sell();
    ack(n);
    upkeep();
}
static void recovery(void)
{
    recover();
    sell();
    ack(ring_status().newest_seq);
    upkeep();
}
static void finish(void)
{
    unsigned i;
    recover();
    check_all();
    for (i = 0; i < 5; ++i) { sell(); if (i % 2u) { ack(ring_status().newest_seq - 1u); upkeep(); } }
    check_all();
    ++runs;
}

/* ---- worlds -------------------------------------------------------------------- */
typedef struct { unsigned char world[sizeof w]; uint8_t *image; } saved_t;
static void save(saved_t *s)
{
    if (!s->image) { s->image = malloc(nor_image_size()); CHECK(s->image); }
    memcpy(s->world, &w, sizeof w);
    nor_save(s->image);
}
static void load(const saved_t *s)
{
    memcpy(&w, s->world, sizeof w);
    nor_load(s->image);
}

/* Cuts once everywhere in work, in every mode. After it, cuts everywhere in the
 * recovery with `modes2` modes taken in turn, and after one in `modes3` of those
 * everywhere a third time. */
static void every_point(void (*body)(void), unsigned modes2, unsigned modes3)
{
    static saved_t start, one, two;
    static unsigned m1, m2, m3, turn2, turn3, sample;
    static void (*run)(void);
    run = body;
    free(start.image); free(one.image); free(two.image);
    start.image = one.image = two.image = NULL;
    save(&start);
    for (at1 = 0;; ++at1)
        for (m1 = 0; m1 < MODES; ++m1) {
            load(&start);
            at2 = at3 = 99999;
            ring_init();
            CHECK(ring_open(w.high_water) == EASY_SYNC_NOR_OPEN_OK);
            w.weak[ring_status().newest_seq] = 1;
            if (!cut(run, at1, m1)) { check_all(); return; }
            if (m1 && !power_cut_was_write) break;
            ++cuts;
            save(&one);
            finish();
            for (at2 = 0; modes2; ++at2)
                for (m2 = 0; m2 < modes2; ++m2) {
                    load(&one);
                    at3 = 99999;
                    if (!cut(recovery, at2, modes2 >= MODES ? m2 : turn2++ % MODES)) goto next;
                    ++cuts2;
                    save(&two);
                    finish();
                    /* Everywhere, but not after every second cut: it takes too long. */
                    for (at3 = 0; modes3 && ++sample % modes3 == 0; sample -= 1, ++at3)
                        for (m3 = 0; m3 < 1; ++m3) {
                            load(&two);
                            if (!cut(recovery, at3, turn3++ % MODES)) goto next3;
                            ++cuts3;
                            finish();
                        }
next3:;
                }
next:;
        }
}
static void begin(uint32_t sector_bytes, uint16_t meta, uint16_t sectors)
{
    memset(&w, 0, sizeof w);
    w.first = 1;
    ring_new(sector_bytes, meta, sectors);
    ring_create(NOR_JOURNAL, 0);
}
static uint32_t small_sector(void) { return ring_record_bytes <= 48 ? 256 : ring_record_bytes <= 112 ? 512 : 1024; }
/* Small log: every position in the ring, then on with cuts. */
static void small(unsigned shard, unsigned shards, int hard, unsigned modes2, unsigned modes3)
{
    unsigned cell, filled, i;
    for (cell = shard; cell < 120; cell += shards) {   /* 30 positions, 4 kinds of work */
        filled = cell % 30u;
        work_kind = cell / 30u;
        begin(small_sector(), 4, 4);
        nor.resettles = !hard;
        for (i = 0; i < filled; ++i) {
            sell();
            if (i % 3u) ack(ring_status().newest_seq - (work_kind >> 1));
            if (i % 5u == 2) upkeep();
        }
        if (!work_kind && filled) ack(ring_status().newest_seq);
        every_point(work, modes2, modes3);
    }
}

/* ---- creating, and going on behind a loss ------------------------------------------ */
static uint64_t new_id, new_floor;
static void create(void) { ring_create(new_id, new_floor); }
static void lose(void)
{
    easy_sync_nor_open_t o = ring_open(8);
    if (o == EASY_SYNC_NOR_OPEN_OK) return;
    CHECK(o == EASY_SYNC_NOR_OPEN_LOST && easy_sync_nor_ring_confirm_loss(&ring) == OK);
}
static void creation(void)
{
    static saved_t start, one;
    static unsigned long a, b;
    static unsigned m, turn, before;
    uint8_t r[202], got[202];
    uint64_t seq;
    unsigned i;
    for (before = 0; before < 4; ++before) {       /* blank, a journal, a stranger's, rubbish */
        begin(256, 4, 4);
        for (i = 0; before && i < 11; ++i) { sell(); if (before == 2) ack(i / 2u); }
        if (before == 2) ring_cfg.device_id ^= 9u;
        if (before == 3) for (i = 256; i < 10 * 256; ++i) if (i < 5 * 256 || i >= 6 * 256) *nor_raw(i) = (uint8_t)(i * 7u);
        if (!before) memset(nor_raw(0), 0xFF, nor.sectors * 256u);
        new_id = 77;
        new_floor = before == 1 ? 0 : 20;
        save(&start);
        for (a = 0;; ++a)
            for (m = 0; m < MODES; ++m) {
                easy_sync_nor_open_t o;
                load(&start);
                ring_init();
                if (!cut(create, a, m)) goto created;
                ++cuts;
                nor.may_destroy = 0;
                save(&one);
                for (b = 0;; ++b) {
                    load(&one);
                    ring_init();
                    o = ring_open(11);
                    if (o == EASY_SYNC_NOR_OPEN_OK && ring_status().journal_id == NOR_JOURNAL) {
                        CHECK(before == 1);        /* not begun: nothing is missing */
                        for (seq = 1; seq <= 11; ++seq) {
                            make(r, w.id[seq]);
                            CHECK(store.read(&ring, seq, got) == OK && !memcmp(got, r, ring_record_bytes));
                        }
                    }
                    if (o == EASY_SYNC_NOR_OPEN_FOREIGN) { /* not begun: the stranger still has it all */
                        CHECK(before == 2);
                        ring_cfg.device_id ^= 9u;
                        ring_init();
                        CHECK(ring_open(11) == EASY_SYNC_NOR_OPEN_OK && ring_status().acked_seq >= 5);
                        for (seq = 6; seq <= 11; ++seq) {
                            make(r, w.id[seq]);
                            CHECK(store.read(&ring, seq, got) == OK && !memcmp(got, r, ring_record_bytes));
                        }
                        ring_cfg.device_id ^= 9u;
                        load(&one);
                    }
                    if (o == EASY_SYNC_NOR_OPEN_CREATING) CHECK(ring_info().journal_id == 77 && ring_info().floor == new_floor);
                    ring_init();
                    if (!cut(create, b, turn++ % MODES)) break;
                    ++cuts2;
                    ring_init();
                    create();
                    CHECK(ring_status().journal_id == 77 && ring_status().newest_seq == new_floor && ring_status().acked_seq == 0);
                    make(r, 5);
                    CHECK(store.append(&ring, r, &seq) == OK && seq == new_floor + 1u);
                    ring_init();
                    CHECK(ring_open_unmarked() == EASY_SYNC_NOR_OPEN_OK && store.read(&ring, seq, got) == OK && !memcmp(got, r, ring_record_bytes));
                    ++runs;
                }
            }
created:;
    }
    ring_cfg.device_id = NOR_DEVICE;
    begin(256, 4, 4);
    for (i = 0; i < 8; ++i) sell();
    ack(6);
    memset(nor_raw(6 * 256), 0xFF, 4 * 256);
    save(&start);
    for (a = 0;; ++a)
        for (m = 0; m < MODES; ++m) {
            load(&start);
            ring_init();
            if (!cut(lose, a, m)) return;
            ++cuts;
            for (b = 0; b < 4; ++b) {              /* and again, wherever it happens */
                ring_init();
                if (!cut(lose, b, turn++ % MODES)) break;
                ++cuts2;
            }
            ring_init();
            lose();
            CHECK(ring_status().newest_seq == 8 && ring_status().acked_seq == 6 && (ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
            make(r, 9);
            CHECK(store.append(&ring, r, &seq) == OK && seq == 9);
            ring_init();
            CHECK(ring_open_unmarked() == EASY_SYNC_NOR_OPEN_OK && ring_status().newest_seq == 9 && (ring_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
            ++runs;
        }
}

/* ---- real sizes ----------------------------------------------------------------------- */
/* Around the change of a sector, in the middle and where the ring closes. */
/* The tail is given up because of failing slots, then the power goes while the next
 * header is written, again while opening; then on. */
static unsigned bad_bodies;
static nor_fault_t spoil(nor_op_t op, uint32_t addr)
{
    if (op != NOR_PROGRAM || addr / nor.sector_bytes < nor.log_first || addr % nor.slot_bytes || !(addr % nor.sector_bytes) || !bad_bodies) return NOR_FINE;
    --bad_bodies;
    return NOR_SILENT;
}
static void two_sales(void) { sell(); sell(); }
static void abandon(unsigned shard, unsigned shards, int hard)
{
    static saved_t start, one, two;
    static unsigned long a, b, c;
    static unsigned m, turn, filled;
    uint8_t r[202];
    uint64_t seq;
    unsigned i;
    uint16_t tail;
    for (filled = shard; filled < 24; filled += shards) {      /* records in the tail: some, or none at all */
        begin(small_sector() * 4u, 4, 4);
        nor.resettles = !hard;
        for (i = 0; i < filled; ++i) { sell(); if (i % 2u) ack(ring_status().newest_seq); }
        tail = ring.tail;
        nor.fault = spoil;
        bad_bodies = 4;
        make(r, 1);
        for (i = 0; i < 4; ++i) CHECK(store.append(&ring, r, &seq) == EASY_SYNC_STORE_IO);
        nor.fault = NULL;
        CHECK(ring.tail_slot >= nor.sector_bytes / nor.slot_bytes || !ring.has_tail || ring.tail != tail || filled % 15u == 0);
        free(start.image); start.image = NULL;
        free(one.image); one.image = NULL;
        free(two.image); two.image = NULL;
        save(&start);
        /* RAM still knows that the tail was given up: keep it for the first cut. */
        {
            static easy_sync_nor_ring_t ram;
            ram = ring;
            for (a = 0;; ++a)
                for (m = 0; m < MODES; ++m) {
                    load(&start);
                    ring = ram;
                    if (!cut(two_sales, a, m)) { check_all(); goto done; }
                    if (m && !power_cut_was_write) break;
                    ++cuts;
                    save(&one);
                    finish();
                    for (b = 0;; ++b) {
                        load(&one);
                        if (!cut(recovery, b, turn++ % MODES)) break;
                        ++cuts2;
                        save(&two);
                        finish();
                        for (c = turn % 7u;; c += 7) {
                            load(&two);
                            if (!cut(recovery, c, turn++ % MODES)) break;
                            ++cuts3;
                            finish();
                        }
                    }
                }
        }
done:;
    }
}
static void large(uint16_t sectors)
{
    static uint64_t shift;
    uint64_t n, target;
    static unsigned where;
    int e;
    uint8_t r[202];
    uint64_t seq;
    for (where = 0; where < 3; ++where) {
        begin(4096, 4, sectors);
        target = where == 0 ? 62 : where == 1 ? (uint64_t)sectors * 63u - 1u : (uint64_t)sectors * 63u * 2u + 62u;
        for (n = 1; n <= target; ++n) {
            make(r, 5000u + n);
            e = store.append(&ring, r, &seq);
            CHECK(e == OK && seq == n);
            if (n % ((uint64_t)sectors * 20u) == 0 || n + 1u == target) CHECK(store.persist_ack(&ring, n - 3u) == OK && store.maintain(&ring) == OK);
        }
        /* The ledger is small: it only follows the last few records. */
        shift = target > 100 ? target - 100 : 0;
        CHECK(shift < UINT32_MAX);
        printf("  %u sectors, %lu records:", (unsigned)sectors, (unsigned long)target);
        {
            static saved_t start, one;
            static unsigned long a, b;
            static unsigned m, turn;
            static uint64_t t;
            unsigned long c = 0;
            uint8_t got[202];
            unsigned k;
            static unsigned long total;
            t = target;
            total = 0;
            free(start.image); free(one.image);
            start.image = one.image = NULL;
            save(&start);
            for (a = 0;; ++a)
                for (m = 0; m < MODES; ++m) {
                    static uint64_t done, acked;
                    int again = 0;
                    load(&start);
                    ring_init();
                    CHECK(ring_open(t) == EASY_SYNC_NOR_OPEN_OK);
                    done = t;
                    acked = t - 4u;
                    nor_seed((uint32_t)++seed);
                    if (!setjmp(power_env)) {
                        power_arm((long)a, set_mode(m));
                        for (k = 0; k < 4; ++k) {
                            make(r, 5000u + done + 1u);
                            CHECK(store.append(&ring, r, &seq) == OK && seq == done + 1u);
                            done = seq;
                            if (k == 2) { CHECK(store.persist_ack(&ring, t) == OK); acked = t; upkeep(); }
                        }
                        power_disarm();
                        goto over;
                    }
                    ++cuts;
                    ++total;
                    for (b = turn % 3u; !again; b += 2) {  /* a second cut while opening */
                        nor_seed((uint32_t)++seed);
                        if (setjmp(power_env)) { ++cuts2; continue; }
                        power_arm((long)b, set_mode(turn++ % MODES));
                        ring_init();
                        CHECK(ring_open(done) == EASY_SYNC_NOR_OPEN_OK);
                        power_disarm();
                        again = 1;
                    }
                    CHECK(ring_status().newest_seq == done || ring_status().newest_seq == done + 1u);
                    CHECK(ring_status().acked_seq == acked || ring_status().acked_seq == t);
                    for (seq = t - 3u; seq <= ring_status().newest_seq; ++seq) {
                        make(r, 5000u + seq);
                        CHECK(store.read(&ring, seq, got) == OK && !memcmp(got, r, ring_record_bytes));
                    }
                    for (seq = ring_status().newest_seq + 1u; seq < t + 80u; ++seq) {
                        uint64_t s2;
                        make(r, 5000u + seq);
                        CHECK(store.append(&ring, r, &s2) == OK && s2 == seq);
                    }
                    ++runs;
                }
over:
            (void)c;
            printf(" %lu cuts\n", total);
        }
    }
}

/* ---- random ------------------------------------------------------------------------------ */
static void random_steps(void)
{
    uint64_t n;
    recover();
    for (;;) {
        n = ring_status().newest_seq;
        switch (rand() % 8) {
        case 0: upkeep(); break;
        case 1: case 2: ack(n); break;
        case 3: if (n > 2) ack(n - 2); break;
        default:
            if (ring_status().free_records == 0) ack(n);
            sell();
            if (n > 1000) return;
        }
    }
}
static void random_run(unsigned first, unsigned count, int hard)
{
    unsigned i;
    for (i = first; i < first + count; ++i) {
        srand(i);
        seed = i * 100000ul;
        begin(small_sector(), (uint16_t)(2 + i % 3u), (uint16_t)(4 + i % 5u));
        nor.resettles = !hard;
        while (cut(random_steps, (unsigned long)(rand() % (rand() % 4 ? 12 : 200)), (unsigned)rand() % MODES)) {
            ++cuts;
            if (cuts % 16u == 0) { recover(); check_all(); }
        }
        recover();
        check_all();
        ++runs;
    }
}

/* test_nor_power [record <bytes>] small|hard|unmarked <shard> <shards> | create | large <sectors>
 *                | abandon|abandon_hard <shard> <shards> | random|random_hard <first seed> <seeds> */
int main(int argc, char **argv)
{
    unsigned a = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 0, b = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 1;
    if (argc > 3 && !strcmp(argv[1], "record")) {
        ring_record_bytes = (uint8_t)a;
        argc -= 2; argv += 2;
        a = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 0;
        b = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 1;
    }
    CHECK(argc > 1);
    atexit(report);
    if (!strcmp(argv[1], "small")) small(a, b, 0, 4, 17);
    else if (!strcmp(argv[1], "hard")) small(a, b, 1, 4, 17);
    else if (!strcmp(argv[1], "unmarked")) { marked = 0; small(a, b, 0, 4, 17); }
    else if (!strcmp(argv[1], "create")) creation();
    else if (!strcmp(argv[1], "abandon")) abandon(a, b, 0);
    else if (!strcmp(argv[1], "abandon_hard")) abandon(a, b, 1);
    else if (!strcmp(argv[1], "large")) large((uint16_t)a);
    else if (!strcmp(argv[1], "random")) random_run(a, b, 0);
    else if (!strcmp(argv[1], "random_hard")) random_run(a, b, 1);
    else CHECK(argc < 0);        /* unknown name */
    finished = 1;
    printf("%s: cuts %lu + %lu + %lu, %lu runs, %lu dropped, %lu repeated, %lu unreadable, %lu errors\n", argv[1], cuts, cuts2,
           cuts3, runs, dropped, repeats, unreadable, retries);
    return 0;
}
