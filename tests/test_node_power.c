/* Power cuts at every point of a workload that wraps the log several times,
 * again during the recovery, and random sequences.
 *
 * The app sells 1, 2, 3 ... and keeps the pending sale in backup SRAM. As seq
 * is contiguous and nothing may be lost or stored twice, sale n must end up
 * as record n, on the node and on the gateway. */
#include "node_rig.h"
#include "check.h"
#include <string.h>

#define SALES 40u
#define MAX_SALES 400u

/* Survives a cut: backup SRAM (with high_water) and the gateway. */
static struct { uint64_t done; int pending; } sram;
static struct { uint64_t cursor, acked; uint32_t request; } gw;
static uint64_t confirmed;         /* highest sale whose append returned OK */
static unsigned long cuts, runs;
static unsigned long current_seed;
static int finished;

static void report(void)
{
    if (!finished) fprintf(stderr, "failed after %lu cuts, seed %lu\n", cuts, current_seed);
}
static void make_record(uint8_t *r, uint64_t sale)
{
    unsigned i;
    for (i = 0; i < FX_RECORD_BYTES; ++i) r[i] = (uint8_t)(sale >> (i % 8u * 8u)) ^ (uint8_t)(i * 5u);
}
static void sold(uint64_t seq)
{
    CHECK(seq == sram.done + 1u);
    if (seq > confirmed) confirmed = seq;
    sram.done = seq;
    sram.pending = 0;
}
static int sell(void)
{
    uint8_t r[FX_RECORD_BYTES];
    uint64_t seq = 0;
    int err;
    sram.pending = 1;
    make_record(r, sram.done + 1u);
    err = easy_sync_node_append(&node, r, &seq);
    if (err == EASY_SYNC_STORE_OK) sold(seq);
    return err;
}
/* Opens the journal and settles a sale that was interrupted. */
static void open_and_settle(void)
{
    uint8_t last[FX_RECORD_BYTES], want[FX_RECORD_BYTES];
    easy_sync_status_t s;
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK);
    (void)easy_sync_node_step(&node);
    s = bus_status();
    CHECK(s.newest_seq >= confirmed && s.newest_seq <= sram.done + 1u);
    CHECK(s.newest_seq == high_water);
    if (sram.pending && s.newest_seq) {
        make_record(want, sram.done + 1u);
        CHECK(fx_store.read(NULL, s.newest_seq, last) == EASY_SYNC_STORE_OK);   /* never reclaimed */
        if (!memcmp(last, want, sizeof last)) sold(s.newest_seq);
    }
}
static void boot(void)
{
    rig_boot();
    open_and_settle();
}
static void sync_once(uint16_t max)
{
    uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES], want[FX_RECORD_BYTES];
    easy_sync_command_t c = {0};
    easy_sync_result_t r;
    unsigned i;
    c.gateway_epoch = 1;
    c.request_id = ++gw.request;
    c.device_id = DEVICE;
    c.journal_id = JOURNAL;
    c.start_seq = max ? gw.cursor + 1u : 0;
    c.max_records = max;
    if (gw.cursor) { c.flags = EASY_SYNC_CMD_HAS_ACK; c.ack_through = gw.cursor; }
    if (!max && !gw.cursor) return;
    CHECK(bus_command(&c) == 0);
    CHECK(easy_sync_node_step(&node) == 1);
    r = bus_result(records);
    CHECK(r.request_id == c.request_id);
    CHECK(r.acked_seq >= gw.acked && r.acked_seq <= gw.cursor);
    gw.acked = r.acked_seq;
    if (r.result_code == EASY_SYNC_RESULT_STORAGE_ERROR) {       /* injected */
        CHECK(r.acked_seq < c.ack_through && r.first_seq == 0);
        return;
    }
    CHECK(r.acked_seq == gw.cursor);
    if (r.result_code == EASY_SYNC_RESULT_NO_DATA) return;
    CHECK(r.result_code == EASY_SYNC_RESULT_OK && (!max || r.first_seq == gw.cursor + 1u));
    for (i = 0; i < r.record_count; ++i) {
        make_record(want, gw.cursor + 1u);
        CHECK(!memcmp(records + i * FX_RECORD_BYTES, want, sizeof want));
        ++gw.cursor;
    }
    CHECK(gw.cursor <= sram.done + 1u);
}
static void work(void)
{
    while (sram.done < SALES) {
        int err = sell();
        CHECK(err == EASY_SYNC_STORE_OK);
        CHECK(!(bus_status().flags & (EASY_SYNC_FLAG_SEQ_LOST | EASY_SYNC_FLAG_STORAGE_ERROR)));
        if (sram.done % 2u == 0) sync_once(3);
        if (sram.done % 5u == 0) CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
    }
}
static void drain(void)
{
    unsigned i;
    for (i = 0; i < MAX_SALES && gw.cursor < sram.done; ++i) sync_once(4);
    CHECK(gw.cursor == sram.done);
    sync_once(0);
    CHECK(gw.acked == sram.done && bus_status().newest_seq == sram.done);
}
static void fresh(void)
{
    memset(&sram, 0, sizeof sram);
    memset(&gw, 0, sizeof gw);
    confirmed = high_water = 0;
    fx_format(JOURNAL);
}

