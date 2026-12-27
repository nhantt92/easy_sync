#include "easy_sync/wire.h"

#define STATUS_FLAGS (EASY_SYNC_FLAG_STORAGE_ERROR | EASY_SYNC_FLAG_NEARLY_FULL | \
                      EASY_SYNC_FLAG_FULL | EASY_SYNC_FLAG_SEQ_LOST)

/* Cursor over registers. Callers check the total length first. */
static void put16(uint16_t **p, uint16_t v)
{
    *(*p)++ = v;
}

static void put32(uint16_t **p, uint32_t v)
{
    put16(p, (uint16_t)(v >> 16));
    put16(p, (uint16_t)(v & 0xFFFFu));
}

static void put64(uint16_t **p, uint64_t v)
{
    put32(p, (uint32_t)(v >> 32));
    put32(p, (uint32_t)(v & 0xFFFFFFFFu));
}

static uint16_t get16(const uint16_t **p)
{
    return *(*p)++;
}

static uint32_t get32(const uint16_t **p)
{
    uint32_t high = get16(p);
    return (high << 16) | get16(p);
}

static uint64_t get64(const uint16_t **p)
{
    uint64_t high = get32(p);
    return (high << 32) | get32(p);
}

static int record_bytes_valid(uint16_t record_bytes)
{
    return record_bytes >= 1u && record_bytes <= EASY_SYNC_PAYLOAD_MAX_BYTES;
}

