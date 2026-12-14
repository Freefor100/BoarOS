/* 模型只替换CSR/跨核通知；活动集合与切换交接来自生产MM。 */
#include <kernel/mm_backend.h>
#include <kernel/heap.h>
#include <kernel/uaccess.h>
#include <kernel/cpu.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if BOAROS_USER_SMP && defined(REMOTE_USER_CASE)
#include "../../kernel/sched/private.h"
#include "../../mm/uaccess_internal.h"
void mm_test_bind(struct kernel_mm *);
unsigned mm_test_parked(unsigned);
#endif

void mm_test_attach(unsigned);
#ifdef REMOTE_USER_CASE
#endif
extern _Thread_local uint64_t mm_test_context;
static unsigned char pool[4 * 1024 * 1024] __attribute__((aligned(4096)));
static struct physical_page_allocator allocator;
static struct kernel_heap heap;
static struct kernel_mm mm;
static uint64_t context, kernel_context;
static unsigned sampled, entered, allow_send, pause_exit, exiting, allow_exit, sample_activation;
static _Thread_local unsigned flushes, instruction_sync;
static uint64_t reentry_table, reentry_address;
static unsigned reentry_entered, reentry_release;
static unsigned membership_pause, membership_entered, membership_flush;
static unsigned membership_joined, membership_leave, membership_left;
static unsigned membership_sync, membership_sampled, membership_ack, membership_done;
static uint64_t membership_address;
static unsigned publication_mode, publication_ready, publication_done, publication_leave;
static unsigned publication_visible, publication_invalid, publication_syncs;
static unsigned publication_instruction_request, publication_instruction_ack;
static unsigned publication_execute_ready, publication_execute_ready_seen;
static unsigned publication_executable_done, publication_executable_seen, publication_instruction_syncs;
static const uint64_t publication_address = UINT64_C(0x20000000);
static unsigned exclusive_cow, exclusive_cow_syncs;
static uint64_t exclusive_cow_address, exclusive_cow_physical;
#ifdef REMOTE_USER_CASE
static unsigned copying, cow_fences;
static uint64_t cow_old;
static unsigned sparse, walk_calls;
static unsigned expect_nonleaf_sync;
static unsigned fail_copy;
static uint64_t failed_page;
static unsigned table_oom, table_allocations, oom_preparing, oom_observed;
static unsigned allocation_calls;
static uint64_t *oom_root_slot, observed_parent;
enum physical_page_status __real_physical_page_allocate(struct physical_page_allocator *,uint64_t *);
enum physical_page_status __wrap_physical_page_allocate(struct physical_page_allocator *a,uint64_t *address)
{
    __atomic_fetch_add(&allocation_calls,1,__ATOMIC_RELAXED);
    /* Keep the failure in force if the fault drops its gate and retries. */
    if (table_oom && ++table_allocations>=2) {
        __atomic_store_n(&oom_preparing,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&oom_observed,__ATOMIC_ACQUIRE)) sched_yield();
        return PHYSICAL_PAGE_STATUS_EMPTY;
    }
    enum physical_page_status status=__real_physical_page_allocate(a,address);
    if (!status && fail_copy) failed_page=*address;
    return status;
}
int __real_physical_page_try_base(struct physical_page_allocator *,uint64_t *);
int __wrap_physical_page_try_base(struct physical_page_allocator *a,uint64_t *address)
{
    __atomic_fetch_add(&allocation_calls,1,__ATOMIC_RELAXED);
    int supplied=__real_physical_page_try_base(a,address);
    if (supplied && fail_copy) failed_page=*address;
    return supplied;
}
enum physical_page_status __real_physical_page_map_owned(const struct physical_page_allocator *,uint64_t,void **);
enum physical_page_status __wrap_physical_page_map_owned(const struct physical_page_allocator *a,uint64_t address,void **pointer)
{
    if (fail_copy && address==failed_page) { fail_copy=0; return PHYSICAL_PAGE_STATUS_INVALID; }
    return __real_physical_page_map_owned(a,address,pointer);
}
enum riscv_sv39_status __real_riscv_sv39_user_detach_range(struct riscv_sv39_user_space *,uint64_t,uint64_t,
    struct kernel_mm_detach_cursor *,struct kernel_mm_retirement *,void (*)(void *,uint64_t,uint64_t),void *);
