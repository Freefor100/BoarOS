#include "abi.h"

struct futex_timeout { long seconds, nanoseconds; };

#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256

enum { FUTEX2_SIZE_U32 = 2, FUTEX2_NUMA = 4, FUTEX2_MPOL = 8,
       SYS_FUTEX_WAKE = 454, SYS_FUTEX_WAIT, SYS_FUTEX_REQUEUE };
struct futex2_waiter {
    unsigned long value, address;
    unsigned flags, reserved;
};
struct futex2_numa_word { unsigned value; int node; } __attribute__((aligned(8)));

static volatile int *futex2_signal_word;

static void futex2_signal_handler(int signal)
{
    if (signal == 10) *futex2_signal_word = 1;
}

static long futex2_interrupted_wait(int *words, int restart)
{
    const struct futex_timeout pause = {0, 1000000};
    struct futex2_waiter pair[2] = {
        {.address = (unsigned long)words, .flags = FUTEX2_SIZE_U32},
        {.address = (unsigned long)(words + 1), .flags = FUTEX2_SIZE_U32},
    };
    words[0] = 0;
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (!child) {
        const struct abi_signal_action action = {
            .handler = (unsigned long)futex2_signal_handler,
            .flags = restart ? 0x10000000UL : 0,
        };
        struct futex_timeout deadline;
        futex2_signal_word = words;
        abi_require(!SC4(134, 10, &action, 0, 8));
        abi_require(!SC2(113, 1, &deadline));
        deadline.seconds += 3;
        long result = CALL(SYS_FUTEX_WAIT, words, 0, 1, FUTEX2_SIZE_U32, &deadline, 1);
        abi_exit(result < 0 && result >= -255 ? -result : 255);
    }
    long moved = 0;
    for (unsigned attempt = 0; !moved && attempt < 1000; ++attempt) {
        moved = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 1);
        if (!moved) abi_require(!SC2(101, &pause, 0));
    }
    abi_require(moved == 1 && !SC2(129, child, 10));
    int status = 0;
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_require(!(status & 0xff) && words[0] == 1);
    return -(status >> 8);
}

static void futex2_wake_queue_lengths(int *words)
{
    enum { waiters = 18 };
    long children[waiters];
    words[0] = 0;
    for (unsigned i = 0; i < waiters; ++i) {
        children[i] = CALL(220, 17, 0, 0, 0, 0, 0);
        abi_require(children[i] >= 0);
        if (children[i] == 0) {
            struct futex_timeout deadline;
            abi_require(!SC2(113, 1, &deadline));
            deadline.seconds += 5;
            long result = CALL(SYS_FUTEX_WAIT, words, 0, i < waiters / 2 ? 1 : 2,
                               FUTEX2_SIZE_U32, &deadline, 1);
            abi_exit(result ? 23 : 0);
        }
    }
    const struct futex_timeout pause = {0, 1000000};
    const struct futex2_waiter pair[2] = {
        {.address = (unsigned long)words, .flags = FUTEX2_SIZE_U32},
        {.address = (unsigned long)(words + 1), .flags = FUTEX2_SIZE_U32},
    };
    long moved = 0;
    for (unsigned attempt = 0; moved < waiters && attempt < 1000; ++attempt) {
        long result = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, waiters - moved);
        abi_require(result >= 0);
        moved += result;
        if (!result) abi_require(!SC2(101, &pause, 0));
    }
    abi_require(moved == waiters);
    long large = SC4(SYS_FUTEX_WAKE, words + 1, 1, 2, FUTEX2_SIZE_U32);
    long small = SC4(SYS_FUTEX_WAKE, words + 1, 2, waiters, FUTEX2_SIZE_U32);
    long remaining = SC4(SYS_FUTEX_WAKE, words + 1, 1, waiters, FUTEX2_SIZE_U32);
    for (unsigned i = 0; i < waiters; ++i) {
        int status = 0;
        abi_require(SC4(260, children[i], &status, 0, 0) == children[i] && status == 0);
    }
    abi_record("futex2.wake.queue-lengths", moved, large, small, remaining, 0, 0);
}

