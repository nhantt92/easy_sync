#include "easy_sync/master.h"

#ifndef EASY_SYNC_DISABLE_MASTER
#include <string.h>

/* Timers hold the time something is due. One that has passed is pulled along
 * with the clock, so an old one never looks like a future one. */
enum { T_WAIT, T_FAST, T_STATUS, T_DEADLINE, T_GAP, T_LIMIT, T_ACK, T_SPIN, T_SCAN, T_RESCAN, T_AUX,
       T_COUNT };
/* T_WAIT: next step of the current state. T_AUX: port, or storing a halt. */
typedef char timers_fit[(int)T_COUNT == (int)EASY_SYNC_MASTER_TIMERS ? 1 : -1];

enum { JOB_NONE, JOB_FAST, JOB_STATUS, JOB_COMMAND, JOB_RESULT };
enum { OP_NONE, OP_LOAD, OP_EPOCH, OP_BATCH, OP_VERIFY, OP_PREV, OP_GAP, OP_SCAN, OP_CHECK, OP_RESOLVE,
       OP_SEEN, OP_HALT, OP_UNHALT, OP_CLEAR };
enum { FOR_FETCH, FOR_ACK, FOR_VERIFY, FOR_SCAN };
enum { CONFIRM_NONE, CONFIRM_DEVICE, CONFIRM_JOURNAL, CONFIRM_BEHIND };
/* Life of a resolve request. */
enum { RESOLVE_NONE, RESOLVE_NEW, RESOLVE_READ, RESOLVE_STATUS, RESOLVE_FORCED };

#define CONFIRM_MS     1000u
#define LINE_FAILS     3u
#define GAP_READS      4u            /* the first one and 3 retries */
#define VERIFY_READS   4u            /* the newest record and 3 others */
#define SPIN_LIMIT     3u
#define MAX_PERIOD_MS  604800000u

/* ---- time ---------------------------------------------------------------- */
static uint32_t backoff(uint8_t *step)
{
    static const uint32_t ms[3] = {1000u, 2000u, 5000u};
    uint32_t wait = ms[*step];
    if (*step < 2u) ++*step;
    return wait;
}
static int passed(uint32_t now, uint32_t due) { return (int32_t)(now - due) >= 0; }
static int due(const easy_sync_master_t *m, uint32_t now, int t) { return passed(now, m->timer[t]); }
/* As due(); when not, *at becomes no later than the timer. */
static int due_or_wait(const easy_sync_master_t *m, uint32_t now, int t, uint32_t *at)
{
    if (due(m, now, t)) return 1;
    if (!passed(m->timer[t], *at)) *at = m->timer[t];
    return 0;
}

/* ---- events and progress ------------------------------------------------- */
static void emit(const easy_sync_master_t *m, easy_sync_event_code_t code, uint64_t from, uint64_t to,
                 uint32_t detail)
{
    easy_sync_event_t e;
    if (!m->cfg.on_event) return;
    e.code = code;
    e.journal_id = m->journal_id;
    e.from = from;
    e.to = to;
    e.detail = detail;
    m->cfg.on_event(m->cfg.hook_ctx, &e);
}
/* For a state that lasts: told once until something else happens. */
static void alarm_once(easy_sync_master_t *m, easy_sync_event_code_t code, uint64_t from, uint32_t detail)
{
    if (m->alarm == (uint32_t)code) return;
    m->alarm = (uint32_t)code;
    emit(m, code, from, 0, detail);
}
static void progressed(easy_sync_master_t *m)
{
    m->idle_commands = m->idle_discovers = 0;
    m->spin_told = 0;
}
static void raise_high(easy_sync_master_t *m, uint64_t *high, uint64_t value)
{
    if (value > *high) { *high = value; progressed(m); }
}
static void look_for_progress(easy_sync_master_t *m)
{
    raise_high(m, &m->high_newest, m->status.newest_seq);
    raise_high(m, &m->high_acked, m->status.acked_seq);
    if (!m->loaded) return;
    raise_high(m, &m->high_through, m->st.through);
    raise_high(m, &m->high_cursor, m->st.cursor);
}
static void tell_spinning(easy_sync_master_t *m)
{
    if (m->spin_told) return;
    m->spin_told = 1;
    emit(m, EASY_SYNC_EV_NO_PROGRESS, 0, 0, 0);
}

/* ---- changes of state ---------------------------------------------------- */
static void set_state(easy_sync_master_t *m, easy_sync_master_state_t state, uint32_t wait_until)
{
    if (m->state != (uint8_t)state) m->wait_step = 0;
    m->state = (uint8_t)state;
    m->timer[T_WAIT] = wait_until;
}
static void drop_command(easy_sync_master_t *m)
{
    m->cmd_active = m->slow = m->epoch_retry = 0;
}
/* The node may have restarted, or what it said cannot be trusted. */
static void detach(easy_sync_master_t *m)
{
    drop_command(m);
    m->attached = 0;
    m->retry_check = 0;                          /* read again, the count stays */
    m->scan_active = 0;
    if (m->resolve_stage == RESOLVE_STATUS) m->resolve_stage = RESOLVE_READ;
}
static void discover(easy_sync_master_t *m, uint32_t now)
{
    uint32_t wait = 0;
    detach(m);
    m->status_now = 0;
    if (m->idle_discovers < SPIN_LIMIT + 2u) ++m->idle_discovers;
    if (m->idle_discovers >= SPIN_LIMIT) {
        uint8_t step = (uint8_t)(m->idle_discovers - SPIN_LIMIT);
        wait = backoff(&step);
        tell_spinning(m);
    }
    set_state(m, EASY_SYNC_MASTER_DISCOVER, now + wait);
}
static void incompatible(easy_sync_master_t *m, uint32_t now)
{
    detach(m);
    set_state(m, EASY_SYNC_MASTER_INCOMPATIBLE, now + m->cfg.status_period_ms);
    alarm_once(m, EASY_SYNC_EV_INCOMPATIBLE, 0, 0);
}
/* The right token, but an answer the specification does not allow. */
static void bad_reply(easy_sync_master_t *m, uint32_t now)
{
    if (++m->bad_replies >= LINE_FAILS) { m->bad_replies = 0; incompatible(m, now); }
    else discover(m, now);
}
static void halted(easy_sync_master_t *m, uint32_t now, uint64_t seq, uint8_t kind)
{
    detach(m);
    set_state(m, EASY_SYNC_MASTER_HALTED, now);
    alarm_once(m, EASY_SYNC_EV_HALTED, seq, kind);
}
/* index: place of the node's record in the batch, or -1. */
static void halt(easy_sync_master_t *m, uint32_t now, uint8_t kind, uint64_t seq, int index)
{
    m->halt_pending = kind;
    m->halt_seq = seq;
    m->halt_raw = index >= 0;
    m->halt_index = index >= 0 ? (uint16_t)index : 0;
    m->halt_step = 0;
    m->timer[T_AUX] = now;
    m->alarm = 0;
    halted(m, now, seq, kind);
}
static int is_halted(const easy_sync_master_t *m)
{
    return m->halt_pending || m->st.halt == EASY_SYNC_HALT_CONFLICT || m->st.halt == EASY_SYNC_HALT_SEQ_BEHIND;
}
static void store_answered(easy_sync_master_t *m, int err)
{
    uint8_t bad = err != EASY_SYNC_GW_OK && err != EASY_SYNC_GW_CONFLICT;
    if (bad == m->store_bad) return;
    m->store_bad = bad;
    emit(m, bad ? EASY_SYNC_EV_STORE_FAULT : EASY_SYNC_EV_STORE_OK, 0, 0, 0);
}
/* Same as a restart of the gateway: only what the store says counts. */
static void store_fault(easy_sync_master_t *m, uint32_t now)
{
    detach(m);
    m->loaded = m->fresh = 0;
    m->retry_active = 0;
    set_state(m, EASY_SYNC_MASTER_STORE_FAULT, now + backoff(&m->store_step));
}

