#include "sim.h"

easy_sync_master_t master;
easy_sync_master_config_t sim_cfg;
uint32_t now;
uint64_t sim_elapsed;
static uint8_t batch[EASY_SYNC_PAYLOAD_MAX_BYTES];

/* ---- random -------------------------------------------------------------- */
static uint64_t random_state = 1;
void sim_seed(uint64_t seed) { random_state = seed * 0x9E3779B97F4A7C15u | 1u; }
uint64_t sim_random(void)
{
    random_state ^= random_state >> 12;
    random_state ^= random_state << 25;
    random_state ^= random_state >> 27;
    return random_state * 0x2545F4914F6CDD1Du;
}
unsigned sim_below(unsigned n) { return (unsigned)((sim_random() >> 32) % n); }

/* ---- ledger -------------------------------------------------------------- */
typedef struct { uint64_t journal, newest; uint8_t have[LEDGER_SEQS + 1], data[LEDGER_SEQS + 1][FX_RECORD_BYTES]; } book_t;
static book_t ledger[2];
static uint8_t pending_record[FX_RECORD_BYTES];
static int pending;
static uint32_t serial;

static uint64_t node_journal(void)
{
    easy_sync_store_status_t s;
    return fx_store.get_status(NULL, &s) ? 0 : s.journal_id;
}
static book_t *book(uint64_t journal)
{
    CHECK(journal == JOURNAL || journal == JOURNAL2);
    return &ledger[journal == JOURNAL2];
}
static void record_in_book(uint64_t seq)
{
    book_t *b = book(node_journal());
    CHECK(seq && seq <= LEDGER_SEQS);
    memcpy(b->data[seq], pending_record, FX_RECORD_BYTES);
    b->have[seq] = 1;
    if (seq > b->newest) b->newest = seq;
    pending = 0;
}
static void new_record(void)
{
    uint32_t crc;
    unsigned i;
    ++serial;
    for (i = 0; i < FX_RECORD_BYTES; ++i) pending_record[i] = (uint8_t)(serial * 2654435761u >> (i % 4u * 8u)) ^ (uint8_t)i;
    crc = easy_sync_crc32(pending_record, FX_RECORD_BYTES - 4u);
    memcpy(pending_record + FX_RECORD_BYTES - 4u, &crc, 4);
    pending = 1;
}
static int validate(void *ctx, uint64_t seq, const uint8_t *r, uint16_t bytes)
{
    uint32_t crc;
    (void)seq;
    CHECK(ctx == &master && bytes == FX_RECORD_BYTES);
    memcpy(&crc, r + bytes - 4u, 4);
    return crc != easy_sync_crc32(r, bytes - 4u);
}

/* ---- node ---------------------------------------------------------------- */
int node_down, node_frozen;
uint32_t node_work_ms, node_restart_ms;
unsigned node_cuts, gateway_cuts;
static uint32_t work_at, restart_at;
static int working, restarting;
uint64_t bad_from, bad_to, bad_crc_seq;
unsigned bad_crc_times;
int storage_error, next_fails;

static int is_bad(uint64_t seq) { return bad_from && seq >= bad_from && seq <= bad_to; }
static int s_status(void *ctx, easy_sync_store_status_t *s)
{
    int err = fx_store.get_status(ctx, s);
    if (!err && storage_error) s->flags |= EASY_SYNC_FLAG_STORAGE_ERROR;
    return err;
}
static int s_append(void *ctx, const uint8_t *r, uint64_t *seq) { return fx_store.append(ctx, r, seq); }
static int s_read(void *ctx, uint64_t seq, uint8_t *r)
{
    int err;
    if (is_bad(seq)) return EASY_SYNC_STORE_IO;
    err = fx_store.read(ctx, seq, r);
    if (!err && seq == bad_crc_seq && bad_crc_times) {
        if (bad_crc_times != ~0u) --bad_crc_times;
        r[5] ^= 0x40u;
    }
    return err;
}
static int s_next(void *ctx, uint64_t from, uint64_t *seq)
{
    int err;
    if (storage_error == 1 || next_fails) return EASY_SYNC_STORE_IO;   /* 2: the flag only */
    do {
        err = fx_store.next_readable(ctx, from, seq);
        if (err || !is_bad(*seq)) return err;
        from = bad_to + 1u;
    } while (from);
    return EASY_SYNC_STORE_NONE;
}
static int s_ack(void *ctx, uint64_t seq) { return fx_store.persist_ack(ctx, seq); }
static int s_maintain(void *ctx) { return fx_store.maintain(ctx); }
static const easy_sync_store_t sim_store = {s_status, s_append, s_read, s_next, s_ack, s_maintain};