static void futex2_node_access(void)
{
    const unsigned numa = FUTEX2_SIZE_U32 | FUTEX_PRIVATE_FLAG | FUTEX2_NUMA;
    const unsigned mpol = FUTEX2_SIZE_U32 | FUTEX_PRIVATE_FLAG | FUTEX2_MPOL;
    long address = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x22, -1, 0);
    abi_require(address >= 0);
    struct futex2_numa_word *word = (void *)address;
    word->value = 7;
    word->node = -1;
    long wait = CALL(SYS_FUTEX_WAIT, word, 8, 1, numa, 0, 1);
    int wait_node = word->node;
    word->node = -1;
    long wake = SC4(SYS_FUTEX_WAKE, word, 1, 0, numa | FUTEX2_MPOL);
    int wake_node = word->node;
    word->node = 1;
    long invalid = SC4(SYS_FUTEX_WAKE, word, 1, 0, numa);
    const long fields[] = {wait_node, wake_node, word->value, word->node};
    abi_record("futex2.numa.node", wait, wake, invalid, 0, fields, sizeof(fields));

    word->node = -1;
    long plain = SC4(SYS_FUTEX_WAKE, &word->node, 1, 0, mpol);
    long unaligned = SC4(SYS_FUTEX_WAKE, &word->node, 1, 0, numa);
    long mpol_wait = CALL(SYS_FUTEX_WAIT, word, 8, 1, mpol, 0, 1);
    const struct futex2_waiter mpol_pair[2] = {
        {.value = 7, .address = (unsigned long)word, .flags = mpol},
        {.address = (unsigned long)&word->node, .flags = mpol},
    };
    long mpol_requeue = SC4(SYS_FUTEX_REQUEUE, mpol_pair, 0, 0, 1);
    const long mpol_results[] = {mpol_requeue, word->node};
    abi_record("futex2.mpol.default", plain, unaligned, mpol_wait, 0,
               mpol_results, sizeof(mpol_results));

    struct futex2_numa_word *other = word + 1;
    other->node = 0;
    abi_require(!SC3(226, address, ABI_PAGE_SIZE, 1));
    long readonly_default = SC4(SYS_FUTEX_WAKE, word, 1, 0, numa);
    long readonly_explicit = SC4(SYS_FUTEX_WAKE, other, 1, 0, numa);
    abi_require(!SC3(226, address, ABI_PAGE_SIZE, 0));
    long protected = SC4(SYS_FUTEX_WAKE, other, 1, 0, numa);
    abi_record("futex2.numa.permissions", readonly_default, readonly_explicit, protected, 0, 0, 0);

    abi_require(!SC3(226, address, ABI_PAGE_SIZE, 3));
    word->node = -1;
    other->node = 1;
    const struct futex2_waiter pair[2] = {
        {.value = 7, .address = (unsigned long)word, .flags = numa},
        {.address = (unsigned long)other, .flags = numa},
    };
    long target_error = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 0);
    int source_node = word->node;
    word->node = -1;
    long bad_count = SC4(SYS_FUTEX_REQUEUE, pair, 0, -1, 0);
    const int nodes[] = {source_node, word->node, other->node};
    abi_record("futex2.numa.requeue-order", target_error, bad_count, -1, 0, nodes, sizeof(nodes));
    abi_require(!SC2(215, address, ABI_PAGE_SIZE));
}

struct futex2_node_wait { struct futex2_numa_word *word; unsigned flags; };
extern long abi_clone_entry(long, void *, int *, void (*)(void *), void *);
static unsigned char futex2_node_stack[8192] __attribute__((aligned(16)));

static void futex2_wait_for_node(void *argument)
{
    const struct futex2_node_wait *request = argument;
    struct futex_timeout deadline;
    abi_require(!SC2(113, 1, &deadline));
    deadline.seconds += 3;
    long result = CALL(SYS_FUTEX_WAIT, request->word, 0, 1, request->flags, &deadline, 1);
    abi_exit(result ? 24 : 0);
}