/* ---- commands ------------------------------------------------------------ */
static void encode_command(easy_sync_master_t *m)
{
    m->cmd.gateway_epoch = m->epoch;
    m->cmd.request_id = m->request_id;
    (void)easy_sync_command_encode(&m->cmd, m->cmd_regs, EASY_SYNC_COMMAND_WORDS);
}
static void send_command(easy_sync_master_t *m, uint32_t now, uint8_t purpose, uint64_t start, uint16_t max)
{
    memset(&m->cmd, 0, sizeof m->cmd);
    m->cmd.device_id = m->cfg.device_id;
    m->cmd.journal_id = m->journal_id;
    m->cmd.start_seq = start;
    m->cmd.max_records = max;
    if (purpose <= FOR_ACK) {
        if (m->st.cursor > m->status.acked_seq && due(m, now, T_ACK)) {
            m->cmd.flags = EASY_SYNC_CMD_HAS_ACK;
            m->cmd.ack_through = m->st.cursor;
        }
        if (m->idle_commands < SPIN_LIMIT + 2u) ++m->idle_commands;
        if (m->idle_commands >= SPIN_LIMIT) {
            uint8_t step = (uint8_t)(m->idle_commands - SPIN_LIMIT);
            m->timer[T_SPIN] = now + backoff(&step);
        }
    }
    m->purpose = purpose;
    m->cmd_newest = m->status.newest_seq;
    m->cmd_active = 1;
    m->head_only = m->slow = m->slow_step = m->mismatches = m->epoch_retry = 0;
    m->timer[T_DEADLINE] = now + m->cfg.command_deadline_ms;
    set_state(m, EASY_SYNC_MASTER_SEND, now);
    if (!m->epoch || m->request_id == UINT32_MAX) { m->op = OP_EPOCH; return; }
    ++m->request_id;
    encode_command(m);
}
static uint16_t at_most(uint16_t max, uint64_t distance)   /* distance + 1 records are there */
{
    return distance < max ? (uint16_t)(distance + 1u) : max;
}

/* ---- verify -------------------------------------------------------------- */
static void verified(easy_sync_master_t *m, uint32_t now)
{
    if (m->st.halt == EASY_SYNC_HALT_RECHECK) { m->op = OP_UNHALT; return; }
    m->attached = 1;
    m->alarm = 0;
    m->timer[T_RESCAN] = now;
    set_state(m, EASY_SYNC_MASTER_IDLE, now);
}
static void verify_newest(easy_sync_master_t *m, uint32_t now)
{
    m->verify_recheck = 0;
    m->verify_tries = 0;
    m->verify_seq = m->st.last_record;
    if (m->verify_seq <= m->status.acked_seq) verified(m, now);
}
static void start_verify(easy_sync_master_t *m, uint32_t now)
{
    set_state(m, EASY_SYNC_MASTER_VERIFY, now);
    if (m->st.halt == EASY_SYNC_HALT_RECHECK && m->st.halt_seq) {
        m->verify_recheck = 1;
        m->verify_seq = m->st.halt_seq;
    } else {
        verify_newest(m, now);
    }
}
static void verify_unreadable(easy_sync_master_t *m, uint32_t now)
{
    /* Not proven to be gone, so the conflict still stands. */
    if (m->verify_recheck) { halt(m, now, EASY_SYNC_HALT_CONFLICT, m->verify_seq, -1); return; }
    set_state(m, EASY_SYNC_MASTER_VERIFY, now);
    if (++m->verify_tries < VERIFY_READS) { m->op = OP_PREV; return; }
    emit(m, EASY_SYNC_EV_VERIFY_SKIPPED, m->st.last_record, 0, 0);
    verified(m, now);
}

/* ---- judging a STATUS ---------------------------------------------------- */
/* Heavy conclusions need two STATUS reads that agree, at least 1 s apart,
 * because a late reply of an earlier request looks like a fresh one. */
