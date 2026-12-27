/* Every Easy_Sync frame of vectors/easy_sync_vectors_v0.4.json, both ways:
 * values -> frame bytes and frame bytes -> values. Frames named pump_* belong
 * to a product profile and are only counted. */
#include "easy_sync/wire.h"
#include "check.h"
#include "crc_ref.h"
#include <string.h>

enum { SLAVE = 17, RECORD_BYTES = 48, FRAME_MAX = 256 };
enum { READ = 0x03, WRITE = 0x10 };

typedef struct { uint8_t b[FRAME_MAX]; size_t n; } frame_t;

/* ---- the few lines of Modbus RTU the vectors need ---- */
static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    while (n--) {
        crc = (uint16_t)(crc ^ *p++);
        for (int i = 0; i < 8; ++i) crc = (uint16_t)((crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1);
    }
    return crc;
}
static void add8(frame_t *f, unsigned v) { CHECK(f->n < FRAME_MAX); f->b[f->n++] = (uint8_t)v; }
static void add16(frame_t *f, unsigned v) { add8(f, v >> 8); add8(f, v & 0xFF); }
static void add_regs(frame_t *f, const uint16_t *r, size_t n)
{
    add8(f, (unsigned)(2 * n));
    while (n--) add16(f, *r++);
}
static frame_t begin(unsigned slave, unsigned function)
{
    frame_t f;
    memset(&f, 0, sizeof f);
    add8(&f, slave);
    add8(&f, function);
    return f;
}
static void finish_and_compare(frame_t *f, const frame_t *want)
{
    uint16_t crc = crc16(f->b, f->n);
    add8(f, crc & 0xFF);
    add8(f, crc >> 8);
    CHECK(f->n == want->n && !memcmp(f->b, want->b, want->n));
}
/* Registers after a byte count at `at`; the frame length must agree. */
static size_t take_regs(const frame_t *f, size_t at, uint16_t *regs)
{
    size_t n = f->b[at] / 2u;
    CHECK(f->b[at] % 2 == 0 && f->n == at + 1 + 2 * n + 2);
    for (size_t i = 0; i < n; ++i)
        regs[i] = (uint16_t)(f->b[at + 1 + 2 * i] << 8 | f->b[at + 2 + 2 * i]);
    return n;
}

/* ---- the vector file ---- */
static char json[65536];
static uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES];   /* pump_records_hex, opaque here */

/* Reads "AA BB ..." starting after the opening quote. */
static size_t hex_bytes(const char *p, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (*p != '"') {
        char *end;
        unsigned long v = strtoul(p, &end, 16);
        CHECK(end == p + 2 && v <= 0xFF && n < cap);
        out[n++] = (uint8_t)v;
        p = *end == ' ' ? end + 1 : end;
    }
    return n;
}
static const char *value_of(const char *from, const char *key)
{
    const char *p = strstr(from, key);
    CHECK(p != NULL);
    p = strchr(p + strlen(key), ':');
    CHECK(p != NULL);
    for (++p; *p == ' ' || *p == '"' || *p == '['|| *p == '\n' || *p == '\r'; ++p) { }
    return p;
}

/* ---- frame kinds ---- */
static void read_request(const frame_t *want, unsigned base, unsigned words)
{
    frame_t f = begin(SLAVE, READ);
    add16(&f, base);
    add16(&f, words);
    finish_and_compare(&f, want);
}
static void exception(const frame_t *want, unsigned function, unsigned code)
{
    frame_t f = begin(SLAVE, function | 0x80);
    add8(&f, code);
    finish_and_compare(&f, want);
}
static void response(const frame_t *want, const uint16_t *regs, size_t words)
{
    frame_t f = begin(SLAVE, READ);
    add_regs(&f, regs, words);
    finish_and_compare(&f, want);
}

static void fast_status(const frame_t *want)
{
    const easy_sync_fast_status_t s = {1, 0, 1062, easy_sync_journal_cookie(17, 3)};
    easy_sync_fast_status_t d;
    uint16_t r[125];
    CHECK(!easy_sync_fast_status_encode(&s, r, EASY_SYNC_FAST_STATUS_WORDS));
    response(want, r, EASY_SYNC_FAST_STATUS_WORDS);
    CHECK(!easy_sync_fast_status_decode(r, take_regs(want, 2, r), &d));
    CHECK(d.app_state == 1 && d.flags == 0 && d.newest_seq == 1062 && d.journal_cookie == 0xCE094CDD);
}

