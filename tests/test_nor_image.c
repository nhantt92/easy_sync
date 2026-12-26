/* A flash image of format version 1 with records of 48 bytes, written by the first
 * version of the ring: vectors/nor_ring_v1_record48.hex. It must stay readable. When this test
 * fails, the format has changed: devices in the field would lose their journal.
 *   test_nor_image <file>     checks it
 *   test_nor_image write      prints a new one; only for a new format version */
#include "nor_store.h"
#include "check.h"
#include <stdlib.h>
#include <string.h>

#define OK    EASY_SYNC_STORE_OK
#define FLOOR 100u
#define LAST  118u
#define ACKED 112u
#define FIRST 109u                 /* older ones were erased when the ring went round */
#define DAMAGED 114u
#define store easy_sync_nor_ring_store

static void make(uint8_t *p, uint64_t seq)
{
    unsigned i;
    for (i = 0; i < 48; ++i) p[i] = (uint8_t)(seq * 5u + i * 11u);
}
static uint32_t bad_erase;
static nor_fault_t stuck(nor_op_t op, uint32_t addr)
{
    return op == NOR_ERASE && addr / nor.sector_bytes == bad_erase ? NOR_ERROR : NOR_FINE;
}
static int bodies;
static nor_fault_t no_body(nor_op_t op, uint32_t addr)
{
    if (op == NOR_PROGRAM && addr / nor.sector_bytes >= nor.log_first && addr % 64u == 0 && addr % nor.sector_bytes && bodies) { --bodies; return NOR_SILENT; }
    return stuck(op, addr);
}
/* Goes round once, with a floor, a slot given up and a sector that cannot be erased. */
static void build(void)
{
    uint8_t r[48];
    uint64_t seq, n;
    unsigned i;
    ring_new(256, 4, 6);
    ring_create(NOR_JOURNAL, FLOOR);
    bad_erase = nor.log_first + 1u;
    nor.fault = no_body;
    for (n = FLOOR + 1u; n <= LAST; ++n) {
        make(r, n);
        if (n == 116) { bodies = 1; CHECK(store.append(&ring, r, &seq) == EASY_SYNC_STORE_IO); }
        for (i = 0; store.append(&ring, r, &seq) != OK; ++i) CHECK(i < 8);
        CHECK(seq == n);
        if (n <= ACKED) CHECK(store.persist_ack(&ring, n) == OK);
        (void)store.maintain(&ring);
    }
    for (i = 0; i < 8; ++i) (void)store.maintain(&ring);       /* until the sector is given up */
    nor.fault = NULL;
}
static void write_image(void)
{
    uint32_t a, i, end = nor.sector_bytes * nor.sectors;
    for (a = 0; a < end; a += 32) {
        for (i = 0; i < 32 && *nor_raw(a + i) == 0xFF; ++i) {}
        if (i == 32) continue;                     /* blank */
        printf("%04lX:", (unsigned long)a);
        for (i = 0; i < 32; ++i) printf(" %02X", *nor_raw(a + i));
        putchar('\n');
    }
}
static void read_image(const char *name)
{
    char line[256], *p, *end;
    unsigned long a, v;
    unsigned i, lines = 0;
    FILE *f = fopen(name, "r");
    CHECK(f);
    ring_new(256, 4, 6);                           /* blank */
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        a = strtoul(line, &end, 16);
        CHECK(*end == ':' && a % 32 == 0 && a + 32 <= nor.sector_bytes * nor.sectors);
        for (i = 0, p = end + 1; i < 32; ++i, p = end) {
            v = strtoul(p, &end, 16);
            CHECK(end != p && v <= 0xFF);
            *nor_raw((uint32_t)a + i) = (uint8_t)v;
        }
        ++lines;
    }
    fclose(f);
    CHECK(lines > 40);
    ring_init();
}
static void check(void)
{
    uint8_t want[48], got[48];
    uint64_t seq, next, seen = 0;
    easy_sync_nor_export_t e;
    easy_sync_nor_export_record_t r;
    int c;
    /* From outside, without knowing whose it is. */
    nor.read_only = 1;
    e.read = nor_flash.read;
    e.ctx = &nor;
    e.sector_bytes = nor.sector_bytes;
    e.meta_first = nor.meta_first;
    e.meta_sectors = nor.meta_sectors;
    e.log_first = nor.log_first;
    e.log_sectors = nor.log_sectors;
    CHECK(easy_sync_nor_export_begin(&e) == OK);
    while ((c = easy_sync_nor_export_next(&e, &r)) != EASY_SYNC_STORE_NONE) {
        CHECK(c == OK && r.device_id == NOR_DEVICE && r.journal_id == NOR_JOURNAL && r.seq > FLOOR && r.seq <= LAST);
        make(want, r.seq);
        CHECK(!memcmp(r.record, want, 48));
        seen |= (uint64_t)1 << (r.seq - FLOOR);
    }
    nor.read_only = 0;
    for (seq = FIRST; seq <= LAST; ++seq) CHECK(seen >> (seq - FLOOR) & 1u);
    /* Opened: every byte of every record, the ACK, the list of bad sectors. */
    CHECK(ring_open(LAST) == EASY_SYNC_NOR_OPEN_OK && ring_info().journal_id == NOR_JOURNAL);
    CHECK(ring_status().newest_seq == LAST && ring_status().acked_seq == ACKED && ring_status().oldest_seq == FIRST);
    CHECK(ring_status().record_bytes == 48 && ring_stats().bad_sectors == 1);
    for (seq = FIRST; seq <= LAST; ++seq) {
        make(want, seq);
        CHECK(store.read(&ring, seq, got) == OK && !memcmp(got, want, 48));
    }
    CHECK(store.read(&ring, FIRST - 1u, got) == EASY_SYNC_STORE_GONE);
    /* And it goes on. */
    make(want, LAST + 1u);
    CHECK(store.persist_ack(&ring, LAST) == OK && store.append(&ring, want, &next) == OK && next == LAST + 1u);
    CHECK(store.read(&ring, next, got) == OK && !memcmp(got, want, 48));
}
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "write")) { build(); write_image(); return 0; }
    read_image(argv[1]);
    check();
    /* One changed byte in a record must be noticed. */
    read_image(argv[1]);
    nor_raw(nor_find(NOR_DEVICE, NOR_JOURNAL, DAMAGED))[20] ^= 1u;
    {
        uint8_t got[48];
        CHECK(ring_open(LAST) == EASY_SYNC_NOR_OPEN_OK && store.read(&ring, DAMAGED, got) == EASY_SYNC_STORE_BAD);
    }
    puts("nor image: ok");
    return 0;
}