static int confirmed(easy_sync_master_t *m, uint32_t now, uint8_t kind, uint64_t value)
{
    int twice = m->confirm_kind == kind && m->confirm_value == value;
    detach(m);
    m->confirm_kind = twice ? CONFIRM_NONE : kind;
    m->confirm_value = value;
    if (!twice) set_state(m, EASY_SYNC_MASTER_DISCOVER, now + CONFIRM_MS);
    return twice;
}
/* With a valid STATUS, and again after the store was loaded. */
static void judge(easy_sync_master_t *m, uint32_t now)
{
    const easy_sync_status_t *s = &m->status;
    int backlog;
    if (!m->loaded) { set_state(m, EASY_SYNC_MASTER_LOAD, now); m->op = OP_LOAD; return; }
    if (s->journal_id != m->journal_id) {
        if (m->journal_id && m->allowed_journal != s->journal_id) {
            if (!confirmed(m, now, CONFIRM_JOURNAL, s->journal_id)) return;
            m->allowed_journal = s->journal_id;
        }
        detach(m);
        set_state(m, EASY_SYNC_MASTER_LOAD, now);
        m->op = OP_LOAD;
        return;
    }
    m->allowed_journal = 0;
    m->journal_told = 0;
    if (s->newest_seq > m->journal_newest) m->journal_newest = s->newest_seq;
    if (is_halted(m)) {
        m->confirm_kind = CONFIRM_NONE;
        halted(m, now, m->halt_pending ? m->halt_seq : m->st.halt_seq,
               m->halt_pending ? m->halt_pending : m->st.halt);
        return;
    }
    if (m->st.through > s->newest_seq) {
        if (confirmed(m, now, CONFIRM_BEHIND, 0)) halt(m, now, EASY_SYNC_HALT_SEQ_BEHIND, 0, -1);
        return;
    }
    m->confirm_kind = CONFIRM_NONE;
    if (s->acked_seq <= m->st.through) m->behind_told = 0;
    else if (!m->behind_told) {
        m->behind_told = 1;
        emit(m, EASY_SYNC_EV_STORE_BEHIND, m->st.through, s->acked_seq, 0);
    }
    look_for_progress(m);
    backlog = s->newest_seq > m->st.through;
    m->seen_due = backlog && m->backlog && s->newest_seq > m->st.newest_seen;
    m->backlog = backlog != 0;
    if (m->cmd_active) return;                   /* a slow command goes on */
    if (!m->attached) start_verify(m, now);
    else set_state(m, EASY_SYNC_MASTER_IDLE, now);
}
static void on_status(easy_sync_master_t *m, uint32_t now, const uint16_t *regs, size_t words)
{
    easy_sync_status_t s;
    uint8_t had_error = m->have_status && (m->status.flags & EASY_SYNC_FLAG_STORAGE_ERROR);
    m->status_now = 0;
    m->timer[T_STATUS] = now + m->cfg.status_period_ms;
    m->timer[T_FAST] = now + m->cfg.fast_period_ms;
    if (easy_sync_status_decode(regs, words, &s) || s.schema_id != m->cfg.schema_id ||
        s.record_bytes != m->cfg.record_bytes) { incompatible(m, now); return; }
    if (m->online != 1u) { m->online = 1; m->alarm = 0; emit(m, EASY_SYNC_EV_ONLINE, 0, 0, 0); }
    if (s.device_id != m->cfg.device_id) {
        if (m->state == EASY_SYNC_MASTER_UNBOUND) detach(m);
        else if (!confirmed(m, now, CONFIRM_DEVICE, s.device_id)) return;
        set_state(m, EASY_SYNC_MASTER_UNBOUND, now + m->cfg.status_period_ms);
        alarm_once(m, EASY_SYNC_EV_UNBOUND, s.device_id, 0);
        return;
    }
    if (!s.journal_id) {
        uint32_t wait;
        detach(m);
        m->have_status = m->fresh = 0;
        if (m->state != EASY_SYNC_MASTER_STORAGE_FAULT) m->wait_step = 0;
        m->state = EASY_SYNC_MASTER_STORAGE_FAULT;
        wait = backoff(&m->wait_step);
        m->timer[T_WAIT] = now + wait;
        alarm_once(m, EASY_SYNC_EV_STORAGE_FAULT, 0, 0);
        return;
    }
    if (m->have_status && s.journal_id == m->status.journal_id && s.newest_seq < m->status.newest_seq) {
        emit(m, EASY_SYNC_EV_SEQ_REGRESSED, m->status.newest_seq, s.newest_seq, 0);
        detach(m);
    }
    if (had_error && !(s.flags & EASY_SYNC_FLAG_STORAGE_ERROR)) m->timer[T_RESCAN] = now;
    m->status = s;
    m->have_status = m->fresh = 1;
    judge(m, now);
}
static void on_fast(easy_sync_master_t *m, uint32_t now, const uint16_t *regs, size_t words)
{
    easy_sync_fast_status_t f;
    int same;
    (void)easy_sync_fast_status_decode(regs, words, &f);
    m->fast = f;
    same = m->have_status &&
           f.journal_cookie == easy_sync_journal_cookie(m->cfg.device_id, m->status.journal_id);
    if (same && f.newest_seq >= m->status.newest_seq) {
        m->status.newest_seq = f.newest_seq;
        if (f.newest_seq > m->journal_newest && m->status.journal_id == m->journal_id)
            m->journal_newest = f.newest_seq;
        look_for_progress(m);
        if (f.flags != m->status.flags) m->status_now = 1;
    } else if (m->state != EASY_SYNC_MASTER_STORE_FAULT) {
        discover(m, now);                        /* STATUS decides */
    }
}

/* ---- an unreadable record after `through` -------------------------------- */
static void unreadable(easy_sync_master_t *m, uint32_t now, uint64_t seq, uint8_t reason, uint64_t next)
{
    if (!m->retry_active || m->retry_seq != seq) {
        m->retry_active = 1;
        m->retry_seq = seq;
        m->retry_count = m->retry_flagged = m->retry_told = 0;
    }
    if (m->retry_count < GAP_READS) ++m->retry_count;
    m->retry_reason = reason;
    m->retry_known = next != 0;
    m->retry_to = next ? next - 1u : m->cmd_newest;
    m->retry_check = 1;
    m->status_now = 1;
    m->timer[T_GAP] = now + m->cfg.gap_retry_ms;
}
/* In IDLE with the STATUS that was read after the failure. */
static void decide_gap(easy_sync_master_t *m, uint32_t now)
{
    int open;
    m->retry_check = 0;
    if (m->retry_known && m->retry_reason != EASY_SYNC_GAP_BAD_RECORD &&
        m->retry_to >= m->status.newest_seq) { bad_reply(m, now); return; }
    if (m->status.flags & EASY_SYNC_FLAG_STORAGE_ERROR) {
        if (!m->retry_told) emit(m, EASY_SYNC_EV_STORAGE_WAIT, m->retry_seq, 0, 0);
        if (!m->retry_told) m->timer[T_LIMIT] = now + m->cfg.storage_wait_ms;
        m->retry_told = m->retry_flagged = 1;
        open = m->retry_known && (m->retry_reason == EASY_SYNC_GAP_RECLAIMED || due(m, now, T_LIMIT));
    } else {
        if (m->retry_flagged) { m->retry_flagged = 0; m->retry_count = 1; }
        open = m->retry_reason == EASY_SYNC_GAP_RECLAIMED || m->retry_count >= GAP_READS;
    }
    if (open) m->op = OP_GAP;
}

/* ---- reading open gaps again --------------------------------------------- */
static void start_scan(easy_sync_master_t *m, uint64_t from, uint64_t to)
{
    m->scan_active = 1;
    m->scan_found = 0;
    m->scan_tries = 0;
    m->scan_at = from;
    m->scan_end = to;
}
static void end_scan(easy_sync_master_t *m, uint32_t now)
{
    m->scan_active = 0;
    if (m->resolve_stage == RESOLVE_READ) {
        m->resolve_stage = RESOLVE_STATUS;
        m->status_now = 1;
        m->timer[T_RESCAN] = now;                /* the other gaps after this */
    }
}
/* Nothing below `next` can be read; 0: nothing at all. */
static void scan_skip(easy_sync_master_t *m, uint32_t now, uint64_t next, int reclaimed)
{
    m->timer[T_SCAN] = now + CONFIRM_MS;
    /* Giving up cannot be undone, so one bad read is not enough for that. */
    if (m->resolve_stage == RESOLVE_READ && !reclaimed && ++m->scan_tries < GAP_READS) return;
    m->scan_tries = 0;
    m->scan_found = 0;
    if (!next || next > m->scan_end) end_scan(m, now);
    else m->scan_at = next;
}

