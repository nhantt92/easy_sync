#ifndef EASY_SYNC_NANOMODBUS_H
#define EASY_SYNC_NANOMODBUS_H
/* An easy_sync node behind a nanoMODBUS RTU server (Easy_Sync_SPEC_v0.4
 * sections 4.4 and 9). The project supplies nanoMODBUS: the company fork,
 * which can send exception 0x06, built with
 * NMBS_SERVER_READ_WRITE_REGISTERS_DISABLED.
 *
 * One complete frame in, at most one reply out. Copies RAM only and never
 * waits, so it may run in the task that serves the bus while the worker is
 * busy with the flash. */
#include "easy_sync/node.h"
#include "nanomodbus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EASY_SYNC_NMBS_FRAME_MAX 256u

/* Supplied by the caller; the contents are private. */
typedef struct {
    nmbs_t server;
    easy_sync_node_t *node;
    const uint8_t *rx;
    uint8_t *tx;
    uint16_t rx_left, tx_length;
    uint8_t address;                 /* 0: not initialised */
} easy_sync_nmbs_t;

/* address 1..247. The node must be initialised. Returns easy_sync_err_t. */
int easy_sync_nmbs_init(easy_sync_nmbs_t *a, uint8_t address, easy_sync_node_t *node);

/* request: one frame with its CRC, as cut out by the silence on the bus.
 * Returns the length of the reply, 0 = send nothing: broadcast, another
 * address, a wrong CRC, malformed, or somebody's exception reply. */
uint16_t easy_sync_nmbs_handle(easy_sync_nmbs_t *a, const uint8_t *request, uint16_t length,
                               uint8_t reply[EASY_SYNC_NMBS_FRAME_MAX]);

#ifdef __cplusplus
}
#endif
#endif
