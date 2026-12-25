#ifndef EASY_SYNC_MASTER_H
#define EASY_SYNC_MASTER_H
/* Master core for one node (Easy_Sync_SPEC_v0.4 section 6, docs/design_s3b.md).
 *
 * The core opens no port and never waits. The caller loops:
 *   easy_sync_master_next()       what to do now
 *     TRANSACTION                 one Modbus request, then easy_sync_master_done()
 *     STORE                       easy_sync_master_run_store(); may block on the
 *                                 database, the serial port is not needed
 *     WAIT                        nothing before at_ms
 *
 * One thread at a time per context. now_ms is any monotonic millisecond
 * counter; it may wrap. Call next() at least every 24 days.
 *
 * Before a request the caller drops all bytes still in the receive buffer. It
 * checks unit, function, length and CRC-16 of the reply. */
#include "easy_sync/wire.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- gateway store ------------------------------------------------------- */
typedef enum {
    EASY_SYNC_GW_OK = 0,
    EASY_SYNC_GW_CONFLICT,       /* same key, other content; nothing written */
    EASY_SYNC_GW_FAILED,         /* certainly nothing written */
    EASY_SYNC_GW_UNSURE          /* may be committed or not */
} easy_sync_gw_err_t;

typedef enum {
    EASY_SYNC_HALT_NONE = 0,
    EASY_SYNC_HALT_CONFLICT,
    EASY_SYNC_HALT_SEQ_BEHIND,   /* the node lost records the gateway has */
    EASY_SYNC_HALT_RECHECK       /* cleared by an operator, not yet verified */
} easy_sync_halt_t;

typedef enum {
    EASY_SYNC_GAP_RECLAIMED = 1,
    EASY_SYNC_GAP_UNREADABLE,
    EASY_SYNC_GAP_BAD_RECORD     /* refused by validate_record */
} easy_sync_gap_reason_t;

typedef struct { uint64_t device_id, journal_id; } easy_sync_gw_key_t;

/* Every seq <= through is a stored record, an open gap or a resolved gap.
 * cursor = lowest open gap - 1, or through when no gap is open. */
typedef struct {
    uint64_t cursor;
    uint64_t through;
    uint64_t last_record;        /* highest stored record, 0 if none */
    uint64_t newest_seen;        /* highest newest_seq the node ever reported */
    uint64_t halt_seq;
    uint32_t open_gaps;
    uint8_t halt;                /* easy_sync_halt_t */
} easy_sync_gw_state_t;

typedef struct {
    uint16_t stored;             /* new records, including the next two */
    uint16_t filled;             /* went into an open gap */
    uint16_t late;               /* went into a resolved gap */
    uint64_t conflict_seq;       /* with CONFLICT */
} easy_sync_gw_commit_t;

typedef struct {
    uint64_t from, to;
    uint16_t reason;             /* easy_sync_gap_reason_t */
    uint8_t resolved;
    uint8_t forced;
} easy_sync_gap_t;

/* Each writing call is one durable transaction and returns
 * easy_sync_gw_err_t. *state is the state after the call; the master ignores
 * it, and every other output but conflict_seq, unless the call returns OK. */
