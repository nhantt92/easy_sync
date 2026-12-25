#include "gw_store.h"
#include "check.h"
#include <string.h>

gw_db_t gw_db;
static gw_db_t draft;
unsigned gw_calls;
int gw_read_only;
static gw_fault_t fault;
static unsigned fault_skip, fault_times;
jmp_buf gw_env;
static long cut_at = -1, points;
void (*gw_on_resolve)(const gw_journal_t *, uint64_t, uint64_t, int);

void gw_arm(long point) { cut_at = point; points = 0; }
long gw_points(void) { return points; }
void gw_point(void)
{
    if (points++ == cut_at) { cut_at = -1; longjmp(gw_env, 1); }
}
void gw_fault(gw_fault_t f, unsigned skip, unsigned times) { fault = f; fault_skip = skip; fault_times = times; }
void gw_reset(void)
{
    memset(&gw_db, 0, sizeof gw_db);
    gw_calls = 0;
    fault_times = 0;
    gw_read_only = 0;
    gw_on_resolve = NULL;
    gw_arm(-1);
}

/* ---- transactions -------------------------------------------------------- */
static int failing(gw_fault_t *kind)
{
    if (!fault_times) return 0;
    if (fault_skip) { --fault_skip; return 0; }
    if (fault_times != ~0u) --fault_times;
    *kind = fault;
    return 1;
}
static void begin(void) { ++gw_calls; draft = gw_db; }
static int commit(easy_sync_gw_state_t *state)
{
    easy_sync_gw_state_t good;
    gw_fault_t kind;
    if (state) { good = *state; memset(state, 0xA5, sizeof *state); }   /* garbage unless OK */
    gw_point();                                  /* draft is lost */
    if (gw_read_only) return EASY_SYNC_GW_FAILED;
    if (failing(&kind)) {
        if (kind == GW_UNSURE_WRITTEN) gw_db = draft;
        return kind == GW_FAIL ? EASY_SYNC_GW_FAILED : EASY_SYNC_GW_UNSURE;
    }
    gw_db = draft;
    gw_point();                                  /* durable, caller not told */
    if (state) *state = good;
    return EASY_SYNC_GW_OK;
}
static int read_fails(void)
{
    gw_fault_t kind;
    ++gw_calls;
    return failing(&kind);
}

/* ---- rows ---------------------------------------------------------------- */
static gw_journal_t *find_in(gw_db_t *db, uint64_t device, uint64_t journal)
{
    uint32_t i;
    for (i = 0; i < db->journals; ++i)
        if (db->journal[i].key.device_id == device && db->journal[i].key.journal_id == journal)
            return &db->journal[i];
    return NULL;
}
gw_journal_t *gw_find(uint64_t device, uint64_t journal) { return find_in(&gw_db, device, journal); }

static uint32_t position(const gw_journal_t *j, uint64_t seq)
{
    uint32_t low = 0, high = j->records;
    while (low < high) {
        uint32_t mid = (low + high) / 2;
        if (j->record[mid].seq < seq) low = mid + 1; else high = mid;
    }
    return low;
}
const gw_record_t *gw_record(const gw_journal_t *j, uint64_t seq)
{
    uint32_t at = position(j, seq);
    return at < j->records && j->record[at].seq == seq ? &j->record[at] : NULL;
}
static gw_gap_t *gap_at(gw_journal_t *j, uint64_t seq)
{
    uint32_t i;
    for (i = 0; i < j->gaps; ++i)
        if (j->gap[i].gap.from <= seq && seq <= j->gap[i].gap.to) return &j->gap[i];
    return NULL;
}
static void insert_gap(gw_journal_t *j, const gw_gap_t *g)
{
    uint32_t i;
    CHECK(j->gaps < GW_GAPS);
    for (i = j->gaps++; i > 0 && j->gap[i - 1].gap.from > g->gap.from; --i) j->gap[i] = j->gap[i - 1];
    j->gap[i] = *g;
}
static void remove_gap(gw_journal_t *j, gw_gap_t *g)
{
    size_t at = (size_t)(g - j->gap);
    memmove(g, g + 1, (j->gaps - at - 1) * sizeof *g);
    --j->gaps;
}
static void settle(gw_journal_t *j, easy_sync_gw_state_t *out)
{
    uint32_t i;
    j->state.cursor = j->state.through;
    j->state.open_gaps = 0;
    for (i = j->gaps; i-- > 0;)
        if (!j->gap[i].gap.resolved) { ++j->state.open_gaps; j->state.cursor = j->gap[i].gap.from - 1u; }
    j->state.last_record = j->records ? j->record[j->records - 1].seq : 0;
    if (j->state.newest_seen < j->state.through) j->state.newest_seen = j->state.through;
    *out = j->state;
}

