#include "easy_sync/node.h"

#ifndef EASY_SYNC_DISABLE_NODE
#include <string.h>

#define CORE_FIRST  0x5000u
#define CORE_LAST   0x5FFFu
#define TOKEN_WORDS 6u               /* gateway_epoch, request_id */
#define FLAGS_MASK  (EASY_SYNC_FLAG_STORAGE_ERROR | EASY_SYNC_FLAG_NEARLY_FULL | \
                     EASY_SYNC_FLAG_FULL | EASY_SYNC_FLAG_SEQ_LOST)

static void lock(easy_sync_node_t *n)
{
    n->cfg.lock(n->cfg.hook_ctx);
}

static void unlock(easy_sync_node_t *n)
{
    n->cfg.unlock(n->cfg.hook_ctx);
}

int easy_sync_node_init(easy_sync_node_t *n, const easy_sync_node_config_t *cfg)
{
    static const easy_sync_result_t idle = {.result_code = EASY_SYNC_RESULT_IDLE};
    if (!n || !cfg || !cfg->lock || !cfg->unlock || !cfg->store || !cfg->store->get_status ||
        !cfg->store->append || !cfg->store->read || !cfg->store->next_readable ||
        !cfg->store->persist_ack) return EASY_SYNC_ERR_ARG;
    if (!cfg->device_id || !easy_sync_max_records(cfg->record_bytes)) return EASY_SYNC_ERR_VALUE;
    memset(n, 0, sizeof *n);
    n->cfg = *cfg;
    return easy_sync_result_encode(&idle, NULL, cfg->record_bytes, n->result[0],
                                   EASY_SYNC_RESULT_MAX_WORDS);
}

/* ---- Modbus callback ---------------------------------------------------- */
int easy_sync_node_read_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, uint16_t *out)
{
    const uint16_t *from = NULL;
    int exception = 0;
    if (addr < CORE_FIRST || addr > CORE_LAST) return EASY_SYNC_EX_ILLEGAL_ADDRESS;
    lock(n);
    if (!n->running) exception = EASY_SYNC_EX_BUSY;
    else if (addr == EASY_SYNC_STATUS_BASE && qty == EASY_SYNC_STATUS_WORDS) from = n->status;
    else if (addr == EASY_SYNC_FAST_STATUS_BASE && qty == EASY_SYNC_FAST_STATUS_WORDS)
        from = n->fast_status;
    else if (addr == EASY_SYNC_RESULT_BASE && qty >= EASY_SYNC_RESULT_HEADER_WORDS &&
             qty <= EASY_SYNC_RESULT_MAX_WORDS) from = n->result[n->visible];
    else exception = EASY_SYNC_EX_ILLEGAL_ADDRESS;
    if (from) memcpy(out, from, qty * sizeof *out);
    unlock(n);
    return exception;
}

/* Locked and not busy, so the hidden buffer is free. */
static void accept(easy_sync_node_t *n, const easy_sync_command_t *c, const uint16_t *regs)
{
    easy_sync_result_t r = {
        .gateway_epoch = c->gateway_epoch, .request_id = c->request_id,
        .device_id = c->device_id, .journal_id = c->journal_id,
        .result_code = EASY_SYNC_RESULT_BUSY
    };
    uint8_t hidden = n->visible ^ 1u;
    if (c->device_id == n->cfg.device_id && c->journal_id == n->journal_id)
        r.acked_seq = n->acked_seq;
    (void)easy_sync_result_encode(&r, NULL, n->cfg.record_bytes, n->result[hidden],
                                  EASY_SYNC_RESULT_MAX_WORDS);
    memcpy(n->held, regs, sizeof n->held);
    n->held_valid = 1;
    n->busy = 1;
    n->visible = hidden;
}

