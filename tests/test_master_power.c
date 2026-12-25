/* One fault at every possible place of a 40 record run, then random faults.
 * Usage: test_master_power line|gateway|store|node SHARD SHARDS
 *        test_master_power random RUNS SEED */
#include "sim.h"

static unsigned long runs, total_events[64];

static void begin(void)
{
    sim_start();
    now = 0xFFFFFFFFu - 1500u;                   /* wraps in the middle */
    gateway_boot();
}
static void forty_records(void)
{
    unsigned turn = 0;
    while (node_down || sim_newest() < 40) {
        sim_run(turn % 7 == 6 ? 900 : 60);
        if (turn % 5) (void)sim_append();
        ++turn;
        CHECK(turn < 2000);
    }
}
static void finish(uint32_t limit)
{
    sim_settle(limit);
    sim_check_no_gaps();
    CHECK(!events[EASY_SYNC_EV_HALTED] && !events[EASY_SYNC_EV_GAP_OPENED] && !events[EASY_SYNC_EV_JOURNAL_CHANGED]);
    ++runs;
}

static void line_faults(unsigned shard, unsigned shards)
{
    unsigned total, i;
    int f;
    begin();
    forty_records();
    finish(5000);
    total = sent_count;
    for (f = LOSE_REQUEST; f <= PORT_FAILS; ++f)
        for (i = shard; i < total; i += shards) {
            begin();
            line_next = (line_fault_t)f;
            while (sent_count < i) { sim_run(1); if (!node_down && sim_newest() < 8) (void)sim_append(); }
            line_next_times = 1;
            forty_records();
            finish(40000);
        }
}
static void gateway_cuts_everywhere(unsigned shard, unsigned shards)
{
    long total, i;
    begin();
    gw_arm(-1);
    forty_records();
    finish(5000);
    total = gw_points();
    for (i = (long)shard; i < total; i += (long)shards) {
        unsigned before = gateway_cuts;
        begin();
        gw_arm(i);
        forty_records();
        finish(5000);
        CHECK(gateway_cuts == before + 1);
        CHECK(!events[EASY_SYNC_EV_NO_PROGRESS]);
    }
}
static void store_faults(unsigned shard, unsigned shards)
{
    unsigned total, i, times;
    int f;
    begin();
    forty_records();
    finish(5000);
    total = gw_calls;
    for (f = GW_FAIL; f <= GW_UNSURE_NOT_WRITTEN; ++f)
        for (times = 1; times <= 4; times += 3)
            for (i = shard; i < total; i += shards) {
                begin();
                gw_fault((gw_fault_t)f, i, times);
                forty_records();
                finish(60000);
                CHECK(events[EASY_SYNC_EV_STORE_FAULT] >= 1);
                CHECK(events[EASY_SYNC_EV_STORE_FAULT] == events[EASY_SYNC_EV_STORE_OK]);
            }
}
static void node_cuts_everywhere(unsigned shard, unsigned shards)
{
    long total, i;
    int mode;
    begin();
    power_arm(-1, CUT_BEFORE);
    forty_records();
    finish(5000);
    total = power_points();
    for (i = (long)shard; i < total; i += (long)shards)
        for (mode = CUT_BEFORE; mode <= CUT_AFTER; ++mode) {
            unsigned before = node_cuts;
            begin();
            power_arm(i, (cut_mode_t)mode);
            forty_records();
            finish(45000);
            CHECK(node_cuts == before + 1);
            if (!power_cut_was_write) break;     /* the modes are the same */
        }
}

/* ---- everything at once -------------------------------------------------- */
static uint64_t seed;
static int finished;
static void report(void) { if (!finished) fprintf(stderr, "seed %llu\n", (unsigned long long)seed); }

