#include <arch/mmu.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/vma.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
void mm_test_attach(unsigned);
static unsigned char pool[16*1024*1024] __attribute__((aligned(16384)));
static struct physical_page_allocator pages;
static struct kernel_heap heap;
void kernel_console_putc(char c) { fputc(c,stderr); }
void mm_test_unavailable(void) { abort(); }
void mm_test_fence(uint64_t v,int instructions) { (void)v;(void)instructions; }
static void *access(uint64_t p) { return (void *)(uintptr_t)p; }
static int address_of(const void *p,uint64_t *out) { *out=(uintptr_t)p;return 1; }
#define P BOAROS_PAGE_SIZE
static void usage(struct kernel_vma_set *set,uint64_t total,uint64_t data)
{ assert(kernel_vma_set_total_bytes(set)==total*P);assert(kernel_vma_set_data_bytes(set)==data*P); }

static void descending_allocations(void)
{
    struct kernel_vma_set *set = NULL, *copy = NULL;
    struct kernel_vma_edit edit;
    struct kernel_vma v = {
        .maximum_permissions = 7, .kind = KERNEL_VMA_KIND_ANONYMOUS,
        .role = KERNEL_VMA_ROLE_MMAP, .fault_policy = KERNEL_VMA_FAULT_DEMAND_ZERO,
    };
    uint64_t top = 1024*P, gap;
    assert(!kernel_vma_set_create(&heap, &set));
    /* Each allocation splits into a guard page and a writable range. */
    for (unsigned i = 1; i <= 48; i++) {
        assert(!kernel_vma_set_find_topdown_gap(set, 0, P, top, 3*P, &gap));
        assert(gap == top - 3*i*P);
        if (i == 24) {
            struct kernel_vma heap = v, snapshot;
            heap.role = KERNEL_VMA_ROLE_HEAP;
            heap.start = P;
            heap.end = 2*P;
            heap.flags = KERNEL_VMA_ANON_HISTORY;
            assert(!kernel_vma_set_insert(set, &heap));
            heap.start = 2*P;
            heap.end = 3*P;
            heap.flags = 0;
            assert(!kernel_vma_set_insert(set, &heap));
            assert(!kernel_vma_set_lookup(set, 2*P, &snapshot));
            assert(kernel_vma_set_mark_anonymous(set, 2*P, kernel_vma_set_generation(set), &snapshot));
        }
        v.start = gap;
        v.end = gap + 3*P;
        assert(!kernel_vma_set_insert(set, &v));
        assert(!kernel_vma_set_prepare_protect(set, gap+P, v.end, 3, &edit));
        assert(!kernel_vma_set_commit_edit(set, &edit));
    }
    struct kernel_vma merged;
    assert(!kernel_vma_set_lookup(set, P, &merged) && merged.end == 3*P);
    assert(!kernel_vma_set_trim_end(set, P, 3*P, P));
    usage(set, 144, 96);
    assert(!kernel_vma_set_prepare_flags(set, top-2*P, top, KERNEL_VMA_GROWSDOWN,
                                         KERNEL_VMA_GROWSDOWN, &edit));
    assert(!kernel_vma_set_commit_edit(set, &edit));
    assert(!kernel_vma_set_find_topdown_gap(set, 0, P, top, P, &gap));
    assert(gap == top - (3 + KERNEL_VMA_STACK_GUARD_PAGES)*P);
    assert(!kernel_vma_set_prepare_flags(set, top-2*P, top, KERNEL_VMA_GROWSDOWN, 0, &edit));
    assert(!kernel_vma_set_commit_edit(set, &edit));
    v.start = top - 36*P;
    v.end = v.start + P;
    assert(!kernel_vma_set_prepare_replace(set, v.start, v.end, NULL, &edit));
    assert(!kernel_vma_set_commit_edit(set, &edit));
    assert(!kernel_vma_set_find_topdown_gap(set, 0, P, top, P, &gap) && gap == v.start);
    assert(!kernel_vma_set_insert(set, &v));
    /* Switch growth direction while only the low end may have spare slots. */
    for (unsigned i = 1; i <= 40; i++) {
        v.start = top + 2*i*P;
        v.end = v.start + P;
        assert(!kernel_vma_set_insert(set, &v));
    }
    uint32_t n;
    const struct kernel_vma *suffix = kernel_vma_set_suffix(set, 0, &n);
    assert(n == 136);
    for (unsigned i = 0; i < n; i++) {
        uint64_t start = i < 96 ? top - (48-i/2)*3*P + (i%2)*P : top + (i-95)*2*P;
        assert(suffix[i].start == start);
        assert(suffix[i].end == start + ((i<96 && i%2) ? 2*P : P));
    }
    assert(!kernel_vma_set_fork(set, &copy, NULL, NULL));
    usage(copy, 184, 96);
    assert(!kernel_vma_set_destroy(&copy));
    assert(!kernel_vma_set_destroy(&set));
}

