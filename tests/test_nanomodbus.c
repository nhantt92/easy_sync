/* The nanoMODBUS adapter: every core frame of the vector file goes through the
 * real library, then every line of section 4.4, then broken and random frames.
 * Usage: test_nanomodbus <easy_sync_vectors_v0.4.json> */
#include "easy_sync_nanomodbus.h"
#include "check.h"
#include <string.h>

#define UNIT 0x11u
#define RECORD 48u

/* ---- a journal that is only numbers ---------------------------------------- */
static easy_sync_store_status_t journal;
static uint8_t records[4 * RECORD];
static uint64_t bad_from, bad_to;
static int state, ack_fails, in_callback, locked;
static unsigned acks, reads;

static int get_status(void *c, easy_sync_store_status_t *out) { (void)c; CHECK(!in_callback && !locked); *out = journal; return state; }
static int append(void *c, const uint8_t *r, uint64_t *s) { (void)c; (void)r; (void)s; return EASY_SYNC_STORE_FULL; }
static int read_one(void *c, uint64_t seq, uint8_t *r)
{
    (void)c;
    CHECK(!in_callback && !locked);
    ++reads;
    if (seq >= bad_from && seq <= bad_to) return EASY_SYNC_STORE_BAD;
    memcpy(r, records + (seq - 1059u) % 4u * RECORD, RECORD);
    return EASY_SYNC_STORE_OK;
}
static int next_readable(void *c, uint64_t from, uint64_t *out)
{
    (void)c;
    *out = from >= bad_from && from <= bad_to ? bad_to + 1u : from;
    return EASY_SYNC_STORE_OK;
}
static int persist_ack(void *c, uint64_t seq)
{
    (void)c;
    CHECK(!in_callback && !locked);
    ++acks;
    if (ack_fails) return EASY_SYNC_STORE_IO;
    journal.acked_seq = seq;
    return EASY_SYNC_STORE_OK;
}
static const easy_sync_store_t store = {get_status, append, read_one, next_readable, persist_ack, NULL};
static void lock(void *c) { (void)c; CHECK(!locked); locked = 1; }
static void unlock(void *c) { (void)c; CHECK(locked); locked = 0; }

/* ---- the bus ------------------------------------------------------------------ */
static easy_sync_node_t node;
static easy_sync_nmbs_t slave;
static uint8_t reply[EASY_SYNC_NMBS_FRAME_MAX];

static uint16_t send(const uint8_t *frame, uint16_t n)
{
    uint16_t got;
    memset(reply, 0xEE, sizeof reply);
    in_callback = 1;
    got = easy_sync_nmbs_handle(&slave, frame, n, reply);
    in_callback = 0;
    CHECK(!locked);
    return got;
}
static uint16_t ask(const uint8_t *body, uint16_t n)
{
    uint8_t frame[EASY_SYNC_NMBS_FRAME_MAX];
    uint16_t crc = nmbs_crc_calc(body, n, NULL);
    memcpy(frame, body, n);
    frame[n] = (uint8_t)(crc >> 8);
    frame[n + 1] = (uint8_t)crc;
    return send(frame, (uint16_t)(n + 2u));
}
static int refused(uint16_t n, unsigned function, unsigned code)
{
    return n == 5 && reply[0] == UNIT && reply[1] == (function | 0x80u) && reply[2] == code &&
           !nmbs_crc_calc(reply, 5, NULL);
}
static uint16_t rd(unsigned address, unsigned words)
{
    uint8_t b[6] = {UNIT, 3, 0, 0, 0, 0};
    b[2] = (uint8_t)(address >> 8); b[3] = (uint8_t)address;
    b[4] = (uint8_t)(words >> 8); b[5] = (uint8_t)words;
    return ask(b, 6);
}
static uint16_t wr(unsigned unit, unsigned address, unsigned words, unsigned bytes, const uint16_t *regs)
{
    uint8_t b[7 + 246] = {0};
    unsigned i;
    b[0] = (uint8_t)unit; b[1] = 16;
    b[2] = (uint8_t)(address >> 8); b[3] = (uint8_t)address;
    b[4] = (uint8_t)(words >> 8); b[5] = (uint8_t)words; b[6] = (uint8_t)bytes;
    for (i = 0; regs && i < bytes / 2u; ++i) { b[7 + 2 * i] = (uint8_t)(regs[i] >> 8); b[8 + 2 * i] = (uint8_t)regs[i]; }
    return ask(b, (uint16_t)(7u + bytes));
}
static uint16_t command(easy_sync_command_t c)
{
    uint16_t regs[EASY_SYNC_COMMAND_WORDS];
    CHECK(easy_sync_command_encode(&c, regs, EASY_SYNC_COMMAND_WORDS) == 0);
    return wr(UNIT, EASY_SYNC_COMMAND_BASE, EASY_SYNC_COMMAND_WORDS, 2 * EASY_SYNC_COMMAND_WORDS, regs);
}
static const easy_sync_command_t fetch4 = {42, 100, 17, 3, 0, 1059, 0, 4};