int sim_node_reads(uint64_t seq)
{
    uint8_t r[FX_RECORD_BYTES];
    easy_sync_store_status_t s;
    if (node_down || fx_store.get_status(NULL, &s) || seq > s.newest_seq) return 0;
    return !is_bad(seq) && !fx_store.read(NULL, seq, r) && !validate(&master, seq, r, FX_RECORD_BYTES) &&
           !(seq == bad_crc_seq && bad_crc_times);
}
uint64_t sim_newest(void)
{
    easy_sync_store_status_t s;
    CHECK(!fx_store.get_status(NULL, &s));
    return s.newest_seq;
}
void node_off(void)
{
    power_locked = power_in_callback = 0;
    fx_close();
    node_down = 1;
    working = 0;
}
void node_boot_raw(void)
{
    rig_boot();
    node.cfg.store = &sim_store;
    node_down = working = 0;
}
static void node_boot_steps(void)
{
    uint8_t r[FX_RECORD_BYTES];
    node_boot_raw();
    CHECK(!fx_open(high_water));
    if (pending) {                               /* append was cut: is it there? */
        uint64_t seq = book(node_journal())->newest + 1u;
        if (sim_newest() >= seq && !fx_store.read(NULL, seq, r) && !memcmp(r, pending_record, sizeof r)) record_in_book(seq);
        pending = 0;
    }
    (void)easy_sync_node_step(&node);
}
static void node_cut(void)
{
    ++node_cuts;
    node_off();
    restarting = 1;
    restart_at = now + node_restart_ms;
}
void node_boot(void)
{
    restarting = 0;
    if (setjmp(power_env)) { node_cut(); return; }
    node_boot_steps();
}
int sim_append(void)
{
    static uint64_t seq;
    static int err;
    if (node_down) return -1;
    new_record();
    if (setjmp(power_env)) { node_cut(); return -1; }
    err = easy_sync_node_append(&node, pending_record, &seq);
    if (!err) record_in_book(seq);
    pending = 0;
    return err;
}
void sim_appends(unsigned count) { while (count--) CHECK(!sim_append()); }

static void node_work(void)
{
    if (restarting && (int32_t)(now - restart_at) >= 0) node_boot();
    if (node_down || node_frozen) return;
    if (node.busy && !working) { working = 1; work_at = now + node_work_ms; }
    if (working && (int32_t)(now - work_at) < 0) return;
    working = 0;
    if (setjmp(power_env)) { node_cut(); return; }
    (void)easy_sync_node_step(&node);
}

/* ---- line ---------------------------------------------------------------- */
line_t line;
line_fault_t line_next;
uint16_t line_next_address;
unsigned line_next_times;
int (*script)(uint8_t, uint16_t, uint16_t, uint16_t *);
static uint8_t late[320];
static size_t late_bytes;
sent_t sent[TRACE];
unsigned sent_count, sent_status, sent_fast, sent_command, sent_result;

