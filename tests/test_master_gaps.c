/* Gaps, damaged records, giving up, conflicts and halts, with the real node. */
#include "sim.h"

#define EV(name) events[EASY_SYNC_EV_##name]
#define LAST(name) last_event[EASY_SYNC_EV_##name]

static void synced(unsigned records)
{
    sim_start();
    sim_appends(records);
    sim_settle(3000);
    sim_forget();
}
static void wait_for(easy_sync_event_code_t code, uint32_t limit)
{
    uint64_t end = sim_elapsed + limit;
    while (!events[code]) {
        (void)sim_step();
        if (sim_elapsed >= end) sim_dump();
        CHECK(sim_elapsed < end);
    }
}
static void resolve(uint64_t from, uint64_t to, int force)
{
    CHECK(!easy_sync_master_resolve_gap(&master, from, to, force, "lost", "op"));
}
/* Gaps are read again in the background; settled is not enough. */
static void filled_after(uint32_t ms)
{
    sim_run(ms);
    sim_settle(2000);
    sim_check_no_gaps();
}
static const gw_journal_t *journal(void) { return &gw_db.journal[gw_db.current - 1]; }

/* ---- opening ------------------------------------------------------------- */
static void test_damaged_record(void)
{
    unsigned place, n;
    for (place = 0; place < 3; ++place) {        /* first, in the middle, newest */
        uint64_t bad = place == 0 ? 3 : place == 1 ? 5 : 8, start;
        synced(2);
        sim_appends(6);
        fx_damage(bad);
        start = sim_elapsed;
        wait_for(EASY_SYNC_EV_GAP_OPENED, 40000);
        CHECK(sim_elapsed - start >= 30000);     /* 4 reads, 10 s apart */
        CHECK(LAST(GAP_OPENED).from == bad && LAST(GAP_OPENED).to == bad && LAST(GAP_OPENED).detail == EASY_SYNC_GAP_UNREADABLE);
        for (n = 0, start = 0; start < sent_count; ++start) n += sent[start].cmd.start_seq == bad && sent[start].cmd.max_records;
        CHECK(n == 4);
        sim_run(3000);
        CHECK(sim_store_state().through == 8 && sim_store_state().cursor == bad - 1 && node.acked_seq == bad - 1);
        sim_check();
        gateway_boot();                          /* nothing <= through is fetched again ... */
        sim_forget();
        sim_run(2000);
        for (n = 0; n < sent_count; ++n)
            if (sent[n].cmd.max_records && sent[n].cmd.start_seq != bad) /* ... but the anchor */
                CHECK(sent[n].cmd.start_seq == sim_store_state().last_record && sent[n].cmd.max_records == 1);
        resolve(bad, bad, 0);
        wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
        CHECK(!LAST(RESOLVE_DONE).detail);
        sim_settle(2000);
        CHECK(node.acked_seq == 8 && !EV(LATE_RECORD));
    }
}
static void test_several_gaps(void)
{
    synced(1);
    sim_appends(9);
    fx_damage(3); fx_damage(4); fx_damage(6); fx_damage(9);
    sim_run(100000);
    CHECK(sim_store_state().through == 10 && sim_store_state().open_gaps == 3 && node.acked_seq == 2);
    CHECK(journal()->gap[0].gap.from == 3 && journal()->gap[0].gap.to == 4);
    resolve(6, 6, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    sim_run(2000);
    CHECK(node.acked_seq == 2);
    sim_forget();
    resolve(3, 4, 0);
    CHECK(easy_sync_master_resolve_gap(&master, 9, 9, 0, "r", "o") == EASY_SYNC_ERR_VALUE);   /* one at a time */
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    sim_run(2000);
    CHECK(node.acked_seq == 8);
    sim_forget();
    resolve(3, 4, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_NOT_FOUND, 5000);
    resolve(8, 9, 0);
    while (EV(RESOLVE_NOT_FOUND) < 2) (void)sim_step();
    resolve(9, 9, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    sim_settle(2000);
}
static void test_first_seq_zero(void)
{
    synced(2);
    sim_appends(3);
    next_fails = 1;                              /* node cannot say what comes next, and no flag */
    bad_from = 3; bad_to = 5;
    sim_run(25000);
    sim_appends(1);                              /* new ones still count up to the last read */
    wait_for(EASY_SYNC_EV_GAP_OPENED, 20000);
    CHECK(LAST(GAP_OPENED).from == 3 && LAST(GAP_OPENED).to == 6);
    next_fails = 0;
    bad_from = 0;
    sim_cfg.rescan_ms = 60000;
    sim_forget();
    sim_run(3700000);                            /* the hourly look fills it */
    CHECK(EV(GAP_FILLED) == 1);
    filled_after(2000);
}
static void test_storage_error_flag(void)
{
    uint64_t start;
    synced(2);                                   /* with a next record: 10 minutes */
    sim_appends(6);
    storage_error = 2;
    bad_from = bad_to = 5;
    start = sim_elapsed;
    sim_run(590000);
    CHECK(EV(STORAGE_WAIT) == 1 && !EV(GAP_OPENED) && sim_store_state().through == 4 && node.acked_seq == 4);
    CHECK(sent_command < 80);
    wait_for(EASY_SYNC_EV_GAP_OPENED, 30000);
    CHECK(sim_elapsed - start >= 600000);
    sim_run(2000);
    CHECK(sim_store_state().through == 8 && sim_store_state().cursor == 4);
    bad_from = 0;                                /* flag goes off: read again */
    storage_error = 0;
    filled_after(35000);

    synced(2);                                   /* nothing known: never */
    sim_appends(6);
    storage_error = 1;
    bad_from = 5; bad_to = 8;
    sim_run(3600000);
    CHECK(EV(STORAGE_WAIT) == 1 && !EV(GAP_OPENED) && sim_store_state().through == 4);
    storage_error = 0;                           /* 3 retries count from here */
    next_fails = 1;
    sim_run(28000);
    CHECK(!EV(GAP_OPENED));
    wait_for(EASY_SYNC_EV_GAP_OPENED, 20000);
    bad_from = 0;
    next_fails = 0;
    resolve(5, 8, 0);                            /* readable again: nothing is given up */
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    CHECK(EV(GAP_FILLED));
    filled_after(2000);

    synced(2);                                   /* error goes away in time: no gap at all */
    sim_appends(6);
    storage_error = 1;
    bad_from = 3; bad_to = 8;
    sim_run(300000);
    storage_error = 0;
    bad_from = 0;
    filled_after(35000);
    CHECK(!EV(GAP_OPENED));
}
static void test_bad_crc(void)
{
    unsigned i, k, n;
    synced(2);
    bad_crc_seq = 4;                             /* damaged once on its way out of the flash */
    bad_crc_times = 1;
    sim_appends(6);
    sim_run(2000);
    CHECK(sim_store_state().through == 3);
    filled_after(12000);
    CHECK(!EV(GAP_OPENED));

    for (i = 0; i < 2; ++i) {                    /* always, first of a batch or later */
        const gw_gap_t *g;
        synced(2);
        bad_crc_seq = 3 + i;
        bad_crc_times = ~0u;
        sim_appends(6);
        wait_for(EASY_SYNC_EV_GAP_OPENED, 40000);
        g = &journal()->gap[0];
        for (n = 0, k = 0; k < sent_count; ++k)
            if (sent[k].cmd.start_seq == 3 + i && sent[k].cmd.max_records) CHECK(++n == 1 || sent[k].cmd.max_records == 1);
        CHECK(n == 4u - i);                      /* seq 4 was refused in the batch from 3 */
        CHECK(g->gap.from == 3 + i && g->gap.to == 3 + i && g->gap.reason == EASY_SYNC_GAP_BAD_RECORD && g->has_raw);
        sim_run(3000);
        CHECK(sim_store_state().through == 8);
        {                                        /* the raw copy is the refused record itself */
            uint8_t r[FX_RECORD_BYTES];
            CHECK(!fx_store.read(NULL, 3 + i, r));
            r[5] ^= 0x40u;
            CHECK(!memcmp(r, g->raw, sizeof r));
        }
        resolve(3 + i, 3 + i, 0);
        wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
        CHECK(journal()->gap[0].gap.resolved);
        sim_settle(2000);
    }
}
static void test_ack_fails(void)
{
    synced(2);
    fx_fault(FAULT_ACK);                         /* once */
    sim_appends(2);
    sim_run(1500);
    CHECK(EV(ACK_FAILED) == 1 && node.acked_seq == 2);
    sim_appends(4);                              /* records still come */
    sim_run(1500);
    CHECK(sim_store_state().through == 8 && node.acked_seq == 2);
    sim_settle(12000);
    CHECK(!EV(GAP_OPENED) && node.acked_seq == 8);
}

/* ---- filling ------------------------------------------------------------- */
static void open_gap_3_to_8(void)
{
    synced(2);
    sim_appends(8);
    bad_from = 3; bad_to = 8;
    wait_for(EASY_SYNC_EV_GAP_OPENED, 40000);
    sim_run(3000);
    CHECK(sim_store_state().through == 10 && sim_store_state().open_gaps == 1);
    sim_forget();
}
static void test_fill(void)
{
    static const struct { uint64_t from, to; unsigned gaps; } still[4] = {{5, 8, 1}, {3, 5, 1}, {3, 3, 1}, {5, 6, 1}};
    unsigned i;
    for (i = 0; i < 4; ++i) {                    /* front, back, most, both ends */
        open_gap_3_to_8();
        bad_from = still[i].from; bad_to = still[i].to;
        sim_run(3700000);
        CHECK(EV(GAP_FILLED) && sim_store_state().open_gaps == still[i].gaps);
        CHECK(journal()->gap[0].gap.from == still[i].from && journal()->gap[0].gap.to == still[i].to);
        CHECK(node.acked_seq == still[i].from - 1u);
        sim_check();
        CHECK(!EV(NO_PROGRESS) && sent_command < 20);
        bad_from = 0;                            /* the node comes back */
        node_off();
        sim_run(5000);
        node_boot();
        filled_after(10000);
    }
    open_gap_3_to_8();                           /* split: 5 can be read */
    bad_from = bad_to = 0;
    fx_damage(4); fx_damage(7);
    sim_run(3700000);
    CHECK(sim_store_state().open_gaps == 2 && node.acked_seq == 3);
    CHECK(gw_record(journal(), 5) && gw_record(journal(), 8) && !gw_record(journal(), 7));
    open_gap_3_to_8();                           /* every hour, not only once */
    sim_run(3 * 3600000u + 600000u);
    bad_from = 0;
    sim_run(3600000u);
    CHECK(EV(GAP_FILLED));
    open_gap_3_to_8();                           /* gateway starts again */
    bad_from = 0;
    gateway_boot();
    filled_after(5000);
}
static void test_resolve(void)
{
    uint64_t start;
    synced(2);                                   /* one bad read is not enough to give up */
    bad_crc_seq = 3;
    bad_crc_times = 7;
    sim_appends(2);
    wait_for(EASY_SYNC_EV_GAP_OPENED, 40000);
    CHECK(bad_crc_times == 3);
    resolve(3, 3, 0);
    start = sim_elapsed;
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    CHECK(sim_elapsed - start >= 3000);          /* 1 s apart */
    CHECK(gw_record(journal(), 3) && !journal()->gaps);

    open_gap_3_to_8();                           /* part can be read: only the rest is given up */
    bad_from = 5; bad_to = 6;
    resolve(3, 7, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    CHECK(gw_record(journal(), 3) && gw_record(journal(), 7) && !gw_record(journal(), 5));
    CHECK(journal()->gap[0].gap.resolved && !journal()->gap[0].gap.forced && journal()->gap[0].gap.to == 6);
    sim_run(5000);
    CHECK(gw_record(journal(), 8));
    sim_settle(3000);

    open_gap_3_to_8();                           /* offline */
    node_off();
    sim_run(3000);
    CHECK(sim_state() == EASY_SYNC_MASTER_OFFLINE);
    resolve(3, 8, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 3000);
    CHECK(sim_store_state().open_gaps == 1);
    resolve(4, 5, 1);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 1000);
    CHECK(LAST(RESOLVE_DONE).detail == 1 && journal()->gap[1].gap.forced && journal()->gap[1].gap.from == 4);
    CHECK(sim_store_state().open_gaps == 2 && !strcmp(journal()->gap[1].operator_name, "op"));

    open_gap_3_to_8();                           /* goes offline in the middle */
    resolve(3, 8, 0);
    while (sent_command < 1) (void)sim_step();
    node_off();
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 5000);
    CHECK(sim_store_state().open_gaps == 1);

    open_gap_3_to_8();                           /* storage error, before and in the middle */
    storage_error = 1;
    sim_run(3000);
    resolve(3, 8, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 3000);
    storage_error = 0;
    sim_run(3000);
    sim_forget();
    resolve(3, 8, 0);
    while (sent_command < 1) (void)sim_step();
    storage_error = 1;
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 5000);
    CHECK(sim_store_state().open_gaps == 1);
    resolve(3, 8, 1);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    CHECK(!sim_store_state().open_gaps && journal()->gap[0].gap.forced);

    open_gap_3_to_8();                           /* the error comes with the very last read */
    sim_forget();
    bad_from = 0;
    fx_damage(8);
    resolve(8, 8, 0);
    while (sent_command < 4) (void)sim_step();
    storage_error = 1;
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 3000);
    CHECK(sim_store_state().open_gaps);

    open_gap_3_to_8();                           /* force changes nothing for a healthy node */
    bad_from = bad_to = 5;
    resolve(3, 8, 1);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    CHECK(!LAST(RESOLVE_DONE).detail && journal()->gap[0].gap.from == 5 && journal()->gap[0].gap.to == 5);
}
static void test_resolve_store_faults(void)
{
    unsigned i, done = 0;
    int f;
    for (f = GW_FAIL; f <= GW_UNSURE_NOT_WRITTEN; ++f)
        for (i = 0; i < 9; ++i) {
            open_gap_3_to_8();
            bad_from = 5; bad_to = 6;
            resolve(3, 8, 0);
            gw_fault((gw_fault_t)f, i, 1);
            wait_for(EASY_SYNC_EV_RESOLVE_DONE, 20000);
            CHECK(!sim_store_state().open_gaps && gw_record(journal(), 4) && gw_record(journal(), 8));
            gw_fault(GW_FAIL, 0, 0);
            sim_settle(40000);
            done += EV(STORE_FAULT) != 0;
        }
    CHECK(done >= 12);
}