/* ---- giving a gap up ----------------------------------------------------- */
static void resolve_over(easy_sync_master_t *m, easy_sync_event_code_t code, uint32_t detail)
{
    m->resolve_stage = RESOLVE_NONE;
    emit(m, code, m->resolve_from, m->resolve_to, detail);
}
static void resolve_step(easy_sync_master_t *m)
{
    int away = m->state == EASY_SYNC_MASTER_OFFLINE || m->state == EASY_SYNC_MASTER_STORAGE_FAULT ||
               m->state == EASY_SYNC_MASTER_UNBOUND || m->state == EASY_SYNC_MASTER_INCOMPATIBLE;
    int idle = m->state == EASY_SYNC_MASTER_IDLE;
    if (m->state == EASY_SYNC_MASTER_HALTED || (away && !m->loaded)) {
        resolve_over(m, EASY_SYNC_EV_RESOLVE_REFUSED, 0);
        return;
    }
    if (!away && !idle) return;                  /* passing, or the store is down: wait */
    if (m->resolve_stage == RESOLVE_NEW) { m->op = OP_CHECK; return; }
    if (m->resolve_stage != RESOLVE_FORCED) {
        if (idle && (m->resolve_stage == RESOLVE_READ || m->status_now)) return;
        if (idle && !(m->status.flags & EASY_SYNC_FLAG_STORAGE_ERROR)) { m->op = OP_RESOLVE; return; }
        if (!m->resolve_force) { resolve_over(m, EASY_SYNC_EV_RESOLVE_REFUSED, 0); return; }
        m->resolve_stage = RESOLVE_FORCED;
    }
    m->op = OP_RESOLVE;
}

/* ---- next ---------------------------------------------------------------- */
/* Picks the work of an idle node. Returns a job, or JOB_NONE after a change of
 * state, an op, or with nothing to do before *at. */
static int idle_work(easy_sync_master_t *m, uint32_t now, uint32_t *at)
{
    const easy_sync_status_t *s = &m->status;
    uint16_t max = easy_sync_max_records(m->cfg.record_bytes);
    int fetch, ack;
    if (m->status_now || due_or_wait(m, now, T_STATUS, at)) {
        if (!m->status_now) m->idle_discovers = 0;            /* quiet for a while */
        return JOB_STATUS;
    }
    if (m->retry_check) {
        decide_gap(m, now);
        if (m->op || m->state != EASY_SYNC_MASTER_IDLE) return JOB_NONE;
    }
    if (m->seen_due) { m->seen_due = 0; m->op = OP_SEEN; return JOB_NONE; }
    if (due_or_wait(m, now, T_FAST, at)) return JOB_FAST;
    fetch = m->st.through < s->newest_seq && (!m->retry_active || due_or_wait(m, now, T_GAP, at));
    ack = m->st.cursor > s->acked_seq && due_or_wait(m, now, T_ACK, at);
    if (fetch || ack) {
        if (m->idle_commands >= SPIN_LIMIT) tell_spinning(m);
        if (m->idle_commands < SPIN_LIMIT || due_or_wait(m, now, T_SPIN, at)) {
            if (m->retry_active && m->retry_reason == EASY_SYNC_GAP_BAD_RECORD) max = 1;
            if (fetch) send_command(m, now, FOR_FETCH, m->st.through + 1u,
                                    at_most(max, s->newest_seq - m->st.through - 1u));
            else send_command(m, now, FOR_ACK, 0, 0);
            return JOB_NONE;
        }
    }
    if (m->resolve_stage == RESOLVE_READ && !m->scan_active)
        start_scan(m, m->resolve_from, m->resolve_to);
    if (!m->scan_active && m->st.open_gaps && due_or_wait(m, now, T_RESCAN, at)) {
        m->timer[T_RESCAN] = now + m->cfg.rescan_ms;
        start_scan(m, 1, m->st.through);
    }
    if (m->scan_active && due_or_wait(m, now, T_SCAN, at)) {
        if (!m->scan_found) m->op = OP_SCAN;
        else send_command(m, now, FOR_SCAN, m->scan_at, at_most(max, m->scan_gap_to - m->scan_at));
    }
    return JOB_NONE;
}
static int choose(easy_sync_master_t *m, uint32_t now, uint32_t *at)
{
    if (m->port_bad && !due_or_wait(m, now, T_AUX, at)) return JOB_NONE;
    switch ((easy_sync_master_state_t)m->state) {
    case EASY_SYNC_MASTER_IDLE:
        return idle_work(m, now, at);
    case EASY_SYNC_MASTER_SEND:
        return due_or_wait(m, now, T_WAIT, at) ? JOB_COMMAND : JOB_NONE;
    case EASY_SYNC_MASTER_WAIT_RESULT:
        if (m->slow && (m->status_now || due_or_wait(m, now, T_STATUS, at))) return JOB_STATUS;
        if (m->slow && due_or_wait(m, now, T_FAST, at)) return JOB_FAST;
        return due_or_wait(m, now, T_WAIT, at) ? JOB_RESULT : JOB_NONE;
    case EASY_SYNC_MASTER_VERIFY:
        send_command(m, now, FOR_VERIFY, m->verify_seq, 1);
        return JOB_NONE;
    case EASY_SYNC_MASTER_HALTED:
        if (m->status_now || due_or_wait(m, now, T_STATUS, at)) return JOB_STATUS;
        return due_or_wait(m, now, T_FAST, at) ? JOB_FAST : JOB_NONE;
    case EASY_SYNC_MASTER_STORE_FAULT:
        if (due_or_wait(m, now, T_WAIT, at)) { m->op = OP_LOAD; return JOB_NONE; }
        return due_or_wait(m, now, T_FAST, at) ? JOB_FAST : JOB_NONE;
    default:
        return due_or_wait(m, now, T_WAIT, at) ? JOB_STATUS : JOB_NONE;
    }
}

