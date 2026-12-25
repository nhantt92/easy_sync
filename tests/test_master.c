/* The master against the real node: main path. */
#include "sim.h"

static void test_main_path(void)
{
    sim_start();
    sim_settle(2000);                            /* empty node: no COMMAND */
    CHECK(sent_command == 0 && sent_status == 1 && gw_db.epoch == 0);
    sim_appends(10);
    sim_settle(2000);
    sim_check_no_gaps();
    CHECK(sent_command == 4);                    /* 4 + 4 + 2, last ACK */
    CHECK(sent[sent_count - 2].cmd.flags == ACK && sent[sent_count - 2].cmd.max_records == 0);
    CHECK(sent[sent_count - 2].cmd.ack_through == 10);
    sim_forget();
    sim_run(60000);                              /* quiet: polls only */
    CHECK(!sent_command && !sent_result && sent_status >= 1 && sent_status <= 3);
    CHECK(sent_fast >= 55 && sent_fast <= 61 && !events[EASY_SYNC_EV_NO_PROGRESS]);
    CHECK(gw_calls < 12);
}
static void test_long_run(void)
{
    unsigned i;
    sim_start();
    for (i = 0; i < 200; ++i) {                  /* needs reclaiming: 12 slots */
        sim_appends(1 + i % 3);
        sim_settle(5000);
    }
    sim_check_no_gaps();
    CHECK(!events[EASY_SYNC_EV_NO_PROGRESS] && !events[EASY_SYNC_EV_GAP_OPENED]);
}
static void test_quiet_for_days(void)
{
    sim_start();
    sim_cfg.fast_period_ms = 30000;              /* less steps */
    gateway_boot();
    now = 0xFFFFFF00u;                           /* clock wraps at once ... */
    gateway_boot();
    sim_appends(5);
    sim_run(30u * 86400000u);                    /* ... and old timers look like future ones */
    sim_settle(1);
    sim_appends(3);
    sim_settle(40000);
    sim_check_no_gaps();
    CHECK(!events[EASY_SYNC_EV_NO_PROGRESS] && !events[EASY_SYNC_EV_OFFLINE]);
}
static void test_restart_of_gateway(void)
{
    sim_start();
    sim_appends(6);
    while (sim_store_state().through < 6) (void)sim_step();
    CHECK(node.acked_seq < 6);                   /* last ACK not sent */
    gateway_boot();
    sim_settle(2000);
    sim_check_no_gaps();
    sim_forget();
    gateway_boot();                              /* nothing new: nothing to read again */
    sim_settle(2000);
    CHECK(!sent_command && gw_db.epoch == 2);
    fx_lose_ack(1);                              /* the node lost its newest mark */
    node_off();
    node_boot();
    CHECK(node.acked_seq < 6);
    sim_settle(31000);                           /* seen in the next STATUS */
    CHECK(node.acked_seq == 6);
}
static void test_arguments(void)
{
    easy_sync_master_config_t c;
    easy_sync_gw_store_t s = gw_store;
    sim_start();
    c = sim_cfg;
    CHECK(easy_sync_master_init(NULL, &c, 0) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_master_init(&master, NULL, 0) == EASY_SYNC_ERR_ARG);
    c.batch = NULL; CHECK(easy_sync_master_init(&master, &c, 0) == EASY_SYNC_ERR_ARG);
    c = sim_cfg; c.store = &s; s.prev_record = NULL;
    CHECK(easy_sync_master_init(&master, &c, 0) == EASY_SYNC_ERR_ARG);
    c = sim_cfg; c.record_bytes = 203; CHECK(easy_sync_master_init(&master, &c, 0) == EASY_SYNC_ERR_VALUE);
    c = sim_cfg; c.rescan_ms = 604800001u; CHECK(easy_sync_master_init(&master, &c, 0) == EASY_SYNC_ERR_VALUE);
    c = sim_cfg; c.validate_record = NULL; c.on_event = NULL; c.hook_ctx = NULL;
    CHECK(!easy_sync_master_init(&master, &c, now));
    sim_appends(3);
    sim_settle(2000);
    sim_check_no_gaps();
    CHECK(easy_sync_master_resolve_gap(&master, 0, 1, 0, "r", "o") == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_master_resolve_gap(&master, 2, 1, 0, "r", "o") == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_master_resolve_gap(&master, 1, 1, 0, NULL, "o") == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_master_clear_halt(&master, "r", "o") == EASY_SYNC_ERR_VALUE);
}
int main(void)
{
    test_main_path();
    test_long_run();
    test_quiet_for_days();
    test_restart_of_gateway();
    test_arguments();
    printf("master: ok; context %zu bytes\n", sizeof(easy_sync_master_t));
    return 0;
}