typedef struct {
    /* Durable before the number is returned; skipping numbers is fine. */
    int (*new_epoch)(void *ctx, uint64_t *epoch);
    /* The current journal of a device; *journal_id = 0 when there is none. */
    int (*load)(void *ctx, uint64_t device_id, uint64_t *journal_id, easy_sync_gw_state_t *state);
    /* Creates the journal if needed, makes it current, raises newest_seen. */
    int (*begin_journal)(void *ctx, const easy_sync_gw_key_t *key, uint64_t newest_seen,
                         easy_sync_gw_state_t *state);
    /* first_seq <= through + 1. Per seq: stored already: compare; above
     * through: add; in an open gap: add, shrink or split the gap; in a
     * resolved gap: add and mark as late. */
    int (*commit_batch)(void *ctx, const easy_sync_gw_key_t *key, uint64_t first_seq, uint16_t count,
                        uint16_t record_bytes, const uint8_t *records,
                        easy_sync_gw_commit_t *commit, easy_sync_gw_state_t *state);
    /* from = through + 1. raw: the refused record, or NULL. */
    int (*open_gap)(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, uint64_t to,
                    uint16_t reason, const uint8_t *raw, uint16_t raw_bytes,
                    easy_sync_gw_state_t *state);
    /* Resolves whatever is still open inside [from, to]. */
    int (*resolve_gap)(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, uint64_t to,
                       int forced, const char *reason, const char *operator_name,
                       easy_sync_gw_state_t *state);
    /* CONFLICT with the seq, SEQ_BEHIND with 0, or NONE after a RECHECK that
     * passed. raw: the node's version of the record; NULL keeps the last one. */
    int (*set_halt)(void *ctx, const easy_sync_gw_key_t *key, uint8_t halt, uint64_t seq,
                    const uint8_t *raw, uint16_t raw_bytes, easy_sync_gw_state_t *state);
    /* Turns the halt into RECHECK; halt_seq stays. */
    int (*clear_halt)(void *ctx, const easy_sync_gw_key_t *key, const char *reason,
                      const char *operator_name, easy_sync_gw_state_t *state);
    /* Highest stored record below `before`; *seq = 0 when there is none. */
    int (*prev_record)(void *ctx, const easy_sync_gw_key_t *key, uint64_t before, uint64_t *seq);
    /* Gaps with to >= from in ascending order, at most `capacity`. */
    int (*list_gaps)(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, int include_resolved,
                     easy_sync_gap_t *gaps, uint32_t capacity, uint32_t *count);
} easy_sync_gw_store_t;

/* ---- events -------------------------------------------------------------- */
typedef enum {
    EASY_SYNC_EV_ONLINE = 1,
    EASY_SYNC_EV_OFFLINE,
    EASY_SYNC_EV_PORT_ERROR,
    EASY_SYNC_EV_STORAGE_FAULT,     /* the node has no usable journal */
    EASY_SYNC_EV_UNBOUND,           /* from: device_id found */
    EASY_SYNC_EV_INCOMPATIBLE,
    EASY_SYNC_EV_STORE_FAULT,       /* the gateway store failed */
    EASY_SYNC_EV_STORE_OK,
    EASY_SYNC_EV_JOURNAL_CHANGED,   /* from: old journal_id */
    EASY_SYNC_EV_JOURNAL_LOST,      /* the old journal was incomplete;
                                       from: its cursor, to: its newest_seq */
    EASY_SYNC_EV_HALTED,            /* from: seq or 0, detail: easy_sync_halt_t */
    EASY_SYNC_EV_HALT_CLEARED,
    EASY_SYNC_EV_STORE_BEHIND,      /* from: through, to: acked_seq */
    EASY_SYNC_EV_SEQ_REGRESSED,     /* from: old newest_seq, to: new one */
    EASY_SYNC_EV_VERIFY_SKIPPED,    /* no stored record could be compared */
    EASY_SYNC_EV_NODE_SLOW,
    EASY_SYNC_EV_NO_PROGRESS,
    EASY_SYNC_EV_ACK_FAILED,        /* from: mark the node could not store */
    EASY_SYNC_EV_STORAGE_WAIT,      /* from: seq unreadable, storage error */
    EASY_SYNC_EV_GAP_OPENED,        /* detail: easy_sync_gap_reason_t */
    EASY_SYNC_EV_GAP_FILLED,        /* from..to: batch; detail: records */
    EASY_SYNC_EV_LATE_RECORD,       /* as GAP_FILLED, gap was resolved */
    EASY_SYNC_EV_RESOLVE_DONE,      /* detail: 1 when forced */
    EASY_SYNC_EV_RESOLVE_REFUSED,
    EASY_SYNC_EV_RESOLVE_NOT_FOUND
} easy_sync_event_code_t;

typedef struct {
    easy_sync_event_code_t code;
    uint64_t journal_id;
    uint64_t from, to;
    uint32_t detail;
} easy_sync_event_t;

