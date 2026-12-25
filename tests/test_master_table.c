/* Every pair of state and reply in design section 2.1, against a node that
 * says whatever the test wants. Pairs that cannot happen are refused by
 * check_allowed() in sim.c, in every test. Also: no reply may make the master
 * spin. */
#include "sim.h"

enum { DISCOVER = EASY_SYNC_MASTER_DISCOVER, LOAD = EASY_SYNC_MASTER_LOAD, VERIFY = EASY_SYNC_MASTER_VERIFY,
       IDLE = EASY_SYNC_MASTER_IDLE, SENDS = EASY_SYNC_MASTER_SEND, WAITS = EASY_SYNC_MASTER_WAIT_RESULT,
       COMMIT = EASY_SYNC_MASTER_COMMIT, NO_JOURNAL = EASY_SYNC_MASTER_STORAGE_FAULT,
       UNBOUND = EASY_SYNC_MASTER_UNBOUND, WRONG = EASY_SYNC_MASTER_INCOMPATIBLE,
       HALTED = EASY_SYNC_MASTER_HALTED, OFFLINE = EASY_SYNC_MASTER_OFFLINE, NO_STORE = EASY_SYNC_MASTER_STORE_FAULT };

/* ---- a node made of variables -------------------------------------------- */
static easy_sync_status_t f;
static uint16_t f_magic, f_version;
static easy_sync_command_t held;
static int f_code;                               /* result_code, or -1: does its work */
static easy_sync_result_t f_result;              /* with f_code == 100 */
static int f_silent, f_command_exception, f_result_exception, f_status_exception, f_fast_exception;
static uint64_t f_token_skew, f_cookie_skew, f_fast_newest;
static uint16_t f_fast_flags;

static int fake(uint8_t function, uint16_t addr, uint16_t qty, uint16_t *regs)
{
    easy_sync_result_t r;
    uint8_t data[202];
    unsigned i;
    if (f_silent) return SILENT;
    if (addr == EASY_SYNC_STATUS_BASE) {
        if (f_status_exception) return f_status_exception;
        CHECK(!easy_sync_status_encode(&f, regs, qty));
        regs[0] ^= f_magic;
        regs[1] ^= f_version;
        return 0;
    }
    if (addr == EASY_SYNC_FAST_STATUS_BASE) {
        easy_sync_fast_status_t s = {0};
        if (f_fast_exception) return f_fast_exception;
        s.flags = f.flags ^ f_fast_flags;
        s.newest_seq = f_fast_newest ? f_fast_newest : f.newest_seq;
        s.journal_cookie = easy_sync_journal_cookie(f.device_id, f.journal_id) ^ (uint32_t)f_cookie_skew;
        CHECK(!easy_sync_fast_status_encode(&s, regs, qty));
        return 0;
    }
    if (function == 0x10) {
        if (f_command_exception) return f_command_exception;
        CHECK(!easy_sync_command_parse(addr, qty, regs, 48, &held));
        return 0;
    }
    if (f_result_exception) return f_result_exception;
    memset(&r, 0, sizeof r);
    r.gateway_epoch = held.gateway_epoch;
    r.request_id = held.request_id;
    r.device_id = held.device_id;
    r.journal_id = held.journal_id;
    r.acked_seq = f.acked_seq;
    if (f_code == -1) {
        if (held.ack_through > f.acked_seq) r.acked_seq = f.acked_seq = held.ack_through;
        if (held.max_records) {
            r.record_count = held.max_records;
            if (f.newest_seq - held.start_seq < r.record_count) r.record_count = (uint16_t)(f.newest_seq - held.start_seq + 1u);
            r.first_seq = held.start_seq;
        }
    } else if (f_code == 100) {
        r.result_code = f_result.result_code;
        r.record_count = f_result.record_count;
        r.first_seq = f_result.first_seq;
        r.acked_seq = f_result.acked_seq;
    } else {
        r.result_code = (uint16_t)f_code;
        if (f_code == EASY_SYNC_RESULT_IDLE) memset(&r, 0, sizeof r), r.result_code = EASY_SYNC_RESULT_IDLE;
        if (f_code == EASY_SYNC_RESULT_WRONG_TARGET) r.acked_seq = 0;
    }
    r.request_id += (uint32_t)f_token_skew;
    for (i = 0; i < sizeof data; ++i) data[i] = (uint8_t)((r.first_seq + i / 48u) * 7u + i % 48u);
    i = r.record_count;                          /* a header read, or more than was asked for */
    if (24u + 24u * i > qty) r.record_count = 0;
    CHECK(!easy_sync_result_encode(&r, data, 48, regs, qty));
    regs[15] = (uint16_t)i;
    return 0;
}
static void honest(void)
{
    f_magic = f_version = 0;
    f_code = -1;
    f_silent = f_command_exception = f_result_exception = f_status_exception = f_fast_exception = 0;
    f_token_skew = f_cookie_skew = f_fast_newest = 0;
    f_fast_flags = 0;
}
static void start(void)
{
    static const easy_sync_status_t clean = {EASY_SYNC_CAP_FAST_STATUS, DEVICE, JOURNAL, 1, 6, 0, 1, 48, 0, 100};
    sim_start();
    sim_cfg.validate_record = NULL;
    gateway_boot();
    f = clean;
    honest();
    script = fake;
}
static void until(int state)
{
    uint64_t end = sim_elapsed + 200000;
    while ((int)sim_state() != state) { (void)sim_step(); CHECK(sim_elapsed < end); }
}
static void synced(void)
{
    start();
    while (f.acked_seq != 6 || sim_state() != EASY_SYNC_MASTER_IDLE) (void)sim_step();
}
static void reach(int state)
{
    if (state == DISCOVER) { start(); return; }
    synced();
    switch (state) {
    case WAITS:                                  /* slow: STATUS and FAST_STATUS in between */
        f.newest_seq = 8;
        f_code = EASY_SYNC_RESULT_BUSY;
        while (!master.slow) (void)sim_step();
        break;
    case HALTED:
        gw_db.journal[0].state.halt = EASY_SYNC_HALT_CONFLICT;
        gw_db.journal[0].state.halt_seq = 3;
        gateway_boot();
        break;
    case NO_JOURNAL: f.journal_id = 0; break;
    case UNBOUND: f.device_id = 77; break;
    case WRONG: f.schema_id = 2; break;
    case OFFLINE: f_silent = 1; break;
    case NO_STORE: f.newest_seq = 7; gw_fault(GW_FAIL, 0, ~0u); break;
    default: break;
    }
    until(state);
    f.journal_id = JOURNAL;
    f.device_id = DEVICE;
    f.schema_id = 1;
    f_silent = 0;
}
/* Runs until `times` requests went to this address. */
static void answer(uint16_t address, unsigned times)
{
    uint64_t end = sim_elapsed + 200000;
    while (times) {
        unsigned before = sent_count;
        (void)sim_step();
        CHECK(sim_elapsed < end);
        if (sent_count != before && sent[(sent_count - 1) % TRACE].address == address) --times;
    }
}