static void futex2_node_transfer(struct futex2_numa_word *words, unsigned private)
{
    const unsigned base = FUTEX2_SIZE_U32 | private;
    const unsigned numa = base | FUTEX2_NUMA;
    words[0] = (struct futex2_numa_word){.node = -1};
    words[1] = (struct futex2_numa_word){.node = -1};
    struct futex2_node_wait request = {words, numa};
    long child = abi_clone_entry((private ? 0x100 : 0) | 17,
        futex2_node_stack + sizeof(futex2_node_stack), 0, futex2_wait_for_node, &request);
    abi_require(child > 0);

    const struct futex2_waiter pair[2] = {
        {.address = (unsigned long)&words[0], .flags = numa | FUTEX2_MPOL},
        {.address = (unsigned long)&words[1], .flags = numa | FUTEX2_MPOL},
    };
    const struct futex_timeout pause = {0, 1000000};
    long moved = 0;
    for (unsigned attempt = 0; !moved && attempt < 1000; ++attempt) {
        moved = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 1);
        if (!moved) abi_require(!SC2(101, &pause, 0));
    }
    abi_require(moved == 1);
    long ordinary = SC4(SYS_FUTEX_WAKE, &words[1], 1, 1, base | FUTEX2_MPOL);
    long directed = SC4(SYS_FUTEX_WAKE, &words[1], 1, 1, numa);
    int status = 0;
    abi_require(SC4(260, child, &status, 0, 0) == child && status == 0);
    const int nodes[] = {words[0].node, words[1].node};
    abi_record(private ? "futex2.numa.private" : "futex2.numa.shared",
               moved, ordinary, directed, 0, nodes, sizeof(nodes));
}