/* ---- master -------------------------------------------------------------- */
typedef struct {
    uint64_t device_id;             /* 0: not bound */
    uint16_t schema_id;
    uint16_t record_bytes;          /* 1..202 */
    const easy_sync_gw_store_t *store;
    void *store_ctx;
    uint8_t *batch;                 /* EASY_SYNC_PAYLOAD_MAX_BYTES, per node */
    /* Optional. 0: the record is intact. */
    int (*validate_record)(void *hook_ctx, uint64_t seq, const uint8_t *record, uint16_t record_bytes);
    /* Optional. Must not call into the master. */
    void (*on_event)(void *hook_ctx, const easy_sync_event_t *event);
    void *hook_ctx;
    /* 0: default. At most 7 days. */
    uint32_t fast_period_ms;        /* 1000 */
    uint32_t status_period_ms;      /* 30000 */
    uint32_t result_delay_ms;       /* 10 */
    uint32_t busy_poll_ms;          /* 20 */
    uint32_t command_deadline_ms;   /* 2000 */
    uint32_t gap_retry_ms;          /* 10000 */
    uint32_t storage_wait_ms;       /* 600000 */
    uint32_t rescan_ms;             /* 3600000 */
} easy_sync_master_config_t;

typedef enum {
    EASY_SYNC_MASTER_DISCOVER = 0,
    EASY_SYNC_MASTER_LOAD,
    EASY_SYNC_MASTER_VERIFY,
    EASY_SYNC_MASTER_IDLE,
    EASY_SYNC_MASTER_SEND,
    EASY_SYNC_MASTER_WAIT_RESULT,
    EASY_SYNC_MASTER_COMMIT,
    EASY_SYNC_MASTER_STORAGE_FAULT,
    EASY_SYNC_MASTER_UNBOUND,
    EASY_SYNC_MASTER_INCOMPATIBLE,
    EASY_SYNC_MASTER_HALTED,
    EASY_SYNC_MASTER_OFFLINE,
    EASY_SYNC_MASTER_STORE_FAULT
} easy_sync_master_state_t;

typedef enum { EASY_SYNC_STEP_WAIT = 0, EASY_SYNC_STEP_TRANSACTION, EASY_SYNC_STEP_STORE } easy_sync_step_kind_t;
typedef enum { EASY_SYNC_TXN_FAST_STATUS = 0, EASY_SYNC_TXN_STATUS, EASY_SYNC_TXN_SYNC } easy_sync_txn_class_t;

typedef struct {
    easy_sync_step_kind_t kind;
    uint32_t at_ms;                 /* WAIT */
    uint32_t ticket;                /* TRANSACTION: give it back to done() */
    easy_sync_txn_class_t txn_class;
    uint8_t function;               /* 0x03 or 0x10 */
    uint16_t address, quantity;
    const uint16_t *write_regs;     /* 0x10; valid until done() */
} easy_sync_step_t;

typedef enum {
    EASY_SYNC_IO_OK = 0,
    EASY_SYNC_IO_EXCEPTION,
    EASY_SYNC_IO_TIMEOUT,
    EASY_SYNC_IO_BAD_FRAME,
    EASY_SYNC_IO_NOT_SENT           /* the gateway's port failed, not the node */
} easy_sync_io_t;

typedef struct {
    easy_sync_master_state_t state;
    uint8_t blocked;                /* a gap is open */
    uint8_t ack_pending;            /* cursor > acked_seq */
    uint8_t halt_saved;             /* 0: halted, but not yet in the store */
    uint64_t journal_id;
    easy_sync_gw_state_t store;
    easy_sync_status_t status;      /* last STATUS, newest_seq and acked_seq updated */
    easy_sync_fast_status_t fast;
} easy_sync_master_info_t;

