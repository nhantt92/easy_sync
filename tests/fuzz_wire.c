/* Random input for every decoder. Buffers are allocated at their exact size,
 * so ASan sees a single register or byte too many.
 * Usage: fuzz_wire [iterations] [seed] */
#include "easy_sync/wire.h"
#include "check.h"
#include <string.h>

static uint64_t state;

static uint64_t next(void)                       /* xorshift64* */
{
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Du;
}
static unsigned below(unsigned n) { return (unsigned)((next() >> 32) % n); }

int main(int argc, char **argv)
{
    unsigned long iterations = argc > 1 ? strtoul(argv[1], NULL, 0) : 2000000ul;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 1u;
    unsigned long accepted[4] = {0};
    state = seed ? seed : 1u;
    printf("fuzz: %lu inputs, seed %llu\n", iterations, (unsigned long long)seed);
    fflush(stdout);
    for (unsigned long i = 0; i < iterations; ++i) {
        static const uint16_t natural[] = {29, 8, 24, 125};
        unsigned kind = below(4);
        size_t words = below(2) ? natural[kind] : below(131), capacity = below(204);
        uint16_t record_bytes = (uint16_t)(below(8) ? below(204) : (unsigned)next() & 0xFFFFu);
        uint16_t *in = malloc(words * 2 + !words), *back = malloc(130 * sizeof *back);
        uint8_t *records = malloc(capacity + !capacity);
        CHECK(in && back && records);
        for (size_t w = 0; w < words; ++w) in[w] = (uint16_t)(below(3) ? next() >> 48 : below(4));
        /* Half of the inputs get plausible key fields to reach deeper code. */
        if (below(2)) {
            if (kind == 0 && words > 24) { in[0] = 0x4553; in[1] = 4; in[24] = (uint16_t)below(210); }
            if (kind == 2 && words > 23) { in[14] = (uint16_t)below(3); in[23] = (uint16_t)below(6); }
            if (kind == 3 && words > 15) in[15] = (uint16_t)below(8);
        }
        if (kind == 0) {
            easy_sync_status_t s;
            if (!easy_sync_status_decode(in, words, &s)) {
                ++accepted[0];
                CHECK(words == 29 && s.record_bytes >= 1 && s.record_bytes <= 202);
                s.capabilities = EASY_SYNC_CAP_FAST_STATUS;
                s.flags &= 0xF;
                in[2] = s.capabilities; in[25] = s.flags; in[28] = 0;
                CHECK(!easy_sync_status_encode(&s, back, 29) && !memcmp(in, back, 58));
            }
        } else if (kind == 1) {
            easy_sync_fast_status_t s;
            if (!easy_sync_fast_status_decode(in, words, &s)) {
                ++accepted[1];
                s.flags &= 0xF;
                in[1] = s.flags;
                CHECK(words == 8 && !easy_sync_fast_status_encode(&s, back, 8) && !memcmp(in, back, 16));
            }
        } else if (kind == 2) {
            easy_sync_command_t c;
            uint16_t address = below(8) ? 0x5100 : (uint16_t)next();
            int e = easy_sync_command_parse(address, (uint16_t)words, in, record_bytes, &c);
            CHECK(e == 0 || e == EASY_SYNC_EX_ILLEGAL_ADDRESS || e == EASY_SYNC_EX_ILLEGAL_VALUE);
            CHECK((e == EASY_SYNC_EX_ILLEGAL_ADDRESS) == (address != 0x5100));
            if (!e) {
                ++accepted[2];
                CHECK(words == 24 && c.gateway_epoch && c.flags <= 1);
                CHECK((size_t)c.max_records * record_bytes <= 202 || !c.max_records);
                CHECK(c.max_records ? c.start_seq > c.ack_through : c.flags == 1 && !c.start_seq);
                CHECK(!easy_sync_command_encode(&c, back, 24) && !memcmp(in, back, 48));
            }
        } else {
            easy_sync_result_t r;
            int e = easy_sync_result_decode(in, words, record_bytes, &r, records, capacity);
            CHECK(e <= 0);
            if (!e) {
                size_t bytes = (size_t)r.record_count * record_bytes, used = 24 + (bytes + 1) / 2;
                if (r.record_count) ++accepted[3];
                CHECK(!r.record_count || (bytes <= 202 && bytes <= capacity));
                if (r.record_count) {
                    if (bytes & 1) in[used - 1] &= 0xFF00;
                    CHECK(used <= words && !easy_sync_result_encode(&r, records, record_bytes, back, used));
                    CHECK(!memcmp(in, back, used * 2));
                }
            }
        }
        free(in); free(back); free(records);
    }
    printf("fuzz: accepted status %lu, fast %lu, command %lu, result with records %lu\n",
           accepted[0], accepted[1], accepted[2], accepted[3]);
    /* A run that never gets past the first check proves nothing. */
    for (unsigned k = 0; iterations >= 100000ul && k < 4; ++k) CHECK(accepted[k] > 100);
    return 0;
}
