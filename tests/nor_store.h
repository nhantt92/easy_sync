#ifndef EASY_SYNC_TEST_NOR_STORE_H
#define EASY_SYNC_TEST_NOR_STORE_H
/* The ring on the flash model, as store_fixture.h wants it and with the extras
 * of the tests of the ring itself. */
#include "nor_sim.h"

#define NOR_DEVICE  0x1122334455667788u
#define NOR_JOURNAL 0xA1A2A3A4A5A6A7A8u

extern easy_sync_nor_ring_t ring;
extern easy_sync_nor_ring_config_t ring_cfg;
extern uint8_t ring_record_bytes;  /* for ring_new, 48 */

/* New blank chip and a closed ring. meta 1..meta, a foreign sector on each side. */
void ring_new(uint32_t sector_bytes, uint16_t meta_sectors, uint16_t log_sectors);
void ring_init(void);              /* RAM is new, as after a reset */
/* With the permission to destroy what is there, whatever it is. */
void ring_create(uint64_t journal_id, uint64_t floor);
easy_sync_nor_open_t ring_open(uint64_t mark);     /* mark of the journal in use */
easy_sync_nor_open_t ring_open_unmarked(void);
easy_sync_store_status_t ring_status(void);
easy_sync_nor_ring_info_t ring_info(void);
easy_sync_nor_ring_stats_t ring_stats(void);
#endif
