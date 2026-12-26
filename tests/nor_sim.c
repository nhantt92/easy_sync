#include "nor_sim.h"
#include "check.h"
#include <string.h>

#define COMMIT 0xA5C35A3Cu

nor_chip_t nor;
jmp_buf nor_caught;
int nor_catch;
static uint8_t *value, *loose;     /* loose: 1 bits are unstable */
static uint8_t *block_reads;
static uint32_t *erased, chip_bytes, rng = 1;
static uint32_t new_block;         /* its body was programmed since power up */

#define RULE(x) do { if (!(x)) { if (nor_catch) longjmp(nor_caught, 1); fprintf(stderr, "flash rule\n"); CHECK(x); } } while (0)

/* ---- power --------------------------------------------------------------- */
jmp_buf power_env;
int power_cut_was_write, power_locked, power_in_callback;
static long cut_at = -1, points;
static cut_mode_t cut_mode;

void power_arm(long point, cut_mode_t mode) { cut_at = point; cut_mode = mode; points = 0; }
void power_disarm(void) { cut_at = -1; points = 0; }
long power_points(void) { return points; }
static void die(int was_write)
{
    power_cut_was_write = was_write;
    power_disarm();
    power_locked = power_in_callback = 0;
    nor_power_up();
    longjmp(power_env, 1);
}
void power_point(void) { if (points++ == cut_at) die(0); }

/* ---- medium -------------------------------------------------------------- */
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}
void nor_seed(uint32_t seed) { rng = seed * 2654435761u + 1u; if (!rng) rng = 1; }
static void note(int op, uint32_t addr, uint32_t bytes, int cut);
void nor_power_up(void) { note(NOR_READ, 0, 0, 0); new_block = 1; memset(block_reads, 0, chip_bytes / 64u); }
uint8_t *nor_raw(uint32_t addr) { CHECK(addr < chip_bytes); return value + addr; }
unsigned nor_sector_erases(uint16_t sector) { return erased[sector]; }

void nor_new(uint32_t sector_bytes, uint16_t sectors, uint16_t meta_first, uint16_t meta_sectors,
             uint16_t log_first, uint16_t log_sectors)
{
    free(value); free(loose); free(block_reads); free(erased);
    memset(&nor, 0, sizeof nor);
    nor.sector_bytes = sector_bytes;
    nor.sectors = sectors;
    nor.slot_bytes = 64;
    nor.meta_first = meta_first;
    nor.meta_sectors = meta_sectors;
    nor.log_first = log_first;
    nor.log_sectors = log_sectors;
    nor.resettles = 1;
    nor.flip_after = 40;
    nor.wrong_bit = -1;
    chip_bytes = sector_bytes * sectors;
    value = malloc(chip_bytes);
    loose = calloc(chip_bytes, 1);
    block_reads = calloc(chip_bytes / 64u, 1);
    erased = calloc(sectors, sizeof *erased);
    CHECK(value && loose && block_reads && erased);
    memset(value, 0xFF, chip_bytes);
}
unsigned nor_unstable(uint32_t addr, uint32_t bytes)
{
    unsigned n = 0, b;
    for (; bytes; --bytes, ++addr) for (b = 0; b < 8; ++b) n += (unsigned)loose[addr] >> b & 1u;
    return n;
}
void nor_make_unstable(uint32_t addr, uint32_t bytes) { memset(loose + addr, 0xFF, bytes); }
void nor_loosen(uint32_t addr, uint32_t bytes) { for (; bytes; --bytes, ++addr) loose[addr] |= (uint8_t)~value[addr]; }
size_t nor_image_size(void) { return 2u * (size_t)chip_bytes; }
void nor_save(void *to)
{
    memcpy(to, value, chip_bytes);
    memcpy((uint8_t *)to + chip_bytes, loose, chip_bytes);
}
void nor_load(const void *from)
{
    memcpy(value, from, chip_bytes);
    memcpy(loose, (const uint8_t *)from + chip_bytes, chip_bytes);
    nor_power_up();
}

/* ---- independent reading -------------------------------------------------- */
uint32_t nor_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
uint64_t nor_get64(const uint8_t *p) { return nor_get32(p) | (uint64_t)nor_get32(p + 4) << 32; }

