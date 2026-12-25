#ifndef EASY_SYNC_TEST_SIM_H
#define EASY_SYNC_TEST_SIM_H
/* The real master and the real node on a simulated RTU line with a virtual
 * clock, power cuts on both sides, and a ledger that shares no code with
 * either of them. */
#include "node_rig.h"
#include "gw_store.h"
#include "check.h"
#include <string.h>

#define JOURNAL2 0xB1B2B3B4B5B6B7B8u
#define LEDGER_SEQS 600u
#define ACK EASY_SYNC_CMD_HAS_ACK

extern easy_sync_master_t master;
extern easy_sync_master_config_t sim_cfg;       /* used at the next gateway boot */
extern uint32_t now;                            /* virtual ms */
extern uint64_t sim_elapsed;

void sim_seed(uint64_t seed);
uint64_t sim_random(void);
unsigned sim_below(unsigned n);

/* Everything new: node formatted with JOURNAL and running, gateway empty. */
void sim_start(void);
void gateway_boot(void);                        /* RAM is lost, the store stays */
void node_off(void);
void node_boot(void);
void node_boot_raw(void);                       /* running = 0 until sim_node_ready */
extern int node_down;                           /* no answer, no work */
extern int node_frozen;                         /* answers, but the worker hangs */
extern uint32_t node_work_ms;                   /* time a command takes */
extern uint32_t node_restart_ms;                /* after a power cut */
extern unsigned node_cuts, gateway_cuts;

/* Appends one record. 0: stored and in the ledger. */
int sim_append(void);
void sim_appends(unsigned count);
uint64_t sim_newest(void);
int sim_node_reads(uint64_t seq);

/* Faults of the node's flash, above the RAM journal. */
extern uint64_t bad_from, bad_to;               /* unreadable while set */
extern int storage_error;                       /* flag bit 0, next_readable fails */
extern int next_fails;                          /* next_readable fails, no flag */
extern uint64_t bad_crc_seq;                    /* validate_record refuses it */
extern unsigned bad_crc_times;

/* One step of the gateway loop. Returns what it was. */
easy_sync_step_kind_t sim_step(void);
void sim_run(uint32_t ms);
int sim_settled(void);                          /* all stored and all ACKed */
void sim_settle(uint32_t limit_ms);             /* fails when it takes longer */
void sim_dump(void);
/* Stored records equal the ledger; every other seq of the ledger is in a gap. */
void sim_check(void);
void sim_check_no_gaps(void);

/* Line faults, chance in 1000 each. */
typedef struct {
    unsigned lose_request, lose_reply, double_request, damage_request, damage_reply, late_reply, port;
} line_t;
extern line_t line;
/* Exactly one fault at the next transaction that matches. */
typedef enum { LINE_OK, LOSE_REQUEST, LOSE_REPLY, DOUBLE_REQUEST, DAMAGE_REQUEST, DAMAGE_REPLY,
               LATE_REPLY, PORT_FAILS } line_fault_t;
extern line_fault_t line_next;
extern uint16_t line_next_address;              /* 0: any */
extern unsigned line_next_times;

/* Answers instead of the node: 0, an exception, SILENT, or PASS. */
#define PASS (-2)
extern int (*script)(uint8_t function, uint16_t address, uint16_t quantity, uint16_t *regs);

/* What was sent. */
#define TRACE 4096u
typedef struct { uint32_t at; uint16_t address, quantity; easy_sync_command_t cmd; int reply; } sent_t;
extern sent_t sent[TRACE];
extern unsigned sent_count, sent_status, sent_fast, sent_command, sent_result;
void sim_forget(void);                          /* counters and events */
void sim_new_tokens(void);                      /* the store went back in time */
extern int database_restored;                   /* until its gap is open again */

extern unsigned events[64];                     /* by code */
extern easy_sync_event_t last_event[64];
easy_sync_master_state_t sim_state(void);
easy_sync_gw_state_t sim_store_state(void);     /* durable, current journal */
extern int resolve_may_lose;                    /* skip the check, for forced */
#endif
