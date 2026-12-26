/* Node core: every row of section 4.4, every result code of section 4.5,
 * publishing order, journal faults. Power cuts are in test_node_power.c. */
#include "node_rig.h"
#include "check.h"
#include <string.h>

enum { AT_IDLE, AT_BUSY, AT_DONE, STATES };
static uint32_t next_request;

static void make_record(uint8_t *r, uint64_t id)
{
    unsigned i;
    for (i = 0; i < FX_RECORD_BYTES; ++i) r[i] = (uint8_t)(id * 31u + i * 7u);
}
static int append(uint64_t id, uint64_t *seq)
{
    uint8_t r[FX_RECORD_BYTES];
    make_record(r, id);
    return easy_sync_node_append(&node, r, seq);
}
static void start_empty(void)
{
    rig_on_committed = NULL;
    rig_on_lock = NULL;
    rig_on_unlock = NULL;
    high_water = 0;
    hook_calls = 0;
    next_request = 1;
    fx_format(JOURNAL);
    rig_boot();
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK);
    CHECK(easy_sync_node_step(&node) == 0);
}
static void start(unsigned records)
{
    uint64_t i, seq;
    start_empty();
    for (i = 1; i <= records; ++i) CHECK(append(i, &seq) == EASY_SYNC_STORE_OK && seq == i);
}
static easy_sync_command_t command(uint64_t start_seq, uint16_t max)
{
    easy_sync_command_t c = {0};
    c.gateway_epoch = 9;
    c.request_id = next_request++;
    c.device_id = DEVICE;
    c.journal_id = JOURNAL;
    c.start_seq = start_seq;
    c.max_records = max;
    return c;
}
static easy_sync_command_t with_ack(easy_sync_command_t c, uint64_t ack)
{
    c.flags = EASY_SYNC_CMD_HAS_ACK;
    c.ack_through = ack;
    return c;
}
/* Runs one command and checks everything but the records. */
static void expect(easy_sync_command_t c, uint16_t code, uint16_t count, uint64_t first, uint64_t acked)
{
    uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES], want[FX_RECORD_BYTES];
    easy_sync_result_t r;
    unsigned i;
    CHECK(bus_command(&c) == 0);
    r = bus_result(NULL);
    CHECK(r.result_code == EASY_SYNC_RESULT_BUSY && r.request_id == c.request_id);
    CHECK(r.device_id == c.device_id && r.journal_id == c.journal_id);
    CHECK(r.record_count == 0 && r.first_seq == 0);
    CHECK(easy_sync_node_step(&node) == 1);
    r = bus_result(records);
    CHECK(r.gateway_epoch == c.gateway_epoch && r.request_id == c.request_id);
    CHECK(r.device_id == c.device_id && r.journal_id == c.journal_id);
    CHECK(r.result_code == code);
    CHECK(r.record_count == count);
    CHECK(r.first_seq == first);
    CHECK(r.acked_seq == acked);
    for (i = 0; i < count && first < 1000; ++i) {
        make_record(want, first + i);
        CHECK(!memcmp(records + i * FX_RECORD_BYTES, want, sizeof want));
    }
    CHECK(easy_sync_node_step(&node) == 0);
}
static void go_to(int state)
{
    easy_sync_command_t c = command(1, 2);
    start(5);
    if (state >= AT_BUSY) CHECK(bus_command(&c) == 0);
    if (state == AT_DONE) CHECK(easy_sync_node_step(&node) == 1);
}
static void snapshot(uint16_t *regs)
{
    CHECK(bus_read(EASY_SYNC_RESULT_BASE, EASY_SYNC_RESULT_MAX_WORDS, regs) == 0);
}