static uint16_t crc16(const uint8_t *p, size_t n)
{
    unsigned crc = 0xFFFFu, i;
    while (n--) for (crc ^= *p++, i = 0; i < 8; ++i) crc = crc & 1u ? crc >> 1 ^ 0xA001u : crc >> 1;
    return (uint16_t)crc;
}
static size_t seal(uint8_t *f, size_t n)
{
    uint16_t c = crc16(f, n);
    f[n] = (uint8_t)c;
    f[n + 1] = (uint8_t)(c >> 8);
    return n + 2;
}
static uint16_t be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put_be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* Slave: request frame in, reply frame out; 0 bytes is silence. */
static size_t slave(const uint8_t *q, size_t n, uint8_t *a)
{
    static uint16_t regs[128];
    static int e;
    uint16_t addr, qty, i;
    if (n < 8 || crc16(q, n - 2) != (uint16_t)(q[n - 2] | q[n - 1] << 8) || q[0] != UNIT) return 0;
    addr = be(q + 2);
    qty = be(q + 4);
    CHECK(qty <= 125);
    memset(regs, 0, sizeof regs);
    if (q[1] == 0x10) for (i = 0; i < qty; ++i) regs[i] = be(q + 7 + 2 * i);
    e = script ? script(q[1], addr, qty, regs) : PASS;
    if (e == PASS && node_down) return 0;
    if (e == PASS) {
        if (setjmp(power_env)) { node_cut(); return 0; }
        e = bus_request(UNIT, q[1], addr, qty, regs);
    }
    if (e == SILENT) return 0;
    a[0] = UNIT;
    a[1] = q[1];
    if (e) { a[1] |= 0x80u; a[2] = (uint8_t)e; return seal(a, 3); }
    if (q[1] == 0x10) { memcpy(a + 2, q + 2, 4); return seal(a, 6); }
    a[2] = (uint8_t)(qty * 2u);
    for (i = 0; i < qty; ++i) put_be(a + 3 + 2 * i, regs[i]);
    return seal(a, 3u + 2u * qty);
}
static int roll(unsigned chance) { return chance && sim_below(1000) < chance; }
static void damage(uint8_t *f, size_t n)
{
    unsigned times = 1 + sim_below(3);
    if (n) while (times--) f[sim_below((unsigned)n)] ^= (uint8_t)(1u << sim_below(8));
}
static void pass_time(uint32_t ms) { now += ms; sim_elapsed += ms; }

/* The master's Modbus port. */
static easy_sync_io_t transact(const easy_sync_step_t *s, uint8_t *exception, uint16_t *regs, size_t *words)
{
    static uint8_t q[320], a[320];
    static size_t n, got;
    line_fault_t f = LINE_OK;
    int e;
    uint16_t i;
    q[0] = UNIT;
    q[1] = s->function;
    put_be(q + 2, s->address);
    put_be(q + 4, s->quantity);
    n = 6;
    if (s->function == 0x10) {
        q[6] = (uint8_t)(s->quantity * 2u);
        for (i = 0; i < s->quantity; ++i) put_be(q + 7 + 2 * i, s->write_regs[i]);
        n = 7u + 2u * s->quantity;
    }
    n = seal(q, n);
    if (line_next_times && (!line_next_address || line_next_address == s->address)) { --line_next_times; f = line_next; }
    if (f == PORT_FAILS || roll(line.port)) return EASY_SYNC_IO_NOT_SENT;
    if (f == LOSE_REQUEST || roll(line.lose_request)) { pass_time(100); node_work(); return EASY_SYNC_IO_TIMEOUT; }
    if (f == DAMAGE_REQUEST) q[n - 3] ^= 1u;
    if (roll(line.damage_request)) damage(q, n);
    got = slave(q, n, a);
    if (f == DOUBLE_REQUEST || roll(line.double_request)) got = slave(q, n, a);
    pass_time(3u + (uint32_t)(n + got) / 11u);   /* 115200 baud */
    if (f == LATE_REPLY || roll(line.late_reply)) {
        /* This reply comes in the next transaction, instead of that one's. */
        static uint8_t was[320];
        size_t was_bytes = late_bytes;
        memcpy(was, late, sizeof was);
        memcpy(late, a, sizeof late);
        late_bytes = got;
        memcpy(a, was, sizeof a);
        got = was_bytes;
    } else if (late_bytes) {
        memcpy(a, late, sizeof a);
        got = late_bytes;
        late_bytes = 0;
    }
    if (f == DAMAGE_REPLY && got) a[got - 3] ^= 1u;
    if (roll(line.damage_reply)) damage(a, got);
    if (f == LOSE_REPLY || roll(line.lose_reply)) got = 0;
    if (!got) { pass_time(100); return EASY_SYNC_IO_TIMEOUT; }
    if (got < 5 || crc16(a, got - 2) != (uint16_t)(a[got - 2] | a[got - 1] << 8) || a[0] != UNIT ||
        (a[1] & 0x7F) != s->function) return EASY_SYNC_IO_BAD_FRAME;
    if (a[1] & 0x80) { *exception = a[2]; return EASY_SYNC_IO_EXCEPTION; }
    e = s->function == 0x10 ? got == 8 && !memcmp(a + 2, q + 2, 4) : got == 5u + a[2] && a[2] == s->quantity * 2u;
    if (!e) return EASY_SYNC_IO_BAD_FRAME;
    *words = s->function == 0x10 ? 0 : s->quantity;
    for (i = 0; i < *words; ++i) regs[i] = be(a + 3 + 2 * i);
    return EASY_SYNC_IO_OK;
}

