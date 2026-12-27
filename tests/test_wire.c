#include "easy_sync/wire.h"
#include "check.h"
#include "crc_ref.h"
#include <string.h>

static uint16_t regs[130];

static void crc_and_limits(void)
{
    CHECK(easy_sync_max_records(0) == 0 && easy_sync_max_records(1) == 202);
    CHECK(easy_sync_max_records(48) == 4 && easy_sync_max_records(67) == 3);
    CHECK(easy_sync_max_records(101) == 2 && easy_sync_max_records(102) == 1);
    CHECK(easy_sync_max_records(202) == 1 && easy_sync_max_records(203) == 0);
    /* Both identifiers matter, and their order. */
    CHECK(easy_sync_journal_cookie(17, 3) != easy_sync_journal_cookie(3, 17));
}

/* Every length up to two of the largest slots, at every alignment. */
static void crc_table(void)
{
    static uint8_t b[512 + 4];
    uint32_t x = 2463534242u;
    for (unsigned round = 0; round < 40; ++round)
        for (size_t n = 0; n <= 512; ++n) {
            uint8_t *p = b + round % 4u;
            for (size_t i = 0; i < n; ++i) {
                x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                p[i] = round < 4 ? 0xFF : round < 8 ? 0 : (uint8_t)(x >> 11);
            }
            CHECK(easy_sync_crc32(p, n) == crc_ref(p, n));
        }
    for (unsigned v = 0; v < 256; ++v) { b[0] = (uint8_t)v; CHECK(easy_sync_crc32(b, 1) == crc_ref(b, 1)); }
}

static void status(void)
{
    /* Every byte differs, so a swapped or shifted field shows. */
    const easy_sync_status_t s = {EASY_SYNC_CAP_FAST_STATUS, 0x0102030405060708u, 0x1112131415161718u,
        0x2122232425262728u, 0x3132333435363738u, UINT64_MAX, 0x4142, 202, 0x000F, 0x51525354u};
    easy_sync_status_t d, untouched;
    CHECK(!easy_sync_status_encode(&s, regs, 29));
    CHECK(regs[0] == 0x4553 && regs[1] == 4 && regs[2] == 2 && regs[3] == 0x0102 && regs[6] == 0x0708);
    CHECK(regs[7] == 0x1112 && regs[11] == 0x2122 && regs[15] == 0x3132 && regs[19] == 0xFFFF);
    CHECK(regs[23] == 0x4142 && regs[24] == 202 && regs[25] == 15 && regs[26] == 0x5152 && regs[27] == 0x5354 && regs[28] == 0);
    CHECK(!easy_sync_status_decode(regs, 29, &d));
    CHECK(d.device_id == s.device_id && d.journal_id == s.journal_id && d.oldest_seq == s.oldest_seq &&
          d.newest_seq == s.newest_seq && d.acked_seq == s.acked_seq && d.schema_id == s.schema_id &&
          d.record_bytes == 202 && d.flags == 15 && d.free_records_estimate == s.free_records_estimate);

    memset(&d, 0xA5, sizeof d);
    untouched = d;
    CHECK(easy_sync_status_decode(regs, 28, &d) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_status_decode(regs, 30, &d) == EASY_SYNC_ERR_SIZE);
    regs[0] ^= 1; CHECK(easy_sync_status_decode(regs, 29, &d) == EASY_SYNC_ERR_MAGIC); regs[0] ^= 1;
    regs[1] = 3; CHECK(easy_sync_status_decode(regs, 29, &d) == EASY_SYNC_ERR_VERSION); regs[1] = 4;
    regs[24] = 0; CHECK(easy_sync_status_decode(regs, 29, &d) == EASY_SYNC_ERR_VALUE);
    regs[24] = 203; CHECK(easy_sync_status_decode(regs, 29, &d) == EASY_SYNC_ERR_VALUE);
    CHECK(!memcmp(&d, &untouched, sizeof d));
    /* Receivers tolerate bits that a later minor revision may define. */
    regs[24] = 1; regs[25] = 0xFFFF; regs[28] = 1;
    CHECK(!easy_sync_status_decode(regs, 29, &d) && d.flags == 0xFFFF);

    easy_sync_status_t bad = s;
    memset(regs, 0x5A, sizeof regs);
    CHECK(easy_sync_status_encode(&s, regs, 28) == EASY_SYNC_ERR_SIZE);
    bad.flags = 0x10; CHECK(easy_sync_status_encode(&bad, regs, 29) == EASY_SYNC_ERR_VALUE); bad = s;
    bad.capabilities = 3; CHECK(easy_sync_status_encode(&bad, regs, 29) == EASY_SYNC_ERR_VALUE); bad = s;
    bad.capabilities = 0; CHECK(easy_sync_status_encode(&bad, regs, 29) == EASY_SYNC_ERR_VALUE); bad = s;
    bad.record_bytes = 0; CHECK(easy_sync_status_encode(&bad, regs, 29) == EASY_SYNC_ERR_VALUE);
    bad.record_bytes = 203; CHECK(easy_sync_status_encode(&bad, regs, 29) == EASY_SYNC_ERR_VALUE);
    for (size_t i = 0; i < 130; ++i) CHECK(regs[i] == 0x5A5A);
    CHECK(easy_sync_status_encode(NULL, regs, 29) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_status_encode(&s, NULL, 29) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_status_decode(NULL, 29, &d) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_status_decode(regs, 29, NULL) == EASY_SYNC_ERR_ARG);
}