static void describe(const easy_sync_master_t *m, easy_sync_step_t *out)
{
    out->kind = EASY_SYNC_STEP_TRANSACTION;
    out->ticket = m->ticket;
    out->function = 0x03;
    switch (m->job) {
    case JOB_FAST:
        out->txn_class = EASY_SYNC_TXN_FAST_STATUS;
        out->address = EASY_SYNC_FAST_STATUS_BASE;
        break;
    case JOB_STATUS:
        out->txn_class = EASY_SYNC_TXN_STATUS;
        out->address = EASY_SYNC_STATUS_BASE;
        break;
    case JOB_COMMAND:
        out->txn_class = EASY_SYNC_TXN_SYNC;
        out->address = EASY_SYNC_COMMAND_BASE;
        out->function = 0x10;
        out->write_regs = m->cmd_regs;
        break;
    default:
        out->txn_class = EASY_SYNC_TXN_SYNC;
        out->address = EASY_SYNC_RESULT_BASE;
        break;
    }
    out->quantity = m->read_words;
}
void easy_sync_master_next(easy_sync_master_t *m, uint32_t now, easy_sync_step_t *out)
{
    int t;
    memset(out, 0, sizeof *out);
    for (t = 0; t < T_COUNT; ++t)
        if (due(m, now, t)) m->timer[t] = now;
    if (m->job != JOB_NONE) { describe(m, out); return; }
    for (;;) {
        uint32_t at = now + m->cfg.status_period_ms;
        uint8_t state = m->state;
        if (!m->op && m->halt_pending && due_or_wait(m, now, T_AUX, &at)) m->op = OP_HALT;
        if (!m->op && !m->halt_pending && m->clear_reason && m->loaded && due_or_wait(m, now, T_AUX, &at))
            m->op = OP_CLEAR;
        if (!m->op && m->resolve_stage && !m->cmd_active) resolve_step(m);
        if (!m->op) m->job = (uint8_t)choose(m, now, &at);
        if (m->op) { out->kind = EASY_SYNC_STEP_STORE; return; }
        if (m->job != JOB_NONE) break;
        if (m->state != state) continue;
        out->kind = EASY_SYNC_STEP_WAIT;
        out->at_ms = at;
        return;
    }
    ++m->ticket;
    switch (m->job) {
    case JOB_FAST: m->read_words = EASY_SYNC_FAST_STATUS_WORDS; break;
    case JOB_STATUS: m->read_words = EASY_SYNC_STATUS_WORDS; break;
    case JOB_COMMAND: m->read_words = EASY_SYNC_COMMAND_WORDS; break;
    default:
        m->read_words = EASY_SYNC_RESULT_HEADER_WORDS;
        if (!m->head_only)
            m->read_words = (uint16_t)(m->read_words + (m->cmd.max_records * m->cfg.record_bytes + 1u) / 2u);
        break;
    }
    describe(m, out);
}

/* ---- results ------------------------------------------------------------- */
/* Checks the records and leaves the good ones before the first bad one. */
static uint16_t good_records(const easy_sync_master_t *m, uint64_t first, uint16_t count)
{
    uint16_t i;
    if (!m->cfg.validate_record) return count;
    for (i = 0; i < count; ++i)
        if (m->cfg.validate_record(m->cfg.hook_ctx, first + i, m->cfg.batch + (size_t)i * m->cfg.record_bytes,
                                   m->cfg.record_bytes)) break;
    return i;
}
static void take_records(easy_sync_master_t *m, uint32_t now, const easy_sync_result_t *r)
{
    uint16_t good = good_records(m, r->first_seq, r->record_count);
    uint64_t bad = r->first_seq + good;          /* only used when good < count */
    m->batch_first = r->first_seq;
    m->batch_count = good;
    set_state(m, EASY_SYNC_MASTER_IDLE, now);
    if (m->purpose == FOR_VERIFY) {
        set_state(m, EASY_SYNC_MASTER_VERIFY, now);
        if (good) m->op = OP_VERIFY; else verify_unreadable(m, now);
        return;
    }
    if (good) m->op = OP_BATCH;
    if (good == r->record_count) return;
    if (m->purpose == FOR_FETCH) {
        unreadable(m, now, bad, EASY_SYNC_GAP_BAD_RECORD, 0);
        m->retry_known = 1;
        m->retry_to = bad;
    } else if (!good) {
        scan_skip(m, now, bad + 1u, 0);            /* wraps to 0: nothing after it */
    }                                            /* else it is first in the next scan read */
}
static void take_failure(easy_sync_master_t *m, uint32_t now, const easy_sync_result_t *r)
{
    int gap = r->result_code == EASY_SYNC_RESULT_GAP;
    set_state(m, EASY_SYNC_MASTER_IDLE, now);
    if (m->purpose == FOR_VERIFY) verify_unreadable(m, now);
    else if (m->purpose == FOR_SCAN) scan_skip(m, now, r->first_seq, gap);
    else unreadable(m, now, m->cmd.start_seq,
                    gap ? EASY_SYNC_GAP_RECLAIMED : EASY_SYNC_GAP_UNREADABLE, r->first_seq);
}
static void on_result(easy_sync_master_t *m, uint32_t now, const uint16_t *regs, size_t words)
{
    easy_sync_result_t r;
    int has_ack = (m->cmd.flags & EASY_SYNC_CMD_HAS_ACK) != 0, acked, fetch = m->cmd.max_records != 0;
    int empty, later;
    (void)easy_sync_result_decode_header(regs, words, &r);
    if (r.result_code == EASY_SYNC_RESULT_IDLE) { discover(m, now); return; }
    if (r.gateway_epoch != m->cmd.gateway_epoch || r.request_id != m->cmd.request_id ||
        r.device_id != m->cmd.device_id || r.journal_id != m->cmd.journal_id) {
        if (++m->mismatches >= LINE_FAILS) discover(m, now);
        else set_state(m, EASY_SYNC_MASTER_SEND, now + m->cfg.busy_poll_ms);
        return;
    }
    if (r.result_code == EASY_SYNC_RESULT_BUSY) {
        m->head_only = 1;
        m->timer[T_WAIT] = now + m->cfg.busy_poll_ms;
        if (!due(m, now, T_DEADLINE)) return;
        m->slow = 1;
        m->timer[T_WAIT] = now + backoff(&m->slow_step);
        if (!m->slow_told) emit(m, EASY_SYNC_EV_NODE_SLOW, 0, 0, 0);
        m->slow_told = 1;
        return;
    }
    if (r.record_count > m->cmd.max_records) { bad_reply(m, now); return; }
    if (r.record_count && m->head_only) { m->head_only = 0; m->timer[T_WAIT] = now; return; }

    acked = !has_ack || r.acked_seq >= m->cmd.ack_through;
    empty = !r.record_count && !r.first_seq;
    later = !r.record_count && (!r.first_seq || r.first_seq > m->cmd.start_seq);
    switch (r.result_code) {
    case EASY_SYNC_RESULT_OK:
        if (!acked || (fetch ? !r.record_count || r.first_seq != m->cmd.start_seq : !empty)) break;
        if (easy_sync_result_decode(regs, words, m->cfg.record_bytes, &r, m->cfg.batch,
                                    EASY_SYNC_PAYLOAD_MAX_BYTES)) break;
        goto finished;
    case EASY_SYNC_RESULT_NO_DATA:
        if (!fetch || !empty || !acked) break;
        discover(m, now);
        return;
    case EASY_SYNC_RESULT_WRONG_TARGET:
        if (!empty || r.acked_seq) break;
        discover(m, now);
        return;
    case EASY_SYNC_RESULT_BAD_REQUEST:
        if (!empty || !has_ack) break;
        discover(m, now);
        return;
    case EASY_SYNC_RESULT_GAP:
        if (!fetch || !later || !acked || r.acked_seq < m->cmd.start_seq) break;
        goto finished;
    case EASY_SYNC_RESULT_STORAGE_ERROR:
        if (acked ? !fetch || !later : !empty) break;
        goto finished;
    default:
        break;
    }
    bad_reply(m, now);
    return;

finished:
    m->bad_replies = 0;
    m->slow_told = 0;
    drop_command(m);
    m->status.acked_seq = r.acked_seq;
    look_for_progress(m);
    if (!acked) {                                /* the mark, not a record */
        m->timer[T_ACK] = now + m->cfg.gap_retry_ms;
        if (!m->ack_told) emit(m, EASY_SYNC_EV_ACK_FAILED, m->cmd.ack_through, 0, 0);
        m->ack_told = 1;
        set_state(m, EASY_SYNC_MASTER_IDLE, now);
        return;
    }
    if (has_ack) m->ack_told = 0;
    if (r.record_count) take_records(m, now, &r);
    else if (fetch) take_failure(m, now, &r);
    else set_state(m, EASY_SYNC_MASTER_IDLE, now);
}

