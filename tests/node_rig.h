#ifndef EASY_SYNC_TEST_NODE_RIG_H
#define EASY_SYNC_TEST_NODE_RIG_H
/* One node on a store fixture, reached through a small Modbus slave. */
#include "store_fixture.h"

#define DEVICE  0x1122334455667788u
#define JOURNAL 0xA1A2A3A4A5A6A7A8u
#define UNIT    5u
#define SILENT  (-1)               /* no reply on the bus */

extern easy_sync_node_t node;
extern uint64_t high_water;        /* backup SRAM, written by on_committed */
extern unsigned hook_calls;
extern void (*rig_on_committed)(uint64_t seq);   /* extra checks in the hook */
extern void (*rig_on_lock)(void);                /* the other task runs just before ... */
extern void (*rig_on_unlock)(void);              /* ... and just after a locked region */

void rig_boot(void);               /* node RAM is new, journal not open yet */
/* Modbus: 0, an exception code, or SILENT. */
int bus_request(uint8_t unit, uint8_t function, uint16_t addr, uint16_t qty, uint16_t *regs);
int bus_read(uint16_t addr, uint16_t qty, uint16_t *out);
int bus_write(uint16_t addr, uint16_t qty, const uint16_t *in);
int bus_command(const easy_sync_command_t *c);
easy_sync_status_t bus_status(void);
easy_sync_result_t bus_result(uint8_t *records); /* room for 202 bytes, or NULL */
#endif