static void fast_status(void)
{
    easy_sync_fast_status_t s = {0x0102, 0x000F, 0x1112131415161718u, 0x21222324u}, d;
    CHECK(!easy_sync_fast_status_encode(&s, regs, 8));
    CHECK(regs[0] == 0x0102 && regs[1] == 15 && regs[2] == 0x1112 && regs[5] == 0x1718 && regs[6] == 0x2122 && regs[7] == 0x2324);
    CHECK(!easy_sync_fast_status_decode(regs, 8, &d) && d.newest_seq == s.newest_seq && d.journal_cookie == s.journal_cookie);
    CHECK(easy_sync_fast_status_decode(regs, 7, &d) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_fast_status_decode(regs, 9, &d) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_fast_status_encode(&s, regs, 7) == EASY_SYNC_ERR_SIZE);
    s.flags = 0x8000; CHECK(easy_sync_fast_status_encode(&s, regs, 8) == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_fast_status_encode(NULL, regs, 8) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_fast_status_decode(regs, 8, NULL) == EASY_SYNC_ERR_ARG);
}

static int check(uint16_t flags, uint64_t start, uint64_t ack, uint16_t max, uint16_t record_bytes)
{
    const easy_sync_command_t c = {42, 7, 17, 3, flags, start, ack, max};
    easy_sync_command_t d;
    int direct = easy_sync_command_check(&c, record_bytes);
    CHECK(!easy_sync_command_encode(&c, regs, 24));
    memset(&d, 0xA5, sizeof d);
    CHECK(easy_sync_command_parse(0x5100, 24, regs, record_bytes, &d) == direct);
    if (direct) CHECK(d.request_id == 0xA5A5A5A5u);        /* untouched when refused */
    else CHECK(d.start_seq == start && d.ack_through == ack && d.max_records == max && d.flags == flags);
    return direct;
}