uint32_t easy_sync_crc32(const void *data, size_t length)
{
    /* What four steps of the bitwise calculation (polynomial 0xEDB88320) make of each
     * low nibble. 256 entries are not faster on an STM32F4: 1 KiB does not fit into
     * the data cache of its flash, 64 bytes do. */
    static const uint32_t nibble[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    while (length--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ nibble[crc & 15u];
        crc = (crc >> 4) ^ nibble[crc & 15u];
    }
    return ~crc;
}

uint32_t easy_sync_journal_cookie(uint64_t device_id, uint64_t journal_id)
{
    uint8_t bytes[16];
    for (unsigned i = 0; i < 8u; ++i) {
        bytes[i] = (uint8_t)(device_id >> (56u - 8u * i));
        bytes[8u + i] = (uint8_t)(journal_id >> (56u - 8u * i));
    }
    return easy_sync_crc32(bytes, sizeof bytes);
}

uint16_t easy_sync_max_records(uint16_t record_bytes)
{
    if (!record_bytes_valid(record_bytes)) return 0;
    return (uint16_t)(EASY_SYNC_PAYLOAD_MAX_BYTES / record_bytes);
}

int easy_sync_status_encode(const easy_sync_status_t *in, uint16_t *regs, size_t words)
{
    if (!in || !regs) return EASY_SYNC_ERR_ARG;
    if (words < EASY_SYNC_STATUS_WORDS) return EASY_SYNC_ERR_SIZE;
    if (in->capabilities != EASY_SYNC_CAP_FAST_STATUS || (in->flags & ~STATUS_FLAGS) ||
        !record_bytes_valid(in->record_bytes)) return EASY_SYNC_ERR_VALUE;
    put16(&regs, EASY_SYNC_MAGIC);
    put16(&regs, EASY_SYNC_WIRE_VERSION);
    put16(&regs, in->capabilities);
    put64(&regs, in->device_id);
    put64(&regs, in->journal_id);
    put64(&regs, in->oldest_seq);
    put64(&regs, in->newest_seq);
    put64(&regs, in->acked_seq);
    put16(&regs, in->schema_id);
    put16(&regs, in->record_bytes);
    put16(&regs, in->flags);
    put32(&regs, in->free_records_estimate);
    put16(&regs, 0);                             /* reserved */
    return EASY_SYNC_OK;
}

int easy_sync_status_decode(const uint16_t *regs, size_t words, easy_sync_status_t *out)
{
    easy_sync_status_t s;
    if (!regs || !out) return EASY_SYNC_ERR_ARG;
    if (words != EASY_SYNC_STATUS_WORDS) return EASY_SYNC_ERR_SIZE;
    if (get16(&regs) != EASY_SYNC_MAGIC) return EASY_SYNC_ERR_MAGIC;
    if (get16(&regs) != EASY_SYNC_WIRE_VERSION) return EASY_SYNC_ERR_VERSION;
    s.capabilities = get16(&regs);
    s.device_id = get64(&regs);
    s.journal_id = get64(&regs);
    s.oldest_seq = get64(&regs);
    s.newest_seq = get64(&regs);
    s.acked_seq = get64(&regs);
    s.schema_id = get16(&regs);
    s.record_bytes = get16(&regs);
    s.flags = get16(&regs);
    s.free_records_estimate = get32(&regs);
    if (!record_bytes_valid(s.record_bytes)) return EASY_SYNC_ERR_VALUE;
    *out = s;
    return EASY_SYNC_OK;
}

int easy_sync_fast_status_encode(const easy_sync_fast_status_t *in, uint16_t *regs, size_t words)
{
    if (!in || !regs) return EASY_SYNC_ERR_ARG;
    if (words < EASY_SYNC_FAST_STATUS_WORDS) return EASY_SYNC_ERR_SIZE;
    if (in->flags & ~STATUS_FLAGS) return EASY_SYNC_ERR_VALUE;
    put16(&regs, in->app_state);
    put16(&regs, in->flags);
    put64(&regs, in->newest_seq);
    put32(&regs, in->journal_cookie);
    return EASY_SYNC_OK;
}

int easy_sync_fast_status_decode(const uint16_t *regs, size_t words, easy_sync_fast_status_t *out)
{
    if (!regs || !out) return EASY_SYNC_ERR_ARG;
    if (words != EASY_SYNC_FAST_STATUS_WORDS) return EASY_SYNC_ERR_SIZE;
    out->app_state = get16(&regs);
    out->flags = get16(&regs);
    out->newest_seq = get64(&regs);
    out->journal_cookie = get32(&regs);
    return EASY_SYNC_OK;
}

int easy_sync_command_check(const easy_sync_command_t *cmd, uint16_t record_bytes)
{
    int has_ack, valid;
    if (!cmd) return EASY_SYNC_EX_ILLEGAL_VALUE;
    has_ack = (cmd->flags & EASY_SYNC_CMD_HAS_ACK) != 0;
    if ((cmd->flags & ~EASY_SYNC_CMD_HAS_ACK) || cmd->gateway_epoch == 0)
        return EASY_SYNC_EX_ILLEGAL_VALUE;
    if (cmd->max_records == 0)                   /* ACK-only */
        valid = has_ack && cmd->start_seq == 0;
    else                                         /* FETCH, with or without ACK */
        valid = cmd->max_records <= easy_sync_max_records(record_bytes) && cmd->start_seq > 0 &&
                (has_ack ? cmd->start_seq > cmd->ack_through : cmd->ack_through == 0);
    return valid ? 0 : EASY_SYNC_EX_ILLEGAL_VALUE;
}

int easy_sync_command_encode(const easy_sync_command_t *in, uint16_t *regs, size_t words)
{
    if (!in || !regs) return EASY_SYNC_ERR_ARG;
    if (words < EASY_SYNC_COMMAND_WORDS) return EASY_SYNC_ERR_SIZE;
    put64(&regs, in->gateway_epoch);
    put32(&regs, in->request_id);
    put64(&regs, in->device_id);
    put64(&regs, in->journal_id);
    put16(&regs, in->flags);
    put64(&regs, in->start_seq);
    put64(&regs, in->ack_through);
    put16(&regs, in->max_records);
    return EASY_SYNC_OK;
}

int easy_sync_command_parse(uint16_t address, uint16_t quantity, const uint16_t *regs,
                            uint16_t record_bytes, easy_sync_command_t *out)
{
    easy_sync_command_t c;
    int exception;
    if (!regs || !out) return EASY_SYNC_ERR_ARG;
    if (address != EASY_SYNC_COMMAND_BASE) return EASY_SYNC_EX_ILLEGAL_ADDRESS;
    if (quantity != EASY_SYNC_COMMAND_WORDS) return EASY_SYNC_EX_ILLEGAL_VALUE;
    c.gateway_epoch = get64(&regs);
    c.request_id = get32(&regs);
    c.device_id = get64(&regs);
    c.journal_id = get64(&regs);
    c.flags = get16(&regs);
    c.start_seq = get64(&regs);
    c.ack_through = get64(&regs);
    c.max_records = get16(&regs);
    exception = easy_sync_command_check(&c, record_bytes);
    if (exception) return exception;
    *out = c;
    return 0;
}

int easy_sync_result_encode(const easy_sync_result_t *in, const uint8_t *records,
                            uint16_t record_bytes, uint16_t *regs, size_t words)
{
    size_t bytes = 0;
    if (!in || !regs) return EASY_SYNC_ERR_ARG;
    if (in->record_count) {
        if (!records) return EASY_SYNC_ERR_ARG;
        if (in->record_count > easy_sync_max_records(record_bytes)) return EASY_SYNC_ERR_VALUE;
        bytes = (size_t)in->record_count * record_bytes;
    }
    if (words > EASY_SYNC_RESULT_MAX_WORDS ||
        words < EASY_SYNC_RESULT_HEADER_WORDS + (bytes + 1u) / 2u) return EASY_SYNC_ERR_SIZE;
    put64(&regs, in->gateway_epoch);
    put32(&regs, in->request_id);
    put64(&regs, in->device_id);
    put64(&regs, in->journal_id);
    put16(&regs, in->result_code);
    put16(&regs, in->record_count);
    put64(&regs, in->first_seq);
    put64(&regs, in->acked_seq);
    for (size_t i = 0; i < 2u * (words - EASY_SYNC_RESULT_HEADER_WORDS); i += 2u) {
        unsigned high = i < bytes ? records[i] : 0u;
        unsigned low = i + 1u < bytes ? records[i + 1u] : 0u;
        put16(&regs, (uint16_t)(high << 8 | low));
    }
    return EASY_SYNC_OK;
}

int easy_sync_result_decode_header(const uint16_t *regs, size_t words, easy_sync_result_t *out)
{
    if (!regs || !out) return EASY_SYNC_ERR_ARG;
    if (words < EASY_SYNC_RESULT_HEADER_WORDS || words > EASY_SYNC_RESULT_MAX_WORDS)
        return EASY_SYNC_ERR_SIZE;
    out->gateway_epoch = get64(&regs);
    out->request_id = get32(&regs);
    out->device_id = get64(&regs);
    out->journal_id = get64(&regs);
    out->result_code = get16(&regs);
    out->record_count = get16(&regs);
    out->first_seq = get64(&regs);
    out->acked_seq = get64(&regs);
    return EASY_SYNC_OK;
}

int easy_sync_result_decode(const uint16_t *regs, size_t words, uint16_t record_bytes,
                            easy_sync_result_t *out, uint8_t *records, size_t capacity)
{
    easy_sync_result_t r;
    size_t bytes = 0;
    int err;
    if (!out) return EASY_SYNC_ERR_ARG;
    err = easy_sync_result_decode_header(regs, words, &r);
    if (err) return err;
    if (r.record_count) {
        if (!records) return EASY_SYNC_ERR_ARG;
        if (r.record_count > easy_sync_max_records(record_bytes)) return EASY_SYNC_ERR_VALUE;
        bytes = (size_t)r.record_count * record_bytes;
        if (words < EASY_SYNC_RESULT_HEADER_WORDS + (bytes + 1u) / 2u || capacity < bytes)
            return EASY_SYNC_ERR_SIZE;
    }
    for (size_t i = 0; i < bytes; ++i) {
        uint16_t word = regs[EASY_SYNC_RESULT_HEADER_WORDS + i / 2u];
        records[i] = (uint8_t)((i & 1u) ? word & 0xFFu : word >> 8);
    }
    *out = r;
    return EASY_SYNC_OK;
}