/* ---- replies ------------------------------------------------------------- */
static void no_reply(easy_sync_master_t *m, uint32_t now)
{
    if (m->state == EASY_SYNC_MASTER_OFFLINE) {
        m->timer[T_WAIT] = now + backoff(&m->offline_step);
        return;
    }
    if (++m->fails < LINE_FAILS) return;         /* the same request again */
    m->fails = 0;
    detach(m);
    m->status_now = 0;
    m->confirm_kind = CONFIRM_NONE;
    set_state(m, EASY_SYNC_MASTER_OFFLINE, now + backoff(&m->offline_step));
    if (m->online != 2u) emit(m, EASY_SYNC_EV_OFFLINE, 0, 0, 0);
    m->online = 2;
}
static void on_exception(easy_sync_master_t *m, uint32_t now, int job, uint8_t code)
{
    if (job == JOB_FAST && m->state == EASY_SYNC_MASTER_STORE_FAULT) return;
    if (job == JOB_COMMAND && code == EASY_SYNC_EX_BUSY) {
        m->timer[T_WAIT] = now + m->cfg.busy_poll_ms;
        if (!due(m, now, T_DEADLINE)) return;
        if (!m->slow_told) emit(m, EASY_SYNC_EV_NODE_SLOW, 0, 0, 0);
        m->slow_told = 1;
        discover(m, now);
    } else if (job == JOB_COMMAND && code == EASY_SYNC_EX_ILLEGAL_VALUE && !m->epoch_retry) {
        m->epoch_retry = 1;                      /* an epoch used before */
        m->op = OP_EPOCH;
    } else if (code != EASY_SYNC_EX_BUSY) {
        incompatible(m, now);
    } else if (job == JOB_STATUS) {              /* the node is recovering */
        detach(m);
        m->status_now = 0;
        set_state(m, EASY_SYNC_MASTER_DISCOVER, now);
        m->timer[T_WAIT] = now + backoff(&m->wait_step);
    } else {
        discover(m, now);
    }
}
int easy_sync_master_done(easy_sync_master_t *m, uint32_t now, uint32_t ticket, easy_sync_io_t io,
                          uint8_t exception, const uint16_t *regs, size_t words)
{
    int job = m->job;
    if (job == JOB_NONE || ticket != m->ticket) return EASY_SYNC_ERR_ARG;
    m->job = JOB_NONE;
    if (io == EASY_SYNC_IO_NOT_SENT) {
        if (!m->port_bad) { m->port_step = 0; emit(m, EASY_SYNC_EV_PORT_ERROR, 0, 0, 0); }
        m->port_bad = 1;
        m->timer[T_AUX] = now + backoff(&m->port_step);
        return EASY_SYNC_OK;
    }
    m->port_bad = 0;
    if (io == EASY_SYNC_IO_EXCEPTION && exception) {
        m->fails = 0;
        if (job == JOB_FAST) m->timer[T_FAST] = now + m->cfg.fast_period_ms;
        on_exception(m, now, job, exception);
        return EASY_SYNC_OK;
    }
    if (io != EASY_SYNC_IO_OK || (job == JOB_COMMAND ? words != 0 : !regs || words != m->read_words)) {
        no_reply(m, now);
        return EASY_SYNC_OK;
    }
    m->fails = 0;
    if (job != JOB_STATUS) m->offline_step = 0;
    switch (job) {
    case JOB_FAST:
        m->timer[T_FAST] = now + m->cfg.fast_period_ms;
        on_fast(m, now, regs, words);
        break;
    case JOB_STATUS:
        on_status(m, now, regs, words);
        break;
    case JOB_COMMAND:                            /* a hint only, RESULT proves it */
        set_state(m, EASY_SYNC_MASTER_WAIT_RESULT, now + m->cfg.result_delay_ms);
        break;
    default:
        on_result(m, now, regs, words);
        break;
    }
    return EASY_SYNC_OK;
}