/* ---- STATUS and FAST_STATUS ---------------------------------------------- */
enum { TIMEOUT1, TIMEOUT3, NOT_SENT, EX6, EX2, MAGIC, VERSION, SCHEMA, RECORD, DEVICE1, DEVICE2, NONE0,
       JOURNAL_1, JOURNAL_2, BEHIND1, BEHIND2, REGRESS, GOOD, REPLIES };
static unsigned prepare(int reply)               /* returns how many replies it takes */
{
    switch (reply) {
    case TIMEOUT1: line_next = LOSE_REPLY; line_next_times = 1; return 1;
    case TIMEOUT3: line_next = LOSE_REPLY; line_next_times = 3; return 3;
    case NOT_SENT: line_next = PORT_FAILS; line_next_times = 1; return 1;
    case EX6: f_status_exception = 6; return 1;
    case EX2: f_status_exception = 2; return 1;
    case MAGIC: f_magic = 1; return 1;
    case VERSION: f_version = 1; return 1;
    case SCHEMA: f.schema_id = 9; return 1;
    case RECORD: f.record_bytes = 50; return 1;
    case DEVICE1: f.device_id = 5; return 1;
    case DEVICE2: f.device_id = 5; return 2;
    case NONE0: f.journal_id = 0; return 1;
    case JOURNAL_1: f.journal_id = JOURNAL2; return 1;
    case JOURNAL_2: f.journal_id = JOURNAL2; return 2;
    case BEHIND1: f.newest_seq = 5; return 1;
    case BEHIND2: f.newest_seq = 5; return 2;
    case REGRESS: f.newest_seq = 6; return 1;
    default: return 1;
    }
}
static void test_status(void)
{
    static const int states[] = {DISCOVER, IDLE, WAITS, HALTED, NO_JOURNAL, UNBOUND, WRONG, OFFLINE};
    unsigned i;
    int reply;
    for (i = 0; i < sizeof states / sizeof *states; ++i)
        for (reply = 0; reply < REPLIES; ++reply) {
            int from = states[i], want, fresh = from == DISCOVER;
            uint32_t failed;
            unsigned times, commands;
            reach(from);
            sim_forget();
            line_next_address = EASY_SYNC_STATUS_BASE;
            times = prepare(reply);
            if (from == WAITS && reply == REGRESS) f.newest_seq = 7;
            answer(EASY_SYNC_STATUS_BASE, times);
            commands = sent_command;
            failed = now;
            switch (reply) {
            case TIMEOUT1: case NOT_SENT: want = from; break;
            case TIMEOUT3: want = OFFLINE; break;
            case EX6: want = DISCOVER; break;
            case EX2: case MAGIC: case VERSION: case SCHEMA: case RECORD: want = WRONG; break;
            case DEVICE1: want = from == UNBOUND ? UNBOUND : DISCOVER; break;
            case DEVICE2: want = UNBOUND; break;
            case NONE0: want = NO_JOURNAL; break;
            case JOURNAL_1: want = fresh ? LOAD : DISCOVER; break;
            case JOURNAL_2: want = LOAD; break;
            case BEHIND1: want = fresh ? LOAD : from == HALTED ? HALTED : DISCOVER; break;
            case BEHIND2: want = HALTED; break;
            /* WAITS: 8 went back to 7, and nothing is left to compare. */
            default: want = fresh ? LOAD : from == HALTED ? HALTED : from == WAITS && reply == GOOD ? WAITS : IDLE; break;
            }
            if (fresh && (reply == JOURNAL_2 || reply == BEHIND2)) continue;   /* first contact, see below */
            if ((int)sim_state() != want) fprintf(stderr, "state %d STATUS reply %d: %d, not %d\n", from, reply, (int)sim_state(), want);
            CHECK((int)sim_state() == want);
            if (reply == REGRESS && from == WAITS) CHECK(events[EASY_SYNC_EV_SEQ_REGRESSED] == 1);
            if (reply == BEHIND2 && from != HALTED) CHECK(events[EASY_SYNC_EV_HALTED] == 1);
            if (reply == DEVICE1 || reply == JOURNAL_1 || (reply == BEHIND1 && !fresh)) {
                /* The second look is not before 1 s, and no COMMAND meanwhile. */
                answer(EASY_SYNC_STATUS_BASE, 1);
                CHECK(fresh || now - failed >= 1000);
                CHECK(fresh || sent_command == commands);
            }
        }
}
enum { F_TIMEOUT1, F_TIMEOUT3, F_NOT_SENT, F_EX6, F_EX2, F_SAME, F_NEWER, F_COOKIE, F_BACK, F_FLAGS, F_REPLIES };
static void test_fast(void)
{
    static const int states[] = {IDLE, WAITS, HALTED, NO_STORE};
    unsigned i;
    int reply;
    for (i = 0; i < 4; ++i)
        for (reply = 0; reply < F_REPLIES; ++reply) {
            int from = states[i], want = from;
            unsigned times = 1, status;
            reach(from);
            sim_forget();
            line_next_address = EASY_SYNC_FAST_STATUS_BASE;
            switch (reply) {
            case F_TIMEOUT1: line_next = LOSE_REPLY; line_next_times = 1; break;
            case F_TIMEOUT3: line_next = LOSE_REPLY; line_next_times = times = 3; want = OFFLINE; break;
            case F_NOT_SENT: line_next = PORT_FAILS; line_next_times = 1; break;
            case F_EX6: f_fast_exception = 6; want = DISCOVER; break;
            case F_EX2: f_fast_exception = 2; want = WRONG; break;
            case F_NEWER: f_fast_newest = 9; break;
            case F_COOKIE: f_cookie_skew = 1; want = DISCOVER; break;
            case F_BACK: f_fast_newest = from == WAITS ? 7 : 5; want = DISCOVER; break;
            case F_FLAGS: f_fast_flags = EASY_SYNC_FLAG_NEARLY_FULL; break;
            default: break;
            }
            if (from == NO_STORE && reply != F_TIMEOUT3) want = NO_STORE;
            answer(EASY_SYNC_FAST_STATUS_BASE, times);
            if ((int)sim_state() != want) fprintf(stderr, "state %d FAST reply %d: %d, not %d\n", from, reply, (int)sim_state(), want);
            CHECK((int)sim_state() == want);
            if (reply == F_NEWER) CHECK(master.status.newest_seq == 9);
            if (reply == F_FLAGS && from != NO_STORE) {   /* STATUS is next, a held command is kept */
                status = sent_status;
                do (void)sim_step(); while (sent[(sent_count - 1) % TRACE].address == EASY_SYNC_FAST_STATUS_BASE);
                CHECK(sent_status == status + 1 && (int)sim_state() == from);
            }
        }
}