static void random_run(void)
{
    unsigned level = 1 + sim_below(80), turns = 40 + sim_below(100), t, damaged = 0;
    begin();
    now = (uint32_t)sim_random();
    if (sim_below(2)) sim_cfg.rescan_ms = 1000 + sim_below(60000);
    if (sim_below(2)) sim_cfg.storage_wait_ms = 20000;
    if (sim_below(2)) sim_cfg.gap_retry_ms = 200;
    gateway_boot();
    node_work_ms = sim_below(3) ? sim_below(60) : 0;
    node_restart_ms = 100 + sim_below(4000);
    for (t = 0; t < turns; ++t) {
        line.lose_request = sim_below(level);
        line.lose_reply = sim_below(level);
        line.double_request = sim_below(level);
        line.damage_request = sim_below(level);
        line.damage_reply = sim_below(level);
        line.late_reply = sim_below(level / 2 + 1);
        line.port = sim_below(level / 4 + 1);
        if (!sim_below(4)) gw_arm((long)sim_below(60));
        if (!sim_below(4)) power_arm((long)sim_below(60), (cut_mode_t)sim_below(3));
        if (!sim_below(6)) gw_fault((gw_fault_t)sim_below(3), sim_below(5), 1 + sim_below(4));
        if (!sim_below(12)) node_work_ms = sim_below(4000);
        if (!sim_below(12)) node_frozen = !node_frozen;
        if (!sim_below(10)) storage_error = (int)sim_below(3);
        if (!sim_below(10) && !master.resolve_stage && !node_down && sim_newest()) {   /* a chip that reads badly for a while */
            bad_from = 1 + sim_below((unsigned)sim_newest());
            bad_to = bad_from + sim_below(4);
        }
        if (!master.resolve_stage && (!sim_below(6) || (sim_store_state().open_gaps && !sim_below(3)))) bad_from = bad_to = 0;
        if (!sim_below(10) && !node_down && sim_newest()) { bad_crc_seq = 1 + sim_below((unsigned)sim_newest()); bad_crc_times = 1 + sim_below(3); }
        if (!sim_below(15) && !node_down && sim_newest() > damaged + 3u) {   /* gone for good */
            uint64_t seq = sim_newest() - sim_below(2);
            if (fx_is_durable(seq)) { fx_damage(seq); damaged = (unsigned)seq; }
        }
        if (!sim_below(12) && gw_db.current && gw_db.journal[gw_db.current - 1].gaps) {
            const gw_journal_t *j = &gw_db.journal[gw_db.current - 1];
            const easy_sync_gap_t *g = &j->gap[sim_below(j->gaps)].gap;
            (void)easy_sync_master_resolve_gap(&master, g->from, g->to, !sim_below(6), "r", "o");
        }
        (void)sim_append();
        if (sim_below(3)) (void)sim_append();
        sim_run(1 + sim_below(sim_below(6) ? 400 : 20000));
        sim_check();
    }
    /* All faults end. */
    memset(&line, 0, sizeof line);
    gw_arm(-1);
    gw_fault(GW_FAIL, 0, 0);
    power_disarm();
    node_frozen = storage_error = 0;
    node_work_ms = 0;
    bad_from = bad_to = bad_crc_seq = 0;
    bad_crc_times = 0;
    sim_run(20000);
    for (t = 0; sim_store_state().open_gaps; ++t) {
        easy_sync_gap_t g;
        uint32_t n;
        easy_sync_gw_key_t key = {DEVICE, JOURNAL};
        CHECK(t < 60 && !gw_store.list_gaps(NULL, &key, 0, 0, &g, 1, &n) && n == 1);
        (void)easy_sync_master_resolve_gap(&master, g.from, g.to, 0, "r", "o");
        sim_run(40000);
    }
    sim_run(130000);
    sim_settle(130000);
    CHECK(!events[EASY_SYNC_EV_HALTED] && !events[EASY_SYNC_EV_JOURNAL_CHANGED]);
    CHECK(sim_store_state().halt == EASY_SYNC_HALT_NONE);
    for (t = 0; t < 64; ++t) total_events[t] += events[t];
    ++runs;
}
int main(int argc, char **argv)
{
    unsigned a, b;
    CHECK(argc == 4);
    a = (unsigned)strtoul(argv[2], NULL, 10);
    b = (unsigned)strtoul(argv[3], NULL, 10);
    if (!strcmp(argv[1], "line")) line_faults(a, b);
    else if (!strcmp(argv[1], "gateway")) gateway_cuts_everywhere(a, b);
    else if (!strcmp(argv[1], "store")) store_faults(a, b);
    else if (!strcmp(argv[1], "node")) node_cuts_everywhere(a, b);
    else {
        atexit(report);
        for (seed = b; seed < (uint64_t)b + a; ++seed) { sim_seed(seed); random_run(); }
        finished = 1;
        printf("events: %lu gaps opened, %lu filled, %lu resolved, %lu refused, %lu store faults, %lu offline\n",
               total_events[EASY_SYNC_EV_GAP_OPENED], total_events[EASY_SYNC_EV_GAP_FILLED],
               total_events[EASY_SYNC_EV_RESOLVE_DONE], total_events[EASY_SYNC_EV_RESOLVE_REFUSED],
               total_events[EASY_SYNC_EV_STORE_FAULT], total_events[EASY_SYNC_EV_OFFLINE]);
        CHECK(runs < 50 || (total_events[EASY_SYNC_EV_GAP_FILLED] && total_events[EASY_SYNC_EV_RESOLVE_DONE]));
    }
    printf("%s: %lu runs, %u node cuts, %u gateway cuts\n", argv[1], runs, node_cuts, gateway_cuts);
    return 0;
}