void abi_futex2_cases(void)
{
    int word = 1;
    const struct futex_timeout expired = {0, 0};
    const unsigned private_word = FUTEX2_SIZE_U32 | FUTEX_PRIVATE_FLAG;
    long mismatch = CALL(SYS_FUTEX_WAIT, &word, 0, 1, private_word, 0, 99);
    long monotonic = CALL(SYS_FUTEX_WAIT, &word, 1, 1, private_word, &expired, 1);
    long realtime = CALL(SYS_FUTEX_WAIT, &word, 1, 1, private_word, &expired, 0);
    abi_record("futex2.wait.deadlines", mismatch, monotonic, realtime, 0, 0, 0);

    long invalid_clock = CALL(SYS_FUTEX_WAIT, &word, 1, 1, private_word, &expired, 2);
    long timeout_fault = CALL(SYS_FUTEX_WAIT, &word, 1, 0, private_word, 8, 1);
    long large_value = CALL(SYS_FUTEX_WAIT, &word, 1UL << 32, 1, private_word, 0, 1);
    abi_record("futex2.wait.invalid", invalid_clock, timeout_fault, large_value, 0, 0, 0);

    long page = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x22, -1, 0);
    abi_require(page >= 0);
    struct futex2_waiter private_pair[2] = {
        {.value = 1, .address = (unsigned long)page, .flags = private_word},
        {.address = (unsigned long)&word, .flags = private_word},
    };
    long cold = CALL(SYS_FUTEX_WAIT, page, 1, 1, private_word, 0, 1);
    abi_require(SC3(226, page, ABI_PAGE_SIZE, 0) == 0);
    long protected_wait = CALL(SYS_FUTEX_WAIT, page, 1, 1, private_word, 0, 1);
    long protected_requeue = SC4(SYS_FUTEX_REQUEUE, private_pair, 0, 0, 1);
    abi_require(SC3(226, page, ABI_PAGE_SIZE, 1) == 0);
    long read_only = SC4(SYS_FUTEX_REQUEUE, private_pair, 0, 0, 1);
    abi_require(SC2(215, page, ABI_PAGE_SIZE) == 0);
    long unmapped = CALL(SYS_FUTEX_WAIT, page, 1, 1, private_word, 0, 1);
    const long fallback_results[] = {read_only, unmapped};
    abi_record("futex2.private.compare-access", cold, protected_wait, protected_requeue,
               0, fallback_results, sizeof(fallback_results));

    long large_mask = SC4(SYS_FUTEX_WAKE, &word, 1UL << 32, 1, private_word);
    long no_mask = SC4(SYS_FUTEX_WAKE, &word, 0, 0, private_word);
    long unaligned = SC4(SYS_FUTEX_WAKE, (char *)&word + 1, 1, 0, private_word);
    abi_record("futex2.wake.invalid", large_mask, no_mask, unaligned, 0, 0, 0);

    long shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    abi_require(shared >= 0);
    struct futex2_waiter pair[2] = {
        {.value = 1, .address = (unsigned long)shared, .flags = FUTEX2_SIZE_U32},
        {.address = (unsigned long)shared + sizeof(word), .flags = FUTEX2_SIZE_U32},
    };
    long compare_fail = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 1);
    pair[1].flags = private_word;
    long mixed_flags = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 1);
    pair[1].flags = FUTEX2_SIZE_U32;
    long negative_count = SC4(SYS_FUTEX_REQUEUE, pair, 0, -1, 1);
    abi_record("futex2.requeue.invalid", compare_fail, mixed_flags, negative_count, 0, 0, 0);

    long boundary = CALL(222, 0, 2 * ABI_PAGE_SIZE, 3, 0x22, -1, 0);
    abi_require(boundary >= 0);
    struct futex2_waiter *across = (void *)(boundary + ABI_PAGE_SIZE - sizeof(*across));
    across[0] = pair[0];
    across[1] = pair[1];
    long across_valid = SC4(SYS_FUTEX_REQUEUE, across, 0, 0, 1);
    abi_require(SC3(226, boundary + ABI_PAGE_SIZE, ABI_PAGE_SIZE, 0) == 0);
    across[0].reserved = 1;
    long first_invalid = SC4(SYS_FUTEX_REQUEUE, across, 0, 0, 1);
    across[0].reserved = 0;
    long second_fault = SC4(SYS_FUTEX_REQUEUE, across, 0, 0, 1);
    abi_record("futex2.requeue.copy-boundary", across_valid, first_invalid, second_fault, 0, 0, 0);
    abi_require(SC2(215, boundary, 2 * ABI_PAGE_SIZE) == 0);

    int ready[2], status = 0;
    abi_require(SC2(59, ready, 0) == 0);
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (child == 0) {
        struct futex_timeout deadline;
        SC1(57, ready[0]);
        abi_require(SC2(113, 1, &deadline) == 0);
        deadline.seconds += 3;
        abi_require(SC3(64, ready[1], "r", 1) == 1);
        long wake = CALL(SYS_FUTEX_WAIT, shared, 0, 2, FUTEX2_SIZE_U32, &deadline, 1);
        abi_exit(wake == 0 ? 0 : 21);
    }
    char ready_byte;
    abi_require(SC1(57, ready[1]) == 0 && SC3(63, ready[0], &ready_byte, 1) == 1);
    pair[0].value = 0;
    long moved = 0;
    const struct futex_timeout pause = {0, 1000000};
    for (unsigned attempt = 0; !moved && attempt < 1000; attempt++) {
        moved = SC4(SYS_FUTEX_REQUEUE, pair, 0, 0, 1);
        if (!moved) abi_require(SC2(101, &pause, 0) == 0);
    }
    abi_require(moved == 1);
    long zero_count = SC4(SYS_FUTEX_WAKE, pair[1].address, 2, 0, FUTEX2_SIZE_U32);
    long wrong_mask = SC4(SYS_FUTEX_WAKE, pair[1].address, 1, 1, FUTEX2_SIZE_U32);
    long old_key = SC4(SYS_FUTEX_WAKE, pair[0].address, 2, 1, FUTEX2_SIZE_U32);
    long woken = SC4(SYS_FUTEX_WAKE, pair[1].address, 2, 1, FUTEX2_SIZE_U32);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("futex2.requeue.wake", moved, old_key, woken, status, 0, 0);
    abi_record("futex2.wake.no-consume", zero_count, wrong_mask, -1, 0, 0, 0);
    long interrupted = futex2_interrupted_wait((int *)shared, 0);
    long restarted = futex2_interrupted_wait((int *)shared, 1);
    abi_record("futex2.wait.signal", interrupted, restarted, -1, 0, 0, 0);
    futex2_wake_queue_lengths((int *)shared);
    futex2_node_access();
    futex2_node_transfer((void *)shared, 0);
    futex2_node_transfer((void *)shared, FUTEX_PRIVATE_FLAG);
    abi_require(SC1(57, ready[0]) == 0 && SC2(215, shared, ABI_PAGE_SIZE) == 0);
}