static void prepared_edit_boundaries(void)
{
    struct kernel_vma_set *set = NULL;
    struct kernel_vma_edit edit;
    struct kernel_vma current;
    int backing;
    const uint64_t huge = ARCH_MMU_HUGE_SIZE;
    struct kernel_vma ordinary = {
        .start=P, .end=5*P, .permissions=3, .maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_ANONYMOUS, .role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_DEMAND_ZERO,
    };
    struct kernel_vma large = {
        .start=huge, .end=huge*2, .permissions=3, .maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_HUGETLB_PRIVATE, .role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_HUGETLB, .backing=&backing,
    };
    assert(!kernel_vma_set_create(&heap, &set));
    assert(!kernel_vma_set_insert(set, &ordinary));
    assert(!kernel_vma_set_insert(set, &large));

    /* A misaligned cut in the last huge mapping precedes the ordinary
     * prefix edit, even when an unmapped gap separates the two mappings. */
    assert(kernel_vma_set_prepare_mprotect(set, 2*P, huge+P, 1, &edit) ==
           KERNEL_VMA_STATUS_INVALID_ARGUMENT && !edit.set);
    assert(kernel_vma_set_prepare_mprotect(set, 2*P, huge, 1, &edit) ==
           KERNEL_VMA_STATUS_NO_MEMORY && edit.set);
    assert(!kernel_vma_set_commit_edit(set, &edit));
    assert(!kernel_vma_set_lookup(set, P, &current) && current.permissions == 3);
    assert(!kernel_vma_set_lookup(set, 2*P, &current) &&
           current.end == 5*P && current.permissions == 1);
    assert(!kernel_vma_set_lookup(set, huge, &current) && current.permissions == 3);

    assert(!kernel_vma_set_prepare_mprotect(set, 3*P, 5*P, 3, &edit) && edit.set);
    ordinary.start = 6*P;
    ordinary.end = 7*P;
    assert(!kernel_vma_set_insert(set, &ordinary));
    assert(kernel_vma_set_commit_edit(set, &edit) == KERNEL_VMA_STATUS_STATE);
    assert(!kernel_vma_set_lookup(set, 3*P, &current) && current.permissions == 1);
    assert(!kernel_vma_set_destroy(&set));
}