int nor_meta(uint32_t *addr)
{
    uint32_t a, best = 0;
    int found = 0;
    for (a = nor.meta_first * nor.sector_bytes; a < (uint32_t)(nor.meta_first + nor.meta_sectors) * nor.sector_bytes; a += 64) {
        const uint8_t *p = value + a;
        if (a % nor.sector_bytes == 0 || nor_get32(p + 60) != COMMIT || nor_get32(p + 56) != easy_sync_crc32(p, 56)) continue;
        if (!found || nor_get32(p) > nor_get32(value + best)) best = a;
        found = 1;
    }
    if (addr) *addr = best;
    return found;
}
uint64_t nor_acked(void)
{
    uint32_t a;
    return nor_meta(&a) && value[a + 7] == 2 ? nor_get64(value + a + 24) : 0;
}
static uint64_t slot_seq(uint32_t a, const uint8_t *ids)
{
    uint8_t b[16 + 256];
    uint32_t n = nor.slot_bytes;
    /* Where nothing settles this one cannot be judged here; the tests keep a ledger. */
    if (!nor.resettles && nor_unstable(a, n)) return 0;
    if (nor_get32(value + a + n - 4) != COMMIT) return 0;
    memcpy(b, ids, 16);
    memcpy(b + 16, value + a, n - 8);
    return nor_get32(value + a + n - 8) == easy_sync_crc32(b, n + 8) ? nor_get64(value + a) : 0;
}
static uint64_t highest(uint32_t sector, const uint8_t *ids)
{
    uint64_t max = 0, s;
    uint32_t a = sector * nor.sector_bytes, i;
    for (i = nor.slot_bytes; i < nor.sector_bytes; i += nor.slot_bytes) if ((s = slot_seq(a + i, ids)) > max) max = s;
    return max;
}
uint32_t nor_find(uint64_t device_id, uint64_t journal_id, uint64_t seq)
{
    uint8_t ids[16];
    uint32_t a, i;
    for (i = 0; i < 8; ++i) { ids[i] = (uint8_t)(device_id >> 8 * i); ids[8 + i] = (uint8_t)(journal_id >> 8 * i); }
    for (a = nor.log_first * nor.sector_bytes; a < (uint32_t)(nor.log_first + nor.log_sectors) * nor.sector_bytes; a += nor.slot_bytes)
        if (a % nor.sector_bytes && slot_seq(a, ids) == seq) return a;
    return 0;
}
static int all(const uint8_t *p, uint8_t v, uint32_t n)
{
    while (n && *p == v) { ++p; --n; }
    return !n;
}

/* ---- rules ---------------------------------------------------------------- */
static int granted(uint32_t addr, uint32_t bytes)
{
    uint32_t s = addr / nor.sector_bytes;
    return bytes && addr + bytes <= chip_bytes && (addr + bytes - 1u) / nor.sector_bytes == s &&
           ((s >= nor.meta_first && s < (uint32_t)nor.meta_first + nor.meta_sectors) ||
            (s >= nor.log_first && s < (uint32_t)nor.log_first + nor.log_sectors));
}
/* The sector is about to lose its records: all must be ACKed, and a newer one
 * must exist elsewhere. Only the medium is asked. */
static void may_go(uint32_t sector)
{
    const uint8_t *h = value + sector * nor.sector_bytes, *ids = h + 8;
    uint32_t n = nor.log_sectors, i, at = sector - nor.log_first, meta;
    uint64_t max;
    if (nor.may_destroy || sector < nor.log_first || sector >= (uint32_t)nor.log_first + n) return;
    if (nor_get32(h + 60) != COMMIT || nor_get32(h + 56) != easy_sync_crc32(h + 4, 52)) {
        if (!nor_meta(&meta)) return;
        ids = value + meta + 8;
    }
    max = highest(sector, ids);
    if (!max) return;
    RULE(max <= nor_acked());
    for (i = 1; i < n && highest(nor.log_first + (at + n - i) % n, ids) <= max; ++i) {}
    RULE(i < n);
}

/* Start of the header, record or meta record that addr is in. */
static uint32_t block_of(uint32_t addr)
{
    uint32_t n = addr / nor.sector_bytes >= nor.log_first && addr / nor.sector_bytes < (uint32_t)nor.log_first + nor.log_sectors
               ? nor.slot_bytes : 64u;
    return addr - addr % n;
}