int easy_sync_node_write_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, const uint16_t *in)
{
    easy_sync_command_t c;
    int exception;
    if (addr < CORE_FIRST || addr > CORE_LAST) return EASY_SYNC_EX_ILLEGAL_ADDRESS;
    exception = easy_sync_command_parse(addr, qty, in, n->cfg.record_bytes, &c);
    if (exception < 0) exception = EASY_SYNC_EX_ILLEGAL_VALUE;
    lock(n);
    if (!n->running) {
        exception = EASY_SYNC_EX_BUSY;
    } else if (exception) {
        /* Refused without touching RESULT. */
    } else if (n->held_valid && !memcmp(n->held, in, TOKEN_WORDS * sizeof *in)) {
        /* A repeat is only echoed; the token must not change its meaning. */
        if (memcmp(n->held, in, sizeof n->held)) exception = EASY_SYNC_EX_ILLEGAL_VALUE;
    } else if (n->busy) {
        exception = EASY_SYNC_EX_BUSY;
    } else {
        accept(n, &c, in);
    }
    unlock(n);
    return exception;
}

void easy_sync_node_set_app_state(easy_sync_node_t *n, uint16_t state)
{
    lock(n);
    n->app_state = state;
    n->fast_status[0] = state;
    unlock(n);
}

/* ---- worker ------------------------------------------------------------- */
/* Takes over the journal state and publishes it. Returns 0 while the store is
 * recovering: the last published state then stays visible. */
static int refresh(easy_sync_node_t *n)
{
    easy_sync_store_status_t s;
    easy_sync_status_t status = {0};
    easy_sync_fast_status_t fast = {0};
    uint16_t status_regs[EASY_SYNC_STATUS_WORDS], fast_regs[EASY_SYNC_FAST_STATUS_WORDS];
    int err;
    memset(&s, 0, sizeof s);
    err = n->cfg.store->get_status(n->cfg.store_ctx, &s);
    if (err == EASY_SYNC_STORE_NOT_READY) return 0;
    n->open = err == EASY_SYNC_STORE_OK && s.journal_id != 0 && s.record_bytes == n->cfg.record_bytes;
    if (!n->open) {
        memset(&s, 0, sizeof s);
        s.flags = EASY_SYNC_FLAG_STORAGE_ERROR;
        s.free_records = EASY_SYNC_FREE_RECORDS_UNKNOWN;
    } else {
        if (s.journal_id != n->committed_journal) {
            n->committed_journal = s.journal_id;
            n->committed = 0;
        }
        if (s.newest_seq > n->committed) {
            /* Durable but not visible yet. */
            if (n->cfg.on_committed) n->cfg.on_committed(n->cfg.hook_ctx, s.newest_seq);
            n->committed = s.newest_seq;
        }
    }
    n->journal = s;

    status.capabilities = EASY_SYNC_CAP_FAST_STATUS;
    status.device_id = n->cfg.device_id;
    status.journal_id = s.journal_id;
    status.oldest_seq = s.oldest_seq;
    status.newest_seq = s.newest_seq;
    status.acked_seq = s.acked_seq;
    status.schema_id = n->cfg.schema_id;
    status.record_bytes = n->cfg.record_bytes;
    status.flags = s.flags & FLAGS_MASK;
    status.free_records_estimate = s.free_records;
    fast.flags = status.flags;
    fast.newest_seq = s.newest_seq;
    fast.journal_cookie = easy_sync_journal_cookie(n->cfg.device_id, s.journal_id);
    (void)easy_sync_status_encode(&status, status_regs, EASY_SYNC_STATUS_WORDS);
    (void)easy_sync_fast_status_encode(&fast, fast_regs, EASY_SYNC_FAST_STATUS_WORDS);

    lock(n);
    memcpy(n->status, status_regs, sizeof n->status);
    memcpy(n->fast_status, fast_regs, sizeof n->fast_status);
    n->fast_status[0] = n->app_state;
    n->journal_id = s.journal_id;
    n->acked_seq = s.acked_seq;
    n->running = 1;
    unlock(n);
    return 1;
}