/* ---- store steps --------------------------------------------------------- */
/* These may fail without a reload after it, so m->st changes only on success. */
static int save_halt(easy_sync_master_t *m, const easy_sync_gw_key_t *key)
{
    easy_sync_gw_state_t st;
    const uint8_t *raw = m->halt_raw ? m->cfg.batch + (size_t)m->halt_index * m->cfg.record_bytes : NULL;
    int err = m->cfg.store->set_halt(m->cfg.store_ctx, key, m->halt_pending, m->halt_seq, raw,
                                     m->cfg.record_bytes, &st);
    if (err) return err;
    m->st = st;
    m->halt_pending = 0;
    return 0;
}
static int save_clear(easy_sync_master_t *m, const easy_sync_gw_key_t *key)
{
    easy_sync_gw_state_t st;
    int err = m->cfg.store->clear_halt(m->cfg.store_ctx, key, m->clear_reason, m->clear_operator, &st);
    if (err) return err;
    m->st = st;
    m->clear_reason = NULL;
    m->alarm = 0;
    emit(m, EASY_SYNC_EV_HALT_CLEARED, m->st.halt_seq, 0, 0);
    return 0;
}
/* Nothing remembered about one journal may be used on another. */
static void switch_journal(easy_sync_master_t *m, uint32_t now, uint64_t journal)
{
    if (journal == m->journal_id) return;
    if (m->resolve_stage && m->journal_id) resolve_over(m, EASY_SYNC_EV_RESOLVE_NOT_FOUND, 0);
    m->journal_id = journal;
    m->journal_newest = 0;
    m->high_through = m->high_cursor = m->high_acked = m->high_newest = 0;
    m->retry_active = m->ack_told = m->behind_told = m->backlog = m->seen_due = 0;
    m->timer[T_ACK] = now;
    progressed(m);
}
static int load(easy_sync_master_t *m, uint32_t now)
{
    const easy_sync_gw_store_t *store = m->cfg.store;
    void *ctx = m->cfg.store_ctx;
    easy_sync_gw_key_t key;
    easy_sync_gw_state_t old;
    uint64_t journal = 0;
    int err = 0;
    key.device_id = m->cfg.device_id;
    key.journal_id = m->journal_id;
    /* What belongs to the old journal goes first. */
    if (m->halt_pending) err = save_halt(m, &key);
    if (!err && m->clear_reason) err = save_clear(m, &key);
    memset(&old, 0, sizeof old);
    if (!err) err = store->load(ctx, m->cfg.device_id, &journal, &old);
    if (err) return err;
    switch_journal(m, now, journal);
    if (m->store_bad && journal) {               /* can it write again? */
        key.journal_id = journal;
        err = store->begin_journal(ctx, &key, 0, &old);
        if (err) return err;
    }
    m->st = old;
    m->loaded = 1;
    if (!m->fresh) {
        set_state(m, EASY_SYNC_MASTER_DISCOVER, now);
        return 0;
    }
    if (m->status.journal_id != journal && (!journal || m->allowed_journal == m->status.journal_id)) {
        if (journal && !m->journal_told) {
            uint64_t newest = old.newest_seen > m->journal_newest ? old.newest_seen : m->journal_newest;
            m->journal_told = 1;                 /* told before it is stored, so never lost */
            if (newest > old.cursor) emit(m, EASY_SYNC_EV_JOURNAL_LOST, old.cursor, newest, 0);
            emit(m, EASY_SYNC_EV_JOURNAL_CHANGED, journal, m->status.journal_id, 0);
        }
        key.journal_id = m->status.journal_id;
        m->loaded = 0;
        err = store->begin_journal(ctx, &key, m->status.newest_seq, &m->st);
        if (err) return err;
        m->loaded = 1;
        switch_journal(m, now, key.journal_id);
    }
    judge(m, now);
    return 0;
}
static int store_records(easy_sync_master_t *m, uint32_t now, const easy_sync_gw_key_t *key, int op)
{
    easy_sync_gw_commit_t c;
    easy_sync_gw_state_t st;
    uint64_t last = m->batch_first + m->batch_count - 1u;
    int err;
    memset(&c, 0, sizeof c);
    err = m->cfg.store->commit_batch(m->cfg.store_ctx, key, m->batch_first, m->batch_count,
                                     m->cfg.record_bytes, m->cfg.batch, &c, &st);
    if (err == EASY_SYNC_GW_CONFLICT) {
        halt(m, now, EASY_SYNC_HALT_CONFLICT, c.conflict_seq, (int)(c.conflict_seq - m->batch_first));
        return err;
    }
    if (err) return err;
    m->st = st;
    if (c.filled) { progressed(m); emit(m, EASY_SYNC_EV_GAP_FILLED, m->batch_first, last, c.filled); }
    if (c.late) emit(m, EASY_SYNC_EV_LATE_RECORD, m->batch_first, last, c.late);
    if (m->retry_active && m->st.through >= m->retry_seq) m->retry_active = m->retry_check = 0;
    if (op == OP_VERIFY) {
        if (m->verify_recheck) verify_newest(m, now); else verified(m, now);
    } else if (m->purpose == FOR_SCAN) {
        m->scan_tries = 0;
        if (last >= m->scan_end) end_scan(m, now);
        else { m->scan_at = last + 1u; m->scan_found = last < m->scan_gap_to; }
    }
    return 0;
}
static int run(easy_sync_master_t *m, uint32_t now, int op)
{
    const easy_sync_gw_store_t *store = m->cfg.store;
    void *ctx = m->cfg.store_ctx;
    easy_sync_gw_key_t key;
    easy_sync_gap_t gap;
    uint64_t seq = 0;
    uint32_t count = 0;
    int err;
    key.device_id = m->cfg.device_id;
    key.journal_id = m->journal_id;
    switch (op) {
    case OP_LOAD:
        return load(m, now);
    case OP_EPOCH:
        err = store->new_epoch(ctx, &m->epoch);
        if (err) { m->epoch = 0; return err; }
        m->request_id = 1;
        encode_command(m);
        return 0;
    case OP_BATCH:
    case OP_VERIFY:
        return store_records(m, now, &key, op);
    case OP_PREV:
        err = store->prev_record(ctx, &key, m->verify_seq, &seq);
        if (err) return err;
        m->verify_seq = seq;
        if (seq <= m->status.acked_seq) {
            emit(m, EASY_SYNC_EV_VERIFY_SKIPPED, m->st.last_record, 0, 0);
            verified(m, now);
        }
        return 0;
    case OP_GAP: {
        int raw = m->retry_reason == EASY_SYNC_GAP_BAD_RECORD;
        uint32_t open = m->st.open_gaps;
        err = store->open_gap(ctx, &key, m->retry_seq, m->retry_to, m->retry_reason,
                              raw ? m->cfg.batch : NULL, raw ? m->cfg.record_bytes : 0, &m->st);
        if (err) return err;
        m->retry_active = 0;
        if (!open) m->timer[T_RESCAN] = now + m->cfg.rescan_ms;
        emit(m, EASY_SYNC_EV_GAP_OPENED, m->retry_seq, m->retry_to, m->retry_reason);
        return 0;
    }
    case OP_SCAN:
        err = store->list_gaps(ctx, &key, m->scan_at, 0, &gap, 1, &count);
        if (err) return err;
        if (!count || gap.from > m->scan_end) { end_scan(m, now); return 0; }
        if (gap.from > m->scan_at) m->scan_at = gap.from;
        m->scan_gap_to = gap.to < m->scan_end ? gap.to : m->scan_end;
        m->scan_found = 1;
        return 0;
    case OP_CHECK:
        err = store->list_gaps(ctx, &key, m->resolve_from, 0, &gap, 1, &count);
        if (err) return err;
        if (!count || gap.from > m->resolve_from || gap.to < m->resolve_to) {
            resolve_over(m, EASY_SYNC_EV_RESOLVE_NOT_FOUND, 0);
        } else if (m->state == EASY_SYNC_MASTER_IDLE && !(m->status.flags & EASY_SYNC_FLAG_STORAGE_ERROR)) {
            m->resolve_stage = RESOLVE_READ;
            m->scan_active = 0;
        } else {
            m->resolve_stage = RESOLVE_STATUS;   /* cannot be read: force or refuse */
        }
        return 0;
    case OP_RESOLVE: {
        int forced = m->resolve_stage == RESOLVE_FORCED;
        err = store->resolve_gap(ctx, &key, m->resolve_from, m->resolve_to, forced, m->resolve_reason,
                                 m->resolve_operator, &m->st);
        /* Unsure: read again and repeat; what is resolved already stays so. */
        if (err) { if (!forced) m->resolve_stage = RESOLVE_READ; return err; }
        resolve_over(m, EASY_SYNC_EV_RESOLVE_DONE, (uint32_t)forced);
        return 0;
    }
    case OP_SEEN:
        return store->begin_journal(ctx, &key, m->status.newest_seq, &m->st);
    case OP_UNHALT:
        err = store->set_halt(ctx, &key, EASY_SYNC_HALT_NONE, 0, NULL, 0, &m->st);
        if (!err) verified(m, now);
        return err;
    case OP_HALT:
        return save_halt(m, &key);
    default:                                     /* OP_CLEAR */
        err = save_clear(m, &key);
        if (!err && m->state == EASY_SYNC_MASTER_HALTED) {
            progressed(m);
            discover(m, now);
        }
        return err;
    }
}
int easy_sync_master_run_store(easy_sync_master_t *m, uint32_t now)
{
    int op = m->op, err;
    if (op == OP_NONE || m->job != JOB_NONE) return EASY_SYNC_ERR_ARG;
    m->op = OP_NONE;
    err = run(m, now, op);
    store_answered(m, err);
    if (!err) {
        if (op != OP_LOAD && op != OP_SCAN && op != OP_PREV && op != OP_CHECK) m->store_step = 0;
        look_for_progress(m);
    } else if (err != EASY_SYNC_GW_CONFLICT) {
        if (op == OP_HALT || op == OP_CLEAR) m->timer[T_AUX] = now + backoff(&m->halt_step);
        else store_fault(m, now);
    }
    return EASY_SYNC_OK;
}