/* ---- every point --------------------------------------------------------- */
typedef struct {
    unsigned char sram[sizeof sram], gw[sizeof gw];
    uint64_t confirmed, high_water;
    unsigned char medium[4096];
} world_t;
static void save(world_t *w)
{
    CHECK(fx_medium_size() <= sizeof w->medium);
    memcpy(w->sram, &sram, sizeof sram);
    memcpy(w->gw, &gw, sizeof gw);
    w->confirmed = confirmed;
    w->high_water = high_water;
    fx_medium_save(w->medium);
}
static void load(const world_t *w)
{
    memcpy(&sram, w->sram, sizeof sram);
    memcpy(&gw, w->gw, sizeof gw);
    confirmed = w->confirmed;
    high_water = w->high_water;
    fx_medium_load(w->medium);
}
/* Runs with a cut armed. Returns 1 if power failed. */
static int powered(void (*body)(void), long point, cut_mode_t mode)
{
    if (setjmp(power_env)) { ++cuts; return 1; }
    power_arm(point, mode);
    body();
    power_disarm();
    return 0;
}
static void first_run(void) { boot(); work(); }
/* Recovery up to and including the next sale. */
static void recovery(void)
{
    boot();
    if (sram.done < SALES) CHECK(sell() == EASY_SYNC_STORE_OK);
}
static void finish(void) { boot(); work(); drain(); ++runs; }

/* Shards split the first cut point, so they can run side by side. */
static void every_point(long shard, long shards)
{
    static world_t after_first;
    long first, second;
    int m1, m2;
    for (first = shard;; first += shards) {
        for (m1 = CUT_BEFORE; m1 <= CUT_AFTER; ++m1) {
            fresh();
            if (!powered(first_run, first, (cut_mode_t)m1)) {
                drain();
                return;
            }
            if (m1 != CUT_BEFORE && !power_cut_was_write) break;
            save(&after_first);
            for (second = 0;; ++second) {
                for (m2 = CUT_BEFORE; m2 <= CUT_AFTER; ++m2) {
                    load(&after_first);
                    if (!powered(recovery, second, (cut_mode_t)m2)) goto recovered;
                    if (m2 != CUT_BEFORE && !power_cut_was_write) break;
                    finish();
                }
            }
recovered:
            load(&after_first);
            finish();
        }
    }
}

/* ---- the last record ------------------------------------------------------ */
static void check_last(void)
{
    uint8_t last[FX_RECORD_BYTES], want[FX_RECORD_BYTES];
    uint64_t seq = bus_status().newest_seq;
    CHECK(seq && fx_store.read(NULL, seq, last) == EASY_SYNC_STORE_OK);
    make_record(want, seq);
    CHECK(!memcmp(last, want, sizeof last));
}
static void ack_all_and_maintain(void)
{
    unsigned i;
    drain();
    for (i = 0; i < 3; ++i) {
        CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
        CHECK(easy_sync_node_step(&node) == 0);
        check_last();
    }
}
static void sell_and_ack_all(void)
{
    CHECK(sell() == EASY_SYNC_STORE_OK);
    ack_all_and_maintain();
}
static void reopen_and_maintain(void)
{
    unsigned i;
    rig_boot();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK);
    CHECK(easy_sync_node_step(&node) == 0);
    check_last();
    for (i = 0; i < 3; ++i) CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
    check_last();
}
/* Everything is ACKed, so only the rule protects the last record. Cuts at every
 * point of the next sale, its ACK and maintain; then maintain runs even before
 * the interrupted sale is settled, and power fails there as well. */
