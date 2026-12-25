/* The RAM store of the gateway: what each transaction does, all or nothing. */
#include "gw_store.h"
#include "check.h"
#include <string.h>

static const easy_sync_gw_key_t key = {7, 9};
static easy_sync_gw_state_t st;
static easy_sync_gw_commit_t done;
static uint8_t data[4 * GW_RECORD_BYTES];

static void fill(uint64_t first, unsigned count, uint8_t salt)
{
    unsigned i;
    for (i = 0; i < count * GW_RECORD_BYTES; ++i)
        data[i] = (uint8_t)((first + i / GW_RECORD_BYTES) * 13u + i % GW_RECORD_BYTES + salt);
}
static int put(uint64_t first, unsigned count, uint8_t salt)
{
    int err;
    fill(first, count, salt);
    err = gw_store.commit_batch(NULL, &key, first, (uint16_t)count, GW_RECORD_BYTES, data, &done, &st);
    gw_check(gw_find(7, 9));
    return err;
}
static int gap(uint64_t from, uint64_t to) { return gw_store.open_gap(NULL, &key, from, to, 2, NULL, 0, &st); }
static int resolve(uint64_t from, uint64_t to) { return gw_store.resolve_gap(NULL, &key, from, to, 0, "r", "op", &st); }
static void start(void)
{
    gw_reset();
    CHECK(!gw_store.begin_journal(NULL, &key, 0, &st));
    CHECK(!st.cursor && !st.through && !st.last_record);
}
static void test_rows(void)
{
    easy_sync_gap_t g[8];
    uint32_t n;
    uint64_t seq;
    start();
    CHECK(!put(1, 4, 0) && st.cursor == 4 && st.through == 4 && done.stored == 4);
    CHECK(!put(3, 4, 0) && st.cursor == 6 && done.stored == 2);           /* overlap */
    CHECK(!gap(7, 20) && st.cursor == 6 && st.through == 20 && st.open_gaps == 1);
    CHECK(!put(21, 2, 0) && st.cursor == 6 && st.through == 22 && st.last_record == 22);
    CHECK(!put(10, 2, 0) && done.filled == 2 && st.open_gaps == 2 && st.cursor == 6);   /* split */
    CHECK(!put(7, 1, 0) && st.cursor == 7 && st.open_gaps == 2);          /* front */
    CHECK(!put(20, 1, 0) && st.open_gaps == 2);                           /* back */
    CHECK(!put(8, 2, 0) && st.cursor == 11 && st.open_gaps == 1);         /* gone */
    CHECK(!resolve(14, 15) && st.open_gaps == 2 && st.cursor == 11);      /* middle */
    CHECK(!gw_store.list_gaps(NULL, &key, 0, 0, g, 8, &n) && n == 2);
    CHECK(g[0].from == 12 && g[0].to == 13 && g[1].from == 16 && g[1].to == 19);
    CHECK(!gw_store.list_gaps(NULL, &key, 14, 1, g, 8, &n) && n == 2 && g[0].resolved && !g[1].resolved);
    CHECK(!resolve(12, 13) && st.cursor == 15);
    CHECK(!put(13, 2, 0) && done.late == 2 && !done.filled && st.cursor == 15);
    CHECK(gw_record(gw_find(7, 9), 14)->late && !gw_record(gw_find(7, 9), 11)->late);
    CHECK(!put(15, 4, 0) && done.late == 1 && done.filled == 3 && st.cursor == 18);
    CHECK(!resolve(1, 100) && st.cursor == 22 && !st.open_gaps);
    CHECK(!gw_store.prev_record(NULL, &key, 22, &seq) && seq == 21);
    CHECK(!gw_store.prev_record(NULL, &key, 13, &seq) && seq == 11);
    CHECK(!gw_store.prev_record(NULL, &key, 1, &seq) && seq == 0);
}
static void test_conflict(void)
{
    gw_db_t before;
    start();
    CHECK(!put(1, 4, 0));
    before = gw_db;
    CHECK(put(3, 4, 1) == EASY_SYNC_GW_CONFLICT && done.conflict_seq == 3);
    CHECK(!memcmp(&before, &gw_db, sizeof before));
    fill(3, 4, 0);
    data[GW_RECORD_BYTES] ^= 1;                                           /* the second one, 4 */
    CHECK(gw_store.commit_batch(NULL, &key, 3, 4, GW_RECORD_BYTES, data, &done, &st) == EASY_SYNC_GW_CONFLICT);
    CHECK(done.conflict_seq == 4 && !memcmp(&before, &gw_db, sizeof before));
    CHECK(!gw_store.set_halt(NULL, &key, EASY_SYNC_HALT_CONFLICT, 4, data, GW_RECORD_BYTES, &st));
    CHECK(st.halt == EASY_SYNC_HALT_CONFLICT && st.halt_seq == 4 && gw_find(7, 9)->halt_has_raw);
    CHECK(!gw_store.clear_halt(NULL, &key, "r", "op", &st) && st.halt == EASY_SYNC_HALT_RECHECK && st.halt_seq == 4);
}
static void test_journals(void)
{
    easy_sync_gw_key_t other = {7, 10};
    uint64_t journal, epoch;
    start();
    CHECK(!put(1, 3, 0));
    CHECK(!gw_store.begin_journal(NULL, &key, 9, &st) && st.newest_seen == 9);
    CHECK(!gw_store.begin_journal(NULL, &other, 2, &st) && st.cursor == 0 && st.newest_seen == 2);
    CHECK(!gw_store.load(NULL, 7, &journal, &st) && journal == 10);
    CHECK(!gw_store.begin_journal(NULL, &key, 0, &st) && st.cursor == 3 && st.newest_seen == 9);
    CHECK(!gw_store.load(NULL, 7, &journal, &st) && journal == 9);
    CHECK(!gw_store.load(NULL, 8, &journal, &st) && journal == 0);
    CHECK(!gw_store.new_epoch(NULL, &epoch) && epoch == 1 && !gw_store.new_epoch(NULL, &epoch) && epoch == 2);
}
static void test_end_of_range(void)
{
    start();
    CHECK(!gap(1, UINT64_MAX - 3) && !put(UINT64_MAX - 2, 3, 0));
    CHECK(st.through == UINT64_MAX && st.last_record == UINT64_MAX && st.cursor == 0);
    CHECK(!resolve(1, UINT64_MAX) && st.cursor == UINT64_MAX);
    start();
    CHECK(!gap(1, UINT64_MAX) && !put(UINT64_MAX, 1, 0) && st.cursor == 0 && st.open_gaps == 1);
}
static int one_of_each(int op)
{
    uint64_t e;
    switch (op) {
    case 0: return put(5, 2, 0);
    case 1: return gap(5, 6);
    case 2: return resolve(3, 3);
    case 3: return gw_store.set_halt(NULL, &key, 1, 2, NULL, 0, &st);
    case 4: return gw_store.begin_journal(NULL, &key, 99, &st);
    default: return gw_store.new_epoch(NULL, &e);
    }
}
static void prepare(void)
{
    start();
    CHECK(!put(1, 2, 0) && !gap(3, 3) && !put(4, 1, 0));
}
static void test_atomic(void)
{
    static gw_db_t before, after;
    static int op, k;                            /* kept across longjmp */
    volatile int cuts = 0;
    for (op = 0; op < 6; ++op) {
        prepare();
        before = gw_db;
        CHECK(!one_of_each(op));
        after = gw_db;
        CHECK(memcmp(&before, &after, sizeof before));
        for (k = 0; k < 3; ++k) {
            prepare();
            gw_fault((gw_fault_t)k, 0, 1);
            CHECK(one_of_each(op) == (k == GW_FAIL ? EASY_SYNC_GW_FAILED : EASY_SYNC_GW_UNSURE));
            CHECK(!memcmp(&gw_db, k == GW_UNSURE_WRITTEN ? &after : &before, sizeof before));
        }
        for (k = 0; k < 2; ++k) {
            prepare();
            if (!setjmp(gw_env)) {
                gw_arm(k);
                (void)one_of_each(op);
                CHECK(0);
            }
            ++cuts;
            CHECK(!memcmp(&gw_db, k ? &after : &before, sizeof before));
        }
    }
    CHECK(cuts == 12);
}
int main(void)
{
    test_rows();
    test_conflict();
    test_journals();
    test_end_of_range();
    test_atomic();
    printf("gateway store: ok\n");
    return 0;
}