/* ---- COMMAND and RESULT -------------------------------------------------- */
static int same_command(unsigned a, unsigned b)  /* counted from the end; without padding */
{
    uint16_t x[2][EASY_SYNC_COMMAND_WORDS];
    CHECK(!easy_sync_command_encode(&sent[(sent_count - a) % TRACE].cmd, x[0], EASY_SYNC_COMMAND_WORDS));
    CHECK(!easy_sync_command_encode(&sent[(sent_count - b) % TRACE].cmd, x[1], EASY_SYNC_COMMAND_WORDS));
    return !memcmp(x[0], x[1], sizeof x[0]);
}
static void with_command(uint64_t newest)
{
    synced();
    f.newest_seq = newest;
    sim_forget();
}
static void test_command(void)
{
    uint32_t at;
    with_command(8);                             /* echo */
    answer(EASY_SYNC_COMMAND_BASE, 1);
    CHECK((int)sim_state() == WAITS);
    at = now;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK(sent[sent_count - 1].at - at == 10 && (int)sim_state() == COMMIT);

    with_command(8);                             /* silence: the same token, then OFFLINE */
    line_next = LOSE_REPLY;
    line_next_address = EASY_SYNC_COMMAND_BASE;
    line_next_times = 3;
    answer(EASY_SYNC_COMMAND_BASE, 2);
    CHECK((int)sim_state() == SENDS && same_command(1, 2));
    answer(EASY_SYNC_COMMAND_BASE, 1);
    CHECK((int)sim_state() == OFFLINE && events[EASY_SYNC_EV_OFFLINE] == 1);

    with_command(8);                             /* port */
    line_next = PORT_FAILS;
    line_next_address = EASY_SYNC_COMMAND_BASE;
    line_next_times = 5;
    answer(EASY_SYNC_COMMAND_BASE, 5);
    CHECK((int)sim_state() == SENDS && events[EASY_SYNC_EV_PORT_ERROR] == 1 && !events[EASY_SYNC_EV_OFFLINE]);
    CHECK(sent[sent_count - 1].at - sent[sent_count - 5].at >= 1000 + 2000 + 5000 + 5000);

    with_command(8);                             /* 0x06: again after 20 ms, up to 2 s */
    f_command_exception = 6;
    answer(EASY_SYNC_COMMAND_BASE, 3);
    CHECK((int)sim_state() == SENDS && sent[sent_count - 1].at - sent[sent_count - 2].at >= 20);
    CHECK(same_command(1, 2));
    until(DISCOVER);
    CHECK(events[EASY_SYNC_EV_NODE_SLOW] == 1 && sent[sent_count - 1].at - sent[1].at >= 1900);

    with_command(8);                             /* 0x03: a new epoch, once */
    f_command_exception = 3;
    answer(EASY_SYNC_COMMAND_BASE, 1);
    CHECK((int)sim_state() == SENDS);
    answer(EASY_SYNC_COMMAND_BASE, 1);
    CHECK((int)sim_state() == WRONG && gw_db.epoch == 2);
    CHECK(sent[sent_count - 1].cmd.gateway_epoch == 2 && sent[sent_count - 2].cmd.gateway_epoch == 1);
    CHECK(sent[sent_count - 1].cmd.start_seq == sent[sent_count - 2].cmd.start_seq);

    with_command(8);
    f_command_exception = 2;
    answer(EASY_SYNC_COMMAND_BASE, 1);
    CHECK((int)sim_state() == WRONG);
}
static void test_result(void)
{
    static const struct { int code; unsigned count; uint64_t first, acked; int want; } row[] = {
        /* FETCH from 7, newest 20, acked 6. want -1: against the specification. */
        {EASY_SYNC_RESULT_OK, 1, 7, 6, COMMIT},          {EASY_SYNC_RESULT_OK, 4, 7, 6, COMMIT},
        {EASY_SYNC_RESULT_OK, 0, 0, 6, -1},              {EASY_SYNC_RESULT_OK, 2, 8, 6, -1},
        {EASY_SYNC_RESULT_NO_DATA, 0, 0, 6, DISCOVER},   {EASY_SYNC_RESULT_NO_DATA, 0, 9, 6, -1},
        {EASY_SYNC_RESULT_NO_DATA, 1, 0, 6, -1},
        {EASY_SYNC_RESULT_GAP, 0, 9, 10, IDLE},          {EASY_SYNC_RESULT_GAP, 0, 0, 10, IDLE},
        {EASY_SYNC_RESULT_GAP, 0, 7, 10, -1},            {EASY_SYNC_RESULT_GAP, 0, 9, 6, -1},
        {EASY_SYNC_RESULT_GAP, 1, 9, 10, -1},
        {EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0, DISCOVER}, {EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 6, -1},
        {EASY_SYNC_RESULT_BAD_REQUEST, 0, 0, 6, -1},
        {EASY_SYNC_RESULT_STORAGE_ERROR, 0, 9, 6, IDLE}, {EASY_SYNC_RESULT_STORAGE_ERROR, 0, 0, 6, IDLE},
        {EASY_SYNC_RESULT_STORAGE_ERROR, 0, 3, 6, -1},   {EASY_SYNC_RESULT_STORAGE_ERROR, 1, 9, 6, -1},
        {8, 0, 0, 6, -1},                                {0xFFFF, 0, 0, 6, -1},
    };
    unsigned i;
    uint32_t at;
    for (i = 0; i < sizeof row / sizeof *row; ++i) {
        with_command(20);
        f_code = 100;
        f_result.result_code = (uint16_t)row[i].code;
        f_result.record_count = (uint16_t)row[i].count;
        f_result.first_seq = row[i].first;
        f_result.acked_seq = row[i].acked;
        answer(EASY_SYNC_RESULT_BASE, 1);
        if ((int)sim_state() != (row[i].want < 0 ? DISCOVER : row[i].want)) fprintf(stderr, "RESULT row %u: %d\n", i, (int)sim_state());
        CHECK((int)sim_state() == (row[i].want < 0 ? DISCOVER : row[i].want));
        CHECK(sim_store_state().through == 6);
        if (row[i].want < 0) {                   /* three in a row: INCOMPATIBLE */
            until(WRONG);
            CHECK(sent_result == 3 && events[EASY_SYNC_EV_INCOMPATIBLE] == 1);
        }
    }
    with_command(20);                            /* the next record is beyond the newest one */
    f_code = 100;
    f_result.result_code = EASY_SYNC_RESULT_STORAGE_ERROR;
    f_result.record_count = 0;
    f_result.first_seq = 30;
    master.st.newest_seen = 20;                  /* no store step in between */
    f_result.acked_seq = f.acked_seq = 5;        /* and an ACK is due again */
    answer(EASY_SYNC_RESULT_BASE, 1);
    answer(EASY_SYNC_STATUS_BASE, 2);
    CHECK(sent_command == 1 && !sim_store_state().open_gaps && !events[EASY_SYNC_EV_GAP_OPENED]);
    with_command(200);                           /* wrong answers, but not in a row */
    for (i = 0; i < 6; ++i) {
        f_code = 99;
        answer(EASY_SYNC_RESULT_BASE, 1);
        CHECK((int)sim_state() == DISCOVER);
        f_code = -1;
        answer(EASY_SYNC_RESULT_BASE, 1);
        CHECK((int)sim_state() != DISCOVER && !events[EASY_SYNC_EV_INCOMPATIBLE]);
    }
    /* With an ACK: one record stored, 7 is the mark. */
    for (i = 0; i < 6; ++i) {
        static const struct { int code; uint64_t first, acked; int bad; } a[6] = {
            {EASY_SYNC_RESULT_OK, 0, 6, 1},          {EASY_SYNC_RESULT_OK, 3, 7, 1},
            {EASY_SYNC_RESULT_OK, 0, 7, 0},          {EASY_SYNC_RESULT_BAD_REQUEST, 0, 6, 0},
            {EASY_SYNC_RESULT_STORAGE_ERROR, 9, 6, 1}, {EASY_SYNC_RESULT_STORAGE_ERROR, 0, 6, 0}};
        with_command(7);
        while (sim_store_state().through < 7) (void)sim_step();
        f_code = 100;
        f_result.result_code = (uint16_t)a[i].code;
        f_result.record_count = 0;
        f_result.first_seq = a[i].first;
        f_result.acked_seq = a[i].acked;
        answer(EASY_SYNC_RESULT_BASE, 1);
        CHECK(sent[sent_count - 2].cmd.flags == ACK);
        CHECK((int)sim_state() == (a[i].bad || a[i].code == EASY_SYNC_RESULT_BAD_REQUEST ? DISCOVER : IDLE));
        CHECK(master.bad_replies == (unsigned)a[i].bad);
        CHECK(events[EASY_SYNC_EV_ACK_FAILED] == (unsigned)(i == 5));
    }
    with_command(8);                             /* exceptions, silence */
    f_result_exception = 6;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == DISCOVER);
    with_command(8);
    f_result_exception = 2;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == WRONG);
    with_command(8);
    line_next = LOSE_REPLY;
    line_next_address = EASY_SYNC_RESULT_BASE;
    line_next_times = 3;
    answer(EASY_SYNC_RESULT_BASE, 2);
    CHECK((int)sim_state() == WAITS && sent_command == 1);
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == OFFLINE);
    with_command(8);                             /* IDLE: the node restarted */
    f_code = EASY_SYNC_RESULT_IDLE;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == DISCOVER);
    with_command(8);                             /* another token: send again, twice */
    f_token_skew = 1;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == SENDS);
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == SENDS && sent_command == 2);
    CHECK(same_command(2, 4));
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK((int)sim_state() == DISCOVER && sim_store_state().through == 6);

    with_command(10);                            /* BUSY for 10 s */
    f_code = EASY_SYNC_RESULT_BUSY;
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK(sent[sent_count - 1].quantity == 24 + 96 && (int)sim_state() == WAITS);
    answer(EASY_SYNC_RESULT_BASE, 1);
    CHECK(sent[sent_count - 1].quantity == 24 && sent[sent_count - 1].at - sent[sent_count - 2].at >= 20);
    at = now;
    sim_run(10000);
    CHECK((int)sim_state() == WAITS && sent_command == 1 && events[EASY_SYNC_EV_NODE_SLOW] == 1);
    CHECK(sent_result < 2000 / 20 + 6 && sent_fast >= 6);
    f_code = -1;                                 /* done: that result is used */
    while (sim_store_state().through < 10) (void)sim_step();
    CHECK(sent_command == 1 && now - at < 16000);
}

