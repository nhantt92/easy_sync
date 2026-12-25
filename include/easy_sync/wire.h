#ifndef EASY_SYNC_WIRE_H
#define EASY_SYNC_WIRE_H
/* Register codec for wire version 0x0004 (Easy_Sync_SPEC_v0.4 section 4).
 *
 * Registers are uint16_t in host order, as Modbus stacks deliver them. Every
 * length is checked before anything is copied. On failure no output is
 * modified. No function keeps state, allocates, or does I/O. */
#include <stddef.h>
#include <stdint.h>
#include "easy_sync/easy_sync_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EASY_SYNC_MAGIC        0x4553u
#define EASY_SYNC_WIRE_VERSION 0x0004u

/* Register map: base address and length in words. */
#define EASY_SYNC_STATUS_BASE         0x5000u
#define EASY_SYNC_STATUS_WORDS        29u
#define EASY_SYNC_FAST_STATUS_BASE    0x5040u
#define EASY_SYNC_FAST_STATUS_WORDS   8u
#define EASY_SYNC_COMMAND_BASE        0x5100u
#define EASY_SYNC_COMMAND_WORDS       24u
#define EASY_SYNC_RESULT_BASE         0x5200u
#define EASY_SYNC_RESULT_HEADER_WORDS 24u
#define EASY_SYNC_RESULT_MAX_WORDS    125u    /* header + 101 payload words */
#define EASY_SYNC_PAYLOAD_MAX_BYTES   202u

/* STATUS capabilities. */
#define EASY_SYNC_CAP_FC17        0x0001u     /* always 0 */
#define EASY_SYNC_CAP_FAST_STATUS 0x0002u     /* always 1 in v0.4 */

/* STATUS and FAST_STATUS flags. */
#define EASY_SYNC_FLAG_STORAGE_ERROR 0x0001u
#define EASY_SYNC_FLAG_NEARLY_FULL   0x0002u
#define EASY_SYNC_FLAG_FULL          0x0004u
#define EASY_SYNC_FLAG_SEQ_LOST      0x0008u

#define EASY_SYNC_FREE_RECORDS_UNKNOWN 0xFFFFFFFFu

/* COMMAND flags. */
#define EASY_SYNC_CMD_HAS_ACK 0x0001u

/* RESULT result_code. */
typedef enum {
    EASY_SYNC_RESULT_OK = 0,
    EASY_SYNC_RESULT_NO_DATA = 1,
    EASY_SYNC_RESULT_BUSY = 2,
    EASY_SYNC_RESULT_GAP = 3,
    EASY_SYNC_RESULT_WRONG_TARGET = 4,
    EASY_SYNC_RESULT_BAD_REQUEST = 5,
    EASY_SYNC_RESULT_STORAGE_ERROR = 6,
    EASY_SYNC_RESULT_IDLE = 7
} easy_sync_result_code_t;

/* Modbus exception codes used by section 4.4. */
#define EASY_SYNC_EX_ILLEGAL_FUNCTION 0x01
#define EASY_SYNC_EX_ILLEGAL_ADDRESS  0x02
#define EASY_SYNC_EX_ILLEGAL_VALUE    0x03
#define EASY_SYNC_EX_BUSY             0x06

/* Codec errors are negative, so they never look like an exception code. */
typedef enum {
    EASY_SYNC_OK = 0,
    EASY_SYNC_ERR_ARG = -1,       /* null pointer */
    EASY_SYNC_ERR_SIZE = -2,      /* buffer too short, or wrong register count */
    EASY_SYNC_ERR_VALUE = -3,     /* a field is outside the specified range */
    EASY_SYNC_ERR_MAGIC = -4,     /* not an Easy_Sync node */
    EASY_SYNC_ERR_VERSION = -5    /* another wire version */
} easy_sync_err_t;

/* magic, version and reserved are handled by the codec. */
typedef struct {
    uint16_t capabilities;
    uint64_t device_id;
    uint64_t journal_id;
    uint64_t oldest_seq;
    uint64_t newest_seq;
    uint64_t acked_seq;
    uint16_t schema_id;
    uint16_t record_bytes;
    uint16_t flags;
    uint32_t free_records_estimate;
} easy_sync_status_t;

typedef struct {
    uint16_t app_state;
    uint16_t flags;
    uint64_t newest_seq;
    uint32_t journal_cookie;
} easy_sync_fast_status_t;

typedef struct {
    uint64_t gateway_epoch;
    uint32_t request_id;
    uint64_t device_id;
    uint64_t journal_id;
    uint16_t flags;
    uint64_t start_seq;
    uint64_t ack_through;
    uint16_t max_records;
} easy_sync_command_t;

typedef struct {
    uint64_t gateway_epoch;
    uint32_t request_id;
    uint64_t device_id;
    uint64_t journal_id;
    uint16_t result_code;
    uint16_t record_count;
    uint64_t first_seq;
    uint64_t acked_seq;
} easy_sync_result_t;

/* CRC-32/ISO-HDLC. */
uint32_t easy_sync_crc32(const void *data, size_t length);
/* CRC-32 of device_id || journal_id, big-endian. Detects a change only; it
 * is not an identifier. */
uint32_t easy_sync_journal_cookie(uint64_t device_id, uint64_t journal_id);
/* floor(202 / record_bytes); 0 when record_bytes is not 1..202. */
uint16_t easy_sync_max_records(uint16_t record_bytes);

/* STATUS and FAST_STATUS. encode: `words` is the capacity. decode: `words`
 * is the received count and must be exact. The encoder refuses undefined
 * flags or capabilities; the decoder keeps them for the caller to see. */
int easy_sync_status_encode(const easy_sync_status_t *in, uint16_t *regs, size_t words);
int easy_sync_status_decode(const uint16_t *regs, size_t words, easy_sync_status_t *out);
int easy_sync_fast_status_encode(const easy_sync_fast_status_t *in, uint16_t *regs, size_t words);
int easy_sync_fast_status_decode(const uint16_t *regs, size_t words, easy_sync_fast_status_t *out);

/* Static rules of sections 4.3 and 4.4. Returns 0 or
 * EASY_SYNC_EX_ILLEGAL_VALUE. record_bytes is the node's record size. */
int easy_sync_command_check(const easy_sync_command_t *cmd, uint16_t record_bytes);
/* Encodes the fields as they are; a master runs easy_sync_command_check first. */
int easy_sync_command_encode(const easy_sync_command_t *in, uint16_t *regs, size_t words);
/* Node side of a unicast 0x10 request: address, register count, then
 * easy_sync_command_check. Returns 0, a Modbus exception code (> 0), or
 * EASY_SYNC_ERR_ARG. */
int easy_sync_command_parse(uint16_t address, uint16_t quantity, const uint16_t *regs,
                            uint16_t record_bytes, easy_sync_command_t *out);

/* RESULT with record_count * record_bytes bytes of records, packed high byte
 * first. words: 24..125, all are written, unused ones with 0. records may be
 * NULL when record_count is 0. */
int easy_sync_result_encode(const easy_sync_result_t *in, const uint8_t *records,
                            uint16_t record_bytes, uint16_t *regs, size_t words);
/* Header only, also from a longer read (24..125 words). */
int easy_sync_result_decode_header(const uint16_t *regs, size_t words, easy_sync_result_t *out);
/* Header and records. capacity is the size of records in bytes. Checks only
 * that the records fit; whether the reply matches the request and the rules
 * of section 4.5 is up to the master. */
int easy_sync_result_decode(const uint16_t *regs, size_t words, uint16_t record_bytes,
                            easy_sync_result_t *out, uint8_t *records, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