static void boot(void)
{
    easy_sync_node_config_t cfg = {0};
    cfg.device_id = 17; cfg.schema_id = 1; cfg.record_bytes = RECORD;
    cfg.store = &store; cfg.lock = lock; cfg.unlock = unlock;
    memset(&journal, 0, sizeof journal);
    journal.journal_id = 3; journal.oldest_seq = 1; journal.newest_seq = 1062; journal.acked_seq = 1058;
    journal.free_records = 30186; journal.record_bytes = RECORD;
    state = EASY_SYNC_STORE_OK;
    ack_fails = 0;
    bad_from = 1; bad_to = 0;
    CHECK(easy_sync_node_init(&node, &cfg) == 0);
    CHECK(easy_sync_nmbs_init(&slave, UNIT, &node) == 0);
    easy_sync_node_set_app_state(&node, 1);
}

/* ---- vectors ------------------------------------------------------------------- */
static char json[65536];
static uint16_t hex(const char *p, uint8_t *out)
{
    uint16_t n = 0;
    unsigned v;
    while (*p != '"') {
        CHECK(sscanf(p, "%2x", &v) == 1 && n < 256);
        out[n++] = (uint8_t)v;
        p += 2;
        if (*p == ' ') ++p;
    }
    return n;
}
static uint16_t vector(const char *name, uint8_t *out)
{
    char key[80];
    const char *p;
    (void)snprintf(key, sizeof key, "\"%s\"", name);
    p = strstr(json, key);
    CHECK(p && (p = strstr(p, "\"hex\"")) != NULL && (p = strchr(p + 5, '"')) != NULL);
    return hex(p + 1, out);
}
static void exchange(const char *request, const char *expected)
{
    uint8_t q[256], a[256];
    uint16_t n = vector(request, q), m = expected ? vector(expected, a) : 0;
    uint16_t got = send(q, n);
    CHECK(got == m && !memcmp(reply, a, m));
}
static void vectors(void)
{
    static const char *const every[] = {"fast_status_req", "status_req", "result_full_req", "result_hdr_req"};
    easy_sync_command_t c = fetch4;
    unsigned i;
    boot();
    for (i = 0; i < 4; ++i) {                        /* still opening */
        uint8_t q[256];
        uint16_t n = vector(every[i], q);
        CHECK(refused(send(q, n), 3, 6));
    }
    exchange("command_fetch4_ack1058", "exception_command_busy");
    CHECK(!easy_sync_node_step(&node));
    exchange("result_hdr_req", "result_idle_after_boot_resp_hdr");
    exchange("fast_status_req", "fast_status_resp");
    exchange("status_req", "status_resp");
    exchange("command_broadcast_must_be_ignored", NULL);
    exchange("result_hdr_req", "result_idle_after_boot_resp_hdr");
    exchange("command_fetch4_ack1058", "command_echo");
    exchange("result_hdr_req", "result_busy_hdr_resp");
    exchange("command_fetch4_ack1058", "command_echo");
    exchange("command_ack_only_1062", "exception_command_busy");
    CHECK(easy_sync_node_step(&node) == 1 && !acks);
    exchange("result_full_req", "result_ok_4rec_resp");
    exchange("command_ack_only_1062", "command_echo");
    CHECK(easy_sync_node_step(&node) == 1 && acks == 1);
    exchange("result_hdr_req", "result_ack_only_resp");
    c.request_id = 9; c.start_seq = 1063;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1);
    exchange("result_hdr_req", "result_no_data_resp_hdr");
    journal.newest_seq = 1080; bad_from = 1063; bad_to = 1069;
    c.request_id = 10;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1);
    exchange("result_hdr_req", "result_storage_error_next_1070_resp_hdr");
    /* The pump area belongs to the application: nothing there yet. */
    { uint8_t q[256]; uint16_t n = vector("pump_live_req", q); CHECK(refused(send(q, n), 3, 2)); }
    { uint8_t q[256]; uint16_t n = vector("pump_time_set", q); CHECK(refused(send(q, n), 16, 2)); }
}