void abi_futex_bitset_cases(void)
{
    int word = 1;
    const struct futex_timeout expired = {0, 0};
    const struct futex_timeout pause = {0, 20000000};
    long result;

    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  1, &expired, 0, 0);
    abi_record("futex.bitset-zero-wait", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG,
                  1, 0, 0, 0);
    abi_record("futex.bitset-zero-wake", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  0, &expired, 0, 2);
    abi_record("futex.bitset-mismatch", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  1, &expired, 0, 2);
    abi_record("futex.bitset-monotonic-expired", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME,
                  1, &expired, 0, 2);
    abi_record("futex.bitset-realtime-expired", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  1, (void *)8, 0, 2);
    abi_record("futex.bitset-timeout-fault", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  1, (void *)8, 0, 0);
    abi_record("futex.bitset-timeout-before-mask", result, -1, -1, 0, 0, 0);
    result = CALL(98, (char *)&word + 1,
                  FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                  1, (void *)8, 0, 2);
    abi_record("futex.bitset-timeout-before-address", result, -1, -1, 0, 0, 0);
    result = CALL(98, &word, FUTEX_WAKE_BITSET | FUTEX_CLOCK_REALTIME,
                  1, 0, 0, 2);
    abi_record("futex.bitset-clock-invalid-wake", result, -1, -1, 0, 0, 0);

    long shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    int ready[2], status = 0;
    char signal;
    abi_require(shared >= 0 && SC2(59, ready, 0) == 0);
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (child == 0) {
        struct futex_timeout deadline;

        SC1(57, ready[0]);
        if (SC2(113, 1, &deadline) != 0) abi_exit(20);
        deadline.seconds += 2;
        abi_require(SC3(64, ready[1], "r", 1) == 1);
        abi_exit(CALL(98, shared, FUTEX_WAIT_BITSET, 0,
                       &deadline, 0, 2) == 0 ? 0 : 21);
    }
    abi_require(SC1(57, ready[1]) == 0);
    abi_require(SC3(63, ready[0], &signal, 1) == 1);
    abi_require(SC2(101, &pause, 0) == 0);
    result = CALL(98, shared, FUTEX_WAKE_BITSET, 1, 0, 0, 1);
    abi_record("futex.bitset-nonintersect", result, -1, -1, 0, 0, 0);
    long matching = CALL(98, shared, FUTEX_WAKE_BITSET, 1, 0, 0, 2);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("futex.bitset-intersect", matching, -1, -1,
               status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
    abi_require(SC2(215, shared, ABI_PAGE_SIZE) == 0);

    shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    abi_require(shared >= 0 && SC2(59, ready, 0) == 0);
    child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (child == 0) {
        struct futex_timeout deadline;

        SC1(57, ready[0]);
        if (SC2(113, 1, &deadline) != 0) abi_exit(20);
        deadline.seconds += 2;
        abi_require(SC3(64, ready[1], "r", 1) == 1);
        abi_exit(CALL(98, shared, FUTEX_WAIT_BITSET, 0,
                       &deadline, 0, 2) == 0 ? 0 : 21);
    }
    abi_require(SC1(57, ready[1]) == 0);
    abi_require(SC3(63, ready[0], &signal, 1) == 1);
    abi_require(SC2(101, &pause, 0) == 0);
    long requeued = CALL(98, shared, 3, 0, 1, shared + 4, 0);
    long nonintersect = CALL(98, shared + 4, FUTEX_WAKE_BITSET,
                             1, 0, 0, 1);
    matching = CALL(98, shared + 4, FUTEX_WAKE_BITSET,
                    1, 0, 0, 2);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("futex.bitset-requeue", requeued, nonintersect,
               matching, status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
    abi_require(SC2(215, shared, ABI_PAGE_SIZE) == 0);
}

static long fork_wait(void *word, int read_end, int write_end,
                      void *unmap_first)
{
    long child = CALL(220, 17, 0, 0, 0, 0, 0);

    abi_require(child >= 0);
    if (child == 0) {
        struct futex_timeout timeout = {2, 0};

        SC1(57, read_end);
        if (unmap_first != 0)
            abi_require(SC2(215, unmap_first, ABI_PAGE_SIZE) == 0);
        abi_require(SC3(64, write_end, "r", 1) == 1);
        abi_exit(CALL(98, word, 0, 0, &timeout, 0, 0) == 0 ? 0 : 21);
    }
    return child;
}

static long wait_until_queued(void *source, void *target, int requeue)
{
    long result = 0;

    for (int attempt = 0; attempt < 10000 && result == 0; attempt++) {
        result = requeue
                     ? CALL(98, source, 3, 0, 1, target, 0)
                     : CALL(98, source, 1, 1, 0, 0, 0);
        if (result == 0) SC0(124);
    }
    return result;
}

static void backing_wait_case(const char *name, long source, long alias,
                              long wrong_offset, long other)
{
    int ready[2], status = 0;
    char signal;
    abi_require(SC2(59, ready, 0) == 0);
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (!child) {
        struct futex_timeout deadline;
        abi_require(SC1(57, ready[0]) == 0 && SC2(113, 1, &deadline) == 0);
        deadline.seconds += 2;
        abi_require(SC3(64, ready[1], "r", 1) == 1);
        abi_exit(CALL(98, source, FUTEX_WAIT_BITSET, 0, &deadline, 0, 2) == 0 ? 0 : 21);
    }
    abi_require(SC1(57, ready[1]) == 0);
    abi_require(SC3(63, ready[0], &signal, 1) == 1);
    /* 实际 requeue 成功才说明子进程已经登记，随后检查隔离与目标唤醒。 */
    long moved = wait_until_queued((void *)alias, (void *)(alias + 4), 1);
    long isolated = CALL(98, wrong_offset + 4, 1, 1, 0, 0, 0) |
                    CALL(98, other + 4, 1, 1, 0, 0, 0) |
                    CALL(98, alias + 4, 1 | FUTEX_PRIVATE_FLAG, 1, 0, 0, 0);
    isolated |= CALL(98, alias + 4, FUTEX_WAKE_BITSET, 1, 0, 0, 1);
    long woken = CALL(98, alias + 4, FUTEX_WAKE_BITSET, 1, 0, 0, 2);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record(name, moved, isolated, woken, status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
}

static void file_robust_case(long owner_map, long waiter_map)
{
    struct robust_head { void *next; long offset; void *pending; };
    struct robust_node { void *next; unsigned word; };
    struct robust_node *node = (void *)(owner_map + 64);
    int owner_ready[2], release[2], waiter_ready[2], owner_status, waiter_status;
    char signal;
    abi_require(SC2(59, owner_ready, 0) == 0 && SC2(59, release, 0) == 0 &&
                SC2(59, waiter_ready, 0) == 0);
    long owner = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(owner >= 0);
    if (!owner) {
        struct robust_head head = {node, 8, 0};
        node->next = &head;
        node->word = (unsigned)SC0(178) | 0x80000000U;
        abi_require(SC2(99, &head, sizeof(head)) == 0 &&
                    SC3(64, owner_ready[1], "r", 1) == 1 &&
                    SC3(63, release[0], &signal, 1) == 1);
        abi_exit(0);
    }
    abi_require(SC3(63, owner_ready[0], &signal, 1) == 1);
    long word = waiter_map + 72;
    unsigned expected = *(volatile unsigned *)word;
    long waiter = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(waiter >= 0);
    if (!waiter) {
        const struct futex_timeout timeout = {2, 0};
        abi_require(SC3(64, waiter_ready[1], "r", 1) == 1);
        abi_exit(CALL(98, word, 0, expected, &timeout, 0, 0) == 0 ? 0 : 22);
    }
    abi_require(SC3(63, waiter_ready[0], &signal, 1) == 1);
    long moved = wait_until_queued((void *)word, (void *)(word + 4), 1);
    long restored = wait_until_queued((void *)(word + 4), (void *)word, 1);
    abi_require(SC3(64, release[1], "x", 1) == 1 &&
                SC4(260, owner, &owner_status, 0, 0) == owner &&
                SC4(260, waiter, &waiter_status, 0, 0) == waiter);
    abi_record("futex.file-robust", moved, restored, owner_status,
               waiter_status, 0, 0);
    abi_record("futex.file-owner-died", node->word == 0xc0000000U,
               -1, -1, 0, 0, 0);
    for (unsigned i=0; i<2; i++)
        abi_require(SC1(57, owner_ready[i]) == 0 && SC1(57, release[i]) == 0 &&
                    SC1(57, waiter_ready[i]) == 0);
}

static void file_and_sysv_cases(void)
{
    long fd = abi_open("/futex-data", 2 | 64 | 128);
    long other_fd = abi_open("/futex-other", 2 | 64 | 128);
    abi_require(fd >= 0 && other_fd >= 0);
    abi_require(SC2(46, fd, 2 * ABI_PAGE_SIZE) == 0 &&
                SC2(46, other_fd, ABI_PAGE_SIZE) == 0);
    abi_require(SC5(37, -100, "/futex-data", -100, "/futex-link", 0) == 0);
    long independent = abi_open("/futex-data", 2);
    long linked = abi_open("/futex-link", 2);
    abi_require(independent >= 0 && linked >= 0);
    long a = CALL(222, 0, 2 * ABI_PAGE_SIZE, 3, 1, fd, 0);
    long b = CALL(222, 0, 2 * ABI_PAGE_SIZE, 3, 1, fd, 0);
    long c = CALL(222, 0, 2 * ABI_PAGE_SIZE, 3, 1, independent, 0);
    long d = CALL(222, 0, ABI_PAGE_SIZE, 3, 1, linked, ABI_PAGE_SIZE);
    long other = CALL(222, 0, ABI_PAGE_SIZE, 3, 1, other_fd, 0);
    abi_require(a >= 0 && b >= 0 && c >= 0 && d >= 0 && other >= 0);
    abi_require(SC1(57, fd) == 0 && SC1(57, independent) == 0 &&
                SC1(57, linked) == 0 && SC1(57, other_fd) == 0);
    abi_require(SC3(35, -100, "/futex-data", 0) == 0 &&
                SC3(35, -100, "/futex-link", 0) == 0);
    backing_wait_case("futex.file-alias", a + ABI_PAGE_SIZE,
                      b + ABI_PAGE_SIZE, b, other);
    backing_wait_case("futex.file-independent-open", a + ABI_PAGE_SIZE,
                      c + ABI_PAGE_SIZE, c, other);
    backing_wait_case("futex.file-hardlink-offset", a + ABI_PAGE_SIZE,
                      d, c, other);
    int ready[2], status;
    char signal;
    abi_require(SC2(59, ready, 0) == 0);
    long child = fork_wait((void *)d, ready[0], ready[1], 0);
    abi_require(SC1(57, ready[1]) == 0 && SC3(63, ready[0], &signal, 1) == 1);
    long moved = wait_until_queued((void *)d, (void *)(d + 4), 1);
    abi_require(SC2(129, child, 9) == 0 && SC4(260, child, &status, 0, 0) == child);
    abi_record("futex.file-killed", moved, CALL(98, d + 4, 1, 1, 0, 0, 0),
               -1, status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
    file_robust_case(a + ABI_PAGE_SIZE, d);
    const struct futex_timeout expired = {0, 0};
    abi_record("futex.file-timeout", CALL(98, d, 0, 0, &expired, 0, 0),
               -1, -1, 0, 0, 0);
    abi_require(SC2(215, a, 2 * ABI_PAGE_SIZE) == 0 &&
                SC2(215, b, 2 * ABI_PAGE_SIZE) == 0 &&
                SC2(215, c, 2 * ABI_PAGE_SIZE) == 0 &&
                SC2(215, d, ABI_PAGE_SIZE) == 0);
    long id = SC3(194, 0, 2 * ABI_PAGE_SIZE, 0600 | 01000);
    abi_require(id >= 0);
    a = SC3(196, id, 0, 0);
    b = SC3(196, id, 0, 0);
    abi_require(a >= 0 && b >= 0 && SC3(195, id, 0, 0) == 0);
    backing_wait_case("futex.sysv-alias", a + ABI_PAGE_SIZE,
                      b + ABI_PAGE_SIZE, b, other);
    abi_require(SC1(197, a) == 0 && SC1(197, b) == 0 &&
                SC2(215, other, ABI_PAGE_SIZE) == 0);
    abi_require(SC3(35, -100, "/futex-other", 0) == 0);
}

void abi_futex_shared_cases(void)
{
    long shared = CALL(222, 0, (2 * ABI_PAGE_SIZE), 3, 0x21, -1, 0);
    int ready[2], status = 0;
    char signal;
    long child, result;

    abi_require(shared >= 0 && SC2(59, ready, 0) == 0);
    child = fork_wait((void *)(shared + ABI_PAGE_SIZE), ready[0], ready[1],
                      (void *)shared);
    abi_require(SC1(57, ready[1]) == 0);
    abi_require(SC3(63, ready[0], &signal, 1) == 1);
    result = wait_until_queued((void *)(shared + ABI_PAGE_SIZE), 0, 0);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("futex.shared-wake", result, -1, -1, status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
    abi_require(SC2(215, shared, (2 * ABI_PAGE_SIZE)) == 0);

    shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    long target = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x22, -1, 0);
    abi_require(shared >= 0 && target >= 0 && SC2(59, ready, 0) == 0);
    child = fork_wait((void *)shared, ready[0], ready[1], 0);
    abi_require(SC1(57, ready[1]) == 0);
    abi_require(SC3(63, ready[0], &signal, 1) == 1);
    result = wait_until_queued((void *)shared, (void *)target, 1);
    long source_wake = CALL(98, shared, 1, 1, 0, 0, 0);
    abi_require(SC2(215, shared, ABI_PAGE_SIZE) == 0);
    long target_wake = CALL(98, target, 1, 1, 0, 0, 0);
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("futex.shared-requeue", result, source_wake,
               target_wake, status, 0, 0);
    abi_require(SC1(57, ready[0]) == 0);
    abi_require(SC2(215, target, ABI_PAGE_SIZE) == 0);

    result = CALL(98, 8, 1, 1, 0, 0, 0);
    abi_record("futex.shared-bad-wake", result, -1, -1, 0, 0, 0);
    shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    abi_require(shared >= 0 && SC3(226, shared, ABI_PAGE_SIZE, 0) == 0);
    result = CALL(98, shared, 1, 1, 0, 0, 0);
    abi_record("futex.shared-protected-wake", result, -1, -1, 0, 0, 0);
    abi_require(SC2(215, shared, ABI_PAGE_SIZE) == 0);
    shared = CALL(222, 0, ABI_PAGE_SIZE, 3, 0x21, -1, 0);
    abi_require(shared >= 0);
    *(volatile unsigned *)shared = 0;
    abi_require(SC3(226, shared, ABI_PAGE_SIZE, 4) == 0);
    abi_record("futex.shared-exec-only-wake", CALL(98, shared, 1, 1, 0, 0, 0),
               -1, -1, 0, 0, 0);
    abi_require(SC2(215, shared, ABI_PAGE_SIZE) == 0);
    file_and_sysv_cases();
}
