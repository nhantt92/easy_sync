#include "easy_sync_nanomodbus.h"
#include <string.h>

#ifndef NMBS_SERVER_READ_WRITE_REGISTERS_DISABLED
#error Function 0x17 must be compiled out: its write half would bypass the COMMAND rules
#endif

enum { FC_READ = 0x03, FC_WRITE = 0x10, READ_LENGTH = 8, WRITE_OVERHEAD = 9, WRITE_WORDS_MAX = 123 };

/* The library only ever sees one complete frame, so nothing blocks. */
static int32_t transport_read(uint8_t *buf, uint16_t count, int32_t timeout_ms, void *arg)
{
    easy_sync_nmbs_t *a = arg;
    uint16_t n = count < a->rx_left ? count : a->rx_left;
    (void)timeout_ms;
    memcpy(buf, a->rx, n);
    a->rx += n;
    a->rx_left = (uint16_t)(a->rx_left - n);
    return n;
}

static int32_t transport_write(const uint8_t *buf, uint16_t count, int32_t timeout_ms, void *arg)
{
    easy_sync_nmbs_t *a = arg;
    (void)timeout_ms;
    if (count > EASY_SYNC_NMBS_FRAME_MAX - a->tx_length) return -1;
    memcpy(a->tx + a->tx_length, buf, count);
    a->tx_length = (uint16_t)(a->tx_length + count);
    return count;
}

static nmbs_error on_read(uint16_t address, uint16_t quantity, uint16_t *out, uint8_t unit_id, void *arg)
{
    (void)unit_id;
    return (nmbs_error)easy_sync_node_read_regs(((easy_sync_nmbs_t *)arg)->node, address, quantity, out);
}

static nmbs_error on_write(uint16_t address, uint16_t quantity, const uint16_t *in, uint8_t unit_id,
                           void *arg)
{
    if (unit_id == 0) return NMBS_ERROR_NONE;     /* broadcast: no side effect */
    return (nmbs_error)easy_sync_node_write_regs(((easy_sync_nmbs_t *)arg)->node, address, quantity, in);
}

int easy_sync_nmbs_init(easy_sync_nmbs_t *a, uint8_t address, easy_sync_node_t *node)
{
    nmbs_platform_conf conf;
    nmbs_callbacks callbacks;
    if (!a || !node) return EASY_SYNC_ERR_ARG;
    memset(a, 0, sizeof *a);
    if (address < 1 || address > 247) return EASY_SYNC_ERR_VALUE;
    a->node = node;
    nmbs_platform_conf_create(&conf);
    conf.transport = NMBS_TRANSPORT_RTU;
    conf.read = transport_read;
    conf.write = transport_write;
    conf.arg = a;
    nmbs_callbacks_create(&callbacks);
    callbacks.read_holding_registers = on_read;
    callbacks.write_multiple_registers = on_write;
    callbacks.arg = a;
    if (nmbs_server_create(&a->server, address, &conf, &callbacks) != NMBS_ERROR_NONE) return EASY_SYNC_ERR_VALUE;
    nmbs_set_read_timeout(&a->server, 0);
    nmbs_set_byte_timeout(&a->server, 0);
    a->address = address;
    return EASY_SYNC_OK;
}

static uint16_t crc_of(const uint8_t *data, uint16_t length)
{
    return nmbs_crc_calc(data, length, NULL);     /* high byte is sent first */
}

static uint16_t exception(const easy_sync_nmbs_t *a, uint8_t function, int code, uint8_t *reply)
{
    uint16_t crc;
    reply[0] = a->address;
    reply[1] = (uint8_t)(function | 0x80u);
    reply[2] = (uint8_t)code;
    crc = crc_of(reply, 3);
    reply[3] = (uint8_t)(crc >> 8);
    reply[4] = (uint8_t)crc;
    return 5;
}

uint16_t easy_sync_nmbs_handle(easy_sync_nmbs_t *a, const uint8_t *request, uint16_t length,
                               uint8_t reply[EASY_SYNC_NMBS_FRAME_MAX])
{
    static const uint16_t nothing[1] = {0};
    uint16_t word, crc;
    uint32_t address, quantity;
    if (!a->address || length < 4 || length > EASY_SYNC_NMBS_FRAME_MAX || request[0] != a->address) return 0;
    crc = crc_of(request, (uint16_t)(length - 2u));
    if (request[length - 2] != (uint8_t)(crc >> 8) || request[length - 1] != (uint8_t)crc) return 0;
    /* An exception reply with our own address comes from a second node with the
     * same address. Answering it would start an endless exchange. */
    if (request[1] & 0x80u) return 0;
    if (request[1] != FC_READ && request[1] != FC_WRITE)
        return exception(a, request[1], EASY_SYNC_EX_ILLEGAL_FUNCTION, reply);
    if (request[1] == FC_READ ? length != READ_LENGTH
                              : length < WRITE_OVERHEAD || length != WRITE_OVERHEAD + (uint32_t)request[6]) return 0;

    /* A length the library would refuse by itself with the wrong code: the node
     * decides. It knows no register count of 0, so it never copies here. */
    address = (uint32_t)request[2] << 8 | request[3];
    quantity = (uint32_t)request[4] << 8 | request[5];
    if (request[1] == FC_READ && (quantity == 0 || quantity > EASY_SYNC_RESULT_MAX_WORDS))
        return exception(a, FC_READ, easy_sync_node_read_regs(a->node, (uint16_t)address, 0, &word), reply);
    if (request[1] == FC_WRITE && (quantity == 0 || quantity > WRITE_WORDS_MAX || request[6] != 2u * quantity))
        return exception(a, FC_WRITE, easy_sync_node_write_regs(a->node, (uint16_t)address, 0, nothing), reply);

    a->rx = request;
    a->rx_left = length;
    a->tx = reply;
    a->tx_length = 0;
    (void)nmbs_server_poll(&a->server);
    return a->tx_length;
}