/* ---- operations ----------------------------------------------------------- */
static int op_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t bytes)
{
    nor_fault_t f;
    uint32_t i;
    unsigned b;
    CHECK(ctx == &nor && bytes && addr + bytes <= chip_bytes && !power_locked && !power_in_callback);
    RULE(granted(addr, bytes) || nor.read_only);
    ++nor.reads;
    nor.read_bytes += bytes;
    f = nor.fault ? nor.fault(NOR_READ, addr) : NOR_FINE;
    if (f == NOR_ERROR) { memset(out, 0x5A, bytes); return EASY_SYNC_NOR_IO; }
    for (i = 0; i < bytes; ++i) {
        uint8_t v = value[addr + i], u = loose[addr + i];
        unsigned n = block_reads[(addr + i) / 64u];
        for (b = 0; u && b < 8; ++b) {
            unsigned was = (unsigned)v >> b & 1u, bit = was;
            if (!((unsigned)u >> b & 1u)) continue;
            switch (nor.policy) {
            case NOR_RANDOM: bit = rnd() >> 7 & 1u; break;
            case NOR_ALTERNATE: bit = n & 1u; break;
            case NOR_ZERO: bit = 0; break;
            case NOR_ONE: bit = 1; break;
            default: bit = n < nor.flip_after ? was : !was; break;
            }
            v = (uint8_t)((v & ~(1u << b)) | bit << b);
        }
        out[i] = v;
        if (((addr + i) % 64u == 63u || i + 1u == bytes) && n < 255) ++block_reads[(addr + i) / 64u];
    }
    if (f == NOR_SILENT) {
        uint32_t bit = (nor.wrong_bit < 0 ? rnd() : (uint32_t)nor.wrong_bit) % (bytes * 8u);
        out[bit / 8u] ^= (uint8_t)(1u << bit % 8u);
    }
    return EASY_SYNC_NOR_OK;
}

/* Bits under `mask` go to `to`. */
static void tear(uint32_t a, uint8_t mask, uint8_t to, int erasing)
{
    unsigned b;
    for (b = 0; b < 8; ++b) {
        uint8_t m = (uint8_t)(1u << b);
        uint32_t r = rnd() >> 9;
        int set = 0, soft = 0;     /* set: gets the new value */
        if (!(mask & m)) continue;
        switch (nor.torn) {
        case NOR_SUBSET: set = r & 1u; break;
        case NOR_MIXED: set = r & 1u; soft = r % 3u == 0; break;
        case NOR_LOOKS_OLD: soft = 1; break;
        default: set = soft = 1; break;
        }
        if (set) value[a] = (uint8_t)((value[a] & ~m) | (to & m));
        if (erasing && nor.torn == NOR_MIXED && r % 7u == 0) value[a] = (uint8_t)(value[a] & ~m);
        if (soft) loose[a] |= m;
    }
}

/* The last operations, printed when a test fails and NOR_TRACE is set. */
static struct { uint32_t addr, bytes; int cut, torn, policy, op; } trace[64];
static unsigned traced;
static void show_trace(void)
{
    unsigned i;
    for (i = traced > 64 ? traced - 64 : 0; i < traced; ++i)
        fprintf(stderr, "%u: %s sector %u slot %u+%u bytes %u%s", i, trace[i % 64].op == 2 ? "erase" : trace[i % 64].op ? "program" : "boot",
                trace[i % 64].addr / nor.sector_bytes, trace[i % 64].addr % nor.sector_bytes / 64u, trace[i % 64].addr % 64u,
                trace[i % 64].bytes, trace[i % 64].cut ? " CUT" : "\n"),
        trace[i % 64].cut ? fprintf(stderr, " mode %d torn %d policy %d\n", trace[i % 64].cut - 1, trace[i % 64].torn, trace[i % 64].policy) : 0;
}
static void note(int op, uint32_t addr, uint32_t bytes, int cut)
{
    static int on = -1;
    if (on < 0) { on = getenv("NOR_TRACE") != NULL; if (on) atexit(show_trace); }
    if (!on) return;
    trace[traced % 64].op = op;
    trace[traced % 64].addr = addr;
    trace[traced % 64].bytes = bytes;
    trace[traced % 64].cut = cut ? 1 + (int)cut_mode : 0;
    trace[traced % 64].torn = (int)nor.torn;
    trace[traced++ % 64].policy = (int)nor.policy;
}