/* ---- section 4.4, line by line --------------------------------------------------- */
static void table(int opening)
{
    unsigned a, f, n;
    uint16_t regs[EASY_SYNC_COMMAND_WORDS];
    easy_sync_command_t c = fetch4;
    /* While it is still opening everything inside the core area is "busy". */
    #define CODE(x) (opening ? 6u : (unsigned)(x))
    boot();
    if (!opening) (void)easy_sync_node_step(&node);
    for (a = 0x4FF0; a <= 0x6010; ++a) {
        static const unsigned lengths[] = {0, 1, 8, 23, 24, 29, 125, 126, 0xFFFF};
        for (n = 0; n < sizeof lengths / sizeof lengths[0]; ++n) {
            unsigned q = lengths[n], core = a >= 0x5000 && a <= 0x5FFF;
            int data = (a == 0x5000 && q == 29) || (a == 0x5040 && q == 8) || (a == 0x5200 && q >= 24 && q <= 125);
            uint16_t got = rd(a, q);
            if (!opening && data) CHECK(got == 5u + 2u * q && reply[2] == 2u * q);
            else CHECK(refused(got, 3, core ? CODE(2) : 2u));
        }
        if (a == 0x5100) continue;
        CHECK(refused(wr(UNIT, a, 24, 48, NULL), 16, a >= 0x5000 && a <= 0x5FFF ? CODE(2) : 2u));
        CHECK(refused(wr(UNIT, a, 0, 0, NULL), 16, a >= 0x5000 && a <= 0x5FFF ? CODE(2) : 2u));
    }
    for (n = 0; n <= 123; ++n) if (n != 24) CHECK(refused(wr(UNIT, 0x5100, n, 2 * n, NULL), 16, CODE(3)));
    CHECK(refused(wr(UNIT, 0x5100, 24, 46, NULL), 16, CODE(3)));     /* counts disagree */
    CHECK(refused(wr(UNIT, 0x5100, 24, 47, NULL), 16, CODE(3)));
    CHECK(refused(wr(UNIT, 0x5100, 124, 246, NULL), 16, CODE(3)));
    CHECK(refused(wr(UNIT, 0xFFFF, 24, 48, NULL), 16, 2));
    for (n = 0; n < 8; ++n) {
        easy_sync_command_t x = fetch4;
        if (n == 0) x.gateway_epoch = 0;
        if (n == 1) x.flags = 2;
        if (n == 2) x.max_records = 5;
        if (n == 3) x.start_seq = 0;
        if (n == 4) x.ack_through = 1;
        if (n == 5) { x.flags = 1; x.ack_through = 1059; }
        if (n == 6) x.max_records = 0;
        if (n == 7) { x.flags = 1; x.max_records = 0; x.start_seq = 7; }
        CHECK(refused(command(x), 16, CODE(3)));
    }
    /* None of it left anything behind. */
    CHECK(easy_sync_node_step(&node) == 0);
    for (f = 0; f < 256; ++f) {
        uint8_t b[14] = {UNIT, 0, 0x51, 0, 0, 24, 0x51, 0, 0, 1, 2, 0, 0, 0};
        b[1] = (uint8_t)f;
        if (f == 3 || f == 16) continue;
        if (f < 0x80) CHECK(refused(ask(b, 6), f, 1) && refused(ask(b, 13), f, 1));
        else CHECK(!ask(b, 6) && !ask(b, 3));
    }
    CHECK(easy_sync_command_encode(&c, regs, EASY_SYNC_COMMAND_WORDS) == 0);
    for (a = 0x5000; a <= 0x5FFF; ++a) CHECK(!wr(0, a, 24, 48, regs) && reply[0] == 0xEE);
    CHECK(easy_sync_node_step(&node) == 0);
    if (opening) return;
    CHECK(command(c) == 8);
    c.max_records = 3;
    CHECK(refused(command(c), 16, 3));               /* same token, other content */
    c.request_id++;
    CHECK(refused(command(c), 16, 6));               /* another one while busy */
    CHECK(rd(0x5000, 29) == 63 && rd(0x5040, 8) == 21 && rd(0x5200, 24) == 53);
    CHECK(easy_sync_node_step(&node) == 1 && command(c) == 8 && easy_sync_node_step(&node) == 1);
}

