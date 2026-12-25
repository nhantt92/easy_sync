#ifndef EASY_SYNC_TEST_GW_STORE_H
#define EASY_SYNC_TEST_GW_STORE_H
/* Gateway store in RAM. Each transaction works on a draft that replaces the
 * durable part in one go, like a database commit. */
#include <setjmp.h>
#include "easy_sync/master.h"

#define GW_RECORD_BYTES 48u
#define GW_RECORDS  600u
#define GW_GAPS     80u
#define GW_JOURNALS 3u

typedef struct { uint64_t seq; uint8_t late, data[GW_RECORD_BYTES]; } gw_record_t;
typedef struct { easy_sync_gap_t gap; uint8_t has_raw, raw[GW_RECORD_BYTES]; char operator_name[16]; } gw_gap_t;
typedef struct {
    easy_sync_gw_key_t key;
    easy_sync_gw_state_t state;
    uint32_t records, gaps;
    uint8_t halt_has_raw, halt_raw[GW_RECORD_BYTES];
    uint32_t clears;
    gw_record_t record[GW_RECORDS];             /* ascending seq */
    gw_gap_t gap[GW_GAPS];                      /* ascending from */
} gw_journal_t;
typedef struct {
    uint64_t epoch;
    uint32_t journals, current;                 /* current: index + 1 */
    gw_journal_t journal[GW_JOURNALS];
} gw_db_t;

extern gw_db_t gw_db;                           /* the durable part */
extern const easy_sync_gw_store_t gw_store;
void gw_reset(void);
gw_journal_t *gw_find(uint64_t device_id, uint64_t journal_id);
const gw_record_t *gw_record(const gw_journal_t *j, uint64_t seq);
uint64_t gw_contiguous(const gw_journal_t *j);  /* counted from the rows */
void gw_check(const gw_journal_t *j);           /* marks against rows */

typedef enum { GW_FAIL, GW_UNSURE_WRITTEN, GW_UNSURE_NOT_WRITTEN } gw_fault_t;
void gw_fault(gw_fault_t fault, unsigned skip, unsigned times);   /* after `skip` calls */
extern unsigned gw_calls;
extern int gw_read_only;                        /* every write fails, reads work */

/* Power: jumps to gw_env at this point, from 0; before or after a commit. */
extern jmp_buf gw_env;
void gw_arm(long point);
void gw_point(void);
long gw_points(void);
extern void (*gw_on_resolve)(const gw_journal_t *j, uint64_t from, uint64_t to, int forced);
#endif
