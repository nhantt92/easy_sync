#include "node_rig.h"
#include "check.h"
#include <string.h>

easy_sync_node_t node;
uint64_t high_water;
unsigned hook_calls;
void (*rig_on_committed)(uint64_t);
void (*rig_on_lock)(void);
void (*rig_on_unlock)(void);

static void lock(void *ctx)
{
    CHECK(ctx == &node);
    CHECK(!power_locked);
    if (rig_on_lock) rig_on_lock();
    power_locked = 1;
}
static void unlock(void *ctx)
{
    CHECK(ctx == &node);
    CHECK(power_locked);
    power_locked = 0;
    power_point();
    if (rig_on_unlock) rig_on_unlock();
}
static void on_committed(void *ctx, uint64_t seq)
{
    CHECK(ctx == &node && !power_locked && !power_in_callback);
    power_point();                 /* durable, hook has done nothing */
    if (rig_on_committed) rig_on_committed(seq);
    if (seq > high_water) high_water = seq;
    ++hook_calls;
    power_point();                 /* hook done, not published */
}

void rig_boot(void)
{
    easy_sync_node_config_t cfg = {0};
    cfg.device_id = DEVICE;
    cfg.schema_id = 1;
    cfg.record_bytes = FX_RECORD_BYTES;
    cfg.store = &fx_store;
    cfg.lock = lock;
    cfg.unlock = unlock;
    cfg.on_committed = on_committed;
    cfg.hook_ctx = &node;
    power_locked = power_in_callback = 0;
    fx_close();
    CHECK(easy_sync_node_init(&node, &cfg) == 0);
}

int bus_request(uint8_t unit, uint8_t function, uint16_t addr, uint16_t qty, uint16_t *regs)
{
    int was = power_in_callback, result;
    if (unit == 0 || unit != UNIT) return SILENT;
    power_in_callback = 1;
    if (function == 0x03) result = easy_sync_node_read_regs(&node, addr, qty, regs);
    else if (function == 0x10) result = easy_sync_node_write_regs(&node, addr, qty, regs);
    else result = EASY_SYNC_EX_ILLEGAL_FUNCTION;
    power_in_callback = was;
    return result;
}
int bus_read(uint16_t addr, uint16_t qty, uint16_t *out) { return bus_request(UNIT, 0x03, addr, qty, out); }
int bus_write(uint16_t addr, uint16_t qty, const uint16_t *in)
{
    uint16_t copy[256] = {0};
    CHECK(qty <= 256);
    memcpy(copy, in, qty * sizeof *in);
    return bus_request(UNIT, 0x10, addr, qty, copy);
}
int bus_command(const easy_sync_command_t *c)
{
    uint16_t regs[EASY_SYNC_COMMAND_WORDS];
    CHECK(easy_sync_command_encode(c, regs, EASY_SYNC_COMMAND_WORDS) == 0);
    return bus_write(EASY_SYNC_COMMAND_BASE, EASY_SYNC_COMMAND_WORDS, regs);
}
easy_sync_status_t bus_status(void)
{
    uint16_t regs[EASY_SYNC_STATUS_WORDS];
    easy_sync_status_t s;
    CHECK(bus_read(EASY_SYNC_STATUS_BASE, EASY_SYNC_STATUS_WORDS, regs) == 0);
    CHECK(easy_sync_status_decode(regs, EASY_SYNC_STATUS_WORDS, &s) == 0);
    return s;
}
easy_sync_result_t bus_result(uint8_t *records)
{
    uint16_t regs[EASY_SYNC_RESULT_MAX_WORDS];
    uint8_t scratch[EASY_SYNC_PAYLOAD_MAX_BYTES];
    easy_sync_result_t r;
    CHECK(bus_read(EASY_SYNC_RESULT_BASE, EASY_SYNC_RESULT_MAX_WORDS, regs) == 0);
    CHECK(easy_sync_result_decode(regs, EASY_SYNC_RESULT_MAX_WORDS, FX_RECORD_BYTES, &r,
                                  records ? records : scratch, EASY_SYNC_PAYLOAD_MAX_BYTES) == 0);
    return r;
}