static void keep_last(void)
{
    static world_t after_first;
    unsigned records;
    long point, second;
    int m1, m2;
    for (records = 1; records <= 2u * FX_CAPACITY; ++records) {
        for (point = 0;; ++point)
            for (m1 = CUT_BEFORE; m1 <= CUT_AFTER; ++m1) {
                fresh();
                boot();
                while (sram.done < records) sell_and_ack_all();
                if (!powered(sell_and_ack_all, point, (cut_mode_t)m1)) goto next;
                if (m1 != CUT_BEFORE && !power_cut_was_write) break;
                save(&after_first);
                for (second = 0;; ++second)
                    for (m2 = CUT_BEFORE; m2 <= CUT_AFTER; ++m2) {
                        load(&after_first);
                        if (!powered(reopen_and_maintain, second, (cut_mode_t)m2)) goto reopened;
                        if (m2 != CUT_BEFORE && !power_cut_was_write) break;
                        reopen_and_maintain();
                        open_and_settle();
                        sell_and_ack_all();
                        ++runs;
                    }
reopened:
                open_and_settle();
                sell_and_ack_all();
            }
next:;
    }
    CHECK(cuts > 1000);
}

/* ---- random -------------------------------------------------------------- */
static uint32_t rng;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng % n;
}
static void random_steps(void)
{
    static const fx_fault_t faults[] = {FAULT_BODY, FAULT_ACK, FAULT_UNSURE_WRITTEN,
                                        FAULT_UNSURE_NOT_WRITTEN};
    boot();
    while (sram.done < 60) {
        switch (rnd(12)) {
        default: {
            int err = sell();
            if (err == EASY_SYNC_STORE_UNSURE || err == EASY_SYNC_STORE_IO) {
                fx_close();                       /* reopen without a reset */
                CHECK(easy_sync_node_step(&node) == 0);
                (void)bus_status();
                open_and_settle();
            } else if (err != EASY_SYNC_STORE_OK) {
                CHECK(err == EASY_SYNC_STORE_FULL);
                CHECK(bus_status().free_records_estimate == 0);   /* dead slots count */
                sync_once(4);
            }
            break; }
        case 5: case 6: case 7: sync_once((uint16_t)rnd(5)); break;
        case 8: CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK); break;
        case 9: fx_fault(faults[rnd(4)]); break;
        case 10:
            if (rnd(4)) break;
            fx_lose_ack(1 + (int)rnd(2));
            gw.acked = 0;
            boot();
            break;
        case 11: (void)easy_sync_node_step(&node); break;
        }
    }
}
static void random_run(unsigned long seed)
{
    unsigned i;
    current_seed = seed;
    rng = (uint32_t)seed * 2654435761u + 1u;
    if (!rng) rng = 1;
    fresh();
    for (i = 0; i < 40; ++i)
        if (!powered(random_steps, (long)rnd(400), (cut_mode_t)rnd(3))) break;
    fx_fault(FAULT_NONE);
    finish();
}

/* test_node_power points <shard> <shards> | random <seeds> <first seed> | last 0 1 */
int main(int argc, char **argv)
{
    long a, b, i;
    CHECK(argc == 4);
    a = strtol(argv[2], NULL, 0);
    b = strtol(argv[3], NULL, 0);
    atexit(report);
    if (!strcmp(argv[1], "points")) {
        CHECK(a >= 0 && b > a);
        every_point(a, b);
        printf("points %ld/%ld: %lu cuts, %lu recovered runs\n", a, b, cuts, runs);
    } else if (!strcmp(argv[1], "last")) {
        keep_last();
        printf("last record: %lu cuts, %lu recovered runs\n", cuts, runs);
    } else {
        for (i = 0; i < a; ++i) random_run((unsigned long)(b + i));
        printf("random: %ld seeds from %ld, %lu cuts\n", a, b, cuts);
    }
    finished = 1;
    return 0;
}
