#ifndef BOAROS_EVENT_FD_INTERNAL_H
#define BOAROS_EVENT_FD_INTERNAL_H
#include "open_file_internal.h"
#include <kernel/raw_lock.h>
#include <kernel/wait_internal.h>

struct kernel_event_fd {
    /* The OFD allocation owns this object; dup/fork share exactly this counter. */
    struct kernel_open_file_description file;
    struct kernel_raw_lock lock;
    struct kernel_wait_queue waiters;
    uint64_t count;
    uint32_t semaphore;
};

static inline uint32_t counter_ready(uint64_t count)
{
    return (count==UINT64_MAX ? KERNEL_POLLERR : 0U) |
        (count ? KERNEL_POLLIN : 0U) | (count<UINT64_MAX-1 ? KERNEL_POLLOUT : 0U);
}

/* Only for a live counter, never the timerfd variant. */
static inline uint32_t kernel_event_counter_snapshot(const struct kernel_open_file_description *file)
{
    const struct kernel_event_fd *event=(const struct kernel_event_fd *)file;
    return counter_ready(__atomic_load_n(&event->count,__ATOMIC_ACQUIRE));
}
#endif