/* ---- checks at every COMMAND --------------------------------------------- */
#define TOKENS 8192u
static uint16_t token[TOKENS][EASY_SYNC_COMMAND_WORDS];
void sim_new_tokens(void) { memset(token, 0, sizeof token); }
static void check_command(const easy_sync_step_t *s, easy_sync_command_t *c)
{
    const gw_journal_t *j;
    uint16_t *t;
    CHECK(s->address == EASY_SYNC_COMMAND_BASE);
    CHECK(!easy_sync_command_parse(s->address, s->quantity, s->write_regs, FX_RECORD_BYTES, c));
    CHECK(sim_state() == EASY_SYNC_MASTER_SEND);
    j = gw_find(c->device_id, c->journal_id);
    CHECK(j && c->device_id == sim_cfg.device_id && gw_db.current == (uint32_t)(j - gw_db.journal) + 1u);
    CHECK(j->state.halt == EASY_SYNC_HALT_NONE ||
          (j->state.halt == EASY_SYNC_HALT_RECHECK && c->max_records == 1 && !c->flags));
    CHECK(c->ack_through <= gw_contiguous(j));
    CHECK(c->gateway_epoch <= gw_db.epoch);
    /* A read of what was handled before stays inside one open gap, except the
     * single record VERIFY looks at. */
    if (c->start_seq && c->start_seq <= j->state.through && !(c->max_records == 1 && gw_record(j, c->start_seq))) {
        uint32_t i;
        for (i = 0; i < j->gaps && j->gap[i].gap.to < c->start_seq; ++i) {}
        CHECK(i < j->gaps && !j->gap[i].gap.resolved && j->gap[i].gap.from <= c->start_seq &&
              c->max_records - 1u <= j->gap[i].gap.to - c->start_seq);
    }
    t = token[(c->gateway_epoch * 8191u + c->request_id) % TOKENS];
    if (!memcmp(t, s->write_regs, 12)) CHECK(!memcmp(t, s->write_regs, EASY_SYNC_COMMAND_WORDS * 2u));
    memcpy(t, s->write_regs, EASY_SYNC_COMMAND_WORDS * 2u);
}
/* The first table of design section 2.1: which state may send what. */
static void check_allowed(uint16_t address)
{
    easy_sync_master_state_t state = sim_state();
    int waiting = state == EASY_SYNC_MASTER_WAIT_RESULT, fast = 0, status = 0;
    switch (state) {
    case EASY_SYNC_MASTER_IDLE: case EASY_SYNC_MASTER_HALTED: fast = status = 1; break;
    case EASY_SYNC_MASTER_WAIT_RESULT: fast = status = master.slow; break;
    case EASY_SYNC_MASTER_STORE_FAULT: fast = 1; break;
    case EASY_SYNC_MASTER_DISCOVER: case EASY_SYNC_MASTER_STORAGE_FAULT: case EASY_SYNC_MASTER_UNBOUND:
    case EASY_SYNC_MASTER_INCOMPATIBLE: case EASY_SYNC_MASTER_OFFLINE: status = 1; break;
    default: break;
    }
    switch (address) {
    case EASY_SYNC_STATUS_BASE: CHECK(status); break;
    case EASY_SYNC_FAST_STATUS_BASE: CHECK(fast); break;
    case EASY_SYNC_COMMAND_BASE: CHECK(state == EASY_SYNC_MASTER_SEND); break;
    default: CHECK(address == EASY_SYNC_RESULT_BASE && waiting); break;
    }
}
/* What the node reclaimed must be stored, or given up. */
int database_restored;
static void check_node_keeps(void)
{
    uint64_t journal = node_down ? 0 : node_journal(), seq, newest;
    const gw_journal_t *j;
    const book_t *b;
    if (database_restored || !journal || !(j = gw_find(DEVICE, journal))) return;
    b = book(journal);
    newest = sim_newest() < b->newest ? sim_newest() : b->newest;
    for (seq = 1; seq <= newest; ++seq) {
        uint8_t r[FX_RECORD_BYTES];
        uint32_t i;
        if (!b->have[seq] || gw_record(j, seq) || fx_store.read(NULL, seq, r) != EASY_SYNC_STORE_GONE) continue;
        for (i = 0; i < j->gaps && !(j->gap[i].gap.from <= seq && seq <= j->gap[i].gap.to); ++i) {}
        CHECK(i < j->gaps);
    }
}