/* Reads the longest intact run from start_seq into n->records. */
static void fetch(easy_sync_node_t *n, const easy_sync_command_t *c, easy_sync_result_t *r)
{
    const easy_sync_store_t *store = n->cfg.store;
    uint64_t next = 0;
    uint16_t count = 0;
    int err = EASY_SYNC_STORE_OK;
    if (c->start_seq > n->journal.newest_seq) {
        r->result_code = EASY_SYNC_RESULT_NO_DATA;
        return;
    }
    /* Compared as a distance, so seq cannot wrap around. */
    while (count < c->max_records && count <= n->journal.newest_seq - c->start_seq) {
        err = store->read(n->cfg.store_ctx, c->start_seq + count,
                          n->records + (size_t)count * n->cfg.record_bytes);
        if (err != EASY_SYNC_STORE_OK) break;
        ++count;
    }
    if (count) {
        r->record_count = count;
        r->first_seq = c->start_seq;
        return;
    }
    r->result_code = err == EASY_SYNC_STORE_GONE ? EASY_SYNC_RESULT_GAP
                                                 : EASY_SYNC_RESULT_STORAGE_ERROR;
    if (c->start_seq < n->journal.newest_seq &&
        store->next_readable(n->cfg.store_ctx, c->start_seq + 1u, &next) == EASY_SYNC_STORE_OK &&
        next > c->start_seq && next <= n->journal.newest_seq) r->first_seq = next;
}

static void execute(easy_sync_node_t *n, const easy_sync_command_t *c, easy_sync_result_t *r)
{
    if (!n->open || c->device_id != n->cfg.device_id || c->journal_id != n->journal.journal_id) {
        r->result_code = EASY_SYNC_RESULT_WRONG_TARGET;
        return;
    }
    r->acked_seq = n->journal.acked_seq;
    if (c->flags & EASY_SYNC_CMD_HAS_ACK) {
        if (c->ack_through > n->journal.newest_seq) {
            r->result_code = EASY_SYNC_RESULT_BAD_REQUEST;
            return;
        }
        if (c->ack_through > n->journal.acked_seq) {
            int err = n->cfg.store->persist_ack(n->cfg.store_ctx, c->ack_through);
            /* The store is the only source of acked_seq. */
            if (!refresh(n) || !n->open || err != EASY_SYNC_STORE_OK ||
                n->journal.acked_seq < c->ack_through) {
                r->result_code = EASY_SYNC_RESULT_STORAGE_ERROR;
                return;
            }
            r->acked_seq = n->journal.acked_seq;
        }
    }
    if (c->max_records) fetch(n, c, r);
}

int easy_sync_node_step(easy_sync_node_t *n)
{
    easy_sync_command_t c;
    easy_sync_result_t r;
    uint8_t busy, hidden;
    if (!refresh(n)) return 0;
    lock(n);
    busy = n->busy;
    hidden = n->visible ^ 1u;
    unlock(n);
    if (!busy) return 0;

    /* Checked by write_regs, and nobody changes it while busy. */
    (void)easy_sync_command_parse(EASY_SYNC_COMMAND_BASE, EASY_SYNC_COMMAND_WORDS, n->held,
                                  n->cfg.record_bytes, &c);
    memset(&r, 0, sizeof r);
    r.gateway_epoch = c.gateway_epoch;
    r.request_id = c.request_id;
    r.device_id = c.device_id;
    r.journal_id = c.journal_id;
    execute(n, &c, &r);
    (void)easy_sync_result_encode(&r, n->records, n->cfg.record_bytes, n->result[hidden],
                                  EASY_SYNC_RESULT_MAX_WORDS);
    lock(n);
    n->visible = hidden;
    n->busy = 0;
    unlock(n);
    return 1;
}

int easy_sync_node_append(easy_sync_node_t *n, const void *record, uint64_t *seq_out)
{
    uint64_t seq = 0;
    int err;
    if (!refresh(n)) return EASY_SYNC_STORE_NOT_READY;
    if (!n->open) return EASY_SYNC_STORE_CLOSED;
    err = n->cfg.store->append(n->cfg.store_ctx, (const uint8_t *)record, &seq);
    (void)refresh(n);                /* new seq, or new error flags */
    if (err == EASY_SYNC_STORE_OK && seq_out) *seq_out = seq;
    return err;
}
#endif