/* Supplied by the caller; the contents are private. */
enum { EASY_SYNC_MASTER_TIMERS = 11 };
typedef struct {
    easy_sync_master_config_t cfg;
    /* What is known about the node and the store. */
    easy_sync_status_t status;
    easy_sync_fast_status_t fast;
    easy_sync_gw_state_t st;        /* of journal_id, valid when loaded */
    uint64_t journal_id;            /* current one in the store, 0: none */
    uint64_t journal_newest;        /* highest newest_seq seen in it */
    uint64_t allowed_journal;       /* a new one, seen twice */
    uint64_t confirm_value;
    /* The held command. */
    easy_sync_command_t cmd;
    uint64_t cmd_newest;            /* newest_seq known before it was sent */
    uint64_t epoch;
    /* Records waiting for the store. */
    uint64_t batch_first;
    /* The first unreadable seq after `through`. */
    uint64_t retry_seq, retry_to;
    uint64_t halt_seq;
    uint64_t verify_seq;
    /* Reading open gaps again. */
    uint64_t scan_at, scan_end, scan_gap_to;
    uint64_t resolve_from, resolve_to;
    uint64_t high_through, high_cursor, high_acked, high_newest;
    const char *resolve_reason, *resolve_operator;
    const char *clear_reason, *clear_operator;
    uint32_t timer[EASY_SYNC_MASTER_TIMERS];
    uint32_t ticket;
    uint32_t request_id;
    uint32_t alarm;                 /* last alarm told */
    uint16_t cmd_regs[EASY_SYNC_COMMAND_WORDS];
    uint16_t batch_count;
    uint16_t read_words;
    uint16_t halt_index;
    uint8_t state, job, op;
    /* Flags and small counters. */
    uint8_t fails, online, port_bad, store_bad, have_status, fresh, loaded, attached;
    uint8_t status_now, confirm_kind, backlog, seen_due, behind_told, journal_told;
    uint8_t cmd_active, purpose, head_only, slow, mismatches, epoch_retry, slow_told, bad_replies;
    uint8_t retry_active, retry_check, retry_known, retry_reason, retry_count, retry_flagged, retry_told;
    uint8_t ack_told, halt_pending, halt_raw;
    uint8_t verify_recheck, verify_tries;
    uint8_t scan_active, scan_found, scan_tries, resolve_stage, resolve_force;
    uint8_t idle_commands, idle_discovers, spin_told;
    uint8_t wait_step, slow_step, port_step, store_step, halt_step, offline_step;
} easy_sync_master_t;

/* Returns easy_sync_err_t. The first step is due at once. */
int easy_sync_master_init(easy_sync_master_t *m, const easy_sync_master_config_t *cfg, uint32_t now_ms);

/* The same step again until it is answered by done() or run_store(). */
void easy_sync_master_next(easy_sync_master_t *m, uint32_t now_ms, easy_sync_step_t *out);

/* exception: with IO_EXCEPTION. regs, words: with IO_OK of a 0x03 request; for
 * 0x10 words is 0. Another ticket than the one in flight changes nothing and
 * returns EASY_SYNC_ERR_ARG. */
int easy_sync_master_done(easy_sync_master_t *m, uint32_t now_ms, uint32_t ticket, easy_sync_io_t io,
                          uint8_t exception, const uint16_t *regs, size_t words);

/* EASY_SYNC_ERR_ARG when no store step is due. */
int easy_sync_master_run_store(easy_sync_master_t *m, uint32_t now_ms);

/* Operator requests. They only note the request (EASY_SYNC_ERR_VALUE when it
 * makes no sense now or another one is running); an event tells the outcome.
 * The strings must stay valid until then.
 *
 * resolve_gap: [from, to] lies inside one open gap. It is read once more, and
 * only what is still unreadable is given up. Refused while the node cannot be
 * read or reports a storage error, unless `force`, which is recorded.
 * clear_halt: "check again". A conflict that is still there halts again. */
int easy_sync_master_resolve_gap(easy_sync_master_t *m, uint64_t from, uint64_t to, int force,
                                 const char *reason, const char *operator_name);
int easy_sync_master_clear_halt(easy_sync_master_t *m, const char *reason, const char *operator_name);
/* Another device_id for this address; not while a step is out. */
int easy_sync_master_bind(easy_sync_master_t *m, uint64_t device_id, uint32_t now_ms);

void easy_sync_master_info(const easy_sync_master_t *m, easy_sync_master_info_t *out);

#ifdef __cplusplus
}
#endif
#endif
