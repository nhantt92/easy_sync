#ifndef EASY_SYNC_NODE_H
#define EASY_SYNC_NODE_H
/* Node core (Easy_Sync_SPEC_v0.4 sections 4.3-4.5, 5.1, 5.2).
 *
 * Who may call what:
 *   easy_sync_node_init                 once, before Modbus and the worker run
 *   easy_sync_node_read_regs,
 *   easy_sync_node_write_regs           the Modbus callback; copy RAM only
 *   easy_sync_node_step,
 *   easy_sync_node_append, and every
 *   call into the store                 one worker
 *   easy_sync_node_set_app_state        any task */
#include "easy_sync/wire.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- journal storage ---------------------------------------------------- */
typedef enum {
    EASY_SYNC_STORE_OK = 0,
    EASY_SYNC_STORE_NOT_READY,   /* still recovering, try again */
    EASY_SYNC_STORE_CLOSED,      /* no usable journal: wrong chip, foreign log,
                                    loss waiting for a technician */
    EASY_SYNC_STORE_NONE,        /* next_readable: nothing at or after `from` */
    EASY_SYNC_STORE_GONE,        /* read: reclaimed */
    EASY_SYNC_STORE_BAD,         /* read: damaged or lost */
    EASY_SYNC_STORE_FULL,        /* append: no room, old data untouched */
    EASY_SYNC_STORE_IO,          /* hardware error; append: the record does
                                    certainly not exist */
    EASY_SYNC_STORE_UNSURE       /* append: the record may or may not exist;
                                    append stays locked until the journal is
                                    opened again */
} easy_sync_store_err_t;

typedef struct {
    uint64_t journal_id;         /* never 0 */
    uint64_t oldest_seq;
    uint64_t newest_seq;         /* seq floor already applied */
    uint64_t acked_seq;
    uint32_t free_records;
    uint16_t record_bytes;
    uint16_t flags;              /* EASY_SYNC_FLAG_* */
} easy_sync_store_status_t;

/* The store assigns seq and never gives one number to two records. How a
 * journal is opened, reopened or declared lost is up to each store; the
 * worker does it outside of these calls. All functions return
 * easy_sync_store_err_t. */
typedef struct {
    /* RAM only. OK, NOT_READY or CLOSED. */
    int (*get_status)(void *ctx, easy_sync_store_status_t *out);
    /* OK only after the record was read back with its commit mark. */
    int (*append)(void *ctx, const uint8_t *record, uint64_t *seq_out);
    /* seq <= newest_seq. A missing seq is GONE when it lies before the
     * retained area and is <= acked_seq, otherwise BAD. */
    int (*read)(void *ctx, uint64_t seq, uint8_t *record);
    /* Smallest readable seq >= from. */
    int (*next_readable)(void *ctx, uint64_t from, uint64_t *seq_out);
    /* OK only after the mark was read back. */
    int (*persist_ack)(void *ctx, uint64_t seq);
    /* Slow work such as erasing. The node never calls it. Here and in append,
     * records are reclaimed oldest first, so the retained area has no hole.
     * Neither ever reclaims the record with seq == newest_seq, even when it is
     * ACKed: the app must be able to read it back after a reset. */
    int (*maintain)(void *ctx);
} easy_sync_store_t;

/* ---- node --------------------------------------------------------------- */
typedef struct {
    uint64_t device_id;          /* not 0 */
    uint16_t schema_id;
    uint16_t record_bytes;       /* 1..202 */
    const easy_sync_store_t *store;
    void *store_ctx;
    /* Protect the snapshots shared with the Modbus callback. Never nested;
     * no store call or hook runs while locked. */
    void (*lock)(void *hook_ctx);
    void (*unlock)(void *hook_ctx);
    /* Optional. Called by the worker, unlocked, when newest_seq has grown:
     * after the record is durable and before anyone can see it. Also at the
     * first opening if the journal is not empty. May only write a fast area
     * such as backup SRAM: no flash, no call into the node. */
    void (*on_committed)(void *hook_ctx, uint64_t newest_seq);
    void *hook_ctx;
} easy_sync_node_config_t;

/* Supplied by the caller; the contents are private. */
typedef struct {
    easy_sync_node_config_t cfg;
    /* Shared, only touched while locked. While `busy`, `held` and the hidden
     * result buffer belong to the worker. */
    uint8_t running;             /* 0: recovering, every request gets 0x06 */
    uint8_t held_valid;
    uint8_t busy;
    uint8_t visible;             /* index of the published result */
    uint16_t app_state;
    uint64_t journal_id;         /* as published, 0 when not open */
    uint64_t acked_seq;
    uint16_t held[EASY_SYNC_COMMAND_WORDS];
    uint16_t status[EASY_SYNC_STATUS_WORDS];
    uint16_t fast_status[EASY_SYNC_FAST_STATUS_WORDS];
    uint16_t result[2][EASY_SYNC_RESULT_MAX_WORDS];
    /* Worker only. */
    uint8_t open;
    uint64_t committed;          /* highest seq given to on_committed ... */
    uint64_t committed_journal;  /* ... in this journal */
    easy_sync_store_status_t journal;
    uint8_t records[EASY_SYNC_PAYLOAD_MAX_BYTES];
} easy_sync_node_t;

/* Touches RAM only, so Modbus can start before the journal is opened.
 * Returns easy_sync_err_t. */
int easy_sync_node_init(easy_sync_node_t *n, const easy_sync_node_config_t *cfg);

/* Unicast 0x03 and 0x10 inside 0x5000-0x5FFF. Return 0 or a Modbus
 * exception code. Broadcast and other functions are the adapter's job. */
int easy_sync_node_read_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, uint16_t *out);
int easy_sync_node_write_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, const uint16_t *in);

/* Publishes the journal state and works on the held command, if any.
 * Returns 1 when a command was completed, else 0. */
int easy_sync_node_step(easy_sync_node_t *n);

/* Returns easy_sync_store_err_t; on OK the record is durable and published.
 * After UNSURE, and after a reset during append, the caller opens the journal
 * again and compares the last record before it runs maintain and before it
 * appends the same data. The store never reclaims that record, so one that
 * cannot be read is damaged or lost. */
int easy_sync_node_append(easy_sync_node_t *n, const void *record, uint64_t *seq_out);

void easy_sync_node_set_app_state(easy_sync_node_t *n, uint16_t state);

#ifdef __cplusplus
}
#endif
#endif