static void status(const frame_t *want)
{
    const easy_sync_status_t s = {EASY_SYNC_CAP_FAST_STATUS, 17, 3, 1, 1062, 1058, 1, 48, 0, 30186};
    easy_sync_status_t d;
    uint16_t r[125];
    CHECK(!easy_sync_status_encode(&s, r, EASY_SYNC_STATUS_WORDS));
    response(want, r, EASY_SYNC_STATUS_WORDS);
    CHECK(!easy_sync_status_decode(r, take_regs(want, 2, r), &d));
    CHECK(d.capabilities == 2 && d.device_id == 17 && d.journal_id == 3 && d.oldest_seq == 1 &&
          d.newest_seq == 1062 && d.acked_seq == 1058 && d.schema_id == 1 && d.record_bytes == 48 &&
          d.flags == 0 && d.free_records_estimate == 30186);
}

static void command(const frame_t *want, unsigned slave, uint32_t request, uint64_t start,
                    uint64_t ack, uint16_t max)
{
    const easy_sync_command_t c = {42, request, 17, 3, EASY_SYNC_CMD_HAS_ACK, start, ack, max};
    easy_sync_command_t d;
    uint16_t r[125];
    frame_t f = begin(slave, WRITE);
    CHECK(easy_sync_command_check(&c, RECORD_BYTES) == 0);
    CHECK(!easy_sync_command_encode(&c, r, EASY_SYNC_COMMAND_WORDS));
    add16(&f, EASY_SYNC_COMMAND_BASE);
    add16(&f, EASY_SYNC_COMMAND_WORDS);
    add_regs(&f, r, EASY_SYNC_COMMAND_WORDS);
    finish_and_compare(&f, want);
    CHECK(take_regs(want, 6, r) == EASY_SYNC_COMMAND_WORDS);
    CHECK(easy_sync_command_parse((uint16_t)(want->b[2] << 8 | want->b[3]),
                                  (uint16_t)(want->b[4] << 8 | want->b[5]), r, RECORD_BYTES, &d) == 0);
    CHECK(d.gateway_epoch == 42 && d.request_id == request && d.device_id == 17 && d.journal_id == 3 &&
          d.flags == EASY_SYNC_CMD_HAS_ACK && d.start_seq == start && d.ack_through == ack &&
          d.max_records == max);
}
static void command_echo(const frame_t *want)
{
    frame_t f = begin(SLAVE, WRITE);
    add16(&f, EASY_SYNC_COMMAND_BASE);
    add16(&f, EASY_SYNC_COMMAND_WORDS);
    finish_and_compare(&f, want);
}

static void result(const frame_t *want, easy_sync_result_t e)
{
    easy_sync_result_t d, h;
    uint8_t got[EASY_SYNC_PAYLOAD_MAX_BYTES];
    uint16_t r[125];
    size_t bytes = (size_t)e.record_count * RECORD_BYTES, words = EASY_SYNC_RESULT_HEADER_WORDS + bytes / 2;
    CHECK(!easy_sync_result_encode(&e, records, RECORD_BYTES, r, words));
    response(want, r, words);
    CHECK(take_regs(want, 2, r) == words);
    CHECK(!easy_sync_result_decode_header(r, words, &h));
    CHECK(!easy_sync_result_decode(r, words, RECORD_BYTES, &d, got, sizeof got));
    CHECK(d.gateway_epoch == e.gateway_epoch && d.request_id == e.request_id && d.device_id == e.device_id &&
          d.journal_id == e.journal_id && d.result_code == e.result_code && d.record_count == e.record_count &&
          d.first_seq == e.first_seq && d.acked_seq == e.acked_seq && !memcmp(got, records, bytes));
    CHECK(h.request_id == d.request_id && h.acked_seq == d.acked_seq && h.record_count == d.record_count);
}