enum riscv_sv39_status __wrap_riscv_sv39_user_detach_range(struct riscv_sv39_user_space *space,uint64_t start,uint64_t end,
    struct kernel_mm_detach_cursor *cursor,struct kernel_mm_retirement *batch,
    void (*before_detach)(void *,uint64_t,uint64_t),void *owner)
{
    if (sparse) walk_calls++;
    return __real_riscv_sv39_user_detach_range(space,start,end,cursor,batch,before_detach,owner);
}
#endif
static void await(unsigned *flag)
{ while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) sched_yield(); }
static void publish(unsigned *flag)
{ __atomic_store_n(flag, 1, __ATOMIC_RELEASE); }
static void *page_access(uint64_t address)
{
    if (address == reentry_table && kernel_cpu_current()->hardware_id == 3) {
        publish(&reentry_entered);
        await(&reentry_release);
    }
    return (void *)(uintptr_t)address;
}
static int page_address(const void *pointer, uint64_t *address)
{ *address = (uintptr_t)pointer; return 1; }
void kernel_console_putc(char c) { fputc(c, stderr); }
void mm_test_unavailable(void) { abort(); }
void kernel_assert_service_context(void) { assert(kernel_cpu_current()->logical_id == 0); }
void kernel_cpu_flush_notifications(void) {}
void kernel_cpu_notify(struct kernel_cpu *cpu, unsigned events) { (void)cpu; (void)events; abort(); }
void mm_test_fence(uint64_t address, int instructions)
{
    if (publication_mode && kernel_cpu_current()->logical_id == 1 && !instructions &&
        __atomic_load_n(&publication_invalid, __ATOMIC_ACQUIRE)) {
        /* The peer may have cached an invalid nonleaf, not just this leaf. */
        assert(address == UINT64_MAX);
        __atomic_store_n(&publication_invalid, 0, __ATOMIC_RELEASE);
    }
    if (!instructions && kernel_cpu_current()->logical_id == 1 &&
        mm_test_context == context && __atomic_exchange_n(&membership_pause, 0, __ATOMIC_ACQ_REL)) {
        /* 活动bit已发布，切root后的本地失效尚未完成。 */
        publish(&membership_entered); await(&membership_flush);
    }
    if (instructions) instruction_sync++; else flushes++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (kernel_cpu_current()->logical_id == 1 && mm_test_context == kernel_context &&
        __atomic_load_n(&pause_exit, __ATOMIC_ACQUIRE)) {
        assert(!kernel_cpu_current()->raw_locks);
        publish(&exiting); await(&allow_exit);
    }
}
static void *hold_reentry_lookup(void *unused)
{
    (void)unused;
    mm_test_attach(3);
    struct kernel_mm_mapping mapping;
    assert(!kernel_mm_lookup(&mm, reentry_address, &mapping));
    return NULL;
}
static unsigned history_left, history_published;
static void *reenter_after_local_publication(void *unused)
{
    (void)unused;
    mm_test_attach(1); kernel_cpu_current()->logical_id = 1;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(!kernel_mm_activate(NULL, kernel_context));
    unsigned instructions = instruction_sync;
    publish(&history_left); await(&history_published);
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(instruction_sync == instructions + 1);
    assert(!kernel_mm_activate(NULL, kernel_context));
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(instruction_sync == instructions + 1);
    assert(!kernel_mm_activate(NULL, kernel_context));
    return NULL;
}
static void inactive_instruction_publication(void)
{
    pthread_t peer;
    assert(!pthread_create(&peer, NULL, reenter_after_local_publication, NULL));
    await(&history_left);
    assert(!kernel_mm_flush_instructions(&mm, 1));
    publish(&history_published);
    assert(!pthread_join(peer, NULL));
    puts("MM retained instruction history detects LOCAL publication while CPU is absent");
}
static void same_mm_reentry(uint64_t address)
{
    assert(!kernel_mm_activate(&mm, kernel_context));
    unsigned tlb = flushes, instructions = instruction_sync;
    const uint64_t ppn_mask = (UINT64_C(1) << 44) - 1;
    const uint64_t *root = (const uint64_t *)(uintptr_t)((context & ppn_mask) << 12);
    /* The root is already mapped in the user space object. Stop at the
     * first child table actually resolved by the lookup. */
    reentry_table = ((root[(address >> 30) & 511] >> 10) & ppn_mask) << 12;
    assert(reentry_table);
    reentry_address = address;
    pthread_t lookup;
    alarm(10);
    assert(!pthread_create(&lookup, NULL, hold_reentry_lookup, NULL));
    await(&reentry_entered);
    /* 已在活动集合的同MM切换，不等待读者持有的PTE发布锁。 */
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == tlb && instruction_sync == instructions);
    /* 同一稳定MM的离开与再次进入也无需等无关PTE查询结束。 */
    assert(!kernel_mm_activate(NULL, kernel_context));
    assert(!kernel_mm_activate(&mm, kernel_context));
    /* A root switch still invalidates translations. With no instruction
     * publication, returning to this MM must retain this CPU's completed I$. */
    assert(flushes == tlb + 2 && instruction_sync == instructions);
    publish(&reentry_release);
    assert(!pthread_join(lookup, NULL));
    alarm(0);
    reentry_table = 0;
    assert(!kernel_mm_activate(NULL, kernel_context));
    mm_test_context = context;
    puts("MM same-root reuse and leave/rejoin progress during an independent PTE lookup");
}
static void *joining_during_unmap(void *unused)
{
    (void)unused; mm_test_attach(1); kernel_cpu_current()->logical_id = 1;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == 1 && instruction_sync == 1);
    struct kernel_mm_mapping mapping;
    assert(kernel_mm_lookup(&mm, membership_address, &mapping) == KERNEL_MM_STATUS_NOT_MAPPED);
    /* 停顿期间发布了新代次；首次进入只记录失效前捕获的旧代次。 */
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == 2 && instruction_sync == 1);
    publish(&membership_joined); await(&membership_leave);
    assert(!kernel_mm_activate(NULL, kernel_context));
    publish(&membership_left);
    return NULL;
}
static void *unmap_joining_cpu(void *unused)
{
    (void)unused; mm_test_attach(0); mm_test_context = context;
    assert(!kernel_mm_munmap(&mm, membership_address, BOAROS_PAGE_SIZE));
    publish(&membership_done);
    return NULL;
}
static void membership_before_publication(uint64_t address)
{
    membership_address = address;
    struct kernel_mm_mapping mapping;
    assert(!kernel_mm_lookup(&mm, address, &mapping));
    uint64_t physical = mapping.physical_address;
    uint64_t available = physical_page_available(&allocator);
    pthread_t visitor, modifier;
    membership_pause = membership_sync = 1;
    alarm(10);
    assert(!pthread_create(&visitor, NULL, joining_during_unmap, NULL));
    await(&membership_entered);
    assert(!pthread_create(&modifier, NULL, unmap_joining_cpu, NULL));
    await(&membership_sampled);
    struct kernel_mm_concurrency_state state;
    kernel_mm_get_concurrency_state(&mm, &state);
    assert(state.active_cpus == 2 && state.pending_retirement);
    publish(&membership_flush); await(&membership_joined);
    assert(!__atomic_load_n(&membership_done, __ATOMIC_ACQUIRE));
    publish(&membership_leave); await(&membership_left);
    kernel_mm_get_concurrency_state(&mm, &state);
    uint32_t references;
    assert(!state.active_cpus && state.pending_retirement);
    assert(!physical_page_reference_count(&allocator, physical, &references) && references == 1);
    assert(!__atomic_load_n(&membership_done, __ATOMIC_ACQUIRE));
    /* 清除活动bit不能替代已经采样的最后目标确认。 */
    publish(&membership_ack);
    assert(!pthread_join(visitor, NULL) && !pthread_join(modifier, NULL));
    alarm(0); membership_sync = 0;
    kernel_mm_get_concurrency_state(&mm, &state);
    assert(!state.active_cpus && !state.pending_retirement && membership_done);
    assert(physical_page_available(&allocator) > available);
    uint64_t placed; unsigned char byte = 19; size_t copied;
    assert(!kernel_mm_mmap_anonymous(&mm, address, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &placed));
    assert(!kernel_copy_to_user(&mm, address, &byte, 1, &copied) && copied == 1);
    puts("MM join before PTE withdrawal, leave during held last-target acknowledgement and retired owners verified");
}
static void *publication_peer(void *unused)
{
    (void)unused; mm_test_attach(1); kernel_cpu_current()->logical_id = 1;
    assert(!kernel_mm_activate(&mm, kernel_context));
    for (unsigned i = 0; i < 2; i++) {
        uint64_t address = publication_address + i * BOAROS_PAGE_SIZE;
        struct kernel_mm_mapping mapping;
        assert(kernel_mm_lookup(&mm, address, &mapping) == KERNEL_MM_STATUS_NOT_MAPPED);
        __atomic_store_n(&publication_invalid, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&publication_ready, i + 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&publication_visible, __ATOMIC_ACQUIRE) != i + 1) sched_yield();
        assert(__atomic_load_n(&publication_invalid, __ATOMIC_ACQUIRE));
        assert(!kernel_mm_lookup(&mm, address, &mapping) && (mapping.permissions & KERNEL_MM_WRITE));
        unsigned before = flushes, before_instructions = instruction_sync;
        assert(!kernel_mm_activate(&mm, kernel_context));
        assert(flushes == before && instruction_sync == before_instructions);
        assert(__atomic_load_n(&publication_invalid, __ATOMIC_ACQUIRE));
        assert(!kernel_mm_resolve_user_fault(&mm, address, KERNEL_MM_WRITE));
        assert(flushes == before + 1 && instruction_sync == before_instructions);
        assert(!__atomic_load_n(&publication_invalid, __ATOMIC_ACQUIRE));
        assert(!kernel_mm_activate(&mm, kernel_context));
        assert(flushes == before + 1 && instruction_sync == before_instructions);
        if (i == 1) {
            before = flushes;
            assert(!kernel_mm_activate(NULL, kernel_context));
            assert(!kernel_mm_activate(&mm, kernel_context));
            assert(flushes == before + 2 && instruction_sync == before_instructions);
            assert(!kernel_mm_lookup(&mm, address, &mapping) && (mapping.permissions & KERNEL_MM_WRITE));
        }
        __atomic_store_n(&publication_done, i + 1, __ATOMIC_RELEASE);
    }
    await(&publication_execute_ready);
    assert(!kernel_mm_activate(&mm, kernel_context));
    unsigned before = flushes;
    publish(&publication_execute_ready_seen);
    await(&publication_instruction_request);
    struct kernel_mm_mapping executable;
    assert(!kernel_mm_lookup(&mm, publication_address + 2 * BOAROS_PAGE_SIZE, &executable));
    assert((executable.permissions & (KERNEL_MM_READ | KERNEL_MM_EXECUTE)) ==
        (KERNEL_MM_READ | KERNEL_MM_EXECUTE) && !(executable.permissions & KERNEL_MM_WRITE));
    mm_test_fence(0, 1);
    assert(!__atomic_load_n(&publication_executable_done, __ATOMIC_ACQUIRE));
    publish(&publication_instruction_ack);
    await(&publication_executable_done);
    /* New executable bytes require I$ publication, but have no old TLB entry
     * to revoke. Reentry must not clear the peer's valid data translations. */
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before);
    publish(&publication_executable_seen);
    await(&publication_leave);
    assert(!kernel_mm_activate(NULL, kernel_context));
    return NULL;
}
static void new_mapping_publication(void)
{
    uint64_t placed;
    assert(!kernel_mm_mmap_anonymous(&mm, publication_address, 3 * BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &placed));
    assert(!kernel_mm_activate(&mm, kernel_context));
    publication_mode = 1;
    pthread_t peer; alarm(10);
    assert(!pthread_create(&peer, NULL, publication_peer, NULL));
    for (unsigned i = 0; i < 2; i++) {
        while (__atomic_load_n(&publication_ready, __ATOMIC_ACQUIRE) != i + 1) sched_yield();
        assert(!kernel_mm_resolve_user_fault(&mm,
            publication_address + i * BOAROS_PAGE_SIZE, KERNEL_MM_WRITE));
        assert(publication_syncs == i + 1);
        unsigned before = flushes, before_instructions = instruction_sync;
        assert(!kernel_mm_activate(&mm, kernel_context));
        assert(flushes == before && instruction_sync == before_instructions);
        __atomic_store_n(&publication_visible, i + 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&publication_done, __ATOMIC_ACQUIRE) != i + 1) sched_yield();
    }
    publication_mode = 4;
    assert(!kernel_mm_mprotect(&mm, publication_address + 2 * BOAROS_PAGE_SIZE,
        BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_EXECUTE));
    assert(!kernel_mm_activate(&mm, kernel_context));
    publish(&publication_execute_ready);
    await(&publication_execute_ready_seen);
    publication_mode = 2;
    unsigned before = publication_syncs, before_instructions = instruction_sync;
    unsigned before_flushes = flushes;
    struct kernel_mm_concurrency_state state;
    kernel_mm_get_concurrency_state(&mm, &state);
    uint64_t generation = state.generation;
    assert(!kernel_mm_resolve_user_fault(&mm,
        publication_address + 2 * BOAROS_PAGE_SIZE, KERNEL_MM_EXECUTE));
    assert(publication_syncs == before + 1);
    assert(flushes == before_flushes + 1 && instruction_sync == before_instructions + 1);
    assert(publication_instruction_syncs == 1);
    kernel_mm_get_concurrency_state(&mm, &state);
    assert(state.generation == generation && !state.pending_retirement && state.active_cpus == 3);
    publish(&publication_executable_done);
    before = flushes;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before);
    await(&publication_executable_seen);
    publication_mode = 4;
    assert(!kernel_mm_mprotect(&mm, publication_address, BOAROS_PAGE_SIZE, KERNEL_MM_READ));
    before = flushes; before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before + 1 && instruction_sync == before_instructions);
    before = publication_syncs;
    assert(kernel_mm_resolve_user_fault(&mm, publication_address, KERNEL_MM_WRITE) == KERNEL_MM_STATUS_ACCESS);
    assert(publication_syncs == before);
    publication_mode = 0;
    publish(&publication_leave);
    assert(!pthread_join(peer, NULL)); alarm(0);
    assert(!kernel_mm_activate(NULL, kernel_context)); mm_test_context = context;
    assert(!kernel_mm_munmap(&mm, publication_address, 3 * BOAROS_PAGE_SIZE));
    puts("MM fresh executable publication flushes only local TLB and confirms both instruction caches; revocation still confirms both TLBs");
}
static void executable_exclusive_cow(void)
{
    struct kernel_mm child = {0};
    uint64_t placed;
    exclusive_cow_address = publication_address + UINT64_C(0x600000);
    assert(!kernel_mm_mmap_anonymous(&mm, exclusive_cow_address, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE | KERNEL_MM_EXECUTE, KERNEL_MM_MAP_FIXED, &placed));
    assert(!kernel_mm_activate(&mm, kernel_context));
    unsigned char byte = 0x53;
    size_t copied;
    assert(!kernel_copy_to_user(&mm, exclusive_cow_address, &byte, 1, &copied) && copied == 1);
    assert(!kernel_mm_fork(&child, &mm));
    assert(!kernel_mm_release(&child));
    struct kernel_mm_mapping mapping;
    assert(!kernel_mm_lookup(&mm, exclusive_cow_address, &mapping));
    exclusive_cow_physical = mapping.physical_address;
    assert((mapping.permissions & (KERNEL_MM_READ | KERNEL_MM_EXECUTE)) ==
        (KERNEL_MM_READ | KERNEL_MM_EXECUTE) && !(mapping.permissions & KERNEL_MM_WRITE));
    uint32_t references;
    assert(!physical_page_reference_count(&allocator, exclusive_cow_physical, &references) && references == 1);
    assert(!kernel_mm_activate(&mm, kernel_context));
    unsigned before_flushes = flushes, before_instructions = instruction_sync;
    uint64_t available = physical_page_available(&allocator);
    struct kernel_mm_concurrency_state state;
    exclusive_cow = 1;
    assert(!kernel_mm_resolve_user_fault(&mm, exclusive_cow_address, KERNEL_MM_WRITE));
    exclusive_cow = 0;
    assert(exclusive_cow_syncs == 1 && flushes == before_flushes + 1 &&
        instruction_sync == before_instructions);
    assert(!kernel_mm_lookup(&mm, exclusive_cow_address, &mapping) &&
        mapping.physical_address == exclusive_cow_physical && (mapping.permissions & KERNEL_MM_WRITE));
    assert(physical_page_available(&allocator) == available);
    kernel_mm_get_concurrency_state(&mm, &state);
    assert(!state.pending_retirement);
    assert(!kernel_copy_from_user(&mm, &byte, exclusive_cow_address, 1, &copied) && copied == 1 && byte == 0x53);
    byte = 0x74;
    assert(!kernel_copy_to_user(&mm, exclusive_cow_address, &byte, 1, &copied) && copied == 1);
    assert(!kernel_copy_from_user(&mm, &byte, exclusive_cow_address, 1, &copied) && copied == 1 && byte == 0x74);
    assert(!kernel_mm_activate(NULL, kernel_context)); mm_test_context = context;
    assert(!kernel_mm_munmap(&mm, exclusive_cow_address, BOAROS_PAGE_SIZE));
    puts("MM exclusive executable COW restores write permission on the same bytes/page without instruction synchronization or retirement");
}
static void fresh_population_reentry(void)
{
    uint64_t address = publication_address + UINT64_C(0x400000), placed;
    assert(!kernel_mm_mmap_anonymous(&mm, address, 3 * BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &placed));
    assert(!kernel_mm_activate(&mm, kernel_context));
    publication_mode = 3;
    unsigned before = publication_syncs;
    assert(!kernel_mm_populate(&mm, address, address + 3 * BOAROS_PAGE_SIZE, KERNEL_MM_WRITE));
    assert(publication_syncs == before + 2); /* new nonleaf, then the leaf batch */
    before = flushes;
    unsigned before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before && instruction_sync == before_instructions);
    publication_mode = 0;
    assert(!kernel_mm_activate(NULL, kernel_context)); mm_test_context = context;
    assert(!kernel_mm_munmap(&mm, address, 3 * BOAROS_PAGE_SIZE));
    puts("MM fresh anonymous population confirms its nonleaf and leaf batch without invalidating same-root reuse");
}
#if BOAROS_MAX_CPUS == 4
static unsigned many_mm_entered, many_mm_release, many_mm_sampled, many_mm_sync;
static uint64_t many_mm_page;
static void *many_mm_visitor(void *argument)
{
    unsigned id=(uintptr_t)argument;mm_test_attach(id);kernel_cpu_current()->logical_id=id;
    if(id==3)await(&many_mm_sampled);
    assert(!kernel_mm_activate(&mm,kernel_context));
    __atomic_fetch_or(&many_mm_entered,1U<<id,__ATOMIC_RELEASE);
    await(&many_mm_release);assert(!kernel_mm_activate(0,kernel_context));return NULL;
}
static void many_mm_activity(uint64_t address)
{
    assert(!kernel_mm_activate(&mm,kernel_context));
    pthread_t visitors[3];
    for(unsigned id=1;id<4;id++) {
        assert(!pthread_create(&visitors[id-1],0,many_mm_visitor,(void *)(uintptr_t)id));
        if(id<3)while(!(__atomic_load_n(&many_mm_entered,__ATOMIC_ACQUIRE)&(1U<<id)))sched_yield();
    }
    struct kernel_mm_mapping mapping;assert(!kernel_mm_lookup(&mm,address,&mapping));many_mm_page=mapping.physical_address;
    struct kernel_mm_concurrency_state state;kernel_mm_get_concurrency_state(&mm,&state);assert(state.active_cpus==7);
    many_mm_sync=1;assert(!kernel_mm_munmap(&mm,address,BOAROS_PAGE_SIZE));many_mm_sync=0;
    assert(kernel_mm_lookup(&mm,address,&mapping)==KERNEL_MM_STATUS_NOT_MAPPED);
    kernel_mm_get_concurrency_state(&mm,&state);assert(state.active_cpus==15 && !state.pending_retirement);
    publish(&many_mm_release);
    for(unsigned i=0;i<3;i++)assert(!pthread_join(visitors[i],0));
    assert(!kernel_mm_activate(0,kernel_context));mm_test_context=context;
    kernel_mm_get_concurrency_state(&mm,&state);assert(!state.active_cpus && !state.pending_retirement);
    uint64_t placed;assert(!kernel_mm_mmap_anonymous(&mm,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&placed));
    unsigned char byte=19;size_t copied;assert(!kernel_copy_to_user(&mm,address,&byte,1,&copied) && copied==1);
    puts("MM four executors: sampled targets 0/1/2, late CPU3 joins during retired-page hold, all active and retirement owners returned");
}
#endif
void riscv_smp_sync_user(uint32_t targets, uint64_t address, uint64_t size, int instructions)
{
    (void)address; (void)size; (void)instructions;
    assert(!kernel_cpu_current()->raw_locks);
    if (exclusive_cow) {
        assert(!(targets & ~UINT32_C(1)) && address == exclusive_cow_address &&
            size == BOAROS_PAGE_SIZE && !instructions);
        struct kernel_mm_concurrency_state state;
        kernel_mm_get_concurrency_state(&mm, &state);
        uint32_t references;
        assert(!state.pending_retirement &&
            !physical_page_reference_count(&allocator, exclusive_cow_physical, &references) && references == 1);
        exclusive_cow_syncs++;
        mm_test_fence(address, 0);
        return;
    }
    if (publication_mode) {
        assert(kernel_cpu_current()->logical_id == 0);
        if (publication_mode == 1) {
            assert(!targets && !instructions);
            if (!publication_syncs) assert(!address && size == UINT64_MAX);
            else assert(address == publication_address + BOAROS_PAGE_SIZE && size == BOAROS_PAGE_SIZE);
        } else if (publication_mode == 2) {
            assert(!targets && !instructions);
            assert(address == publication_address + 2 * BOAROS_PAGE_SIZE && size == BOAROS_PAGE_SIZE);
        } else if (publication_mode == 3) assert(!targets && !instructions);
        else assert(targets == 3);
        publication_syncs++;
        mm_test_fence(size == BOAROS_PAGE_SIZE ? address : UINT64_MAX, 0);
        if (instructions) mm_test_fence(0, 1);
        return;
    }
    if (membership_sync) {
        /* 最后一个叶被移除也会退休空非叶，实际同步覆盖完整翻译。 */
        assert(targets == 2 && !address && size == UINT64_MAX && !instructions);
        publish(&membership_sampled); await(&membership_ack);
        assert(!__atomic_load_n(&membership_done, __ATOMIC_ACQUIRE));
        mm_test_fence(address, 0);
        return;
    }
#if BOAROS_MAX_CPUS == 4
    if(many_mm_sync) {
        if(many_mm_sync==2) {
            assert(targets==15);mm_test_fence(size==BOAROS_PAGE_SIZE?address:UINT64_MAX,0);
            if(instructions)mm_test_fence(0,1);
            return;
        }
        assert(targets==7);many_mm_sync=2;publish(&many_mm_sampled);
        while(__atomic_load_n(&many_mm_entered,__ATOMIC_ACQUIRE)!=14)sched_yield();
        struct kernel_mm_concurrency_state state;uint32_t references;
        kernel_mm_get_concurrency_state(&mm,&state);assert(state.active_cpus==15);
        assert(!physical_page_reference_count(&allocator,many_mm_page,&references) && references);
        mm_test_fence(size==BOAROS_PAGE_SIZE?address:UINT64_MAX,0);
        if(instructions)mm_test_fence(0,1);
        return;
    }
#endif
    uint32_t local = kernel_cpu_current()->active_mm_record ?
        UINT32_C(1) << kernel_cpu_current()->logical_id : 0;
    assert(!(targets & ~local));
#ifdef REMOTE_USER_CASE
    if (expect_nonleaf_sync) { assert(address==0 && size==UINT64_MAX); expect_nonleaf_sync=0; }
    if (copying) {
        uint32_t references;
        assert(!physical_page_reference_count(&allocator, cow_old, &references));
        assert(references >= 2); /* child与尚未确认失效的旧父PTE owner均存在。 */
        cow_fences++;
    }
#endif
    /* 修改者已采样空集合；CPU1随后首次进入，不能靠本次远端通知。 */
    if (sample_activation) { publish(&sampled); await(&allow_send); }
    mm_test_fence(size==BOAROS_PAGE_SIZE?address:UINT64_MAX,0);
    if (instructions) mm_test_fence(0,1);
}
static unsigned icache_ready, icache_local_done, icache_local_seen;
static unsigned icache_request, icache_nested_done, icache_allow_ack, icache_ack;
static unsigned icache_finished, icache_remote_exit, icache_global_calls;
#if BOAROS_MAX_CPUS == 4
static unsigned icache_late_entered, icache_late_exit;
#endif
void riscv_smp_sync_instructions(uint32_t targets)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    assert(cpu->preempt_depth && !cpu->raw_locks);
    mm_test_fence(0,1);
    if (publication_mode == 2) {
        assert(cpu->logical_id == 0 && targets == 3);
        publication_instruction_syncs++;
        publish(&publication_instruction_request);
        await(&publication_instruction_ack);
        assert(!__atomic_load_n(&publication_executable_done, __ATOMIC_ACQUIRE));
        return;
    }
    if (!(targets & ~(1U<<cpu->logical_id))) return;
    assert(cpu->logical_id==0 && targets==3);
    icache_global_calls++;
    publish(&icache_request);
    await(&icache_ack);
    assert(!__atomic_load_n(&icache_finished,__ATOMIC_ACQUIRE));
}
static void *icache_remote(void *unused)
{
    (void)unused;mm_test_attach(1);kernel_cpu_current()->logical_id=1;
    assert(!kernel_mm_activate(&mm,kernel_context));
    unsigned tlb=flushes, instructions=instruction_sync;
    publish(&icache_ready);await(&icache_local_done);
    /* LOCAL left this already-active CPU stale; same-root entry must sync I$. */
    assert(!kernel_mm_activate(&mm,kernel_context));
    assert(flushes==tlb && instruction_sync==instructions+1);
    publish(&icache_local_seen);await(&icache_request);
    /* Publish a later generation while CPU0 waits for its old RFENCE ack. */
    assert(!kernel_mm_flush_instructions(&mm,1));
    instructions=instruction_sync;
    publish(&icache_nested_done);await(&icache_allow_ack);
    mm_test_fence(0,1);publish(&icache_ack);
    await(&icache_remote_exit);
    assert(!kernel_mm_activate(&mm,kernel_context));
    assert(flushes==tlb && instruction_sync==instructions+1);
    assert(!kernel_mm_activate(0,kernel_context));return NULL;
}
#if BOAROS_MAX_CPUS == 4
static void *icache_late(void *unused)
{
    (void)unused;mm_test_attach(2);kernel_cpu_current()->logical_id=2;
    await(&icache_nested_done);
    assert(!kernel_mm_activate(&mm,kernel_context));
    assert(instruction_sync==1);
    publish(&icache_late_entered);await(&icache_late_exit);
    assert(!kernel_mm_activate(0,kernel_context));return NULL;
}
#endif
static void *icache_ack_controller(void *unused)
{
    (void)unused;mm_test_attach(3);
    await(&icache_nested_done);
#if BOAROS_MAX_CPUS == 4
    await(&icache_late_entered);
#endif
    struct kernel_mm_concurrency_state state;
    kernel_mm_get_concurrency_state(&mm,&state);
    assert(state.references==2 && !state.pending_retirement);
    assert(state.active_cpus==
#if BOAROS_MAX_CPUS == 4
        7
#else
        3
#endif
    );
    /* Hold acknowledgement long enough to observe the still-running call. */
    assert(!__atomic_load_n(&icache_finished,__ATOMIC_ACQUIRE));
    publish(&icache_allow_ack);return NULL;
}
static void instruction_publication_cases(void)
{
    assert(!kernel_mm_activate(&mm,kernel_context));
    pthread_t remote,controller;
    assert(!pthread_create(&remote,0,icache_remote,0));await(&icache_ready);
    unsigned tlb=flushes,instructions=instruction_sync;
    assert(!kernel_mm_flush_instructions(&mm,1));
    assert(flushes==tlb && instruction_sync==instructions+1 && !icache_global_calls);
    instructions=instruction_sync;
    assert(!kernel_mm_activate(&mm,kernel_context));
    assert(flushes==tlb && instruction_sync==instructions);
    publish(&icache_local_done);await(&icache_local_seen);
#if BOAROS_MAX_CPUS == 4
    pthread_t late;assert(!pthread_create(&late,0,icache_late,0));
#endif
    assert(!pthread_create(&controller,0,icache_ack_controller,0));
    assert(!kernel_mm_flush_instructions(&mm,0));publish(&icache_finished);
    assert(icache_global_calls==1 && flushes==tlb && instruction_sync==instructions+1);
    /* The original call cannot claim the newer LOCAL generation was seen. */
    assert(!kernel_mm_activate(&mm,kernel_context));
    assert(flushes==tlb && instruction_sync==instructions+2);
    publish(&icache_remote_exit);assert(!pthread_join(remote,0) && !pthread_join(controller,0));
#if BOAROS_MAX_CPUS == 4
    publish(&icache_late_exit);assert(!pthread_join(late,0));
#endif
    assert(!kernel_mm_activate(0,kernel_context));
    struct kernel_mm_concurrency_state state;kernel_mm_get_concurrency_state(&mm,&state);
    assert(state.references==1 && !state.active_cpus && !state.pending_retirement);
    puts("MM instruction-only LOCAL/deferred entry, held RFENCE acknowledgement, concurrent generation and late CPU entry verified");
}
static void *modify(void *unused)
{
    (void)unused; mm_test_attach(0); mm_test_context = context;
    assert(!kernel_mm_mprotect(&mm, 0x40000, BOAROS_PAGE_SIZE, KERNEL_MM_READ));
    return 0;
}
static void *enter(void *unused)
{
    (void)unused; mm_test_attach(1); kernel_cpu_current()->logical_id = 1;
    await(&sampled);
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == 1 && instruction_sync == 1);
    unsigned before = flushes;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before && instruction_sync == 1); /* 同MM、同代次保留有效翻译。 */
    publish(&entered); await(&pause_exit);
    assert(!kernel_mm_activate(0, kernel_context));
    assert(!kernel_cpu_current()->active_mm_record);
    return 0;
}
#ifdef REMOTE_USER_CASE
static void *observe_partial_fault(void *unused)
{
    (void)unused; mm_test_attach(1); kernel_cpu_current()->logical_id=1;
    await(&oom_preparing);
    assert(!kernel_mm_activate(&mm,kernel_context));
    observed_parent=__atomic_load_n(oom_root_slot,__ATOMIC_ACQUIRE);
    assert(!kernel_mm_activate(0,kernel_context));
    publish(&oom_observed);
    return 0;
}
#if BOAROS_USER_SMP
static unsigned resident_protect, resident_started, resident_done;
static struct kernel_mm resident_child;
static void *resident_mutate(void *unused)
{
    (void)unused; mm_test_attach(3);
    kernel_cpu_current()->logical_id = 1;
    mm_test_context = context;
    mm_test_bind(&mm);
    kernel_task_current()->arch.user_mode = 1;
    publish(&resident_started);
    if (resident_protect)
        assert(!kernel_mm_mprotect(&mm,0x40000,BOAROS_PAGE_SIZE,KERNEL_MM_READ));
    else assert(!kernel_mm_fork(&resident_child,&mm));
    assert(!kernel_io_context_current()->user_pins && !kernel_io_context_current()->locks);
    publish(&resident_done); return NULL;
}
static void resident_enter(void)
{
    mm_test_attach(1); mm_test_context=context; mm_test_bind(&mm);
    kernel_task_current()->arch.user_mode=1;
}
static void resident_leave(void)
{
    assert(!kernel_io_context_current()->user_pins && !kernel_io_context_current()->locks);
    kernel_task_current()->arch.user_mode=0; mm_test_bind(NULL);
    kernel_cpu_current()->logical_id=0;
}
static void interleaved_write_faults(void)
{
    const uint64_t base = UINT64_C(0x400000);
    const unsigned stride = 16;
    uint64_t placed;
    assert(!kernel_mm_mmap_anonymous(&mm,base,2*stride*BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&placed));
    resident_enter();
    /* Alternate the streams deterministically. Each CPU sees two adjacent
     * writes even though the previous global fault was a distant page. */
    for (unsigned page=0;page<2;page++) for (unsigned cpu=0;cpu<2;cpu++) {
        kernel_cpu_current()->logical_id=cpu;
        uint64_t address=base+(cpu*stride+page)*BOAROS_PAGE_SIZE;
        assert(!kernel_mm_resolve_owned_user_fault(&mm,kernel_task_current(),address,KERNEL_MM_WRITE));
    }
    resident_leave();
    for (unsigned cpu=0;cpu<2;cpu++) {
        struct kernel_mm_mapping next;
        assert(!kernel_mm_lookup(&mm,base+(cpu*stride+2)*BOAROS_PAGE_SIZE,&next));
        assert(next.permissions&KERNEL_MM_WRITE);
        unsigned char *bytes=page_access(next.physical_address);
        for (size_t i=0;i<BOAROS_PAGE_SIZE;i++) assert(!bytes[i]);
    }
    assert(!kernel_mm_munmap(&mm,base,2*stride*BOAROS_PAGE_SIZE));
}
static void resident_wait_drain(unsigned before)
{
    await(&resident_started);
    /* 只有该actor3变更者在运行；其park必须等待这次真实pin归还。 */
    while (mm_test_parked(3)==before && !__atomic_load_n(&resident_done,__ATOMIC_ACQUIRE)) sched_yield();
    assert(mm_test_parked(3)>before && !__atomic_load_n(&resident_done,__ATOMIC_ACQUIRE));
}
static void resident_pin_cases(uint64_t address)
{
    struct kernel_mm_user_pin pin={0}, rejected={0};
    pthread_t mutator;
    resident_enter();
    unsigned calls=__atomic_load_n(&allocation_calls,__ATOMIC_RELAXED);
    assert(!kernel_mm_pin_user_page(&mm,address,KERNEL_MM_WRITE,&pin));
    assert(__atomic_load_n(&allocation_calls,__ATOMIC_RELAXED)==calls);
    unsigned before=mm_test_parked(3), local_before=mm_test_parked(1);
    resident_started=resident_done=resident_protect=0;
    assert(!pthread_create(&mutator,NULL,resident_mutate,NULL));
    resident_wait_drain(before);
    assert(!kernel_mm_pin_user_page(&mm,address,KERNEL_MM_READ,&rejected));
    kernel_mm_unpin_user_page(&rejected);
    assert(mm_test_parked(1)==local_before);
    ((unsigned char *)pin.page)[0]=0x66;
    kernel_mm_unpin_user_page(&pin);
    assert(!pthread_join(mutator,NULL)); resident_leave();
    unsigned char byte=0; size_t copied;
    assert(!kernel_copy_from_user(&resident_child,&byte,address,1,&copied) && copied==1 && byte==0x66);
    resident_enter(); calls=__atomic_load_n(&allocation_calls,__ATOMIC_RELAXED);
    assert(kernel_mm_pin_user_page(&mm,address,KERNEL_MM_WRITE,&rejected)==KERNEL_MM_STATUS_ACCESS);
    assert(!rejected.registration && __atomic_load_n(&allocation_calls,__ATOMIC_RELAXED)==calls);
    struct kernel_uaccess_write_cursor cursor={0};
    byte=0x77; copied=99;
    assert(!kernel_uaccess_write_cursor_copy(&mm,&cursor,address,&byte,1,&copied) && copied==1);
    kernel_uaccess_write_cursor_finish(&cursor);
    assert(!kernel_mm_pin_user_page(&mm,address,KERNEL_MM_READ,&pin));
    assert(((unsigned char *)pin.page)[0]==0x77); kernel_mm_unpin_user_page(&pin);
    resident_leave(); byte=0x77;
    assert(!kernel_copy_to_user(&mm,address,&byte,1,&copied) && copied==1);
    assert(!kernel_copy_from_user(&resident_child,&byte,address,1,&copied) && byte==0x66);
    assert(!kernel_mm_release(&resident_child));

    resident_enter();
    assert(!kernel_mm_pin_user_page(&mm,address,KERNEL_MM_WRITE,&pin));
    before=mm_test_parked(3); local_before=mm_test_parked(1);
    resident_started=resident_done=0; resident_protect=1;
    assert(!pthread_create(&mutator,NULL,resident_mutate,NULL));
    resident_wait_drain(before);
    assert(kernel_mm_pin_user_page(&mm,address,KERNEL_MM_WRITE,&rejected)==KERNEL_MM_STATUS_CONFLICT);
    assert(!rejected.registration && mm_test_parked(1)==local_before);
    ((unsigned char *)pin.page)[1]=0x88; kernel_mm_unpin_user_page(&pin);
    assert(!pthread_join(mutator,NULL));
    assert(kernel_mm_pin_user_page(&mm,address,KERNEL_MM_WRITE,&rejected)==KERNEL_MM_STATUS_ACCESS);
    assert(!rejected.registration && !kernel_mm_pin_user_page(&mm,address,KERNEL_MM_READ,&pin));
    assert(((unsigned char *)pin.page)[1]==0x88); kernel_mm_unpin_user_page(&pin);
    resident_leave();
    assert(!kernel_mm_mprotect(&mm,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    uint64_t placed;
    assert(!kernel_mm_mmap_anonymous(&mm,address+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&placed));
    resident_enter(); calls=__atomic_load_n(&allocation_calls,__ATOMIC_RELAXED);
    const unsigned char source[]={0x95,0x96}; unsigned char imported[]={0,0};
    cursor=(struct kernel_uaccess_write_cursor){0};
    assert(!kernel_uaccess_write_cursor_copy(&mm,&cursor,address+BOAROS_PAGE_SIZE-1,source,2,&copied) && copied==2);
    kernel_uaccess_write_cursor_finish(&cursor);
    assert(!kernel_copy_from_user(&mm,imported,address+BOAROS_PAGE_SIZE-1,2,&copied));
    assert(copied==2 && imported[0]==0x95 && imported[1]==0x96);
    assert(!kernel_io_context_current()->user_pins && __atomic_load_n(&allocation_calls,__ATOMIC_RELAXED)>calls);
    resident_leave();
    assert(!kernel_copy_from_user(&mm,&byte,address+BOAROS_PAGE_SIZE-1,1,&copied) && byte==0x95);
    assert(!kernel_mm_munmap(&mm,address+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE));
    byte=19; assert(!kernel_copy_to_user(&mm,address,&byte,1,&copied));
    struct kernel_mm_concurrency_state state;
    kernel_mm_get_concurrency_state(&mm,&state);
    assert(!state.pins && !state.write_pins && !state.pending_retirement);
    puts("MM resident pin fork/mprotect drain, COW retry and exact copy/import prefix verified");
}
#endif
#endif
int main(void)
{
    mm_test_attach(0);
    struct boot_memory_layout layout = {0};
    layout.usable_count = 1; layout.usable[0].base = (uintptr_t)pool; layout.usable[0].size = sizeof(pool);
    assert(!physical_page_allocator_init(&allocator, &layout));
    assert(!physical_page_allocator_bind_access(&allocator, page_access));
    assert(!physical_page_allocator_finalize(&allocator));
    assert(!kernel_heap_init(&heap, &allocator, page_address));
    struct arch_mmu_page_table table = {0}; struct arch_mmu_user_space space = {0};
    assert(!riscv_sv39_page_table_init(&table, &allocator)); table.state = ARCH_MMU_STATE_ACTIVE;
    kernel_context = (UINT64_C(8) << 60) | (table.root_address >> 12);
    uint64_t baseline = physical_page_available(&allocator);
    assert(!arch_mmu_user_space_init(&space, &allocator, &table));
    assert(!kernel_mm_create(&mm, &space) && !kernel_mm_vma_enable(&mm, &heap));
    assert(!kernel_mm_brk_initialize(&mm, 0x10000, 0x20000));
    assert(!kernel_mm_context(&mm, &context)); mm_test_context = context;
    uint64_t address; size_t copied; unsigned char byte = 19;
    assert(!kernel_mm_mmap_anonymous(&mm, 0x40000, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &address));
    assert(!kernel_copy_to_user(&mm, address, &byte, 1, &copied));
    assert(!kernel_mm_check_task_domain(&mm));
    const char *selected = getenv("MM_ACTIVITY_CASE");
    int exclusive_only = selected && !strcmp(selected, "exclusive-cow");
    if (exclusive_only) {
        executable_exclusive_cow();
        goto finish;
    }
    new_mapping_publication();
    executable_exclusive_cow();
    fresh_population_reentry();
    same_mm_reentry(address);
    membership_before_publication(address);
#if BOAROS_MAX_CPUS == 4
    many_mm_activity(address);
#endif
    /* Publish a real new instruction generation: a fresh host pthread is not
     * a fresh CPU, and CPU1 may already have synchronized this MM earlier. */
    assert(!kernel_mm_flush_instructions(&mm, 1));
    sample_activation=1;
    pthread_t modifier, visitor;
    assert(!pthread_create(&visitor, 0, enter, 0) && !pthread_create(&modifier, 0, modify, 0));
    await(&entered);
    struct kernel_mm_concurrency_state state;
    kernel_mm_get_concurrency_state(&mm, &state); assert(state.active_cpus == 2);
    publish(&allow_send); assert(!pthread_join(modifier, 0)); sample_activation=0;
    publish(&pause_exit); await(&exiting);
    kernel_mm_get_concurrency_state(&mm, &state); assert(state.active_cpus == 2);
    publish(&allow_exit); assert(!pthread_join(visitor, 0));
    unsigned before_flush = flushes, before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush + 1 && instruction_sync == before_instructions + 1);
    before_flush = flushes; before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush && instruction_sync == before_instructions);
    before_flush=flushes; before_instructions=instruction_sync;
    /* Earlier modifier already made this read-only; exercise a real PTE change. */
    assert(!kernel_mm_mprotect(&mm, 0x40000, BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_WRITE));
    assert(flushes==before_flush+1 && instruction_sync==before_instructions);
    before_flush = flushes; before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush + 1 && instruction_sync == before_instructions);
    before_flush=flushes; before_instructions=instruction_sync;
    assert(!kernel_mm_mprotect(&mm, 0x40000, BOAROS_PAGE_SIZE, KERNEL_MM_READ|KERNEL_MM_EXECUTE));
    assert(flushes==before_flush+1 && instruction_sync==before_instructions+1);
    before_flush = flushes; before_instructions = instruction_sync;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush + 1 && instruction_sync == before_instructions + 1);
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush + 1 && instruction_sync == before_instructions + 1);
    assert(!kernel_mm_activate(0, kernel_context));
    mm_test_context = context;
    kernel_mm_get_concurrency_state(&mm, &state); assert(!state.active_cpus && !state.pending_retirement);