static void test_44_reads(void)
{
    uint16_t regs[125], full[125];
    int state;
    unsigned addr, qty, i;
    for (state = 0; state < STATES; ++state) {
        go_to(state);
        snapshot(full);
        for (addr = 0x5000; addr <= 0x5FFF; ++addr)
            for (qty = 1; qty <= 125; ++qty) {
                int valid = (addr == 0x5000 && qty == 29) || (addr == 0x5040 && qty == 8) ||
                            (addr == 0x5200 && qty >= 24);
                int got = bus_read((uint16_t)addr, (uint16_t)qty, regs);
                CHECK(got == (valid ? 0 : EASY_SYNC_EX_ILLEGAL_ADDRESS));
                if (addr == 0x5200 && valid) CHECK(!memcmp(regs, full, qty * sizeof *regs));
            }
        for (i = state == AT_DONE ? 24 + 48 : 24; i < 125; ++i) CHECK(full[i] == 0);
    }
}
static void test_44_writes(void)
{
    uint16_t good[125] = {0}, before[125], after[125], bad[24];
    easy_sync_command_t c;
    unsigned addr, qty, bit, i;
    int state;
    for (state = 0; state < STATES; ++state) {
        easy_sync_command_t bads[9];
        go_to(state);
        snapshot(before);
        c = command(2, 1);
        CHECK(easy_sync_command_encode(&c, good, 24) == 0);
        for (addr = 0x5000; addr <= 0x5FFF; ++addr)
            if (addr != 0x5100) {
                CHECK(bus_write((uint16_t)addr, 24, good) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
                CHECK(bus_write((uint16_t)addr, 1, good) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
            }
        for (qty = 1; qty <= 123; ++qty)
            if (qty != 24) CHECK(bus_write(0x5100, (uint16_t)qty, good) == EASY_SYNC_EX_ILLEGAL_VALUE);
        for (bit = 1; bit < 16; ++bit) {
            memcpy(bad, good, sizeof bad);
            bad[14] = (uint16_t)(1u << bit);
            CHECK(bus_write(0x5100, 24, bad) == EASY_SYNC_EX_ILLEGAL_VALUE);
        }
        for (i = 0; i < 9; ++i) bads[i] = c;
        bads[0].gateway_epoch = 0;
        bads[1].max_records = 5;                 /* 4 x 48 fits, 5 does not */
        bads[2].start_seq = 0;
        bads[3].max_records = 0;                 /* start without fetch */
        bads[4].max_records = 0;                 /* nothing to do at all */
        bads[4].start_seq = 0;
        bads[5].ack_through = 1;                 /* ack value without the flag */
        bads[6].flags = EASY_SYNC_CMD_HAS_ACK;   /* start_seq not after the ack */
        bads[6].ack_through = 2;
        bads[7].max_records = 0xFFFF;
        bads[8].gateway_epoch = 0;
        bads[8].request_id = 0;
        for (i = 0; i < 9; ++i) CHECK(bus_command(&bads[i]) == EASY_SYNC_EX_ILLEGAL_VALUE);
        snapshot(after);
        CHECK(!memcmp(before, after, sizeof before));
        CHECK(bus_write(0x5100, 24, good) == (state == AT_BUSY ? EASY_SYNC_EX_BUSY : 0));
        snapshot(after);
        CHECK((memcmp(before, after, sizeof before) == 0) == (state == AT_BUSY));
    }
}
static void test_44_repeat(void)
{
    uint16_t regs[24], other[24], before[125], after[125];
    easy_sync_command_t c;
    unsigned i, calls;
    int busy;
    start(5);
    c = with_ack(command(3, 2), 2);
    CHECK(easy_sync_command_encode(&c, regs, 24) == 0);
    CHECK(bus_write(0x5100, 24, regs) == 0);
    for (busy = 1; busy >= 0; --busy) {
        snapshot(before);
        calls = fx_calls;
        CHECK(bus_write(0x5100, 24, regs) == 0);
        /* Same token, any other word changed. */
        for (i = 6; i < 24; ++i) {
            memcpy(other, regs, sizeof other);
            other[i] ^= 1u;
            CHECK(bus_write(0x5100, 24, other) == EASY_SYNC_EX_ILLEGAL_VALUE);
        }
        snapshot(after);
        CHECK(!memcmp(before, after, sizeof before));
        CHECK(easy_sync_node_step(&node) == busy);
        if (!busy) CHECK(fx_calls == calls);
    }
    CHECK(bus_result(NULL).acked_seq == 2 && bus_result(NULL).record_count == 2);
    /* A different epoch or request is a new token. */
    for (i = 0; i < 6; ++i) {
        memcpy(other, regs, sizeof other);
        other[i] ^= 2u;
        CHECK(bus_write(0x5100, 24, other) == 0);
        CHECK(easy_sync_node_step(&node) == 1);
    }
    c.request_id = 0;                            /* a valid token */
    c.gateway_epoch = 10;
    expect(c, EASY_SYNC_RESULT_OK, 2, 3, 2);
}
static void test_44_recovering(void)
{
    uint16_t regs[125] = {0};
    easy_sync_command_t c = command(1, 1);
    unsigned addr;
    fx_format(JOURNAL);
    rig_boot();
    for (addr = 0x5000; addr <= 0x5FFF; ++addr) {
        CHECK(bus_read((uint16_t)addr, 8, regs) == EASY_SYNC_EX_BUSY);
        CHECK(bus_write((uint16_t)addr, 24, regs) == EASY_SYNC_EX_BUSY);
    }
    CHECK(bus_read(0x5000, 29, regs) == EASY_SYNC_EX_BUSY);
    CHECK(bus_command(&c) == EASY_SYNC_EX_BUSY);
    CHECK(easy_sync_node_step(&node) == 0);       /* store still not ready */
    CHECK(append(1, NULL) == EASY_SYNC_STORE_NOT_READY);
    CHECK(bus_read(0x5000, 29, regs) == EASY_SYNC_EX_BUSY);
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK);
    CHECK(bus_read(0x5000, 29, regs) == EASY_SYNC_EX_BUSY);
    CHECK(easy_sync_node_step(&node) == 0);
    CHECK(bus_status().journal_id == JOURNAL);
    CHECK(bus_result(NULL).result_code == EASY_SYNC_RESULT_IDLE);
}
static void test_44_adapter(void)
{
    uint16_t regs[125] = {0}, before[125], after[125];
    easy_sync_command_t c;
    unsigned f;
    int state;
    for (state = 0; state < STATES; ++state) {
        go_to(state);
        snapshot(before);
        c = command(1, 1);
        CHECK(easy_sync_command_encode(&c, regs, 24) == 0);
        for (f = 1; f < 128; ++f)
            if (f != 0x03 && f != 0x10)
                CHECK(bus_request(UNIT, (uint8_t)f, 0x5100, 24, regs) == EASY_SYNC_EX_ILLEGAL_FUNCTION);
        CHECK(bus_request(0, 0x10, 0x5100, 24, regs) == SILENT);
        CHECK(bus_request(0, 0x03, 0x5000, 29, regs) == SILENT);
        snapshot(after);
        CHECK(!memcmp(before, after, sizeof before));
        CHECK(easy_sync_node_step(&node) == (state == AT_BUSY));
    }
    CHECK(easy_sync_node_read_regs(&node, 0x4FFF, 1, regs) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
    CHECK(easy_sync_node_read_regs(&node, 0x6000, 1, regs) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
    CHECK(easy_sync_node_write_regs(&node, 0x6000, 24, regs) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
}

static void test_45_results(void)
{
    easy_sync_command_t c;
    uint64_t seq;
    unsigned i;
    int err;
    /* IDLE: every other field 0. */
    start(0);
    {
        uint16_t regs[125];
        snapshot(regs);
        for (i = 0; i < 125; ++i) CHECK(regs[i] == (i == 14 ? EASY_SYNC_RESULT_IDLE : 0));
    }
    expect(command(1, 4), EASY_SYNC_RESULT_NO_DATA, 0, 0, 0);
    expect(with_ack(command(0, 0), 1), EASY_SYNC_RESULT_BAD_REQUEST, 0, 0, 0);

    start(6);
    expect(command(1, 4), EASY_SYNC_RESULT_OK, 4, 1, 0);
    expect(command(5, 4), EASY_SYNC_RESULT_OK, 2, 5, 0);           /* short batch */
    expect(command(6, 1), EASY_SYNC_RESULT_OK, 1, 6, 0);
    expect(command(7, 4), EASY_SYNC_RESULT_NO_DATA, 0, 0, 0);
    expect(command(UINT64_MAX, 4), EASY_SYNC_RESULT_NO_DATA, 0, 0, 0);
    expect(with_ack(command(0, 0), 3), EASY_SYNC_RESULT_OK, 0, 0, 3);
    CHECK(bus_status().acked_seq == 3);
    i = fx_writes;
    expect(with_ack(command(0, 0), 3), EASY_SYNC_RESULT_OK, 0, 0, 3);  /* equal */
    expect(with_ack(command(0, 0), 1), EASY_SYNC_RESULT_OK, 0, 0, 3);  /* older */
    expect(with_ack(command(4, 1), 2), EASY_SYNC_RESULT_OK, 1, 4, 3);
    expect(with_ack(command(4, 1), 0), EASY_SYNC_RESULT_OK, 1, 4, 3);
    expect(with_ack(command(8, 1), 7), EASY_SYNC_RESULT_BAD_REQUEST, 0, 0, 3);
    CHECK(fx_writes == i && bus_status().acked_seq == 3);
    expect(with_ack(command(7, 1), 4), EASY_SYNC_RESULT_NO_DATA, 0, 0, 4);

    /* Wrong target, also with ids of 0: no side effect, acked_seq 0. */
    i = fx_calls;
    for (err = 0; err < 4; ++err) {
        c = with_ack(command(7, 1), 6);
        if (err == 0) c.device_id = DEVICE + 1;
        if (err == 1) c.device_id = 0;
        if (err == 2) c.journal_id = JOURNAL + 1;
        if (err == 3) c.journal_id = 0;
        CHECK(bus_command(&c) == 0);
        CHECK(bus_result(NULL).acked_seq == 0);
        c.request_id = next_request++;
        CHECK(easy_sync_node_step(&node) == 1);
        expect(c, EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0);
    }
    CHECK(fx_calls == i && bus_status().acked_seq == 4);
    c = command(5, 1);                                             /* BUSY carries the mark */
    CHECK(bus_command(&c) == 0 && bus_result(NULL).acked_seq == 4);

    /* Damaged record first, in the middle, last. */
    start(6);
    fx_damage(4);
    expect(command(2, 4), EASY_SYNC_RESULT_OK, 2, 2, 0);
    expect(command(4, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 5, 0);
    expect(with_ack(command(4, 4), 3), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 5, 3);
    fx_damage(6);
    expect(command(5, 4), EASY_SYNC_RESULT_OK, 1, 5, 3);
    expect(command(6, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 0, 3);

    /* GAP: the first two sectors are reclaimed. */
    start(8);
    expect(with_ack(command(0, 0), 6), EASY_SYNC_RESULT_OK, 0, 0, 6);
    CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
    CHECK(easy_sync_node_step(&node) == 0);
    CHECK(bus_status().oldest_seq == 7);
    for (seq = 1; seq <= 6; ++seq) expect(command(seq, 4), EASY_SYNC_RESULT_GAP, 0, 7, 6);
    expect(command(7, 4), EASY_SYNC_RESULT_OK, 2, 7, 6);
    fx_damage(7);
    fx_damage(8);
    expect(command(2, 4), EASY_SYNC_RESULT_GAP, 0, 0, 6);          /* nothing left to read */
}
static void test_ack_failure(void)
{
    start(5);
    expect(with_ack(command(0, 0), 2), EASY_SYNC_RESULT_OK, 0, 0, 2);
    fx_fault(FAULT_ACK);
    expect(with_ack(command(5, 1), 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 0, 2);
    CHECK(bus_status().acked_seq == 2);
    CHECK(bus_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
    expect(with_ack(command(5, 1), 4), EASY_SYNC_RESULT_OK, 1, 5, 4);
    CHECK(!(bus_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
}

/* ---- journal ------------------------------------------------------------- */
static void expect_closed(void)
{
    easy_sync_status_t s;
    easy_sync_fast_status_t f;
    easy_sync_command_t c;
    uint16_t regs[8];
    unsigned calls = fx_calls;
    CHECK(easy_sync_node_step(&node) == 0);
    s = bus_status();
    CHECK(s.device_id == DEVICE && s.journal_id == 0);
    CHECK(s.oldest_seq == 0 && s.newest_seq == 0 && s.acked_seq == 0);
    CHECK(s.flags == EASY_SYNC_FLAG_STORAGE_ERROR);
    CHECK(s.free_records_estimate == EASY_SYNC_FREE_RECORDS_UNKNOWN);
    CHECK(bus_read(0x5040, 8, regs) == 0 && easy_sync_fast_status_decode(regs, 8, &f) == 0);
    CHECK(f.newest_seq == 0 && f.flags == EASY_SYNC_FLAG_STORAGE_ERROR);
    CHECK(f.journal_cookie == easy_sync_journal_cookie(DEVICE, 0));
    expect(command(1, 1), EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0);
    c = command(1, 1);
    c.journal_id = 0;
    expect(c, EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0);
    c = with_ack(command(0, 0), 1);
    c.journal_id = 0;
    expect(c, EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0);
    CHECK(append(1, NULL) == EASY_SYNC_STORE_CLOSED);
    CHECK(fx_calls == calls);
}
static void test_closed(void)
{
    uint64_t seq = 0;
    /* Foreign journal. */
    start(4);
    fx_make_foreign();
    rig_boot();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_CLOSED);
    expect_closed();
    /* Closed after it had been open: the old id and marks disappear. */
    start(4);
    fx_make_foreign();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_CLOSED);
    expect_closed();
    /* Empty log although records are known to have existed. */
    start(4);
    fx_lose_from(1);
    rig_boot();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_CLOSED);
    expect_closed();
    CHECK(fx_confirm_loss(high_water) == EASY_SYNC_STORE_OK);
    CHECK(easy_sync_node_step(&node) == 0);
    CHECK(bus_status().journal_id == JOURNAL && bus_status().newest_seq == 4);
    CHECK(bus_status().flags & EASY_SYNC_FLAG_SEQ_LOST);
    CHECK(append(5, &seq) == EASY_SYNC_STORE_OK && seq == 5);
    expect(command(1, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 5, 0);
}
static void test_lost_tail(void)
{
    uint64_t seq = 0;
    start(8);
    expect(with_ack(command(0, 0), 4), EASY_SYNC_RESULT_OK, 0, 0, 4);
    fx_lose_from(6);                              /* 6..8 vanish, 5 stays */
    rig_boot();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK);
    CHECK(easy_sync_node_step(&node) == 0);
    CHECK(bus_status().newest_seq == 8);
    CHECK(bus_status().flags & EASY_SYNC_FLAG_SEQ_LOST);
    expect(command(6, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 0, 4);
    CHECK(append(9, &seq) == EASY_SYNC_STORE_OK && seq == 9);
    expect(command(5, 4), EASY_SYNC_RESULT_OK, 1, 5, 4);
    expect(command(6, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 9, 4);
    expect(with_ack(command(0, 0), 7), EASY_SYNC_RESULT_OK, 0, 0, 7);
    CHECK(bus_status().flags & EASY_SYNC_FLAG_SEQ_LOST);
    expect(with_ack(command(9, 1), 8), EASY_SYNC_RESULT_OK, 1, 9, 8);
    CHECK(!(bus_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
    /* Without high_water, acked_seq is still a floor. */
    start(8);
    expect(with_ack(command(0, 0), 7), EASY_SYNC_RESULT_OK, 0, 0, 7);
    fx_lose_from(6);
    rig_boot();
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK);
    CHECK(append(8, &seq) == EASY_SYNC_STORE_OK && seq == 8);
}
static void test_lost_ack(void)
{
    uint64_t seq, oldest;
    unsigned writes;
    int copies;
    for (copies = 1; copies <= 2; ++copies) {
        uint64_t old = copies == 1 ? 3 : 0;
        start(9);
        expect(with_ack(command(0, 0), 3), EASY_SYNC_RESULT_OK, 0, 0, 3);
        expect(with_ack(command(0, 0), 8), EASY_SYNC_RESULT_OK, 0, 0, 8);
        CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
        fx_lose_ack(copies);
        rig_boot();
        CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK);
        CHECK(easy_sync_node_step(&node) == 0);
        oldest = bus_status().oldest_seq;
        CHECK(oldest == 7);
        CHECK(bus_status().acked_seq == old);     /* not guessed from oldest_seq */
        /* It may prepare empty places once, but takes nothing away. */
        CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
        CHECK(bus_status().oldest_seq == oldest);
        for (seq = 7; seq <= 9; ++seq) CHECK(fx_is_durable(seq));
        writes = fx_writes;
        CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
        CHECK(fx_writes == writes);
        for (seq = 10; seq <= 18; ++seq) CHECK(append(seq, NULL) == EASY_SYNC_STORE_OK);
        CHECK(append(19, NULL) == EASY_SYNC_STORE_FULL);
        CHECK(bus_status().flags & EASY_SYNC_FLAG_FULL);
        CHECK(bus_status().oldest_seq == oldest && bus_status().newest_seq == 18);
        for (seq = 7; seq <= 18; ++seq) CHECK(fx_is_durable(seq));
        /* The gateway repeats its mark and everything goes on. */
        expect(with_ack(command(10, 4), 9), EASY_SYNC_RESULT_OK, 4, 10, 9);
        CHECK(!(bus_status().flags & (EASY_SYNC_FLAG_FULL | EASY_SYNC_FLAG_SEQ_LOST)));
        CHECK(append(19, &seq) == EASY_SYNC_STORE_OK && seq == 19);
        expect(command(2, 1), EASY_SYNC_RESULT_GAP, 0, 10, 9);
    }
}
static void test_unsure(void)
{
    uint64_t seq = 0;
    int written;
    for (written = 0; written <= 1; ++written) {
        easy_sync_command_t c;
        start(4);
        fx_fault(written ? FAULT_UNSURE_WRITTEN : FAULT_UNSURE_NOT_WRITTEN);
        CHECK(append(5, &seq) == EASY_SYNC_STORE_UNSURE);
        CHECK(append(5, &seq) == EASY_SYNC_STORE_IO);       /* locked */
        CHECK(bus_status().newest_seq == 4 && high_water == 4);
        CHECK(bus_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR);
        expect(command(4, 4), EASY_SYNC_RESULT_OK, 1, 4, 0);
        /* Reopening, no reset: Modbus keeps answering, commands wait. */
        fx_close();
        CHECK(easy_sync_node_step(&node) == 0);
        CHECK(bus_status().newest_seq == 4 && bus_status().journal_id == JOURNAL);
        c = command(4, 4);
        CHECK(bus_command(&c) == 0);
        CHECK(easy_sync_node_step(&node) == 0);
        CHECK(bus_result(NULL).result_code == EASY_SYNC_RESULT_BUSY);
        CHECK(append(5, &seq) == EASY_SYNC_STORE_NOT_READY);
        CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK);
        CHECK(easy_sync_node_step(&node) == 1);
        CHECK(bus_result(NULL).record_count == 1 + written);
        CHECK(bus_status().newest_seq == 4u + (unsigned)written);
        CHECK(high_water == 4u + (unsigned)written);
        CHECK(!(bus_status().flags & EASY_SYNC_FLAG_STORAGE_ERROR));
        CHECK(append(5u + (unsigned)written, &seq) == EASY_SYNC_STORE_OK);
        CHECK(seq == 5u + (unsigned)written);
    }
    /* A plain write error: no record, the seq is used by the next one. */
    start(4);
    fx_fault(FAULT_BODY);
    CHECK(append(5, &seq) == EASY_SYNC_STORE_IO);
    CHECK(bus_status().newest_seq == 4 && !fx_is_durable(5));
    CHECK(append(5, &seq) == EASY_SYNC_STORE_OK && seq == 5);
    expect(command(4, 4), EASY_SYNC_RESULT_OK, 2, 4, 0);
}
static void test_full_and_wrap(void)
{
    uint64_t seq, id;
    start(FX_CAPACITY);
    CHECK(append(13, NULL) == EASY_SYNC_STORE_FULL);
    for (seq = 1; seq <= FX_CAPACITY; ++seq) CHECK(fx_is_durable(seq));
    for (id = 13; id <= 60; ++id) {
        expect(with_ack(command(id - 1, 1), id - 2), EASY_SYNC_RESULT_OK, 1, id - 1, id - 2);
        CHECK(append(id, &seq) == EASY_SYNC_STORE_OK && seq == id);
    }
    CHECK(!(bus_status().flags & EASY_SYNC_FLAG_SEQ_LOST));
}
/* Reclaiming goes oldest first, also when append does it and the physical order
 * of the sectors differs from their age. */
static void test_reclaim_order(void)
{
    uint64_t seq, id, oldest;
    start(FX_CAPACITY);
    expect(with_ack(command(0, 0), 3), EASY_SYNC_RESULT_OK, 0, 0, 3);
    for (id = 13; id <= 15; ++id) CHECK(append(id, NULL) == EASY_SYNC_STORE_OK);
    expect(with_ack(command(0, 0), 15), EASY_SYNC_RESULT_OK, 0, 0, 15);
    for (id = 16; id <= 40; ++id) {
        CHECK(append(id, NULL) == EASY_SYNC_STORE_OK);
        oldest = bus_status().oldest_seq;
        for (seq = oldest; seq <= id; ++seq) CHECK(fx_is_durable(seq));
        CHECK(oldest > 1);
        expect(command(oldest - 1u, 1), EASY_SYNC_RESULT_GAP, 0, oldest, bus_status().acked_seq);
        expect(with_ack(command(0, 0), id), EASY_SYNC_RESULT_OK, 0, 0, id);
    }
}
/* The newest record stays although it is ACKed, also when a newer sector was
 * opened but no record got into it. */
static void test_keep_newest(void)
{
    uint8_t got[FX_RECORD_BYTES], want[FX_RECORD_BYTES];
    uint64_t seq;
    unsigned n, i, fail;
    for (n = 1; n <= 2u * FX_CAPACITY; ++n)
        for (fail = 0; fail <= 4; ++fail) {
            start_empty();
            for (i = 1; i <= n; ++i) {
                CHECK(append(i, &seq) == EASY_SYNC_STORE_OK && seq == i);
                expect(with_ack(command(0, 0), i), EASY_SYNC_RESULT_OK, 0, 0, i);
            }
            for (i = 0; i < 4u; ++i) {
                if (i < fail) {
                    fx_fault(FAULT_BODY);
                    CHECK(append(n + 1u, NULL) == EASY_SYNC_STORE_IO);
                }
                CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
                CHECK(easy_sync_node_step(&node) == 0);
                CHECK(fx_store.read(NULL, n, got) == EASY_SYNC_STORE_OK);
                make_record(want, n);
                CHECK(!memcmp(got, want, sizeof got));
                CHECK(bus_status().newest_seq == n && bus_status().acked_seq == n);
                CHECK(bus_status().oldest_seq >= 1 && bus_status().oldest_seq <= n);
            }
            rig_boot();
            CHECK(fx_open(high_water) == EASY_SYNC_STORE_OK && easy_sync_node_step(&node) == 0);
            expect(command(n, 1), EASY_SYNC_RESULT_OK, 1, n, n);
            CHECK(append(n + 1u, &seq) == EASY_SYNC_STORE_OK && seq == n + 1u);
        }
}
static void test_last_seq(void)
{
    uint64_t seq = 0;
    start(1);
    rig_boot();
    CHECK(fx_open(UINT64_MAX - 2) == EASY_SYNC_STORE_OK);
    CHECK(append(1, &seq) == EASY_SYNC_STORE_OK && seq == UINT64_MAX - 1);
    CHECK(append(2, &seq) == EASY_SYNC_STORE_OK && seq == UINT64_MAX);
    CHECK(append(3, &seq) == EASY_SYNC_STORE_FULL);
    expect(command(UINT64_MAX - 1, 4), EASY_SYNC_RESULT_OK, 2, UINT64_MAX - 1, 0);
    expect(command(UINT64_MAX, 4), EASY_SYNC_RESULT_OK, 1, UINT64_MAX, 0);
    fx_damage(UINT64_MAX);
    expect(command(UINT64_MAX, 4), EASY_SYNC_RESULT_STORAGE_ERROR, 0, 0, 0);
    expect(with_ack(command(0, 0), UINT64_MAX), EASY_SYNC_RESULT_OK, 0, 0, UINT64_MAX);
}
static void test_new_journal(void)
{
    uint64_t seq = 0;
    start(5);
    fx_format(JOURNAL + 1);
    high_water = 0;
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK);
    hook_calls = 0;
    CHECK(append(1, &seq) == EASY_SYNC_STORE_OK && seq == 1);
    CHECK(hook_calls == 1 && high_water == 1);
    CHECK(bus_status().journal_id == JOURNAL + 1 && bus_status().newest_seq == 1);
    expect(command(1, 1), EASY_SYNC_RESULT_WRONG_TARGET, 0, 0, 0);
}

/* ---- concurrency --------------------------------------------------------- */
static uint64_t hook_seq;
static void in_hook(uint64_t seq)
{
    hook_seq = seq;
    CHECK(fx_is_durable(seq));                    /* commit came first ... */
    CHECK(bus_status().newest_seq == seq - 1u);   /* ... publishing comes later */
    CHECK(node.fast_status[5] == (uint16_t)(seq - 1u));
}
static void test_commit_hook_publish(void)
{
    uint64_t seq, i;
    start(0);
    rig_on_committed = in_hook;
    for (i = 1; i <= 7; ++i) {
        CHECK(append(i, &seq) == EASY_SYNC_STORE_OK && seq == i);
        CHECK(hook_seq == i && hook_calls == i && bus_status().newest_seq == i);
    }
    CHECK(easy_sync_node_step(&node) == 0 && hook_calls == 7);
}
static unsigned polls;
static int polling;
/* The Modbus task, running in the middle of the worker's work. */
static void poll_bus(void)
{
    easy_sync_status_t s;
    easy_sync_result_t r;
    uint16_t regs[24];
    if (polling || power_in_callback) return;
    polling = 1;
    s = bus_status();
    CHECK(s.journal_id == JOURNAL && s.acked_seq <= s.newest_seq);
    CHECK(bus_read(0x5040, 8, regs) == 0);
    CHECK(bus_read(0x5200, 24, regs) == 0);
    CHECK(easy_sync_result_decode_header(regs, 24, &r) == 0);
    if (r.result_code == EASY_SYNC_RESULT_BUSY) CHECK(r.record_count == 0);
    ++polls;
    polling = 0;
}
static void test_long_busy(void)
{
    easy_sync_command_t c;
    unsigned before;
    start(8);
    expect(with_ack(command(0, 0), 6), EASY_SYNC_RESULT_OK, 0, 0, 6);
    c = command(7, 2);
    CHECK(bus_command(&c) == 0);
    fx_on_write = poll_bus;
    rig_on_unlock = poll_bus;
    before = polls;
    CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK);
    CHECK(polls >= before + 4);                   /* polled inside every erase */
    CHECK(bus_result(NULL).result_code == EASY_SYNC_RESULT_BUSY);
    CHECK(bus_result(NULL).request_id == c.request_id);
    CHECK(easy_sync_node_step(&node) == 1);
    CHECK(bus_result(NULL).record_count == 2);
    expect(with_ack(command(8, 1), 7), EASY_SYNC_RESULT_OK, 1, 8, 7);
    CHECK(append(9, NULL) == EASY_SYNC_STORE_OK);
    fx_on_write = NULL;
    rig_on_unlock = NULL;
}
/* The Modbus task runs before every lock, after every unlock and inside every
 * store call of one step. It must see BUSY and the marks in force until the
 * whole result appears at once. */
static easy_sync_command_t slow_command;
static uint64_t slow_acked;                       /* durable mark */
static unsigned slow_busy, slow_done;
static void poll_step(void)
{
    uint16_t fast[8], regs[24], full[125];
    uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES], want[FX_RECORD_BYTES];
    easy_sync_status_t s;
    easy_sync_fast_status_t f;
    easy_sync_result_t r;
    easy_sync_command_t c;
    unsigned i;
    if (polling || power_in_callback) return;
    polling = 1;
    s = bus_status();
    CHECK(s.journal_id == JOURNAL && s.newest_seq == 8 && s.acked_seq <= slow_acked);
    CHECK(bus_read(0x5040, 8, fast) == 0 && easy_sync_fast_status_decode(fast, 8, &f) == 0);
    CHECK(f.newest_seq == 8 && f.journal_cookie == easy_sync_journal_cookie(DEVICE, JOURNAL));
    CHECK(bus_read(0x5200, 24, regs) == 0 && easy_sync_result_decode_header(regs, 24, &r) == 0);
    CHECK(r.request_id == slow_command.request_id && r.journal_id == JOURNAL);
    snapshot(full);
    if (r.result_code == EASY_SYNC_RESULT_BUSY) {
        CHECK(!slow_done);                        /* never back to BUSY */
        CHECK(r.record_count == 0 && r.first_seq == 0 && r.acked_seq == 0);
        for (i = 24; i < 125; ++i) CHECK(full[i] == 0);
        CHECK(bus_command(&slow_command) == 0);   /* echo; anything new waits */
        c = slow_command;
        c.request_id += 1000;
        CHECK(bus_command(&c) == EASY_SYNC_EX_BUSY);
        ++slow_busy;
    } else {
        CHECK(r.result_code == EASY_SYNC_RESULT_OK && r.record_count == 4);
        CHECK(r.first_seq == 3 && r.acked_seq == 2 && s.acked_seq == 2);
        CHECK(easy_sync_result_decode(full, 125, FX_RECORD_BYTES, &r, records, sizeof records) == 0);
        for (i = 0; i < 4; ++i) {
            make_record(want, 3u + i);
            CHECK(!memcmp(records + i * FX_RECORD_BYTES, want, sizeof want));
        }
        ++slow_done;
    }
    polling = 0;
}
static int slow_get_status(void *ctx, easy_sync_store_status_t *out)
{
    int err;
    poll_step();
    err = fx_store.get_status(ctx, out);
    poll_step();
    return err;
}
static int slow_read(void *ctx, uint64_t seq, uint8_t *record)
{
    int err;
    poll_step();
    err = fx_store.read(ctx, seq, record);
    poll_step();
    return err;
}
static int slow_persist_ack(void *ctx, uint64_t seq)
{
    int err;
    poll_step();
    CHECK(bus_status().acked_seq == 0);
    err = fx_store.persist_ack(ctx, seq);
    slow_acked = seq;
    poll_step();
    CHECK(bus_status().acked_seq == 0);           /* durable, not yet published */
    return err;
}
static void test_poll_inside_step(void)
{
    static easy_sync_store_t slow;
    easy_sync_command_t other;
    start(8);
    slow = fx_store;
    slow.get_status = slow_get_status;
    slow.read = slow_read;
    slow.persist_ack = slow_persist_ack;
    node.cfg.store = &slow;
    slow_command = with_ack(command(3, 4), 2);
    slow_acked = 0;
    slow_busy = slow_done = 0;
    CHECK(bus_command(&slow_command) == 0);
    rig_on_lock = rig_on_unlock = poll_step;
    CHECK(easy_sync_node_step(&node) == 1);
    rig_on_lock = rig_on_unlock = NULL;
    CHECK(slow_busy >= 14 && slow_done == 1);
    other = command(3, 1);                        /* the node is free again */
    CHECK(bus_command(&other) == 0);
}
/* The journal is lost while a command waits. */
static void test_closed_while_busy(void)
{
    easy_sync_command_t c;
    easy_sync_result_t r;
    unsigned calls;
    start(4);
    c = with_ack(command(3, 2), 2);
    CHECK(bus_command(&c) == 0);
    fx_make_foreign();
    CHECK(fx_open(high_water) == EASY_SYNC_STORE_CLOSED);
    calls = fx_calls;
    CHECK(easy_sync_node_step(&node) == 1 && fx_calls == calls);
    r = bus_result(NULL);
    CHECK(r.result_code == EASY_SYNC_RESULT_WRONG_TARGET && r.request_id == c.request_id);
    CHECK(r.journal_id == JOURNAL && r.record_count == 0 && r.first_seq == 0 && r.acked_seq == 0);
    CHECK(bus_status().journal_id == 0 && bus_status().newest_seq == 0);
}
static void test_no_commit_hook(void)
{
    uint64_t seq = 0;
    start(2);
    node.cfg.on_committed = NULL;
    hook_calls = 0;
    CHECK(append(3, &seq) == EASY_SYNC_STORE_OK && seq == 3);
    CHECK(append(4, NULL) == EASY_SYNC_STORE_OK);
    CHECK(hook_calls == 0 && bus_status().newest_seq == 4);
    expect(command(1, 4), EASY_SYNC_RESULT_OK, 4, 1, 0);
}
static int odd_get_status(void *ctx, easy_sync_store_status_t *out)
{
    int err = fx_store.get_status(ctx, out);
    out->flags |= 0xFFF0u;
    return err;
}
static void test_unknown_store_flags(void)
{
    static easy_sync_store_t odd;
    uint16_t regs[29];
    start(2);
    odd = fx_store;
    odd.get_status = odd_get_status;
    node.cfg.store = &odd;
    CHECK(easy_sync_node_step(&node) == 0);
    CHECK(append(3, NULL) == EASY_SYNC_STORE_OK);
    CHECK(bus_read(0x5000, 29, regs) == 0 && regs[25] == 0);
    CHECK(bus_status().newest_seq == 3);          /* really published */
    CHECK(bus_read(0x5040, 8, regs) == 0 && regs[1] == 0 && regs[5] == 3);
}
static unsigned locks;
static void count_lock(void) { ++locks; }
static void test_app_state(void)
{
    uint16_t regs[8];
    rig_on_committed = NULL;
    fx_format(JOURNAL);
    rig_boot();
    easy_sync_node_set_app_state(&node, 3);       /* before the journal opens */
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK && easy_sync_node_step(&node) == 0);
    CHECK(bus_read(0x5040, 8, regs) == 0 && regs[0] == 3);
    locks = 0;
    rig_on_lock = count_lock;
    easy_sync_node_set_app_state(&node, 4);
    rig_on_lock = NULL;
    CHECK(locks == 1);
    CHECK(bus_read(0x5040, 8, regs) == 0 && regs[0] == 4);
    CHECK(append(1, NULL) == EASY_SYNC_STORE_OK);
    CHECK(bus_read(0x5040, 8, regs) == 0 && regs[0] == 4);
    CHECK(regs[1] == 0 && regs[5] == 1);
}
static void test_init(void)
{
    easy_sync_node_config_t good, cfg;
    easy_sync_node_t n;
    easy_sync_store_t store = fx_store;
    start(0);
    good = node.cfg;
    CHECK(easy_sync_node_init(NULL, &good) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_node_init(&n, NULL) == EASY_SYNC_ERR_ARG);
    cfg = good; cfg.lock = NULL; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_ARG);
    cfg = good; cfg.unlock = NULL; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_ARG);
    cfg = good; cfg.store = NULL; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_ARG);
    cfg = good; cfg.store = &store;
#define MISSING(f) store = fx_store; store.f = NULL; \
    CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_ARG)
    MISSING(get_status);
    MISSING(append);
    MISSING(read);
    MISSING(next_readable);
    MISSING(persist_ack);
#undef MISSING
    cfg = good; cfg.device_id = 0; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_VALUE);
    cfg = good; cfg.record_bytes = 0; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_VALUE);
    cfg = good; cfg.record_bytes = 203; CHECK(easy_sync_node_init(&n, &cfg) == EASY_SYNC_ERR_VALUE);
    /* A journal of another record size is not usable. */
    cfg = good; cfg.record_bytes = 40; cfg.hook_ctx = &node; CHECK(easy_sync_node_init(&node, &cfg) == 0);
    CHECK(easy_sync_node_step(&node) == 0 && node.journal_id == 0);
}

int main(void)
{
    test_44_reads();
    test_44_writes();
    test_44_repeat();
    test_44_recovering();
    test_44_adapter();
    test_45_results();
    test_ack_failure();
    test_closed();
    test_lost_tail();
    test_lost_ack();
    test_unsure();
    test_full_and_wrap();
    test_reclaim_order();
    test_keep_newest();
    test_last_seq();
    test_new_journal();
    test_commit_hook_publish();
    test_long_busy();
    test_poll_inside_step();
    test_closed_while_busy();
    test_no_commit_hook();
    test_unknown_store_flags();
    test_app_state();
    test_init();
    printf("node: ok (context %u bytes)\n", (unsigned)sizeof(easy_sync_node_t));
    return 0;
}