static int op_program(void *ctx, uint32_t addr, const uint8_t *in, uint32_t bytes)
{
    int cut = points++ == cut_at, strict;
    nor_fault_t f;
    uint32_t i;
    CHECK(ctx == &nor && !power_locked && !power_in_callback);
    RULE(!nor.read_only);
    RULE(granted(addr, bytes));
    note(NOR_PROGRAM, addr, bytes, cut);
    RULE(addr / 256u == (addr + bytes - 1u) / 256u);
    /* The commit of an old block may be programmed again whatever is left of it. A new
     * block must not contain unstable bits. */
    if (bytes > 4) {                               /* a header follows its ERASED mark */
        uint32_t skip = addr % nor.sector_bytes ? 0 : 4;
        new_block = all(value + addr + skip, 0xFF, bytes - skip) && !nor_unstable(addr, bytes) ? block_of(addr) : 1;
    }
    strict = bytes > 4 || block_of(addr) == new_block;
    /* Where nothing settles, a slot that was killed can look blank for ever. */
    for (i = 0; i < bytes; ++i) RULE(!(in[i] & (uint8_t)((~value[addr + i] & ~loose[addr + i]) | (nor.resettles && strict ? loose[addr + i] : 0))));
    if (addr % nor.sector_bytes == 0 && bytes == 64 && all(in, 0, 64)) may_go(addr / nor.sector_bytes);
    ++nor.programs;
    ++fx_writes;
    if (fx_on_write) fx_on_write();
    f = nor.fault ? nor.fault(NOR_PROGRAM, addr) : NOR_FINE;
    if (f == NOR_FINE && (!cut || cut_mode != CUT_BEFORE))
        for (i = 0; i < bytes; ++i) {
            uint8_t zero = (uint8_t)~in[i];
            uint8_t change = zero & (uint8_t)(value[addr + i] | loose[addr + i]);
            if (cut && cut_mode == CUT_TORN) { tear(addr + i, change, 0, 0); continue; }
            value[addr + i] &= in[i];
            if (nor.resettles) loose[addr + i] &= in[i];
        }
    if (cut) die(1);
    return f == NOR_ERROR ? EASY_SYNC_NOR_IO : EASY_SYNC_NOR_OK;
}

static int op_erase(void *ctx, uint32_t addr)
{
    int cut = points++ == cut_at;
    nor_fault_t f;
    uint32_t i;
    CHECK(ctx == &nor && !power_locked && !power_in_callback);
    RULE(!nor.read_only);
    RULE(addr % nor.sector_bytes == 0 && granted(addr, nor.sector_bytes));
    if (nor_get32(value + addr + 60) & COMMIT) may_go(addr / nor.sector_bytes);
    /* Never the meta sector with the newest record, whoever wrote that. */
    if (addr / nor.sector_bytes < (uint32_t)nor.meta_first + nor.meta_sectors && addr / nor.sector_bytes >= nor.meta_first &&
        nor_meta(&i) && !nor_unstable(i, 64)) RULE(i / nor.sector_bytes != addr / nor.sector_bytes);
    note(NOR_ERASE, addr, nor.sector_bytes, cut);
    ++nor.erases;
    ++erased[addr / nor.sector_bytes];
    ++fx_writes;
    if (fx_on_write) fx_on_write();
    f = nor.fault ? nor.fault(NOR_ERASE, addr) : NOR_FINE;
    if (f == NOR_FINE && (!cut || cut_mode != CUT_BEFORE)) {
        if (cut && cut_mode == CUT_TORN) for (i = 0; i < nor.sector_bytes; ++i) tear(addr + i, 0xFF, 0xFF, 1);
        else {
            memset(value + addr, 0xFF, nor.sector_bytes);
            memset(loose + addr, 0, nor.sector_bytes);
        }
    }
    if (cut) die(1);
    return f == NOR_ERROR ? EASY_SYNC_NOR_IO : EASY_SYNC_NOR_OK;
}
const easy_sync_nor_flash_t nor_flash = {op_read, op_program, op_erase};