#ifdef REMOTE_USER_CASE
    assert(!kernel_mm_mprotect(&mm, address, BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_WRITE));
#if BOAROS_USER_SMP
    interleaved_write_faults();
    resident_pin_cases(address);
#endif
    struct kernel_mm child = {0};
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(!kernel_mm_fork(&child, &mm));
    assert(!kernel_mm_activate(&mm, kernel_context));
    struct kernel_mm_mapping original;
    assert(!kernel_mm_lookup(&mm,address,&original)); cow_old=original.physical_address;
    /* Compare owned pages without including an unused per-CPU reserve. */
    physical_page_drain_base_spares(&allocator);
    uint64_t before_failure=physical_page_available(&allocator);
    fail_copy=1;
    assert(kernel_mm_resolve_user_fault(&mm,address,KERNEL_MM_WRITE)==KERNEL_MM_STATUS_PAGE_ACCESS);
    physical_page_drain_base_spares(&allocator);
    assert(!fail_copy && physical_page_available(&allocator)==before_failure);
    assert(!kernel_mm_lookup(&mm,address,&original) && original.physical_address==cow_old && !(original.permissions&KERNEL_MM_WRITE));
    copying=1; byte=27;
    assert(!kernel_copy_to_user(&mm,address,&byte,1,&copied) && copied==1);
    copying=0; assert(cow_fences);
    before_flush = flushes;
    assert(!kernel_mm_activate(&mm, kernel_context));
    assert(flushes == before_flush + 1);
    assert(!kernel_copy_from_user(&child,&byte,address,1,&copied) && byte==19);
    assert(!kernel_mm_release(&child));
    assert(!kernel_mm_activate(NULL, kernel_context)); mm_test_context = context;
    uint64_t failed_va=UINT64_C(0x800000000), placed;
    assert(!kernel_mm_mmap_anonymous(&mm,failed_va,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&placed));
    uint64_t *user_root=(void *)(uintptr_t)((context&((UINT64_C(1)<<44)-1))<<12);
    oom_root_slot=&user_root[(failed_va>>30)&511];
    assert(!*oom_root_slot);
    before_failure=physical_page_available(&allocator);
    table_oom=1; pthread_t observer;
    assert(!pthread_create(&observer,0,observe_partial_fault,0));
    assert(kernel_mm_resolve_user_fault(&mm,failed_va,KERNEL_MM_WRITE)==KERNEL_MM_STATUS_NO_MEMORY);
    assert(!pthread_join(observer,0)); table_oom=0;
    /* 远端在二级准备失败前不能见到随后直接归还的非叶owner。 */
    assert(!observed_parent && !*oom_root_slot && physical_page_available(&allocator)==before_failure);
    assert(kernel_mm_lookup(&mm,failed_va,&original)==KERNEL_MM_STATUS_NOT_MAPPED);
    assert(!kernel_mm_munmap(&mm,failed_va,BOAROS_PAGE_SIZE));
    uint64_t far=UINT64_C(0x1000000000);
    assert(!kernel_mm_mmap_anonymous(&mm,far,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED,&placed) && placed==far);
    expect_nonleaf_sync=1;
    assert(!kernel_copy_to_user(&mm,far,&byte,1,&copied) && !expect_nonleaf_sync);
    sparse=1;
    assert(!kernel_mm_munmap(&mm,address,far+BOAROS_PAGE_SIZE-address));
    sparse=0; fprintf(stderr,"64GiB sparse detach batches=%u\n",walk_calls);
    assert(walk_calls && walk_calls<=256); /* 64GiB空洞不按虚拟页枚举。 */
#endif
    instruction_publication_cases();
    inactive_instruction_publication();
finish:
    mm_test_context = 0; assert(!kernel_mm_release(&mm));
    physical_page_drain_base_spares(&allocator);
    assert(physical_page_available(&allocator) == baseline && !physical_page_allocator_audit(&allocator));
    puts(exclusive_only ? "MM exclusive COW page/heap owners returned" :
        "MM late entry, same-root reuse, independent instruction publication and leave-before-retirement verified");
}
