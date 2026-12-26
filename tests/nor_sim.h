#ifndef EASY_SYNC_TEST_NOR_SIM_H
#define EASY_SYNC_TEST_NOR_SIM_H
/* SPI NOR model. Every bit has a value and may be unstable after a power cut.
 * It also watches the rules every user of the chip has to keep; a broken rule
 * ends the test. Implements the power supply of store_fixture.h: each program
 * and each erase is one cut point. */
#include "store_fixture.h"
#include "easy_sync_nor_ring.h"

/* What CUT_TORN leaves behind. */
typedef enum {
    NOR_SUBSET,                    /* any set of bits has changed, all stable */
    NOR_MIXED,                     /* old, new (erase: also 0) or unstable */
    NOR_LOOKS_OLD,                 /* unstable, holds the old value */
    NOR_LOOKS_DONE,                /* unstable, holds the new value */
    NOR_TORN_KINDS
} nor_torn_t;
/* What an unstable bit returns. */
typedef enum {
    NOR_RANDOM, NOR_ALTERNATE, NOR_ZERO, NOR_ONE,
    NOR_FLIPS_LATER,               /* its value, the opposite after flip_after reads */
    NOR_POLICIES
} nor_policy_t;
typedef enum { NOR_READ, NOR_PROGRAM, NOR_ERASE } nor_op_t;
typedef enum {
    NOR_FINE,
    NOR_ERROR,                     /* nothing done, error returned */
    NOR_SILENT                     /* reported as done: read returns wrong data,
                                      program and erase do nothing */
} nor_fault_t;

typedef struct {
    uint32_t sector_bytes, sectors;
    uint32_t slot_bytes;           /* of a record, 64 after nor_new */
    uint16_t meta_first, meta_sectors, log_first, log_sectors;
    nor_torn_t torn;
    nor_policy_t policy;
    unsigned flip_after;           /* reads of one 64-byte block since power up */
    int resettles;                 /* programming 0 again makes the bit stable */
    int read_only;                 /* any program or erase fails the test */
    int may_destroy;               /* records may be erased: creating a journal */
    long wrong_bit;                /* that a NOR_SILENT read flips, -1: any */
    nor_fault_t (*fault)(nor_op_t op, uint32_t addr);
    unsigned long reads, programs, erases, read_bytes;
} nor_chip_t;
extern nor_chip_t nor;
extern const easy_sync_nor_flash_t nor_flash;      /* ctx is &nor */

/* A broken rule jumps here instead of ending the test, when armed. */
extern jmp_buf nor_caught;
extern int nor_catch;

/* New chip, all bits 1. Geometry as in the ring: absolute sector numbers. */
void nor_new(uint32_t sector_bytes, uint16_t sectors, uint16_t meta_first, uint16_t meta_sectors,
             uint16_t log_first, uint16_t log_sectors);
void nor_seed(uint32_t seed);
void nor_power_up(void);           /* read counters start again */
uint8_t *nor_raw(uint32_t addr);   /* direct access, for damage and checks */
unsigned nor_unstable(uint32_t addr, uint32_t bytes);     /* number of bits */
void nor_make_unstable(uint32_t addr, uint32_t bytes);
void nor_loosen(uint32_t addr, uint32_t bytes);           /* only the bits at 0 */
unsigned nor_sector_erases(uint16_t sector);
size_t nor_image_size(void);
void nor_save(void *to);
void nor_load(const void *from);

/* An independent reading of the medium, without the ring. */
uint32_t nor_get32(const uint8_t *p);
uint64_t nor_get64(const uint8_t *p);
/* Newest meta record: 1 and its address, or 0. */
int nor_meta(uint32_t *addr);
uint64_t nor_acked(void);
/* Address of the record with this seq, or 0. */
uint32_t nor_find(uint64_t device_id, uint64_t journal_id, uint64_t seq);
#endif
