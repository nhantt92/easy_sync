/* The flash model itself: a test is worth no more than its chip. */
#include "nor_sim.h"
#include "check.h"
#include <stdio.h>
#include <string.h>

unsigned fx_calls, fx_writes;
void (*fx_on_write)(void);

#define S 256u                     /* sector bytes; meta 1..2, log 4..7 */
static uint8_t buf[S], ff[S], zero[S];

static int rd(uint32_t a, uint32_t n) { return nor_flash.read(&nor, a, buf, n); }
static int pg(uint32_t a, const uint8_t *p, uint32_t n) { return nor_flash.program(&nor, a, p, n); }
static int er(uint32_t a) { return nor_flash.erase(&nor, a); }
static void fresh(void) { nor_new(S, 9, 1, 2, 4, 4); nor_seed(7); }

#define REFUSED(op) do { nor_catch = 1; if (!setjmp(nor_caught)) { (void)(op); fprintf(stderr, "allowed: %s\n", #op); CHECK(0); } nor_catch = 0; } while (0)

static void test_basic(void)
{
    static const uint8_t a = 0xF0, b = 0x30, c = 0x31;
    fresh();
    CHECK(!rd(4 * S, S) && !memcmp(buf, ff, S));
    CHECK(!pg(4 * S + 5, &a, 1) && !rd(4 * S + 5, 1) && buf[0] == 0xF0);
    CHECK(!pg(4 * S + 5, &b, 1) && !rd(4 * S + 5, 1) && buf[0] == 0x30);
    REFUSED(pg(4 * S + 5, &c, 1));                 /* 0 to 1 */
    CHECK(!er(4 * S) && !rd(4 * S, S) && !memcmp(buf, ff, S));
    CHECK(nor.erases == 1 && nor.programs == 2 && nor_sector_erases(4) == 1);
}
static void test_rules(void)
{
    fresh();
    REFUSED(pg(0, zero, 1));                       /* outside of meta and log */
    REFUSED(pg(3 * S, zero, 1));
    REFUSED(pg(8 * S, zero, 1));
    REFUSED(pg(4 * S + 250, zero, 10));            /* page crossing */
    REFUSED(er(3 * S));
    REFUSED(er(4 * S + 64));
    REFUSED(rd(0, 1));
    nor_make_unstable(4 * S, 1);
    REFUSED(pg(4 * S, ff, 60));                    /* a 1 on an unstable bit */
    CHECK(!pg(4 * S, zero, 1) && !nor_unstable(4 * S, 1));
    nor.read_only = 1;
    REFUSED(pg(4 * S, zero, 1));
    REFUSED(er(4 * S));
}
static void put_record(uint32_t a, uint64_t seq)
{
    uint8_t b[80] = {1, 0, 0, 0, 0, 0, 0, 0, 2};
    uint32_t crc, i;
    for (i = 0; i < 8; ++i) b[16 + i] = (uint8_t)(seq >> 8 * i);
    crc = easy_sync_crc32(b, 72);
    for (i = 0; i < 4; ++i) { b[72 + i] = (uint8_t)(crc >> 8 * i); b[76 + i] = (uint8_t)(0xA5C35A3Cu >> 8 * i); }
    memcpy(nor_raw(a), b + 16, 64);
}
static void put_meta(uint32_t a, uint32_t generation, uint64_t acked)
{
    uint8_t *b = nor_raw(a);
    uint32_t crc, i;
    memset(b, 0, 64);
    b[0] = (uint8_t)generation; b[7] = 2; b[8] = 1; b[16] = 2; b[24] = (uint8_t)acked;
    crc = easy_sync_crc32(b, 56);
    for (i = 0; i < 4; ++i) { b[56 + i] = (uint8_t)(crc >> 8 * i); b[60 + i] = (uint8_t)(0xA5C35A3Cu >> 8 * i); }
}
static void test_records(void)
{
    fresh();
    put_record(4 * S + 64, 5);
    put_record(4 * S + 128, 6);
    put_record(5 * S + 64, 7);
    put_meta(1 * S + 64, 3, 5);
    CHECK(nor_acked() == 5 && nor_find(1, 2, 6) == 4 * S + 128 && !nor_find(1, 3, 6) && !nor_find(1, 2, 8));
    REFUSED(er(4 * S));                            /* 6 is not ACKed */
    REFUSED(pg(4 * S, zero, 64));
    put_meta(2 * S + 64, 4, 7);
    CHECK(nor_acked() == 7);
    REFUSED(er(5 * S));                            /* 7 is the newest */
    CHECK(!pg(4 * S, zero, 64) && !er(4 * S));
    nor.may_destroy = 1;
    CHECK(!er(5 * S));
}
/* Each kind of torn write leaves what it promises. */
static void test_torn(void)
{
    static uint8_t image[2 * 9 * S];
    static int k, p, op, old, now, soft, i;
    static uint8_t first[S];
    for (op = 0; op < 2; ++op)
        for (k = 0; k < NOR_TORN_KINDS; ++k) {
            fresh();
            if (op) CHECK(!pg(4 * S, zero, S));
            nor.torn = (nor_torn_t)k;
            power_arm(0, CUT_TORN);
            if (!setjmp(power_env)) { (void)(op ? er(4 * S) : pg(4 * S, zero, S)); CHECK(0); }
            CHECK(power_cut_was_write);
            old = now = 0;
            for (i = 0; i < (int)S * 8; ++i)
                if ((*nor_raw(4 * S + (uint32_t)i / 8u) >> i % 8 & 1) == !op) ++old; else ++now;
            soft = (int)nor_unstable(4 * S, S);
            if (k == NOR_SUBSET) CHECK(!soft && old > 500 && now > 500);
            if (k == NOR_MIXED) CHECK(soft > 300 && soft < 1500 && old > 300 && now > 300);
            if (k == NOR_LOOKS_OLD) CHECK(soft == (int)S * 8 && !now);
            if (k == NOR_LOOKS_DONE) CHECK(soft == (int)S * 8 && !old);
            CHECK(nor_image_size() == sizeof image);
            nor_save(image);
            for (p = 0; p < NOR_POLICIES; ++p) {
                unsigned n, changes = 0;
                nor_load(image);
                nor.policy = (nor_policy_t)p;
                nor.flip_after = 16;
                CHECK(!rd(4 * S, S));
                memcpy(first, buf, S);
                for (n = 1; n < 40; ++n) {
                    CHECK(!rd(4 * S, S));
                    if (memcmp(first, buf, S)) ++changes;
                    if (p == NOR_FLIPS_LATER) CHECK(!memcmp(first, buf, S) == (n < 16 || !soft));
                }
                if (!soft || p == NOR_ZERO || p == NOR_ONE) CHECK(!changes);
                if (soft && p == NOR_RANDOM) CHECK(changes == 39);
                if (soft && p == NOR_ALTERNATE) CHECK(changes == 20);
            }
            nor_load(image);
            nor.resettles = 0;
            CHECK(!pg(4 * S, zero, S) && (int)nor_unstable(4 * S, S) == soft);
            nor.resettles = 1;
            CHECK(!pg(4 * S, zero, S) && !nor_unstable(4 * S, S));
            CHECK(!er(4 * S) && !nor_unstable(4 * S, S) && !rd(4 * S, S) && !memcmp(buf, ff, S));
        }
}
static nor_fault_t wanted;
static nor_fault_t all_fail(nor_op_t op, uint32_t addr) { (void)op; (void)addr; return wanted; }
static void test_faults(void)
{
    fresh();
    nor.fault = all_fail;
    wanted = NOR_ERROR;
    CHECK(rd(4 * S, 64) && pg(4 * S, zero, 1) && er(4 * S));
    wanted = NOR_SILENT;
    CHECK(!rd(4 * S, 64) && memcmp(buf, ff, 64) && !pg(4 * S, zero, 1) && *nor_raw(4 * S) == 0xFF);
    *nor_raw(4 * S) = 0;
    CHECK(!er(4 * S) && *nor_raw(4 * S) == 0);
}
int main(void)
{
    memset(ff, 0xFF, sizeof ff);
    test_basic();
    test_rules();
    test_records();
    test_torn();
    test_faults();
    puts("nor sim: ok (5 groups)");
    return 0;
}
