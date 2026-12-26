#ifndef EASY_SYNC_NOR_RING_H
#define EASY_SYNC_NOR_RING_H
/* Journal on SPI NOR flash (Easy_Sync_SPEC_v0.4 sections 5.2-5.4, reasons in
 * docs/design_s4.md). Implements easy_sync_store_t.
 *
 * One worker calls everything here, except that easy_sync_nor_ring_info and
 * _stats only read RAM. The RAM used does not depend on the number of sectors. */
#include "easy_sync/node.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EASY_SYNC_NOR_BLOCK_BYTES  64u     /* header and meta record */
#define EASY_SYNC_NOR_RECORD_MAX   202u    /* what fits into one frame */
#define EASY_SYNC_NOR_SLOT_MAX     256u    /* a slot is 64, 128 or 256 bytes */
#define EASY_SYNC_NOR_BAD_MAX      10u
#define EASY_SYNC_NOR_FORMAT       1u

/* ---- flash, supplied by the caller ---------------------------------------- */
typedef enum { EASY_SYNC_NOR_OK = 0, EASY_SYNC_NOR_IO, EASY_SYNC_NOR_TIMEOUT } easy_sync_nor_err_t;
typedef struct {
    /* Must wait until the chip is idle: the MCU may have been reset while the
     * chip was still programming or erasing. All three have a time limit. */
    int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t bytes);
    /* Return when the chip is done. Never crosses a 256-byte page. */
    int (*program)(void *ctx, uint32_t addr, const uint8_t *in, uint32_t bytes);
    int (*erase)(void *ctx, uint32_t addr);        /* one sector */
} easy_sync_nor_flash_t;

typedef struct {
    const easy_sync_nor_flash_t *flash;
    void *flash_ctx;
    uint64_t device_id;            /* not 0 */
    uint32_t sector_bytes;         /* power of two, 4 slots..32768; real chips: 4096 */
    uint16_t meta_first, meta_sectors;     /* 2 or more, better 4 */
    uint16_t log_first, log_sectors;       /* 4 or more */
    uint16_t ready_sectors;        /* erased in advance by maintain, 0 means 1 */
    uint8_t record_bytes;          /* 1..202; slot: the power of two, 64 or more, that
                                      holds 16 bytes more */
    uint32_t nearly_full_records;  /* flag bit 1 at or below this many free */
} easy_sync_nor_ring_config_t;

/* ---- results --------------------------------------------------------------- */
typedef enum {
    EASY_SYNC_NOR_OPEN_OK = 0,
    EASY_SYNC_NOR_OPEN_RETRY,      /* the flash could not be read, open again later */
    EASY_SYNC_NOR_OPEN_EMPTY,      /* blank and no trace of a journal: create one */
    EASY_SYNC_NOR_OPEN_LOST,       /* a journal is known, its records are gone */
    EASY_SYNC_NOR_OPEN_CREATING,   /* creation was interrupted: continue it */
    EASY_SYNC_NOR_OPEN_VERSION,    /* written by an unknown format version */
    EASY_SYNC_NOR_OPEN_FOREIGN,    /* journal of another device */
    EASY_SYNC_NOR_OPEN_GEOMETRY,   /* sectors or record size do not match */
    EASY_SYNC_NOR_OPEN_MIXED,      /* more than one journal */
    EASY_SYNC_NOR_OPEN_UNKNOWN,    /* not blank, nothing valid */
    EASY_SYNC_NOR_OPEN_NEVER       /* open has not been called */
} easy_sync_nor_open_t;

typedef enum {
    EASY_SYNC_NOR_LAST_NONE = 0,   /* no record has the number newest_seq */
    EASY_SYNC_NOR_LAST_OK,
    EASY_SYNC_NOR_LAST_UNREADABLE  /* the number is used, the record cannot be trusted */
} easy_sync_nor_last_t;

/* Reasons for flag bit 0. Only UNSURE stops append by itself. */
#define EASY_SYNC_NOR_FAULT_READ   0x01u   /* a place could not be read and still cannot */
#define EASY_SYNC_NOR_FAULT_UNSURE 0x02u   /* append returned UNSURE: open again */
#define EASY_SYNC_NOR_FAULT_ACK    0x04u   /* the last ACK mark could not be written */
#define EASY_SYNC_NOR_FAULT_CHIP   0x08u   /* erasing fails in several places */
#define EASY_SYNC_NOR_FAULT_LIST   0x10u   /* the list of bad sectors is full */
#define EASY_SYNC_NOR_FAULT_META   0x20u   /* less than two good meta sectors */

typedef struct {
    easy_sync_nor_open_t result;
    uint64_t journal_id;           /* as found, also a stranger's; 0 if none could be read */
    uint64_t floor;                /* CREATING: the floor given to create_begin */
    /* About the record with seq == newest_seq when the journal was opened. The
     * app looks at these before it compares the last record. */
    easy_sync_nor_last_t last_state;
    uint64_t discarded_seq;        /* an unfinished record that was dropped; its
                                      number will be used again. 0 if none */
    /* These two are always up to date, not only after opening. */
    uint8_t faults;                /* EASY_SYNC_NOR_FAULT_*, 0: flag bit 0 is off */
    uint8_t append_ok;             /* the next append can be expected to work */
} easy_sync_nor_ring_info_t;

/* Counted by seq, so a damaged record still counts. 0 while not open. */
typedef struct {
    uint32_t stored, unacked, free_records;
    uint32_t append_erases;        /* appends that had to erase, since init */
    uint16_t bad_sectors;          /* log and meta */
} easy_sync_nor_ring_stats_t;

/* newest_seq as the app remembers it. seq 0 is valid: nothing published yet. */
typedef struct { uint64_t journal_id, seq; } easy_sync_nor_mark_t;