/* Answers of the journal as they arrive on the bus. */
static uint64_t word64(unsigned at)
{
    uint64_t v = 0;
    unsigned i;
    for (i = 0; i < 8; ++i) v = v << 8 | reply[3u + 2u * at + i];
    return v;
}
static void answers(void)
{
    easy_sync_command_t c = fetch4;
    unsigned i;
    boot();
    (void)easy_sync_node_step(&node);
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1);
    CHECK(rd(0x5200, 125) == 255 && !memcmp(reply + 51, records, sizeof records));
    /* A record that cannot be read: an error, and nothing of the last answer. */
    bad_from = 1; bad_to = UINT64_MAX - 1u;
    c.request_id++;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1 && rd(0x5200, 125) == 255);
    CHECK(reply[3 + 2 * 14 + 1] == EASY_SYNC_RESULT_STORAGE_ERROR && !reply[3 + 2 * 15 + 1]);
    for (i = 51; i < 253; ++i) CHECK(!reply[i]);
    /* ACK: refused, or stored first. */
    acks = 0;
    c = fetch4; c.request_id = 200; c.flags = 1; c.start_seq = 0; c.max_records = 0; c.ack_through = 1063;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1 && rd(0x5200, 24) == 53);
    CHECK(reply[32] == EASY_SYNC_RESULT_BAD_REQUEST && word64(20) == 1058 && !acks);
    c.request_id++; c.ack_through = 1062; c.journal_id = 4;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1 && rd(0x5200, 24) == 53);
    CHECK(reply[32] == EASY_SYNC_RESULT_WRONG_TARGET && !word64(20) && !acks);
    c.request_id++; c.journal_id = 3; c.device_id = 18;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1 && rd(0x5200, 24) == 53);
    CHECK(reply[32] == EASY_SYNC_RESULT_WRONG_TARGET && !acks);
    c.request_id++; c.device_id = 17; ack_fails = 1;
    CHECK(command(c) == 8 && easy_sync_node_step(&node) == 1 && rd(0x5200, 24) == 53);
    CHECK(reply[32] == EASY_SYNC_RESULT_STORAGE_ERROR && word64(20) == 1058 && !word64(16) && acks == 1);
    CHECK(rd(0x5000, 29) == 63 && word64(19) == 1058);
}

static void broken(void)
{
    uint8_t q[256];
    uint16_t n;
    unsigned i, bit;
    uint32_t seed = 1;
    boot();
    (void)easy_sync_node_step(&node);
    n = vector("command_fetch4_ack1058", q);
    for (i = 0; i < n; ++i) for (bit = 0; bit < 8; ++bit) {
        q[i] ^= (uint8_t)(1u << bit);
        CHECK(!send(q, n));
        q[i] ^= (uint8_t)(1u << bit);
    }
    for (i = 0; i < n; ++i) CHECK(!send(q, (uint16_t)i));
    CHECK(easy_sync_node_step(&node) == 0);          /* none of them was taken */
    for (i = 0; i < 500000; ++i) {
        uint8_t b[254];
        uint16_t m = (uint16_t)(2u + i % 253u), got;
        unsigned k;
        for (k = 0; k < m; ++k) b[k] = (uint8_t)((seed = seed * 1103515245u + 12345u) >> 16);
        b[0] = UNIT;
        if (i & 1u) b[1] = (i & 2u) ? 3 : 16;
        if (i & 4u) { b[2] = (uint8_t)(0x50u + (i >> 3) % 4u); if (m > 3) b[3] = 0; }
        if (b[1] == 16 && m >= 7) b[6] = (uint8_t)(m - 7u);
        got = ask(b, m);
        CHECK(got == 0 || (got >= 5 && reply[0] == UNIT && !nmbs_crc_calc(reply, got, NULL)));
        if (i % 7u == 0) (void)easy_sync_node_step(&node);
    }
}

int main(int argc, char **argv)
{
    FILE *f;
    unsigned i;
    const char *p;
    CHECK(argc == 2 && (f = fopen(argv[1], "rb")) != NULL);
    CHECK(fread(json, 1, sizeof json - 1u, f) > 0);
    (void)fclose(f);
    p = strstr(json, "\"pump_records_hex\"");
    CHECK(p != NULL && (p = strchr(p, '[')) != NULL);
    for (i = 0; i < 4; ++i) {
        uint8_t b[256];
        CHECK((p = strchr(p, '"')) != NULL && hex(p + 1, b) == RECORD);
        memcpy(records + i * RECORD, b, RECORD);
        CHECK((p = strchr(p + 1, '"')) != NULL);
        ++p;
    }
    memset(&slave, 0, sizeof slave);
    { uint8_t q[256]; uint16_t n = vector("status_req", q); CHECK(!send(q, n)); }   /* not initialised */
    CHECK(easy_sync_nmbs_init(NULL, 1, &node) == EASY_SYNC_ERR_ARG && easy_sync_nmbs_init(&slave, 1, NULL) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_nmbs_init(&slave, 0, &node) == EASY_SYNC_ERR_VALUE && easy_sync_nmbs_init(&slave, 248, &node) == EASY_SYNC_ERR_VALUE);
    vectors();
    table(1);
    table(0);
    answers();
    broken();
    printf("nanomodbus adapter: vectors, section 4.4, answers, broken frames PASS\n");
    return 0;
}