/* ---- no spinning --------------------------------------------------------- */
static void test_spin(void)
{
    static const int code[] = {EASY_SYNC_RESULT_NO_DATA, EASY_SYNC_RESULT_WRONG_TARGET, EASY_SYNC_RESULT_IDLE,
                               EASY_SYNC_RESULT_BAD_REQUEST, EASY_SYNC_RESULT_STORAGE_ERROR, EASY_SYNC_RESULT_GAP, 99};
    unsigned i, total;
    int ack;
    for (i = 0; i < 7; ++i)
        for (ack = 0; ack < 2; ++ack) {
            with_command(ack ? 7 : 8);
            if (ack) while (sim_store_state().through < 7) (void)sim_step();
            f_code = code[i];
            sim_forget();
            sim_run(60000);
            total = sent_status + sent_command + sent_result;
            /* At most one round of three requests every 5 s, after the first few. */
            if (total > 55 || sent_fast > 61) fprintf(stderr, "code %d ack %d: %u + %u\n", code[i], ack, total, sent_fast);
            CHECK(total <= 55 && sent_fast <= 61);
            /* 10 s between ACK attempts is slow enough to need 30 s to be told. */
            CHECK(events[EASY_SYNC_EV_NO_PROGRESS] == 1 || events[EASY_SYNC_EV_INCOMPATIBLE] ||
                  events[EASY_SYNC_EV_GAP_OPENED]);
            honest();                            /* it ends by itself */
            f.newest_seq = 9;
            sim_run(45000);
            CHECK(sim_store_state().through == 9);
        }
    synced();                                    /* also when the retry time is set very short */
    sim_cfg.gap_retry_ms = 1;
    gateway_boot();
    f.newest_seq = 8;
    f.flags = EASY_SYNC_FLAG_STORAGE_ERROR;
    f_code = EASY_SYNC_RESULT_STORAGE_ERROR;
    sim_forget();
    sim_run(60000);
    CHECK(sent_status + sent_command + sent_result <= 60 && events[EASY_SYNC_EV_NO_PROGRESS] == 1);
    for (i = 0; i < 6; ++i) {                    /* nothing but errors */
        with_command(8);
        if (i == 0) f_silent = 1;
        if (i == 1) f_status_exception = f_fast_exception = f_command_exception = f_result_exception = 6;
        if (i == 2) f_command_exception = 6;
        if (i == 3) f_result_exception = 6;
        if (i == 4) f_cookie_skew = 1;
        if (i == 5) f.journal_id = 0;
        sim_forget();
        sim_run(60000);
        /* A COMMAND that meets 0x06 is repeated every 20 ms for 2 s, by the specification. */
        CHECK(sent_count - sent_fast <= (i == 2 ? 1200u : 60u));
    }
}