static int run(const char *name, const frame_t *f)
{
#define IS(n) (!strcmp(name, n))
#define RESULT(id, code, count, first, acked) \
    result(f, (easy_sync_result_t){42, id, 17, 3, code, count, first, acked})
    if (IS("fast_status_req")) read_request(f, EASY_SYNC_FAST_STATUS_BASE, EASY_SYNC_FAST_STATUS_WORDS);
    else if (IS("fast_status_resp")) fast_status(f);
    else if (IS("status_req")) read_request(f, EASY_SYNC_STATUS_BASE, EASY_SYNC_STATUS_WORDS);
    else if (IS("status_resp")) status(f);
    else if (IS("command_fetch4_ack1058")) command(f, SLAVE, 7, 1059, 1058, 4);
    else if (IS("command_echo")) command_echo(f);
    else if (IS("result_full_req")) read_request(f, EASY_SYNC_RESULT_BASE, EASY_SYNC_RESULT_HEADER_WORDS + 96);
    else if (IS("result_hdr_req")) read_request(f, EASY_SYNC_RESULT_BASE, EASY_SYNC_RESULT_HEADER_WORDS);
    else if (IS("result_busy_hdr_resp")) RESULT(7, EASY_SYNC_RESULT_BUSY, 0, 0, 1058);
    else if (IS("result_ok_4rec_resp")) RESULT(7, EASY_SYNC_RESULT_OK, 4, 1059, 1058);
    else if (IS("command_ack_only_1062")) command(f, SLAVE, 8, 0, 1062, 0);
    else if (IS("result_ack_only_resp")) RESULT(8, EASY_SYNC_RESULT_OK, 0, 0, 1062);
    else if (IS("result_no_data_resp_hdr")) RESULT(9, EASY_SYNC_RESULT_NO_DATA, 0, 0, 1062);
    else if (IS("result_storage_error_next_1070_resp_hdr")) RESULT(10, EASY_SYNC_RESULT_STORAGE_ERROR, 0, 1070, 1062);
    else if (IS("result_idle_after_boot_resp_hdr"))
        result(f, (easy_sync_result_t){0, 0, 0, 0, EASY_SYNC_RESULT_IDLE, 0, 0, 0});
    else if (IS("exception_command_busy")) exception(f, WRITE, EASY_SYNC_EX_BUSY);
    else if (IS("exception_command_bad_value")) exception(f, WRITE, EASY_SYNC_EX_ILLEGAL_VALUE);
    else if (IS("exception_read_bad_address")) exception(f, READ, EASY_SYNC_EX_ILLEGAL_ADDRESS);
    /* Same registers; ignoring address 0 is the adapter's job. */
    else if (IS("command_broadcast_must_be_ignored")) command(f, 0, 7, 1059, 1058, 4);
    else return 0;
    return 1;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file != NULL);
    size_t size = fread(json, 1, sizeof json - 1, file);
    fclose(file);
    CHECK(size > 0 && size < sizeof json - 1);

    CHECK(easy_sync_crc32("123456789", 9) == strtoul(value_of(json, "\"crc32_check_123456789\""), NULL, 16));
    CHECK(easy_sync_crc32("", 0) == 0);
    CHECK(easy_sync_journal_cookie(17, 3) == strtoul(value_of(json, "\"journal_cookie\""), NULL, 16));

    const char *p = value_of(json, "\"pump_records_hex\"");
    for (size_t i = 0; i < 4; ++i) {
        CHECK(hex_bytes(p, records + i * RECORD_BYTES, RECORD_BYTES) == RECORD_BYTES);
        p = strchr(p, '"');
        CHECK(p != NULL);
        if (i < 3) { p = strchr(p + 1, '"'); CHECK(p != NULL); ++p; }
    }

    for (size_t i = 0; i <= sizeof records; ++i) CHECK(easy_sync_crc32(records, i) == crc_ref(records, i));

    unsigned tested = 0, skipped = 0;
    for (p = json; (p = strstr(p, "\"name\"")) != NULL;) {
        char name[64] = {0};
        const char *text = value_of(p, "\"name\"");
        size_t n = strcspn(text, "\"");
        CHECK(n < sizeof name);
        memcpy(name, text, n);
        frame_t f;
        f.n = hex_bytes(value_of(p, "\"hex\""), f.b, sizeof f.b);
        CHECK(f.n == strtoul(value_of(p, "\"len\""), NULL, 10) && f.n >= 4);
        CHECK(crc16(f.b, f.n - 2) == (f.b[f.n - 2] | f.b[f.n - 1] << 8));
        for (size_t i = 0; i <= f.n; ++i) CHECK(easy_sync_crc32(f.b + i, f.n - i) == crc_ref(f.b + i, f.n - i));
        if (!strncmp(name, "pump_", 5)) ++skipped;
        else if (run(name, &f)) ++tested;
        else { fprintf(stderr, "vector without a test: %s\n", name); return 1; }
        p = text + n;
    }
    CHECK(tested == 19 && skipped == 6);
    printf("vectors: %u Easy_Sync frames both ways, %u pump_ frames left to the profile\n", tested, skipped);
    return 0;
}
