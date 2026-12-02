#ifndef BOAROS_KERNEL_TRACE_EVENTS_H
#define BOAROS_KERNEL_TRACE_EVENTS_H
#include <stdint.h>
#include <stddef.h>
enum kernel_trace_id {
    KERNEL_TRACE_SYS_ENTER=1, KERNEL_TRACE_SYS_EXIT,
    KERNEL_TRACE_SCHED_WAKEUP, KERNEL_TRACE_SCHED_SWITCH,
    KERNEL_TRACE_BLOCK_ISSUE, KERNEL_TRACE_BLOCK_COMPLETE, KERNEL_TRACE_COUNT
};
struct kernel_trace_entry {
    uint16_t type;
    uint8_t flags,preempt_count;
    int32_t pid;
};
struct kernel_trace_sys_enter {
    struct kernel_trace_entry common;
    long id;
    unsigned long args[6];
};
struct kernel_trace_sys_exit {
    struct kernel_trace_entry common;
    long id;
    long ret;
};
struct kernel_trace_sched_wakeup {
    struct kernel_trace_entry common;
    char comm[16];
    int32_t pid,prio,target_cpu;
    uint32_t padding;
    uint64_t event_ns;
};
struct kernel_trace_sched_switch {
    struct kernel_trace_entry common;
    char prev_comm[16];
    int32_t prev_pid,prev_prio;
    int64_t prev_state;
    char next_comm[16];
    int32_t next_pid,next_prio;
    uint64_t event_ns;
};
struct kernel_trace_block_issue {
    struct kernel_trace_entry common;
    uint32_t dev,padding;
    uint64_t sector;
    uint32_t nr_sector, bytes;
    uint16_t ioprio;
    char rwbs[10],comm[16];
    uint32_t cmd;
    uint64_t event_ns,request_id;
    char cmd_text[8];
};
struct kernel_trace_block_complete {
    struct kernel_trace_entry common;
    uint32_t dev,padding;
    uint64_t sector;
    uint32_t nr_sector;
    int32_t error;
    uint16_t ioprio;
    char rwbs[10];
    uint32_t cmd;
    uint64_t event_ns,request_id;
    char cmd_text[8];
};
static inline const char *kernel_trace_name(unsigned id)
{
    switch(id){
    case KERNEL_TRACE_SYS_ENTER:return "sys_enter";
    case KERNEL_TRACE_SYS_EXIT:return "sys_exit";
    case KERNEL_TRACE_SCHED_WAKEUP:return "sched_wakeup";
    case KERNEL_TRACE_SCHED_SWITCH:return "sched_switch";
    case KERNEL_TRACE_BLOCK_ISSUE:return "block_rq_issue";
    case KERNEL_TRACE_BLOCK_COMPLETE:return "block_rq_complete";
    default:return NULL;
    }
}
static inline size_t kernel_trace_size(unsigned id)
{
    switch(id){
    case KERNEL_TRACE_SYS_ENTER:return sizeof(struct kernel_trace_sys_enter);
    case KERNEL_TRACE_SYS_EXIT:return sizeof(struct kernel_trace_sys_exit);
    case KERNEL_TRACE_SCHED_WAKEUP:return sizeof(struct kernel_trace_sched_wakeup);
    case KERNEL_TRACE_SCHED_SWITCH:return sizeof(struct kernel_trace_sched_switch);
    case KERNEL_TRACE_BLOCK_ISSUE:return sizeof(struct kernel_trace_block_issue);
    case KERNEL_TRACE_BLOCK_COMPLETE:return sizeof(struct kernel_trace_block_complete);
    default:return 0;
    }
}
#endif