/* ---- conflicts and halts ------------------------------------------------- */
/* The node loses its tail and its backup RAM while the gateway is away, and
 * gives the same numbers to other records. */
static void reuse_numbers(uint64_t from, unsigned count)
{
    node_off();
    fx_lose_from(from);
    high_water = 0;
    node_boot();
    CHECK(sim_newest() == from - 1u);
    while (count--) CHECK(!sim_append());
}
static void stored_not_acked(unsigned records)   /* the last ones stored, but not ACKed */
{
    synced(2);
    sim_appends(records);
    while (sim_store_state().through < 2 + records) (void)sim_step();
    CHECK(node.acked_seq < 2 + records);
}
static void test_conflict_on_verify(void)
{
    uint8_t old[FX_RECORD_BYTES];
    unsigned commands;
    stored_not_acked(2);
    memcpy(old, gw_record(journal(), 4)->data, sizeof old);
    reuse_numbers(4, 3);                         /* newest is 6 now, above through */
    CHECK(node.acked_seq <= 3);
    gateway_boot();
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    CHECK(LAST(HALTED).from == 4 && LAST(HALTED).detail == EASY_SYNC_HALT_CONFLICT);
    sim_run(2000);
    CHECK(sim_store_state().halt == EASY_SYNC_HALT_CONFLICT && sim_store_state().halt_seq == 4);
    CHECK(!memcmp(gw_record(journal(), 4)->data, old, sizeof old));
    {
        uint8_t r[FX_RECORD_BYTES];
        CHECK(!fx_store.read(NULL, 4, r) && !memcmp(r, journal()->halt_raw, sizeof r) && journal()->halt_has_raw);
    }
    commands = sent_command;
    gateway_boot();                              /* still halted, still polled */
    sent_fast = sent_status = 0;
    sim_run(70000);
    CHECK(sim_state() == EASY_SYNC_MASTER_HALTED && sent_command == commands && sent_fast > 50 && sent_status >= 2);
    CHECK(easy_sync_master_resolve_gap(&master, 1, 1, 1, "r", "o") == 0);
    wait_for(EASY_SYNC_EV_RESOLVE_REFUSED, 3000);

    sim_forget();                                /* check again: it is still there */
    CHECK(!easy_sync_master_clear_halt(&master, "checked", "op"));
    CHECK(easy_sync_master_clear_halt(&master, "checked", "op") == EASY_SYNC_ERR_VALUE);
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    CHECK(EV(HALT_CLEARED) == 1 && sent_command == 1 && journal()->clears == 1);
    sim_run(5000);
    CHECK(sent_command == 1 && sim_store_state().halt == EASY_SYNC_HALT_CONFLICT);

    sim_forget();                                /* the gateway dies in the middle of it */
    CHECK(!easy_sync_master_clear_halt(&master, "checked", "op"));
    while (sim_store_state().halt != EASY_SYNC_HALT_RECHECK) (void)sim_step();
    gateway_boot();
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    sim_run(3000);
    CHECK(sent_command == 1 && sim_store_state().halt == EASY_SYNC_HALT_CONFLICT);

    bad_from = bad_to = 4;                       /* unreadable proves nothing: halted again */
    sim_forget();
    CHECK(!easy_sync_master_clear_halt(&master, "checked", "op"));
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    sim_run(3000);
    CHECK(sent_command == 1 && sim_store_state().halt == EASY_SYNC_HALT_CONFLICT && journal()->halt_has_raw);
}
static void test_conflict_goes_away(void)
{
    /* The gateway's record was wrong, and was corrected in the database. */
    uint8_t r[FX_RECORD_BYTES];
    unsigned pass;
    for (pass = 0; pass < 2; ++pass) {           /* the conflict is the anchor, or below it */
        uint64_t seq = pass ? 3 : 4;
        stored_not_acked(2);
        reuse_numbers(5, 2);                     /* nothing lost, two new ones */
        CHECK(!fx_store.read(NULL, seq, r));
        ((gw_record_t *)(uintptr_t)gw_record(journal(), seq))->data[0] ^= 1u;
        gw_db.journal[0].state.halt = EASY_SYNC_HALT_CONFLICT;
        gw_db.journal[0].state.halt_seq = seq;
        gateway_boot();
        sim_run(3000);
        CHECK(sim_state() == EASY_SYNC_MASTER_HALTED);
        sim_forget();
        CHECK(!easy_sync_master_clear_halt(&master, "r", "op"));
        wait_for(EASY_SYNC_EV_HALTED, 3000);     /* also below the anchor */
        sim_run(100);
        memcpy(((gw_record_t *)(uintptr_t)gw_record(journal(), seq))->data, r, sizeof r);
        CHECK(!easy_sync_master_clear_halt(&master, "r", "op"));
        filled_after(5000);
        CHECK(sim_store_state().halt == EASY_SYNC_HALT_NONE);
    }
}
/* A sound database never answers these to the master, so a wrapper does. */
static int odd_commit(void *ctx, const easy_sync_gw_key_t *key, uint64_t first, uint16_t count, uint16_t bytes,
                      const uint8_t *records, easy_sync_gw_commit_t *c, easy_sync_gw_state_t *state)
{
    int err;
    if (first == 3 && count == 4) { c->conflict_seq = 5; return EASY_SYNC_GW_CONFLICT; }
    err = gw_store.commit_batch(ctx, key, first, count, bytes, records, c, state);
    if (!err) c->late = 1;
    return err;
}
static void test_conflict_elsewhere(void)
{
    uint8_t r[FX_RECORD_BYTES];
    stored_not_acked(2);                         /* seq 3 is sound now, but the anchor is not */
    reuse_numbers(5, 1);
    CHECK(!fx_store.read(NULL, 4, r));
    ((gw_record_t *)(uintptr_t)gw_record(journal(), 4))->data[0] ^= 1u;
    gw_db.journal[0].state.halt = EASY_SYNC_HALT_RECHECK;
    gw_db.journal[0].state.halt_seq = 3;
    gateway_boot();
    wait_for(EASY_SYNC_EV_HALTED, 3000);
    CHECK(LAST(HALTED).from == 4);
}
static void test_conflict_on_commit(void)
{
    easy_sync_gw_store_t odd = gw_store;
    uint8_t r[FX_RECORD_BYTES];
    synced(2);
    odd.commit_batch = odd_commit;
    sim_cfg.store = &odd;
    gateway_boot();
    sim_appends(4);
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    CHECK(LAST(HALTED).from == 5 && sent_command == 1);
    sim_run(5000);
    CHECK(sent_command == 1 && node.acked_seq == 2 && sim_store_state().through == 2);
    CHECK(!fx_store.read(NULL, 5, r) && !memcmp(r, journal()->halt_raw, sizeof r));   /* the third of the batch */
    synced(2);
    sim_cfg.store = &odd;
    gateway_boot();
    sim_appends(1);
    wait_for(EASY_SYNC_EV_LATE_RECORD, 5000);
    CHECK(LAST(LATE_RECORD).from == 3 && LAST(LATE_RECORD).to == 3 && LAST(LATE_RECORD).detail == 1);
    sim_cfg.store = &gw_store;
}
static void test_halt_not_saved(void)
{
    unsigned commands, i;
    stored_not_acked(2);
    reuse_numbers(4, 3);
    gateway_boot();
    while (sim_state() != EASY_SYNC_MASTER_VERIFY || !master.op) (void)sim_step();   /* the record is here */
    gw_fault(GW_FAIL, 0, 15);                    /* longer than a STATUS period; compare works, then the flag cannot be stored */
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    commands = sent_command;
    for (i = 0; i < 400 && sim_store_state().halt == EASY_SYNC_HALT_NONE; ++i) {
        easy_sync_master_info_t info;
        easy_sync_master_info(&master, &info);
        CHECK(info.state == EASY_SYNC_MASTER_HALTED && !info.halt_saved && info.store.through == 4);
        (void)sim_step();
    }
    CHECK(sim_store_state().halt == EASY_SYNC_HALT_CONFLICT && journal()->halt_has_raw && sent_command == commands);
    CHECK(EV(STORE_FAULT) == 1 && EV(STORE_OK) == 1);

    stored_not_acked(2);                         /* a new journal before it is saved: goes to the old one */
    reuse_numbers(4, 3);
    gateway_boot();
    while (sim_state() != EASY_SYNC_MASTER_VERIFY || !master.op) (void)sim_step();
    gw_fault(GW_FAIL, 0, 4);
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    node_off();
    fx_format(JOURNAL2);
    high_water = 0;
    node_boot();
    sim_appends(2);
    sim_run(60000);                              /* no sim_check: the ledger has the new seq 4 */
    CHECK(sim_settled());
    CHECK(gw_find(DEVICE, JOURNAL)->state.halt == EASY_SYNC_HALT_CONFLICT);
    CHECK(gw_find(DEVICE, JOURNAL2)->state.halt == EASY_SYNC_HALT_NONE && gw_find(DEVICE, JOURNAL2)->records == 2);
    CHECK(EV(JOURNAL_CHANGED) == 1);
}
/* The node restarts between two polls, so nothing but one 0x06 shows it. */
static unsigned busy_once;
static int one_0x06(uint8_t function, uint16_t address, uint16_t quantity, uint16_t *regs)
{
    (void)function; (void)quantity; (void)regs;
    if (address != EASY_SYNC_FAST_STATUS_BASE || !busy_once) return PASS;
    --busy_once;
    return EASY_SYNC_EX_BUSY;
}
static void test_quick_restart(void)
{
    synced(2);
    fx_fault(FAULT_ACK);
    sim_appends(4);
    while (sim_store_state().through < 6 || sim_state() != EASY_SYNC_MASTER_IDLE) (void)sim_step();
    CHECK(node.acked_seq == 2);
    reuse_numbers(5, 4);
    busy_once = 1;
    script = one_0x06;
    wait_for(EASY_SYNC_EV_HALTED, 3000);
    CHECK(LAST(HALTED).from == 6 && node.acked_seq == 2);
}
static void test_node_went_back(void)
{
    open_gap_3_to_8();                           /* newest between cursor and through */
    reuse_numbers(6, 0);
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    CHECK(LAST(HALTED).detail == EASY_SYNC_HALT_SEQ_BEHIND);

    stored_not_acked(4);                         /* through > newest */
    reuse_numbers(5, 0);
    gateway_boot();
    sim_forget();
    wait_for(EASY_SYNC_EV_HALTED, 5000);
    CHECK(LAST(HALTED).detail == EASY_SYNC_HALT_SEQ_BEHIND && !sent_command);
    sim_run(1000);
    CHECK(sim_store_state().halt == EASY_SYNC_HALT_SEQ_BEHIND);
    CHECK(!easy_sync_master_clear_halt(&master, "r", "op"));
    sim_run(5000);
    CHECK(EV(HALTED) == 2 && !sent_command && sim_store_state().halt == EASY_SYNC_HALT_SEQ_BEHIND);
    sim_appends(3);                              /* above through, with other content: found by VERIFY */
    CHECK(!easy_sync_master_clear_halt(&master, "r", "op"));
    sim_run(5000);
    CHECK(EV(HALTED) == 3 && sim_store_state().halt == EASY_SYNC_HALT_CONFLICT);

    synced(4);                                   /* went back, but not behind the gateway */
    node_frozen = 1;
    sim_appends(4);
    sim_run(1200);
    CHECK(master.status.newest_seq == 8 && sim_store_state().through == 4);
    reuse_numbers(7, 0);
    node_frozen = 0;
    sim_settle(10000);
    CHECK(EV(SEQ_REGRESSED) == 1 && !EV(HALTED) && sim_store_state().through == 6);
}
static void test_anchor(void)
{
    unsigned n, i, bad;
    for (bad = 1; bad <= 4; ++bad) {
        synced(2);
        fx_fault(FAULT_ACK);                     /* 3..8 stored, ACKs up to 2 */
        sim_appends(6);
        while (sim_store_state().through < 8) (void)sim_step();
        CHECK(node.acked_seq == 2);
        bad_from = 9u - bad; bad_to = 8;
        gateway_boot();
        sim_forget();
        while (sim_state() != EASY_SYNC_MASTER_IDLE) (void)sim_step();
        for (n = i = 0; i < sent_count; ++i) if (sent[i].cmd.max_records) CHECK(sent[i].cmd.start_seq == 8u - n++);
        CHECK(n == (bad < 4 ? bad + 1 : 4) && EV(VERIFY_SKIPPED) == (bad == 4));
        filled_after(3000);
    }
    stored_not_acked(2);                         /* fewer than 3 others */
    bad_from = 3; bad_to = 4;
    gateway_boot();
    sim_settle(5000);
    CHECK(EV(VERIFY_SKIPPED) == 1);
}

