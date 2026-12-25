/* Random Modbus requests to a node that also appends, reclaims and steps, all
 * compared with a small model. Register buffers have their exact size, so ASan
 * sees a single register too many.
 * Usage: fuzz_node [iterations] [seed] */
#include "node_rig.h"
#include "check.h"
#include <string.h>

static uint64_t state;
static unsigned long iteration;
static int finished;

static uint64_t next(void)                       /* xorshift64* */
{
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Du;
}
static unsigned below(unsigned n) { return (unsigned)((next() >> 32) % n); }
static void report(void)
{
    if (!finished) fprintf(stderr, "failed at input %lu\n", iteration);
}

/* ---- model ---------------------------------------------------------------- */
static uint16_t held[24], result[125];           /* RESULT as last published */
static int held_valid, busy;
static easy_sync_command_t pending;
static uint64_t newest, acked, oldest;
static unsigned long seen[8], refused[7];

static void make_record(uint8_t *r, uint64_t seq)
{
    unsigned i;
    for (i = 0; i < FX_RECORD_BYTES; ++i) r[i] = (uint8_t)(seq >> (i % 3u * 8u)) ^ (uint8_t)(i * 5u);
}
/* The callback as the adapter calls it, with buffers of the exact size. */
static int request(int write, uint16_t addr, uint16_t qty, uint16_t *regs)
{
    int e;
    power_in_callback = 1;                       /* any store call fails the test */
    e = write ? easy_sync_node_write_regs(&node, addr, qty, regs)
              : easy_sync_node_read_regs(&node, addr, qty, regs);
    power_in_callback = 0;
    return e;
}
static void read_result(uint16_t *regs)
{
    CHECK(request(0, 0x5200, 125, regs) == 0);
}

static void fuzz_read(void)
{
    static const uint16_t base[] = {0x5000, 0x5040, 0x5200, 0x5100, 0x5218};
    static const uint16_t words[] = {29, 8, 24, 125};
    uint16_t addr = below(4) ? base[below(5)] : (uint16_t)(below(8) ? 0x4FF0u + below(0x1020) : next());
    uint16_t qty = (uint16_t)(below(3) ? words[below(4)] : below(140)), *regs = malloc(qty * 2u + !qty);
    int valid = (addr == 0x5000 && qty == 29) || (addr == 0x5040 && qty == 8) ||
                (addr == 0x5200 && qty >= 24 && qty <= 125), e;
    CHECK(regs);
    memset(regs, 0xA5, qty * 2u);
    e = request(0, addr, qty, regs);
    CHECK(e == (valid ? 0 : EASY_SYNC_EX_ILLEGAL_ADDRESS));
    if (!valid) { unsigned i; for (i = 0; i < qty; ++i) CHECK(regs[i] == 0xA5A5); }
    else if (addr == 0x5200) CHECK(!memcmp(regs, result, qty * 2u));
    else if (addr == 0x5000) {
        easy_sync_status_t s;
        CHECK(!easy_sync_status_decode(regs, qty, &s));
        CHECK(s.device_id == DEVICE && s.journal_id == JOURNAL);
        CHECK(s.newest_seq == newest && s.acked_seq == acked && s.oldest_seq == oldest);
    } else {
        easy_sync_fast_status_t f;
        CHECK(!easy_sync_fast_status_decode(regs, qty, &f) && f.newest_seq == newest);
    }
    free(regs);
}

static void fuzz_write(void)
{
    uint16_t addr = (uint16_t)(below(8) ? 0x5100u : below(2) ? 0x4FF0u + below(0x1020) : next());
    uint16_t qty = (uint16_t)(below(8) ? 24u : below(130)), *in = malloc(qty * 2u + !qty), after[125];
    easy_sync_command_t c = {0};
    unsigned i;
    int want, e;
    CHECK(in);
    for (i = 0; i < qty; ++i) in[i] = (uint16_t)next();
    if (qty == 24 && below(16)) {
        c.gateway_epoch = 1u + below(2);         /* few tokens, so they repeat */
        c.request_id = below(4);
        c.device_id = below(16) ? DEVICE : below(2);
        c.journal_id = below(16) ? JOURNAL : below(2);
        c.max_records = (uint16_t)(below(3) ? 1u + below(4) : 0u);
        if (c.max_records) c.start_seq = oldest + below(16) > 3u ? oldest + below(16) - 3u : 1u;
        if (below(2) || !c.max_records) {
            c.flags = EASY_SYNC_CMD_HAS_ACK;
            c.ack_through = acked + below(5);
            if (c.max_records && c.start_seq <= c.ack_through) c.start_seq = c.ack_through + 1u;
        }
        if (easy_sync_command_encode(&c, in, 24)) CHECK(0);
        if (held_valid && !below(4)) memcpy(in, held, sizeof held);
        if (!below(6)) in[below(24)] ^= (uint16_t)(1u << below(16));
    }
    if (addr < 0x5000 || addr > 0x5FFF) want = EASY_SYNC_EX_ILLEGAL_ADDRESS;
    else want = easy_sync_command_parse(addr, qty, in, FX_RECORD_BYTES, &c);
    if (!want && held_valid && !memcmp(in, held, 12)) {
        want = memcmp(in, held, sizeof held) ? EASY_SYNC_EX_ILLEGAL_VALUE : 0;
        e = request(1, addr, qty, in);
        CHECK(e == want);
    } else {
        if (!want && busy) want = EASY_SYNC_EX_BUSY;
        e = request(1, addr, qty, in);
        CHECK(e == want);
        if (!want) {
            easy_sync_result_t r = {0};
            memcpy(held, in, sizeof held);
            held_valid = busy = 1;
            pending = c;
            r.gateway_epoch = c.gateway_epoch;
            r.request_id = c.request_id;
            r.device_id = c.device_id;
            r.journal_id = c.journal_id;
            r.result_code = EASY_SYNC_RESULT_BUSY;
            if (c.device_id == DEVICE && c.journal_id == JOURNAL) r.acked_seq = acked;
            CHECK(!easy_sync_result_encode(&r, NULL, FX_RECORD_BYTES, result, 125));
        }
    }
    ++refused[want];
    read_result(after);                          /* unchanged unless accepted */
    CHECK(!memcmp(after, result, sizeof after));
    free(in);
}