/* ---- context, supplied by the caller; the contents are private -------------- */
typedef struct {
    easy_sync_nor_ring_config_t cfg;
    easy_sync_nor_ring_info_t info;
    uint64_t journal_id, acked, newest;
    uint64_t top;                  /* highest number the log itself proves */
    uint64_t tail_first, oldest_first;
    uint64_t lost_through, lost_count, oldest_lost;
    uint64_t seen_seq;
    uint32_t generation;
    uint64_t other_id;             /* journal of the newest record of anybody */
    uint32_t meta_addr;            /* newest meta record, 0 if none */
    uint32_t any_meta;             /* the same, whoever wrote it */
    uint32_t fault_addr;
    uint32_t odd[4];               /* slots that cannot be trusted */
    uint32_t append_erases, free_records, unacked;
    uint16_t bad[EASY_SYNC_NOR_BAD_MAX];
    uint16_t tail, oldest, last_sector, keep;      /* index in the log */
    uint16_t slot;                 /* bytes */
    uint16_t tail_slot, meta_slot; /* next to write */
    uint16_t meta_sector;          /* index in meta */
    uint16_t hint_sector, hint_slot;
    uint16_t try_sector;           /* absolute, being prepared */
    uint16_t create_at;
    uint16_t ghost;                /* absolute: its header may come alive, NO_SECTOR if none */
    uint8_t tries, condemned, slot_fails, fault_tries, odd_at;
    uint8_t state;                 /* easy_sync_store_err_t of get_status */
    uint16_t ready;                /* sectors behind the tail erased since power up */
    uint8_t has_tail, meta_suspect, meta_torn, slot_suspect;
    uint8_t meta_dirty, list_dirty, meta_next, locked, ack_failed, chip_fault, fault, blocked;
    uint8_t creating, seen, budget;
    uint8_t block[16u + EASY_SYNC_NOR_SLOT_MAX];
} easy_sync_nor_ring_t;

/* ctx is an easy_sync_nor_ring_t. */
extern const easy_sync_store_t easy_sync_nor_ring_store;

/* RAM only. Returns easy_sync_err_t. */
int easy_sync_nor_ring_init(easy_sync_nor_ring_t *r, const easy_sync_nor_ring_config_t *cfg);

/* Opens, or opens again. Writes nothing unless the journal is usable; then it may
 * erase the next meta sector, never one of the log. marks may be NULL when the app
 * has none. After OK the app raises its mark to newest_seq before the node runs. */
easy_sync_nor_open_t easy_sync_nor_ring_open(easy_sync_nor_ring_t *r, const easy_sync_nor_mark_t *marks,
                                             unsigned count);

/* DESTROYS whatever the two areas hold. Call open first: what it found decides.
 * journal_id: random, not 0 and not all ones; or the old id together with the old
 * newest_seq as floor when a blank chip replaces a lost journal. An interrupted
 * creation is continued with the same two values.
 * destroy: 0. Only to give up records it must be the journal_id that info reports, or
 * EASY_SYNC_NOR_DESTROY_UNKNOWN if that is 0. Needed when the journal is open and has
 * records without ACK, when open returned FOREIGN, GEOMETRY, MIXED, UNKNOWN or VERSION,
 * and to replace an interrupted creation by another one.
 * CLOSED: refused, nothing was written and the journal stays as it was. Always so
 * before open, after RETRY and after UNSURE, and for the id of a journal that still
 * has records. IO: open again first.
 * create_step erases at most one sector and returns NOT_READY until it is done,
 * then OK and the journal is open. After IO it can be called again. */
#define EASY_SYNC_NOR_DESTROY_UNKNOWN UINT64_MAX
int easy_sync_nor_ring_create_begin(easy_sync_nor_ring_t *r, uint64_t journal_id, uint64_t floor, uint64_t destroy);
int easy_sync_nor_ring_create_step(easy_sync_nor_ring_t *r);

/* After OPEN_LOST with a journal_id: go on behind the lost records. Returns
 * easy_sync_store_err_t; on IO it can be called again. */
int easy_sync_nor_ring_confirm_loss(easy_sync_nor_ring_t *r);

/* RAM only. */
void easy_sync_nor_ring_info(const easy_sync_nor_ring_t *r, easy_sync_nor_ring_info_t *out);
void easy_sync_nor_ring_stats(const easy_sync_nor_ring_t *r, easy_sync_nor_ring_stats_t *out);

/* ---- reading without opening ------------------------------------------------ */
/* Returns every valid record of the log area, in physical order, whatever
 * easy_sync_nor_ring_open says about the journal. Has no way to write. */
typedef struct {
    int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t bytes);
    void *ctx;
    uint32_t sector_bytes;
    uint16_t meta_first, meta_sectors, log_first, log_sectors;
    /* private */
    uint8_t ids[4][16];
    uint32_t next;
    uint8_t sizes[4], id_count, size_only;
    uint8_t block[16u + EASY_SYNC_NOR_SLOT_MAX];
} easy_sync_nor_export_t;
typedef struct {
    uint64_t device_id, journal_id, seq;
    uint16_t sector;
    uint8_t record_bytes;
    uint8_t record[EASY_SYNC_NOR_RECORD_MAX];
} easy_sync_nor_export_record_t;

/* Fill in the public fields first. Returns easy_sync_store_err_t; IO means some
 * sector could not be read, going on is allowed. */
int easy_sync_nor_export_begin(easy_sync_nor_export_t *e);
/* OK, NONE at the end, or IO: this block could not be read, call again for the
 * following ones. */
int easy_sync_nor_export_next(easy_sync_nor_export_t *e, easy_sync_nor_export_record_t *out);

#ifdef __cplusplus
}
#endif
#endif