/* ---- calls of the application -------------------------------------------- */
static int set_periods(easy_sync_master_config_t *c)
{
    uint32_t *const value[8] = {&c->fast_period_ms, &c->status_period_ms, &c->result_delay_ms, &c->busy_poll_ms,
                                &c->command_deadline_ms, &c->gap_retry_ms, &c->storage_wait_ms, &c->rescan_ms};
    static const uint32_t standard[8] = {1000u, 30000u, 10u, 20u, 2000u, 10000u, 600000u, 3600000u};
    int i;
    for (i = 0; i < 8; ++i) {
        if (!*value[i]) *value[i] = standard[i];
        if (*value[i] > MAX_PERIOD_MS) return EASY_SYNC_ERR_VALUE;
    }
    return EASY_SYNC_OK;
}
static void restart(easy_sync_master_t *m, uint32_t now)
{
    int t;
    for (t = 0; t < T_COUNT; ++t) m->timer[t] = now;
    m->state = EASY_SYNC_MASTER_DISCOVER;
}
int easy_sync_master_init(easy_sync_master_t *m, const easy_sync_master_config_t *cfg, uint32_t now)
{
    const easy_sync_gw_store_t *s;
    easy_sync_master_config_t c;
    if (!m || !cfg || !cfg->store || !cfg->batch) return EASY_SYNC_ERR_ARG;
    s = cfg->store;
    if (!s->new_epoch || !s->load || !s->begin_journal || !s->commit_batch || !s->open_gap || !s->resolve_gap ||
        !s->set_halt || !s->clear_halt || !s->prev_record || !s->list_gaps) return EASY_SYNC_ERR_ARG;
    c = *cfg;
    if (!easy_sync_max_records(c.record_bytes) || set_periods(&c)) return EASY_SYNC_ERR_VALUE;
    memset(m, 0, sizeof *m);
    m->cfg = c;
    restart(m, now);
    return EASY_SYNC_OK;
}
int easy_sync_master_bind(easy_sync_master_t *m, uint64_t device_id, uint32_t now)
{
    easy_sync_master_config_t cfg;
    uint64_t epoch;
    uint32_t request_id, ticket;
    if (!m) return EASY_SYNC_ERR_ARG;
    if (m->job != JOB_NONE || m->op != OP_NONE || m->halt_pending || m->clear_reason || m->resolve_stage)
        return EASY_SYNC_ERR_VALUE;
    cfg = m->cfg;
    epoch = m->epoch;
    request_id = m->request_id;
    ticket = m->ticket;
    memset(m, 0, sizeof *m);
    m->cfg = cfg;
    m->cfg.device_id = device_id;
    m->epoch = epoch;                            /* tokens are never used twice */
    m->request_id = request_id;
    m->ticket = ticket;
    restart(m, now);
    return EASY_SYNC_OK;
}
int easy_sync_master_resolve_gap(easy_sync_master_t *m, uint64_t from, uint64_t to, int force,
                                 const char *reason, const char *operator_name)
{
    if (!m || !reason || !operator_name) return EASY_SYNC_ERR_ARG;
    if (!from || to < from || m->resolve_stage) return EASY_SYNC_ERR_VALUE;
    m->resolve_stage = RESOLVE_NEW;
    m->resolve_from = from;
    m->resolve_to = to;
    m->resolve_force = force != 0;
    m->resolve_reason = reason;
    m->resolve_operator = operator_name;
    return EASY_SYNC_OK;
}
int easy_sync_master_clear_halt(easy_sync_master_t *m, const char *reason, const char *operator_name)
{
    if (!m || !reason || !operator_name) return EASY_SYNC_ERR_ARG;
    if (!m->loaded || !is_halted(m) || m->clear_reason) return EASY_SYNC_ERR_VALUE;
    m->clear_reason = reason;
    m->clear_operator = operator_name;
    return EASY_SYNC_OK;
}
void easy_sync_master_info(const easy_sync_master_t *m, easy_sync_master_info_t *out)
{
    memset(out, 0, sizeof *out);
    out->state = (easy_sync_master_state_t)m->state;
    if (m->op != OP_NONE && m->state == EASY_SYNC_MASTER_IDLE) out->state = EASY_SYNC_MASTER_COMMIT;
    out->blocked = m->loaded && m->st.open_gaps != 0;
    out->ack_pending = m->loaded && m->have_status && m->st.cursor > m->status.acked_seq;
    out->halt_saved = !m->halt_pending;
    out->journal_id = m->journal_id;
    out->store = m->st;
    out->status = m->status;
    out->fast = m->fast;
}
#endif