static void fuzz_step(void)
{
    uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES] = {0};
    easy_sync_result_t r = {0};
    uint16_t got[125];
    unsigned i;
    CHECK(easy_sync_node_step(&node) == busy);
    oldest = bus_status().oldest_seq;
    if (!busy) return;
    busy = 0;
    r.gateway_epoch = pending.gateway_epoch;
    r.request_id = pending.request_id;
    r.device_id = pending.device_id;
    r.journal_id = pending.journal_id;
    if (r.device_id != DEVICE || r.journal_id != JOURNAL) r.result_code = EASY_SYNC_RESULT_WRONG_TARGET;
    else if (pending.ack_through > newest) {
        r.result_code = EASY_SYNC_RESULT_BAD_REQUEST;
        r.acked_seq = acked;
    } else {
        if (pending.ack_through > acked) acked = pending.ack_through;
        r.acked_seq = acked;
        if (!pending.max_records) r.result_code = EASY_SYNC_RESULT_OK;
        else if (pending.start_seq > newest) r.result_code = EASY_SYNC_RESULT_NO_DATA;
        else if (pending.start_seq < oldest) {   /* nothing is damaged here */
            r.result_code = EASY_SYNC_RESULT_GAP;
            r.first_seq = oldest;
        } else {
            uint64_t left = newest - pending.start_seq + 1u;
            r.first_seq = pending.start_seq;
            r.record_count = left < pending.max_records ? (uint16_t)left : pending.max_records;
            for (i = 0; i < r.record_count; ++i) make_record(records + i * FX_RECORD_BYTES, r.first_seq + i);
        }
    }
    CHECK(!easy_sync_result_encode(&r, records, FX_RECORD_BYTES, result, 125));
    read_result(got);
    CHECK(!memcmp(got, result, sizeof got));
    CHECK(bus_status().acked_seq == acked);
    ++seen[r.result_code];
}

static void fuzz_append(void)
{
    uint8_t *r = malloc(FX_RECORD_BYTES);
    uint64_t seq = 0;
    int e;
    CHECK(r);
    make_record(r, newest + 1u);
    e = easy_sync_node_append(&node, r, &seq);
    free(r);
    if (e == EASY_SYNC_STORE_OK) CHECK(seq == ++newest);
    else CHECK(e == EASY_SYNC_STORE_FULL && (bus_status().flags & EASY_SYNC_FLAG_FULL));
    oldest = bus_status().oldest_seq;
    CHECK(oldest <= acked + 1u && fx_is_durable(newest));   /* un-ACKed and newest stay */
}

int main(int argc, char **argv)
{
    unsigned long iterations = argc > 1 ? strtoul(argv[1], NULL, 0) : 1000000ul;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 1u;
    unsigned k;
    state = seed ? seed : 1u;
    printf("fuzz node: %lu inputs, seed %llu\n", iterations, (unsigned long long)seed);
    fflush(stdout);
    atexit(report);
    fx_format(JOURNAL);
    rig_boot();
    CHECK(fx_open(0) == EASY_SYNC_STORE_OK && easy_sync_node_step(&node) == 0);
    read_result(result);
    for (iteration = 0; iteration < iterations; ++iteration) {
        switch (below(16)) {
        case 0: fuzz_append(); break;
        case 1: CHECK(fx_store.maintain(NULL) == EASY_SYNC_STORE_OK); fuzz_step(); break;
        case 2: case 3: case 4: fuzz_step(); break;
        case 5: case 6: case 7: case 8: fuzz_read(); break;
        default: fuzz_write(); break;
        }
    }
    printf("fuzz node: ok %lu, no data %lu, gap %lu, wrong target %lu, bad request %lu; "
           "refused 02 %lu, 03 %lu, 06 %lu; newest %llu\n", seen[0], seen[1], seen[3], seen[4], seen[5],
           refused[2], refused[3], refused[6], (unsigned long long)newest);
    /* A run that misses a kind of answer proves little. */
    if (iterations >= 100000ul)
        for (k = 0; k < 6; ++k) if (k != EASY_SYNC_RESULT_BUSY) CHECK(seen[k] > 100);
    finished = 1;
    return 0;
}