/* ---- identity ------------------------------------------------------------ */
static void test_identity(void)
{
    unsigned i;
    start();                                     /* not bound */
    sim_cfg.device_id = 0;
    gateway_boot();
    sim_forget();
    sim_run(100000);
    CHECK((int)sim_state() == UNBOUND && !gw_db.journals && !sent_command && sent_status <= 6);
    CHECK(events[EASY_SYNC_EV_UNBOUND] == 1 && last_event[EASY_SYNC_EV_UNBOUND].from == DEVICE);
    sim_cfg.device_id = DEVICE;
    CHECK(!easy_sync_master_bind(&master, DEVICE, now));
    sim_run(2000);
    CHECK(sim_store_state().through == 6);

    synced();                                    /* two strange replies, but not in a row */
    for (i = 0; i < 4; ++i) {
        f.device_id = 5;
        answer(EASY_SYNC_STATUS_BASE, 1);
        CHECK((int)sim_state() == DISCOVER);
        f.device_id = DEVICE;
        answer(EASY_SYNC_STATUS_BASE, 1);
        CHECK((int)sim_state() == IDLE);
    }

    synced();                                    /* two strange ones in a row that do not agree */
    f.device_id = 5;
    answer(EASY_SYNC_STATUS_BASE, 1);
    f.device_id = 9;
    answer(EASY_SYNC_STATUS_BASE, 1);
    CHECK((int)sim_state() == DISCOVER);
    answer(EASY_SYNC_STATUS_BASE, 1);
    CHECK((int)sim_state() == UNBOUND);

    synced();                                    /* the same after a silence */
    f.device_id = 5;
    answer(EASY_SYNC_STATUS_BASE, 1);
    line_next = LOSE_REPLY;
    line_next_address = 0;
    line_next_times = 3;
    answer(EASY_SYNC_STATUS_BASE, 3);
    CHECK((int)sim_state() == OFFLINE);
    answer(EASY_SYNC_STATUS_BASE, 1);
    CHECK((int)sim_state() == DISCOVER);

    synced();                                    /* silences count only in a row */
    for (i = 0; i < 4; ++i) {
        line_next_times = 2;
        answer(EASY_SYNC_FAST_STATUS_BASE, 3);
        CHECK((int)sim_state() == IDLE && !events[EASY_SYNC_EV_OFFLINE]);
    }

    synced();                                    /* a register too few, or none */
    for (i = 0; i < 2; ++i) {
        uint16_t regs[29];
        easy_sync_step_t s;
        gateway_boot();
        easy_sync_master_next(&master, now, &s);
        CHECK(!easy_sync_status_encode(&f, regs, 29));
        CHECK(!easy_sync_master_done(&master, now, s.ticket, EASY_SYNC_IO_OK, 0, i ? NULL : regs, i ? 29 : 28));
        CHECK((int)sim_state() == DISCOVER && master.fails == 1);
    }

    synced();                                    /* a journal of 0 for a while */
    f.journal_id = 0;
    f_fast_newest = 1;
    until(NO_JOURNAL);
    sim_forget();
    sim_run(30000);
    CHECK((int)sim_state() == NO_JOURNAL && !sent_command && sent_status <= 9);
    honest();
    f.journal_id = JOURNAL;
    f.newest_seq = 8;
    sim_run(6000);
    CHECK(sim_store_state().through == 8 && !events[EASY_SYNC_EV_JOURNAL_CHANGED]);

    for (i = 0; i < 2; ++i) {                    /* new journal; the old one complete or not */
        synced();
        if (i) {                                 /* too short for the store to know */
            f.newest_seq = 9;
            f_code = EASY_SYNC_RESULT_STORAGE_ERROR;
            answer(EASY_SYNC_RESULT_BASE, 1);
            CHECK(sim_store_state().newest_seen == 6);
            honest();
        }
        sim_forget();
        f.journal_id = JOURNAL2;
        f.newest_seq = 3;
        f.acked_seq = 0;
        sim_run(4000);
        CHECK(gw_db.journals == 2 && sim_store_state().through == 3 && f.acked_seq == 3);
        CHECK(events[EASY_SYNC_EV_JOURNAL_CHANGED] == 1 && events[EASY_SYNC_EV_JOURNAL_LOST] == i);
        CHECK(!i || (last_event[EASY_SYNC_EV_JOURNAL_LOST].from == 6 && last_event[EASY_SYNC_EV_JOURNAL_LOST].to == 9));
        f.journal_id = JOURNAL;                  /* and back: goes on where it was */
        f.newest_seq = 10;
        f.acked_seq = 6;
        sim_run(4000);
        CHECK(gw_db.journals == 2 && sim_store_state().through == 10 && f.acked_seq == 10);
    }
    synced();                                    /* lost part is known after a restart */
    f.newest_seq = 9;
    f_code = EASY_SYNC_RESULT_STORAGE_ERROR;
    sim_run(15000);
    CHECK(sim_store_state().newest_seen == 9 && sim_store_state().through == 6);
    honest();
    f.journal_id = JOURNAL2;
    f.newest_seq = 1;
    f.acked_seq = 0;
    gateway_boot();
    sim_forget();
    sim_run(4000);
    CHECK(events[EASY_SYNC_EV_JOURNAL_LOST] == 1 && sim_store_state().through == 1);
}
/* seq up to the last number. */
static void test_end_of_range(void)
{
    static const uint64_t max = UINT64_MAX;
    synced();
    CHECK(gw_db.journal[0].state.through == 6);
    f_code = EASY_SYNC_RESULT_GAP;               /* the node reclaimed nearly all */
    f.newest_seq = max;
    f.acked_seq = max - 6u;
    f_code = 100;
    f_result.result_code = EASY_SYNC_RESULT_GAP;
    f_result.record_count = 0;
    f_result.first_seq = max - 5u;
    f_result.acked_seq = max - 6u;
    while (!sim_store_state().open_gaps) (void)sim_step();
    CHECK(events[EASY_SYNC_EV_STORE_BEHIND] == 1);
    honest();
    sim_run(2000);
    CHECK(sim_store_state().last_record == max && sim_store_state().through == max && sim_store_state().cursor == 6);
    CHECK((int)sim_state() == IDLE || (int)sim_state() == WAITS || (int)sim_state() == SENDS);
}
/* Any registers, length, exception and ticket. */
static void test_fuzz(unsigned long count, uint64_t seed)
{
    unsigned long i, commits = 0;
    start();
    sim_seed(seed);
    script = NULL;
    for (i = 0; i < count; ++i) {
        easy_sync_step_t s;
        easy_sync_master_info_t info;
        uint16_t *regs, given[125];
        size_t words = sim_below(8) ? 0 : sim_below(126), k;
        unsigned how = sim_below(16);
        easy_sync_master_next(&master, now, &s);
        if (s.kind == EASY_SYNC_STEP_WAIT) { now = s.at_ms; continue; }
        if (s.kind == EASY_SYNC_STEP_STORE) {
            uint64_t before = sim_store_state().through;
            if (!sim_below(20)) gw_fault((gw_fault_t)sim_below(3), sim_below(2), 1);
            CHECK(!easy_sync_master_run_store(&master, now));
            commits += sim_store_state().through != before;
            if (gw_db.journals == GW_JOURNALS || (gw_db.journals && (gw_db.journal[0].records > GW_RECORDS - 8 ||
                gw_db.journal[0].gaps > GW_GAPS - 8))) { gw_reset(); gateway_boot(); }
            continue;
        }
        /* Mostly the fake node's answer with a few registers changed. */
        memset(given, 0, sizeof given);
        if (s.function == 0x10) memcpy(given, s.write_regs, s.quantity * 2u);
        f.newest_seq = sim_below(4) ? f.newest_seq : sim_store_state().through + sim_below(4);
        f_code = sim_below(3) ? -1 : (int)sim_below(8);
        (void)fake(s.function, s.address, s.quantity, given);
        if (words == 0 && s.function == 0x03) words = s.quantity;
        regs = malloc(words * 2u + !words);
        CHECK(regs);
        for (k = 0; k < words; ++k) regs[k] = given[k];
        if (how < 6 && words) regs[sim_below((unsigned)words)] ^= (uint16_t)(1u << sim_below(16));
        if (how == 6) for (k = 0; k < words; ++k) regs[k] = (uint16_t)sim_random();
        if (!sim_below(4)) CHECK(easy_sync_master_done(&master, now, s.ticket + 1u + sim_below(9), EASY_SYNC_IO_OK, 0, regs, words) == EASY_SYNC_ERR_ARG);
        CHECK(!easy_sync_master_done(&master, now, s.ticket, how == 7 ? (easy_sync_io_t)sim_below(7) : EASY_SYNC_IO_OK,
                                     (uint8_t)(how == 7 ? sim_below(9) : 0), words || sim_below(2) ? regs : NULL, words));
        free(regs);
        easy_sync_master_info(&master, &info);
        now += sim_below(30);
        if (!sim_below(50)) (void)easy_sync_master_resolve_gap(&master, 1 + sim_below(40), 1 + sim_below(60), (int)sim_below(2), "r", "o");
        if (!sim_below(50)) (void)easy_sync_master_clear_halt(&master, "r", "o");
        if (!sim_below(3000)) { gw_reset(); f.newest_seq = 6; f.acked_seq = 0; gateway_boot(); }
    }
    CHECK(commits > count / 500);
    printf("fuzz: %lu inputs, %lu commits\n", count, commits);
}
int main(int argc, char **argv)
{
    if (argc > 2) { test_fuzz(strtoul(argv[1], NULL, 10), strtoull(argv[2], NULL, 10)); return 0; }
    test_status();
    test_fast();
    test_command();
    test_result();
    test_spin();
    test_identity();
    test_end_of_range();
    printf("master table: ok\n");
    return 0;
}
