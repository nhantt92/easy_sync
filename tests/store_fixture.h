#ifndef EASY_SYNC_TEST_STORE_FIXTURE_H
#define EASY_SYNC_TEST_STORE_FIXTURE_H
/* What the node tests need from a journal store. ram_store.c implements it;
 * another store can be tested by implementing it again. */
#include <setjmp.h>
#include "easy_sync/node.h"

/* ---- power supply -------------------------------------------------------- */
typedef enum { CUT_BEFORE, CUT_TORN, CUT_AFTER } cut_mode_t;
extern jmp_buf power_env;          /* a cut jumps here, like a dead MCU */
extern int power_cut_was_write;    /* the last cut hit a write: modes differ */
extern int power_locked;           /* node lock held */
extern int power_in_callback;      /* inside the Modbus callback */
void power_arm(long point, cut_mode_t mode);   /* cut at this point, from 0 */
void power_disarm(void);
long power_points(void);           /* points passed since arm or disarm */
void power_point(void);            /* a place between two writes */

/* ---- journal ------------------------------------------------------------- */
#define FX_RECORD_BYTES 48u
#define FX_SECTORS 4u
#define FX_SLOTS   3u
#define FX_CAPACITY (FX_SECTORS * FX_SLOTS)

extern const easy_sync_store_t fx_store;       /* ctx is not used */
extern unsigned fx_calls;          /* store calls, except get_status */
extern unsigned fx_writes;         /* writes and erases that were started */
extern void (*fx_on_write)(void);  /* runs before every write */

void fx_format(uint64_t journal_id);
void fx_close(void);               /* everything not durable is gone */
int fx_open(uint64_t high_water);  /* store error; also reopens */
int fx_confirm_loss(uint64_t high_water);

typedef enum {
    FAULT_NONE, FAULT_BODY, FAULT_ACK,
    FAULT_UNSURE_WRITTEN, FAULT_UNSURE_NOT_WRITTEN
} fx_fault_t;
void fx_fault(fx_fault_t fault);   /* hits the next matching operation */
void fx_damage(uint64_t seq);
void fx_lose_from(uint64_t seq);   /* records and their traces vanish */
void fx_lose_ack(int copies);      /* 1: newest mark, 2: all marks */
void fx_make_foreign(void);
int fx_is_durable(uint64_t seq);   /* looks at the medium only */

size_t fx_medium_size(void);
void fx_medium_save(void *to);
void fx_medium_load(const void *from);
#endif