uint64_t gw_contiguous(const gw_journal_t *j)
{
    uint64_t at = 0;
    uint32_t r = 0, g = 0;
    for (;;) {
        while (r < j->records && j->record[r].seq <= at) ++r;
        while (g < j->gaps && j->gap[g].gap.to <= at) ++g;
        if (at == UINT64_MAX) return at;
        if (r < j->records && j->record[r].seq == at + 1u) at = j->record[r].seq;
        else if (g < j->gaps && j->gap[g].gap.from <= at + 1u && j->gap[g].gap.resolved) at = j->gap[g].gap.to;
        else return at;
    }
}
void gw_check(const gw_journal_t *j)
{
    uint32_t i, open = 0;
    for (i = 1; i < j->records; ++i) CHECK(j->record[i - 1].seq < j->record[i].seq);
    for (i = 0; i < j->gaps; ++i) {
        const easy_sync_gap_t *g = &j->gap[i].gap;
        uint32_t at = position(j, g->from);
        CHECK(g->from && g->from <= g->to && g->to <= j->state.through);
        if (i) CHECK(j->gap[i - 1].gap.to < g->from);
        if (!g->resolved) {
            ++open;
            CHECK(at == j->records || j->record[at].seq > g->to);
        }
    }
    CHECK(open == j->state.open_gaps);
    CHECK(j->state.cursor == gw_contiguous(j) && j->state.cursor <= j->state.through);
    CHECK(j->state.last_record == (j->records ? j->record[j->records - 1].seq : 0));
    CHECK(j->state.last_record <= j->state.through);
}