/* ---- gateway ------------------------------------------------------------- */
unsigned events[64];
easy_sync_event_t last_event[64];
int resolve_may_lose;
static void on_event(void *ctx, const easy_sync_event_t *e)
{
    CHECK(ctx == &master && e->code > 0 && e->code < 64);
    ++events[e->code];
    last_event[e->code] = *e;
}
static void on_resolve(const gw_journal_t *j, uint64_t from, uint64_t to, int forced)
{
    uint64_t seq;
    if (forced || resolve_may_lose || node_down || j->key.journal_id != node_journal()) return;
    for (seq = from; seq <= to && seq <= sim_newest(); ++seq) CHECK(!sim_node_reads(seq));
}
easy_sync_master_state_t sim_state(void)
{
    easy_sync_master_info_t i;
    easy_sync_master_info(&master, &i);
    return i.state;
}
easy_sync_gw_state_t sim_store_state(void)
{
    static const easy_sync_gw_state_t none;
    return gw_db.current ? gw_db.journal[gw_db.current - 1].state : none;
}
void sim_forget(void)
{
    sent_count = sent_status = sent_fast = sent_command = sent_result = 0;
    memset(events, 0, sizeof events);
}
void gateway_boot(void)
{
    memset(&master, 0xA5, sizeof master);
    memset(batch, 0xA5, sizeof batch);
    CHECK(!easy_sync_master_init(&master, &sim_cfg, now));
}
static easy_sync_step_kind_t step(void)
{
    static uint16_t regs[125];
    static easy_sync_step_t s, again;
    static uint8_t exception;
    static size_t words;
    static easy_sync_io_t io;
    node_work();
    easy_sync_master_next(&master, now, &s);
    easy_sync_master_next(&master, now, &again);
    CHECK(!memcmp(&s, &again, sizeof s));
    if (s.kind == EASY_SYNC_STEP_WAIT) {
        uint32_t wait = s.at_ms - now;
        CHECK(wait > 0 && wait <= sim_cfg.status_period_ms + 30000u);
        CHECK(easy_sync_master_done(&master, now, s.ticket, EASY_SYNC_IO_OK, 0, regs, 0) == EASY_SYNC_ERR_ARG);
        pass_time(wait);
        return s.kind;
    }
    if (s.kind == EASY_SYNC_STEP_STORE) {
        CHECK(!easy_sync_master_run_store(&master, now));
        if (gw_db.current) gw_check(&gw_db.journal[gw_db.current - 1]);
        gw_point();
        return s.kind;
    }
    {
        sent_t *t = &sent[sent_count++ % TRACE];
        memset(t, 0, sizeof *t);
        t->at = now;
        t->address = s.address;
        t->quantity = s.quantity;
        check_allowed(s.address);
        if (s.address == EASY_SYNC_STATUS_BASE) ++sent_status;
        else if (s.address == EASY_SYNC_FAST_STATUS_BASE) ++sent_fast;
        else if (s.address == EASY_SYNC_RESULT_BASE) ++sent_result;
        else { ++sent_command; check_command(&s, &t->cmd); check_node_keeps(); }
    }
    CHECK(easy_sync_master_run_store(&master, now) == EASY_SYNC_ERR_ARG);
    exception = 0;
    words = 0;
    gw_point();
    io = transact(&s, &exception, regs, &words);
    sent[(sent_count - 1) % TRACE].reply = io == EASY_SYNC_IO_EXCEPTION ? 100 + exception : (int)io;
    gw_point();
    CHECK(easy_sync_master_done(&master, now, s.ticket + 1u, io, exception, regs, words) == EASY_SYNC_ERR_ARG);
    CHECK(!easy_sync_master_done(&master, now, s.ticket, io, exception, regs, words));
    return s.kind;
}
easy_sync_step_kind_t sim_step(void)
{
    if (setjmp(gw_env)) { ++gateway_cuts; gateway_boot(); return EASY_SYNC_STEP_WAIT; }
    return step();
}
void sim_run(uint32_t ms)
{
    uint64_t end = sim_elapsed + ms;
    while (sim_elapsed < end) (void)sim_step();
}
int sim_settled(void)
{
    easy_sync_master_info_t i;
    easy_sync_master_info(&master, &i);
    return i.state == EASY_SYNC_MASTER_IDLE && !node_down && i.journal_id == node_journal() &&
           i.store.through == sim_newest() && i.store.cursor == node.acked_seq && !master.status_now;
}
/* For a failed test: the marks and the last transactions. */
void sim_dump(void)
{
    easy_sync_master_info_t i;
    unsigned n;
    easy_sync_master_info(&master, &i);
    fprintf(stderr, "now %u state %d through %llu cursor %llu newest %llu acked %llu gaps %u halt %d\n", now,
            (int)i.state, (unsigned long long)i.store.through, (unsigned long long)i.store.cursor,
            (unsigned long long)i.status.newest_seq, (unsigned long long)i.status.acked_seq, i.store.open_gaps,
            i.store.halt);
    for (n = sent_count > 30 ? sent_count - 30 : 0; n < sent_count; ++n) {
        const sent_t *t = &sent[n % TRACE];
        fprintf(stderr, "  %u %04x/%u rid %u start %llu ack %llu/%u max %u -> %d\n", t->at, t->address, t->quantity,
                t->cmd.request_id, (unsigned long long)t->cmd.start_seq, (unsigned long long)t->cmd.ack_through,
                t->cmd.flags, t->cmd.max_records, t->reply);
    }
    for (n = 0; n < 64; ++n) if (events[n]) fprintf(stderr, "  event %u x%u\n", n, events[n]);
}
void sim_settle(uint32_t limit)
{
    uint64_t end = sim_elapsed + limit;
    while (!sim_settled()) {
        (void)sim_step();
        if (sim_elapsed >= end) sim_dump();
        CHECK(sim_elapsed < end);
    }
    sim_check();
}
void sim_check(void)
{
    uint32_t n, i;
    for (n = 0; n < gw_db.journals; ++n) {
        const gw_journal_t *j = &gw_db.journal[n];
        const book_t *b = book(j->key.journal_id);
        uint64_t seq;
        gw_check(j);
        for (i = 0; i < j->records; ++i) {
            seq = j->record[i].seq;
            CHECK(seq <= LEDGER_SEQS && b->have[seq] && !memcmp(b->data[seq], j->record[i].data, FX_RECORD_BYTES));
        }
        for (seq = 1; seq <= j->state.through && seq <= b->newest; ++seq) {
            if (gw_record(j, seq)) continue;
            for (i = 0; i < j->gaps && !(j->gap[i].gap.from <= seq && seq <= j->gap[i].gap.to); ++i) {}
            CHECK(i < j->gaps);
        }
    }
    check_node_keeps();
}
void sim_check_no_gaps(void)
{
    const gw_journal_t *j = &gw_db.journal[gw_db.current - 1];
    sim_check();
    CHECK(j->gaps == 0 && j->records == book(j->key.journal_id)->newest);
}
void sim_start(void)
{
    static const line_t clean;
    power_disarm();
    gw_reset();
    gw_on_resolve = on_resolve;
    memset(ledger, 0, sizeof ledger);
    memset(token, 0, sizeof token);
    memset(&sim_cfg, 0, sizeof sim_cfg);
    line = clean;
    line_next_times = 0;
    line_next_address = 0;
    late_bytes = 0;
    script = NULL;
    pending = restarting = node_frozen = storage_error = next_fails = resolve_may_lose = database_restored = 0;
    bad_from = bad_to = bad_crc_seq = 0;
    bad_crc_times = 0;
    node_work_ms = 0;
    node_restart_ms = 500;
    high_water = 0;
    fx_format(JOURNAL);
    node_boot();
    sim_cfg.device_id = DEVICE;
    sim_cfg.schema_id = 1;
    sim_cfg.record_bytes = FX_RECORD_BYTES;
    sim_cfg.store = &gw_store;
    sim_cfg.batch = batch;
    sim_cfg.validate_record = validate;
    sim_cfg.on_event = on_event;
    sim_cfg.hook_ctx = &master;
    sim_cfg.status_period_ms = 30000;
    gateway_boot();
    sim_forget();
}