struct rebind_failure { unsigned visited; int child_owner; };
static enum kernel_vma_status fail_second_rebind(struct kernel_vma *entry,void *context)
{
    struct rebind_failure *trial=context;
    if (++trial->visited==2) return KERNEL_VMA_STATUS_NO_MEMORY;
    entry->backing_owner=&trial->child_owner;
    return KERNEL_VMA_STATUS_OK;
}
int main(void)
{
    mm_test_attach(0);
    struct boot_memory_layout layout={0};layout.usable_count=1;layout.usable[0].base=(uintptr_t)pool;layout.usable[0].size=sizeof(pool);
    assert(!physical_page_allocator_init(&pages,&layout)&&!physical_page_allocator_bind_access(&pages,access)&&!physical_page_allocator_finalize(&pages));
    assert(!kernel_heap_init(&heap,&pages,address_of));
    uint64_t baseline=physical_page_available(&pages);
    descending_allocations();
    prepared_edit_boundaries();
    struct kernel_vma_set *set=0,*copy=0;assert(!kernel_vma_set_create(&heap,&set));
    struct kernel_vma v={.start=P,.end=2*P,.permissions=3,.maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_ANONYMOUS,.role=KERNEL_VMA_ROLE_MMAP,.fault_policy=KERNEL_VMA_FAULT_DEMAND_ZERO};
    assert(!kernel_vma_set_insert(set,&v));usage(set,1,1);
    v.start=2*P;v.end=3*P;v.permissions=1;assert(!kernel_vma_set_insert(set,&v));usage(set,2,1);
    v.start=3*P;v.end=4*P;v.permissions=3;v.role=KERNEL_VMA_ROLE_STACK;
    assert(!kernel_vma_set_insert(set,&v));usage(set,3,1);
    int backing;
    v.start=4*P;v.end=5*P;v.role=KERNEL_VMA_ROLE_MMAP;v.kind=KERNEL_VMA_KIND_ANON_SHARED;
    v.backing=&backing;v.fault_policy=KERNEL_VMA_FAULT_ANON_SHARED;
    assert(!kernel_vma_set_insert(set,&v));usage(set,4,1);
    v.start=5*P;v.end=6*P;v.kind=KERNEL_VMA_KIND_FILE_PRIVATE;v.fault_policy=KERNEL_VMA_FAULT_FILE_PRIVATE;
    assert(!kernel_vma_set_insert(set,&v));usage(set,5,2);
    struct kernel_vma_edit edit;
    assert(!kernel_vma_set_prepare_protect(set,2*P,3*P,3,&edit)&&!kernel_vma_set_commit_edit(set,&edit));usage(set,5,3);
    assert(!kernel_vma_set_prepare_protect(set,P,2*P,1,&edit)&&!kernel_vma_set_commit_edit(set,&edit));usage(set,5,2);
    assert(!kernel_vma_set_prepare_replace(set,5*P,6*P,0,&edit)&&!kernel_vma_set_commit_edit(set,&edit));usage(set,4,1);
    assert(!kernel_vma_set_prepare_flags(set,P,3*P,KERNEL_VMA_LOCK_MASK,3,&edit)&&!kernel_vma_set_commit_edit(set,&edit));
    assert(kernel_vma_set_locked_bytes(set)==2*P);
    assert(kernel_vma_set_locked_range(set,2*P,4*P)==P);
    assert(!kernel_vma_set_prepare_protect(set,P,2*P,1,&edit)&&!kernel_vma_set_commit_edit(set,&edit));
    assert(kernel_vma_set_locked_bytes(set)==2*P);usage(set,4,1);
    assert(!kernel_vma_set_fork(set,&copy,NULL,NULL));usage(copy,4,1);
    assert(!kernel_vma_set_locked_bytes(copy));
    assert(kernel_vma_set_locked_bytes(set)==2*P);
    assert(!kernel_vma_set_prepare_protect(set,P,2*P,1,&edit)&&!kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_prepare_protect(copy,2*P,3*P,1,&edit)&&!kernel_vma_set_commit_edit(copy,&edit));usage(copy,4,0);usage(set,4,1);
    assert(!kernel_vma_set_destroy(&copy));
    assert(!kernel_vma_set_prepare_flags(set,P,2*P,KERNEL_VMA_DONTFORK,KERNEL_VMA_DONTFORK,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_prepare_flags(set,2*P,3*P,KERNEL_VMA_WIPEONFORK,KERNEL_VMA_WIPEONFORK,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_fork(set,&copy,NULL,NULL));usage(copy,3,1);
    struct kernel_vma inherited;
    assert(kernel_vma_set_lookup(copy,P,&inherited)==KERNEL_VMA_STATUS_NOT_FOUND);
    assert(!kernel_vma_set_lookup(copy,2*P,&inherited)&&inherited.flags==KERNEL_VMA_WIPEONFORK);
    assert(!kernel_vma_set_locked_bytes(copy));
    kernel_vma_set_clear_locks(set);
    assert(!kernel_vma_set_lookup(set,P,&inherited)&&inherited.flags==KERNEL_VMA_DONTFORK);
    assert(!kernel_vma_set_lookup(set,2*P,&inherited)&&inherited.flags==KERNEL_VMA_WIPEONFORK);
    assert(!kernel_vma_set_destroy(&copy)&&!kernel_vma_set_destroy(&set));
    assert(!kernel_vma_set_create(&heap,&set));
    v=(struct kernel_vma){.start=P,.end=5*P,.permissions=3,.maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_ANONYMOUS,.role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_DEMAND_ZERO,.flags=KERNEL_VMA_LOCKED};
    assert(!kernel_vma_set_insert(set,&v));
    v.start=5*P;v.end=6*P;assert(!kernel_vma_set_insert(set,&v));
    usage(set,5,5);assert(kernel_vma_set_count(set)==1&&kernel_vma_set_locked_bytes(set)==5*P);
    uint32_t recent=0;
    uint64_t generation;
    assert(!kernel_vma_set_lookup_recent(set,5*P,&recent,&inherited,&generation));
    assert(inherited.permissions==3 && generation==kernel_vma_set_generation(set));
    /* 替换跨过旧范围尾部，保留左侧不同分类的片段；插入合并只新增本次字节。 */
    v.start=2*P;v.end=7*P;v.permissions=1;v.flags=0;
    assert(!kernel_vma_set_prepare_replace(set,v.start,v.end,&v,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_lookup_recent(set,5*P,&recent,&inherited,&generation));
    assert(recent==1 && inherited.permissions==1 && generation==kernel_vma_set_generation(set));
    usage(set,6,1);assert(kernel_vma_set_locked_bytes(set)==P);
    assert(kernel_vma_set_insert(set,&v)==KERNEL_VMA_STATUS_CONFLICT);usage(set,6,1);
    assert(!kernel_vma_set_trim_end(set,2*P,7*P,4*P));usage(set,3,1);
    assert(kernel_vma_set_lookup_recent(set,5*P,&recent,&inherited,&generation)==KERNEL_VMA_STATUS_NOT_FOUND);
    assert(kernel_vma_set_locked_bytes(set)==P);
    uint64_t gap;
    assert(!kernel_vma_set_find_topdown_gap(set,0,0,P,P,&gap)&&!gap);
    assert(kernel_vma_set_find_topdown_gap(set,0,P,2*P,P,&gap)==KERNEL_VMA_STATUS_NOT_FOUND);
    assert(!kernel_vma_set_find_topdown_gap(set,2*P,P,5*P,P,&gap)&&gap==4*P);
    assert(!kernel_vma_set_prepare_flags(set,P,4*P,KERNEL_VMA_LOCK_MASK,0,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_locked_bytes(set));usage(set,3,1);
    assert(!kernel_vma_set_prepare_protect(set,P,4*P,3,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));usage(set,3,3);
    assert(kernel_vma_set_count(set)==1);
    assert(!kernel_vma_set_trim_end(set,P,4*P,2*P));usage(set,1,1);
    assert(!kernel_vma_set_trim_end(set,P,2*P,P));usage(set,0,0);
    assert(!kernel_vma_set_destroy(&set));
    assert(!kernel_vma_set_create(&heap,&set));
    v=(struct kernel_vma){.start=1024*P,.end=1028*P,.permissions=3,.maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_ANONYMOUS,.role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_DEMAND_ZERO,.flags=KERNEL_VMA_GROWSDOWN};
    assert(!kernel_vma_set_insert(set,&v));usage(set,4,0);
    assert(!kernel_vma_set_find_topdown_gap(set,1023*P,P,1028*P,P,&gap)&&gap==767*P);
    assert(!kernel_vma_set_find_topdown_gap(set,0,P,900*P,P,&gap)&&gap==767*P);
    assert(!kernel_vma_set_find_topdown_gap(set,767*P,P,1028*P,P,&gap)&&gap==767*P);
    assert(!kernel_vma_set_destroy(&set));
    /* Writable object VMAs retain MAYWRITE across mprotect. Splits, duplicate
     * mappings and fork charge exact virtual bytes; removal balances them. */
    uint64_t writable=0;
    assert(!kernel_vma_set_create(&heap,&set));
    v=(struct kernel_vma){.start=P,.end=4*P,.permissions=3,.maximum_permissions=3,
        .kind=KERNEL_VMA_KIND_OBJECT_SHARED,.role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_OBJECT_SHARED,.backing=&backing,
        .shared_mapping_bytes=&writable};
    assert(!kernel_vma_set_insert(set,&v)&&writable==3*P);
    assert(!kernel_vma_set_prepare_protect(set,2*P,3*P,1,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit)&&writable==3*P);
    assert(kernel_vma_set_prepare_protect(set,P,2*P,7,&edit)==KERNEL_VMA_STATUS_ACCESS);
    assert(!kernel_vma_set_fork(set,&copy,NULL,NULL)&&writable==6*P);
    assert(!kernel_vma_set_prepare_replace(set,2*P,3*P,NULL,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit)&&writable==5*P);
    assert(!kernel_vma_set_destroy(&copy)&&writable==2*P);
    assert(!kernel_vma_set_destroy(&set)&&!writable);
    assert(!kernel_vma_set_create(&heap,&set));
    v.start=P;v.end=2*P;v.backing_owner=&backing;
    assert(!kernel_vma_set_insert(set,&v));
    v.start=3*P;v.end=4*P;
    assert(!kernel_vma_set_insert(set,&v)&&writable==2*P);
    struct rebind_failure trial={0};
    assert(kernel_vma_set_fork(set,&copy,fail_second_rebind,&trial)==KERNEL_VMA_STATUS_NO_MEMORY);
    assert(trial.visited==2 && writable==3*P && kernel_vma_set_count(copy)==1);
    assert(!kernel_vma_set_lookup(copy,P,&inherited)&&inherited.backing_owner==&trial.child_owner);
    assert(!kernel_vma_set_lookup(set,P,&inherited)&&inherited.backing_owner==&backing);
    assert(!kernel_vma_set_destroy(&copy)&&writable==2*P);
    assert(!kernel_vma_set_destroy(&set)&&!writable);
    assert(!kernel_vma_set_create(&heap,&set));
    v=(struct kernel_vma){.start=8*P,.end=12*P,.backing_offset=2*P,.permissions=3,
        .maximum_permissions=7,.kind=KERNEL_VMA_KIND_FILE_PRIVATE,.role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_FILE_PRIVATE,.backing=&backing,.flags=KERNEL_VMA_LOCKED};
    assert(!kernel_vma_set_insert(set,&v));
    v.start=14*P;v.end=15*P;
    assert(!kernel_vma_set_insert(set,&v));
    assert(kernel_vma_set_range_is_anonymous(set,12*P,14*P));
    assert(!kernel_vma_set_range_is_anonymous(set,9*P,10*P));
    assert(!kernel_vma_set_prepare_replace(set,9*P,11*P,NULL,&edit));
    assert(!kernel_vma_set_commit_edit(set,&edit));
    usage(set,3,3);
    assert(kernel_vma_set_locked_range(set,9*P,14*P)==P);
    assert(!kernel_vma_set_lookup(set,8*P,&inherited)&&inherited.backing_offset==2*P);
    assert(kernel_vma_set_lookup(set,9*P,&inherited)==KERNEL_VMA_STATUS_NOT_FOUND);
    assert(!kernel_vma_set_lookup(set,11*P,&inherited)&&inherited.backing_offset==5*P);
    assert(!kernel_vma_set_lookup(set,14*P,&inherited)&&inherited.backing_offset==2*P);
    assert(!kernel_vma_set_destroy(&set));
    assert(!kernel_vma_set_create(&heap,&set));
    v=(struct kernel_vma){.start=P,.end=2*P,.permissions=3,.maximum_permissions=7,
        .kind=KERNEL_VMA_KIND_ANONYMOUS,.role=KERNEL_VMA_ROLE_MMAP,
        .fault_policy=KERNEL_VMA_FAULT_DEMAND_ZERO};
    assert(!kernel_vma_set_insert(set,&v));
    uint64_t initial_generation=kernel_vma_set_generation(set);
    struct kernel_vma snapshot, simultaneous;
    assert(!kernel_vma_set_lookup(set,P,&snapshot));
    simultaneous=snapshot;
    v.start=3*P;v.end=4*P;
    assert(!kernel_vma_set_insert(set,&v));
    uint64_t mapped_generation=kernel_vma_set_generation(set);
    /* Another thread may have moved the shared hint to the second area. */
    assert(kernel_vma_set_mark_anonymous_at(set,P,initial_generation,&snapshot,1));
    assert(snapshot.flags & KERNEL_VMA_ANON_HISTORY);
    assert(!kernel_vma_set_lookup(set,3*P,&inherited) && !(inherited.flags & KERNEL_VMA_ANON_HISTORY));
    uint64_t marked_generation=kernel_vma_set_generation(set);
    assert(marked_generation==mapped_generation);
    assert(kernel_vma_set_mark_anonymous_at(set,P,initial_generation,&simultaneous,0));
    assert(simultaneous.flags & KERNEL_VMA_ANON_HISTORY);
    assert(kernel_vma_set_generation(set)==marked_generation);
    int unchanged;
    assert(!kernel_vma_set_permission_addition(set,P,4*P,3,&unchanged));
    v.start=2*P;v.end=3*P;
    assert(!kernel_vma_set_insert(set,&v));
    assert(kernel_vma_set_permission_addition(set,P,4*P,3,&unchanged) && unchanged);
    v.start=6*P;v.end=7*P;
    assert(!kernel_vma_set_insert(set,&v));
    assert(!kernel_vma_set_lookup(set,2*P,&simultaneous));
    assert(kernel_vma_set_mark_anonymous(set,2*P,kernel_vma_set_generation(set),&simultaneous));
    /* Marking made two old fragments mergeable. An edit elsewhere must
     * still coalesce them on the next successful edit. */
    assert(!kernel_vma_set_prepare_protect(set,6*P,7*P,1,&edit));
    assert(!kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_lookup(set,P,&simultaneous) && simultaneous.end==4*P);
    assert(!kernel_vma_set_prepare_protect(set,P,2*P,1,&edit)&&
        !kernel_vma_set_commit_edit(set,&edit));
    assert(!kernel_vma_set_mark_anonymous_at(set,P,marked_generation,&snapshot,0));
    assert(!kernel_vma_set_destroy(&set));
    struct kernel_heap_statistics stats;kernel_heap_get_statistics(&heap,&stats);
    assert(!stats.live_allocations&&!stats.current_pages&&physical_page_available(&pages)==baseline);
    assert(!physical_page_allocator_audit(&pages));
    printf("VMA_LIMITS page_shift=%u classification/edit/clone/owners PASS\n",BOAROS_PAGE_SHIFT);
}