/* ---- interface ----------------------------------------------------------- */
static int new_epoch(void *ctx, uint64_t *epoch)
{
    uint64_t e;
    int err;
    (void)ctx;
    begin();
    e = ++draft.epoch;
    err = commit(NULL);
    *epoch = err ? 0xA5A5u : e;
    return err;
}
static int load(void *ctx, uint64_t device, uint64_t *journal, easy_sync_gw_state_t *state)
{
    (void)ctx;
    if (read_fails()) return EASY_SYNC_GW_FAILED;
    *journal = 0;
    if (gw_db.current && gw_db.journal[gw_db.current - 1].key.device_id == device) {
        *journal = gw_db.journal[gw_db.current - 1].key.journal_id;
        *state = gw_db.journal[gw_db.current - 1].state;
    }
    return EASY_SYNC_GW_OK;
}
static int begin_journal(void *ctx, const easy_sync_gw_key_t *key, uint64_t newest, easy_sync_gw_state_t *state)
{
    gw_journal_t *j;
    (void)ctx;
    CHECK(key->device_id && key->journal_id);
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    if (!j) {
        CHECK(draft.journals < GW_JOURNALS);
        j = &draft.journal[draft.journals++];
        j->key = *key;
    }
    draft.current = (uint32_t)(j - draft.journal) + 1u;
    if (newest > j->state.newest_seen) j->state.newest_seen = newest;
    settle(j, state);
    return commit(state);
}
static int commit_batch(void *ctx, const easy_sync_gw_key_t *key, uint64_t first, uint16_t count,
                        uint16_t record_bytes, const uint8_t *records,
                        easy_sync_gw_commit_t *done, easy_sync_gw_state_t *state)
{
    easy_sync_gw_commit_t c = {0};
    gw_journal_t *j;
    uint16_t i;
    (void)ctx;
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    CHECK(j && count && record_bytes == GW_RECORD_BYTES);
    CHECK(first && first - 1u <= j->state.through && (uint64_t)count - 1u <= UINT64_MAX - first);
    for (i = 0; i < count; ++i) {
        const uint8_t *data = records + (size_t)i * record_bytes;
        uint64_t seq = first + i;
        uint32_t at = position(j, seq);
        gw_record_t r = {0};
        if (at < j->records && j->record[at].seq == seq) {
            if (!memcmp(j->record[at].data, data, record_bytes)) continue;
            done->conflict_seq = seq;
            memset(state, 0xA5, sizeof *state);
            return EASY_SYNC_GW_CONFLICT;                /* draft is dropped */
        }
        if (seq > j->state.through) j->state.through = seq;
        else {
            gw_gap_t *g = gap_at(j, seq);
            CHECK(g);                                    /* else a hole without a row */
            if (g->gap.resolved) { r.late = 1; ++c.late; }
            else {
                gw_gap_t tail = *g;
                ++c.filled;
                tail.gap.from = seq + 1u;                /* seq < through here or tail is empty */
                if (seq == g->gap.to) {
                    if (g->gap.from == g->gap.to) remove_gap(j, g); else --g->gap.to;
                } else if (seq == g->gap.from) ++g->gap.from;
                else { g->gap.to = seq - 1u; insert_gap(j, &tail); }
            }
        }
        ++c.stored;
        r.seq = seq;
        memcpy(r.data, data, record_bytes);
        CHECK(j->records < GW_RECORDS);
        memmove(&j->record[at + 1], &j->record[at], (j->records - at) * sizeof r);
        j->record[at] = r;
        ++j->records;
    }
    settle(j, state);
    *done = c;
    return commit(state);
}
static int open_gap(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, uint64_t to, uint16_t reason,
                    const uint8_t *raw, uint16_t raw_bytes, easy_sync_gw_state_t *state)
{
    gw_journal_t *j;
    gw_gap_t g = {0};
    (void)ctx;
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    CHECK(j && from == j->state.through + 1u && from && to >= from);
    g.gap.from = from;
    g.gap.to = to;
    g.gap.reason = reason;
    if (raw) { CHECK(raw_bytes == GW_RECORD_BYTES); g.has_raw = 1; memcpy(g.raw, raw, raw_bytes); }
    insert_gap(j, &g);
    j->state.through = to;
    settle(j, state);
    return commit(state);
}
static int resolve_gap(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, uint64_t to, int forced,
                       const char *reason, const char *operator_name, easy_sync_gw_state_t *state)
{
    gw_journal_t *j;
    uint32_t i;
    (void)ctx;
    CHECK(reason && operator_name);
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    CHECK(j);
    for (i = 0; i < j->gaps; ++i) {
        gw_gap_t *g = &j->gap[i], part = *g;
        if (g->gap.resolved || g->gap.to < from || g->gap.from > to) continue;
        if (g->gap.from < from) {                        /* keep the front open */
            g->gap.to = from - 1u;
            part.gap.from = from;
            insert_gap(j, &part);
            continue;                                    /* the part comes next */
        }
        if (g->gap.to > to) {                            /* keep the back open */
            part.gap.from = to + 1u;
            g->gap.to = to;
            insert_gap(j, &part);
            g = &j->gap[i];
        }
        g->gap.resolved = 1;
        g->gap.forced = forced != 0;
        strncpy(g->operator_name, operator_name, sizeof g->operator_name - 1);
        if (gw_on_resolve) gw_on_resolve(j, g->gap.from, g->gap.to, forced);
    }
    settle(j, state);
    return commit(state);
}
static int set_halt(void *ctx, const easy_sync_gw_key_t *key, uint8_t halt, uint64_t seq, const uint8_t *raw,
                    uint16_t raw_bytes, easy_sync_gw_state_t *state)
{
    gw_journal_t *j;
    (void)ctx;
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    CHECK(j && halt != EASY_SYNC_HALT_RECHECK);
    j->state.halt = halt;
    j->state.halt_seq = seq;
    if (raw) { j->halt_has_raw = 1; CHECK(raw_bytes == GW_RECORD_BYTES); memcpy(j->halt_raw, raw, raw_bytes); }
    settle(j, state);
    return commit(state);
}
static int clear_halt(void *ctx, const easy_sync_gw_key_t *key, const char *reason, const char *operator_name,
                      easy_sync_gw_state_t *state)
{
    gw_journal_t *j;
    (void)ctx;
    CHECK(reason && operator_name);
    begin();
    j = find_in(&draft, key->device_id, key->journal_id);
    CHECK(j && j->state.halt);
    j->state.halt = EASY_SYNC_HALT_RECHECK;
    ++j->clears;
    settle(j, state);
    return commit(state);
}
static int prev_record(void *ctx, const easy_sync_gw_key_t *key, uint64_t before, uint64_t *seq)
{
    const gw_journal_t *j = gw_find(key->device_id, key->journal_id);
    uint32_t at;
    (void)ctx;
    if (read_fails()) return EASY_SYNC_GW_FAILED;
    CHECK(j);
    at = position(j, before);
    *seq = at ? j->record[at - 1].seq : 0;
    return EASY_SYNC_GW_OK;
}
static int list_gaps(void *ctx, const easy_sync_gw_key_t *key, uint64_t from, int include_resolved,
                     easy_sync_gap_t *gaps, uint32_t capacity, uint32_t *count)
{
    const gw_journal_t *j = gw_find(key->device_id, key->journal_id);
    uint32_t i;
    (void)ctx;
    if (read_fails()) return EASY_SYNC_GW_FAILED;
    CHECK(j);
    *count = 0;
    for (i = 0; i < j->gaps && *count < capacity; ++i)
        if (j->gap[i].gap.to >= from && (include_resolved || !j->gap[i].gap.resolved))
            gaps[(*count)++] = j->gap[i].gap;
    return EASY_SYNC_GW_OK;
}

const easy_sync_gw_store_t gw_store = {new_epoch, load, begin_journal, commit_batch, open_gap, resolve_gap,
                                       set_halt, clear_halt, prev_record, list_gaps};