/* ---- database ------------------------------------------------------------ */
static void test_old_database(void)
{
    static gw_db_t old;
    unsigned i;
    synced(4);
    old = gw_db;
    for (i = 0; i < 6; ++i) { sim_appends(4); sim_settle(3000); }
    CHECK(sim_newest() == 28 && !fx_is_durable(6));
    gw_db = old;                                 /* restored from a backup, epoch too */
    sim_new_tokens();
    database_restored = 1;
    gateway_boot();
    sim_forget();
    sim_run(5000);
    database_restored = 0;
    CHECK(EV(STORE_BEHIND) == 1 && LAST(STORE_BEHIND).from == 4 && LAST(STORE_BEHIND).to == 28);
    CHECK(EV(GAP_OPENED) == 1 && LAST(GAP_OPENED).from == 5 && LAST(GAP_OPENED).detail == EASY_SYNC_GAP_RECLAIMED);
    CHECK(sim_store_state().through == 28 && sim_store_state().last_record == 28 && !EV(HALTED));
    sim_check();
    CHECK(node.acked_seq == 28);
    resolve(5, LAST(GAP_OPENED).to, 0);
    wait_for(EASY_SYNC_EV_RESOLVE_DONE, 15000);
    sim_appends(2);
    sim_settle(3000);
}
static void test_store_down(void)
{
    unsigned commands;
    synced(4);
    gw_fault(GW_FAIL, 0, ~0u);
    sim_appends(4);
    wait_for(EASY_SYNC_EV_STORE_FAULT, 3000);
    commands = sent_command;
    sent_fast = 0;
    sim_run(120000);
    CHECK(sent_command == commands && sent_fast > 100 && sim_state() == EASY_SYNC_MASTER_STORE_FAULT);
    CHECK(EV(STORE_FAULT) == 1 && node.acked_seq == 4 && gw_calls < 60);
    sim_appends(2);                              /* the application still sees the node */
    sim_run(1500);
    CHECK(master.fast.newest_seq == 10);
    gw_fault(GW_FAIL, 0, 0);
    filled_after(8000);
}
static void test_database_read_only(void)
{
    unsigned commands;
    synced(4);
    gw_read_only = 1;                            /* a full disk: loading still works */
    sim_appends(4);
    wait_for(EASY_SYNC_EV_STORE_FAULT, 3000);
    commands = sent_command;
    sim_run(60000);
    CHECK(sent_command == commands && EV(STORE_FAULT) == 1 && !EV(STORE_OK));
    gw_read_only = 0;
    filled_after(8000);
    sim_forget();
    gw_fault(GW_FAIL, 0, 1);                     /* the wait is short again */
    sim_appends(1);
    wait_for(EASY_SYNC_EV_STORE_FAULT, 3000);
    commands = now;
    wait_for(EASY_SYNC_EV_STORE_OK, 5000);
    CHECK(now - commands < 1500);
}
static void test_tokens(void)
{
    synced(2);                                   /* request_id runs out */
    master.request_id = UINT32_MAX - 1u;
    sim_appends(6);
    sim_settle(3000);
    CHECK(gw_db.epoch == 2 && node.held[5] <= 3);
    sim_check_no_gaps();

    synced(2);                                   /* the epoch counter went back */
    node_frozen = 1;
    sim_appends(1);
    while (!sent_command) (void)sim_step();      /* held by the node: epoch 1, request 3 */
    gw_db.epoch = 0;
    sim_new_tokens();
    gateway_boot();
    master.epoch = 1;
    master.request_id = sent[sent_count - 1].cmd.request_id - 1u;
    gw_db.epoch = 1;
    sim_appends(1);                              /* same token, other content: 0x03 */
    node_frozen = 0;
    sim_settle(5000);
    CHECK(gw_db.epoch == 2);
    sim_check_no_gaps();

    synced(2);                                   /* node still works for the last gateway */
    node_frozen = 1;
    sim_appends(2);
    while (!sent_command) (void)sim_step();
    gateway_boot();
    sim_appends(1);
    sim_forget();
    sim_run(5000);
    CHECK(sent_command > 5 && EV(NODE_SLOW) == 1 && sim_store_state().through == 2);
    node_frozen = 0;
    filled_after(6000);
}
int main(void)
{
    test_damaged_record();
    test_several_gaps();
    test_first_seq_zero();
    test_storage_error_flag();
    test_bad_crc();
    test_ack_fails();
    test_fill();
    test_resolve();
    test_resolve_store_faults();
    printf("gaps: ok\n");
    test_conflict_on_verify();
    test_conflict_goes_away();
    test_conflict_elsewhere();
    test_conflict_on_commit();
    test_halt_not_saved();
    test_quick_restart();
    test_node_went_back();
    test_anchor();
    printf("halts: ok\n");
    test_old_database();
    test_store_down();
    test_database_read_only();
    test_tokens();
    printf("database: ok\n");
    return 0;
}