static void command(void)
{
    enum { BAD = EASY_SYNC_EX_ILLEGAL_VALUE };
    const uint16_t ack_flag = EASY_SYNC_CMD_HAS_ACK;
    /* FETCH */
    CHECK(check(0, 1, 0, 1, 48) == 0 && check(0, 1, 0, 4, 48) == 0);
    CHECK(check(0, 1, 0, 5, 48) == BAD);                    /* over floor(202/48) */
    CHECK(check(0, 0, 0, 4, 48) == BAD);
    CHECK(check(0, 5, 4, 4, 48) == BAD);                    /* ack_through without HAS_ACK */
    CHECK(check(0, 0, 0, 0, 48) == BAD && check(0, 1, 0, 0, 48) == BAD);
    /* FETCH + ACK */
    CHECK(check(ack_flag, 5, 4, 4, 48) == 0 && check(ack_flag, 1, 0, 1, 48) == 0);
    CHECK(check(ack_flag, 9, 4, 4, 48) == 0);               /* start need not be ack + 1 */
    CHECK(check(ack_flag, 4, 4, 4, 48) == BAD && check(ack_flag, 3, 4, 4, 48) == BAD);
    CHECK(check(ack_flag, 0, 0, 4, 48) == BAD);
    /* ACK-only */
    CHECK(check(ack_flag, 0, 1062, 0, 48) == 0 && check(ack_flag, 0, UINT64_MAX, 0, 48) == 0);
    CHECK(check(ack_flag, 1063, 1062, 0, 48) == BAD);
    /* Unknown bits, alone and together with HAS_ACK. */
    for (unsigned bit = 1; bit < 16; ++bit) {
        CHECK(check((uint16_t)(1u << bit), 1, 0, 1, 48) == BAD);
        CHECK(check((uint16_t)(1u << bit | 1u), 5, 4, 1, 48) == BAD);
    }
    /* seq near the end of the range: no wrap-around in the comparisons. */
    CHECK(check(0, UINT64_MAX, 0, 4, 48) == 0);
    CHECK(check(ack_flag, UINT64_MAX, UINT64_MAX - 1, 4, 48) == 0);
    CHECK(check(ack_flag, UINT64_MAX, UINT64_MAX, 4, 48) == BAD);
    CHECK(check(ack_flag, UINT64_MAX - 1, UINT64_MAX, 4, 48) == BAD);
    /* max_records for every record size, and sizes that are not legal. */
    for (unsigned size = 1; size <= 202; ++size) {
        uint16_t limit = (uint16_t)(202 / size);
        CHECK(check(0, 1, 0, limit, (uint16_t)size) == 0);
        CHECK(check(0, 1, 0, (uint16_t)(limit + 1), (uint16_t)size) == BAD);
        CHECK(check(0, 1, 0, 0xFFFF, (uint16_t)size) == BAD);
    }
    CHECK(check(0, 1, 0, 1, 0) == BAD && check(0, 1, 0, 1, 203) == BAD);

    easy_sync_command_t c = {0, 7, 17, 3, 0, 1, 0, 1}, d;
    CHECK(easy_sync_command_check(&c, 48) == BAD);          /* epoch 0 */
    c.gateway_epoch = 1; c.request_id = 0;
    CHECK(easy_sync_command_check(&c, 48) == 0);
    /* Identity is judged by the worker (WRONG_TARGET), not here. */
    c.device_id = c.journal_id = 0;
    CHECK(easy_sync_command_check(&c, 48) == 0 && easy_sync_command_check(NULL, 48) == BAD);

    /* Address before length, length before content (section 4.4). */
    CHECK(!easy_sync_command_encode(&c, regs, 24));
    CHECK(easy_sync_command_parse(0x5100, 24, regs, 48, &d) == 0);
    CHECK(easy_sync_command_parse(0x5101, 23, regs, 48, &d) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
    CHECK(easy_sync_command_parse(0x5000, 24, regs, 48, &d) == EASY_SYNC_EX_ILLEGAL_ADDRESS);
    CHECK(easy_sync_command_parse(0x5100, 23, regs, 48, &d) == BAD);
    CHECK(easy_sync_command_parse(0x5100, 25, regs, 48, &d) == BAD);
    CHECK(easy_sync_command_parse(0x5100, 0, regs, 48, &d) == BAD);
    CHECK(easy_sync_command_parse(0x5100, 24, NULL, 48, &d) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_command_parse(0x5100, 24, regs, 48, NULL) == EASY_SYNC_ERR_ARG);
    CHECK(easy_sync_command_encode(&c, regs, 23) == EASY_SYNC_ERR_SIZE);
}

/* count records of size bytes in exactly the needed buffers. */
static void result_size(uint16_t count, uint16_t size)
{
    uint8_t in[202], out[203];
    size_t bytes = (size_t)count * size, words = 24 + (bytes + 1) / 2;
    const easy_sync_result_t r = {42, 7, 17, 3, EASY_SYNC_RESULT_OK, count, UINT64_MAX - 1, 0x0102030405060708u};
    easy_sync_result_t d;
    for (size_t i = 0; i < sizeof in; ++i) in[i] = (uint8_t)(i * 7 + 1);
    memset(regs, 0x5A, sizeof regs);
    CHECK(!easy_sync_result_encode(&r, in, size, regs, words) && regs[words] == 0x5A5A);
    CHECK(regs[24] >> 8 == in[0]);                          /* even byte is the high byte */
    if (bytes & 1) CHECK((regs[words - 1] & 0xFF) == 0);    /* padding */
    memset(out, 0x5A, sizeof out);
    CHECK(!easy_sync_result_decode(regs, words, size, &d, out, bytes));
    CHECK(!memcmp(in, out, bytes) && out[bytes] == 0x5A);
    CHECK(d.first_seq == UINT64_MAX - 1 && d.acked_seq == r.acked_seq && d.record_count == count);
    /* One byte or one register short: refused, nothing written. */
    memset(out, 0x5A, sizeof out);
    memset(&d, 0xA5, sizeof d);
    CHECK(easy_sync_result_decode(regs, words, size, &d, out, bytes - 1) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_result_decode(regs, words - 1, size, &d, out, sizeof out) == EASY_SYNC_ERR_SIZE);
    CHECK(out[0] == 0x5A && d.request_id == 0xA5A5A5A5u);
    CHECK(easy_sync_result_encode(&r, in, size, regs, words - 1) == EASY_SYNC_ERR_SIZE);
}

static void result(void)
{
    uint8_t out[202];
    easy_sync_result_t d, r = {42, 7, 17, 3, EASY_SYNC_RESULT_OK, 1, 1, 0};
    for (unsigned size = 1; size <= 202; ++size)
        for (unsigned count = 1; count <= 202 / size; ++count) result_size((uint16_t)count, (uint16_t)size);

    /* 125 registers: a full payload, and a short one padded with zeros. */
    memset(out, 0xFF, sizeof out);
    CHECK(!easy_sync_result_encode(&r, out, 202, regs, 125) && regs[124] == 0xFFFF);
    memset(regs, 0x5A, sizeof regs);
    CHECK(!easy_sync_result_encode(&r, out, 3, regs, 125));
    CHECK(regs[24] == 0xFFFF && regs[25] == 0xFF00 && regs[125] == 0x5A5A);
    for (size_t i = 26; i < 125; ++i) CHECK(regs[i] == 0);
    CHECK(!easy_sync_result_decode(regs, 125, 3, &d, out, 3));
    CHECK(easy_sync_result_encode(&r, out, 3, regs, 126) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_result_decode(regs, 126, 3, &d, out, 3) == EASY_SYNC_ERR_SIZE);

    /* More records than 202 bytes, illegal record sizes. */
    r.record_count = 5;
    CHECK(easy_sync_result_encode(&r, out, 48, regs, 125) == EASY_SYNC_ERR_VALUE);
    r.record_count = 1;
    CHECK(easy_sync_result_encode(&r, out, 203, regs, 125) == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_result_encode(&r, out, 0, regs, 125) == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_result_encode(&r, NULL, 48, regs, 125) == EASY_SYNC_ERR_ARG);
    CHECK(!easy_sync_result_encode(&r, out, 48, regs, 125));
    regs[15] = 0xFFFF;                                      /* record_count */
    CHECK(easy_sync_result_decode(regs, 125, 48, &d, out, sizeof out) == EASY_SYNC_ERR_VALUE);
    CHECK(!easy_sync_result_decode_header(regs, 125, &d) && d.record_count == 0xFFFF);
    CHECK(easy_sync_result_decode(regs, 125, 0, &d, out, sizeof out) == EASY_SYNC_ERR_VALUE);
    CHECK(easy_sync_result_decode(regs, 125, 48, &d, NULL, 0) == EASY_SYNC_ERR_ARG);

    /* Header only. */
    r.record_count = 0; r.result_code = EASY_SYNC_RESULT_GAP;
    CHECK(!easy_sync_result_encode(&r, NULL, 48, regs, 24));
    CHECK(!easy_sync_result_decode(regs, 24, 48, &d, NULL, 0) && d.result_code == EASY_SYNC_RESULT_GAP);
    CHECK(easy_sync_result_encode(&r, NULL, 48, regs, 23) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_result_decode_header(regs, 23, &d) == EASY_SYNC_ERR_SIZE);
    CHECK(easy_sync_result_decode_header(NULL, 24, &d) == EASY_SYNC_ERR_ARG);
}

int main(void)
{
    crc_and_limits();
    crc_table();
    status();
    fast_status();
    command();
    result();
    puts("wire: limits, 4.3/4.4 command rules, every payload size, short buffers");
    return 0;
}
