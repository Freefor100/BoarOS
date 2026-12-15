/* 数字物理地址0的owner与空候选必须可区分；映射回独立宿主pool。 */
#include <arch/mmu.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void mm_test_attach(unsigned);
static unsigned char pool[1024 * BOAROS_PAGE_SIZE] __attribute__((aligned(BOAROS_PAGE_SIZE)));
static struct physical_page_allocator pages;
static struct arch_mmu_page_table kernel;
static unsigned access_calls, fences;
static void *access(uint64_t physical)
{ access_calls++; return physical < sizeof(pool) ? pool + physical : 0; }
void kernel_console_putc(char c) { fputc(c, stderr); }
void mm_test_unavailable(void) { abort(); }
void mm_test_fence(uint64_t address, int instructions)
{ (void)address; (void)instructions; fences++; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static uint64_t allocate(void)
{
    uint64_t physical;
    assert(!physical_page_allocate(&pages, &physical));
    memset(access(physical), 0, BOAROS_PAGE_SIZE);
    return physical;
}
static void take_zero(void)
{
    uint64_t held[1024]; unsigned count = 0;
    while (1) {
        uint64_t physical = allocate();
        if (!physical) break;
        assert(count < 1024); held[count++] = physical;
    }
    while (count) assert(!physical_page_release(&pages, held[--count]));
}
static void drain(struct kernel_mm_retirement *batch)
{
    arch_mmu_flush_all();
    for (unsigned i = 0; i < batch->count; i++)
        assert(!physical_page_release(&pages, batch->pages[i]));
    batch->count = 0;
}
static unsigned detached;
static void before_detach(void *owner,uint64_t address,uint64_t physical)
{
    struct arch_mmu_user_space *space=owner;
    uint32_t refs;
    assert(!physical_page_reference_count(&pages,physical,&refs) && refs);
    uint64_t cursor=address, found;
    assert(!arch_mmu_user_next_owned(space,&cursor,address+BOAROS_PAGE_SIZE,&found) && found==address);
    detached++;
}
static void detach(struct arch_mmu_user_space *space,uint64_t start,uint64_t end,unsigned expected)
{
    struct kernel_mm_detach_cursor cursor={0};
    unsigned calls=0; detached=0;
    enum arch_mmu_status status;
    do {
        struct kernel_mm_retirement batch={0};
        status=arch_mmu_user_detach_range(space,start,end,&cursor,&batch,before_detach,space);
        assert(status==ARCH_MMU_STATUS_OK || status==ARCH_MMU_STATUS_NOT_MAPPED);
        assert(batch.count<=KERNEL_MM_RETIRE_CAPACITY);
        if (batch.count) drain(&batch);
        assert(++calls<128);
    } while (status==ARCH_MMU_STATUS_OK);
    assert(detached==expected);
}
struct span_policy { uint64_t base, end; unsigned calls; };
static int inherit_span(void *opaque,uint64_t address)
{
    struct span_policy *plan=opaque;
    plan->calls++;
    unsigned index=(address-plan->base)/BOAROS_PAGE_SIZE;
    if (index<35) {
        plan->end=plan->base+35*BOAROS_PAGE_SIZE;
        return ARCH_MMU_FORK_PRIVATE;
    }
    if (index<39) {
        plan->end=plan->base+39*BOAROS_PAGE_SIZE;
        return ARCH_MMU_FORK_SKIP;
    }
    plan->end=plan->base+64*BOAROS_PAGE_SIZE;
    return ARCH_MMU_FORK_SHARED;
}
static void dense_private_fork(void)
{
    struct arch_mmu_user_space space={0},child={0};
    struct span_policy plan={.base=UINT64_C(0x400000)};
    const uint32_t rw=ARCH_MMU_READ|ARCH_MMU_WRITE;
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
    assert(!arch_mmu_user_map_zeroed_page(&space,plan.base,rw));
    for (unsigned i=1;i<64;i++) {
        uint64_t *slot=NULL;
        unsigned missing;
        struct kernel_mm_leaf leaf;
        assert(arch_mmu_user_leaf_probe_slot(&space,plan.base+i*BOAROS_PAGE_SIZE,&leaf,
            &missing,&slot)==ARCH_MMU_STATUS_NOT_MAPPED && !missing && slot);
        uint64_t frame=allocate();
        assert(!riscv_sv39_user_install_anon_slot(&space,slot,frame,rw));
        assert(riscv_sv39_user_install_anon_slot(&space,slot,frame,rw)==ARCH_MMU_STATUS_CONFLICT);
    }
    /* Leave enough memory for the child's root, middle and first leaf table.
     * Aborting at the next table must undo every previously acquired page. */
    uint64_t next=plan.base+RISCV_SV39_PAGE_SIZE_2M;
    assert(!arch_mmu_user_map_zeroed_page(&space,next,rw));
    uint64_t held[1024];
    unsigned n=0;
    while (physical_page_available(&pages)>3) held[n++]=allocate();
    struct arch_mmu_user_space failed={0};
    assert(arch_mmu_user_space_fork_prepare(&failed,&space,NULL,NULL,NULL)==ARCH_MMU_STATUS_NO_MEMORY);
    assert(failed.leaf_pages==64 && !space.cow_pages);
    assert(!arch_mmu_user_space_destroy(&failed) && physical_page_available(&pages)==3);
    while (n) assert(!physical_page_release(&pages,held[--n]));
    for (unsigned i=0;i<64;i++) {
        struct arch_mmu_mapping page;
        uint32_t refs;
        assert(!arch_mmu_user_lookup(&space,plan.base+i*BOAROS_PAGE_SIZE,&page));
        assert((page.permissions&ARCH_MMU_WRITE) &&
            !physical_page_reference_count(&pages,page.physical_address,&refs) && refs==1);
    }
    detach(&space,next,next+BOAROS_PAGE_SIZE,1);
    assert(!riscv_sv39_user_space_fork_prepare_span(&child,&space,inherit_span,NULL,&plan,&plan.end));
    assert(plan.calls==3 && child.leaf_pages==60 && child.cow_pages==35 && !space.cow_pages);
    int changed=0;
    assert(!riscv_sv39_user_space_fork_commit(&space,&child,NULL,&changed) && changed && space.cow_pages==35);
    for (unsigned i=0;i<64;i++) {
        struct arch_mmu_mapping parent,copy;
        uint64_t address=plan.base+i*BOAROS_PAGE_SIZE;
        assert(!arch_mmu_user_lookup(&space,address,&parent));
        assert(!!(parent.permissions&ARCH_MMU_WRITE)==(i>=35));
        enum arch_mmu_status found=arch_mmu_user_lookup(&child,address,&copy);
        if (i>=35 && i<39) assert(found==ARCH_MMU_STATUS_NOT_MAPPED);
        else assert(!found && parent.permissions==copy.permissions && parent.physical_address==copy.physical_address);
    }
    struct kernel_mm_retirement batch={0};
    struct kernel_mm_detach_cursor cursor={0};
    assert(arch_mmu_user_detach_range(&space,plan.base,plan.end,&cursor,&batch,NULL,NULL)==ARCH_MMU_STATUS_OK);
    assert(batch.count && space.cow_pages==35-batch.count && space.leaf_pages==64-batch.count);
    drain(&batch);
    assert(!arch_mmu_user_space_destroy(&space) && !arch_mmu_user_space_destroy(&child));
    puts("MM dense fork respects private, skipped and shared span boundaries and empty-slot conflicts");
}
/* Last slot of a 16-entry window, a hole, and the last window of
 * each table. With many tables the combined path must fall back intact. */
static void sparse_fork(unsigned tables)
{
    struct arch_mmu_user_space parent={0},child={0};
    struct kernel_raw_rwlock metadata;
    kernel_raw_rwlock_init(&metadata,KERNEL_RAW_RANK_MM);
    assert(!arch_mmu_user_space_init(&parent,&pages,&kernel));
    const unsigned slots[]={15,16,510,511};
    for (unsigned i=0;i<tables;i++) for (unsigned j=0;j<4;j++) {
        uint64_t v=(i+1)*RISCV_SV39_PAGE_SIZE_2M+slots[j]*BOAROS_PAGE_SIZE;
        assert(!arch_mmu_user_map_owned_page(&parent,v,allocate(),ARCH_MMU_READ|ARCH_MMU_WRITE));
        if (j==1) assert(!arch_mmu_user_mark_cow_page(&parent,v));
    }
    int changed=0;
    assert(!riscv_sv39_user_space_fork_locked(&child,&parent,NULL,NULL,NULL,NULL,&metadata,&changed));
    assert(changed && parent.cow_pages==4*tables && child.cow_pages==parent.cow_pages);
    for (unsigned i=0;i<tables;i++) for (unsigned j=0;j<4;j++) {
        uint64_t v=(i+1)*RISCV_SV39_PAGE_SIZE_2M+slots[j]*BOAROS_PAGE_SIZE;
        struct arch_mmu_mapping a,b;
        assert(!arch_mmu_user_lookup(&parent,v,&a) && !arch_mmu_user_lookup(&child,v,&b));
        assert(a.physical_address==b.physical_address && !((a.permissions|b.permissions)&ARCH_MMU_WRITE));
    }
    assert(!arch_mmu_user_space_destroy(&child) && !arch_mmu_user_space_destroy(&parent));
}

/* Adjacent tables share one physical owner to exercise duplicate references.
 * The last table already has a COW slot and must not be counted twice. */
static void full_table_fork(void)
{
    struct arch_mmu_user_space parent={0},child={0},again={0};
    struct kernel_raw_rwlock metadata;
    kernel_raw_rwlock_init(&metadata,KERNEL_RAW_RANK_MM);
    assert(!arch_mmu_user_space_init(&parent,&pages,&kernel));
    uint64_t frame=allocate(),base=RISCV_SV39_PAGE_SIZE_2M;
    const unsigned count=3*(RISCV_SV39_PAGE_SIZE_2M/BOAROS_PAGE_SIZE);
    for (unsigned i=0;i<count;i++) {
        if (i) assert(!physical_page_acquire(&pages,frame));
        assert(!arch_mmu_user_map_owned_page(&parent,base+i*BOAROS_PAGE_SIZE,frame,
            ARCH_MMU_READ|ARCH_MMU_WRITE));
    }
    assert(!arch_mmu_user_mark_cow_page(&parent,base+(count-1)*BOAROS_PAGE_SIZE));
    int changed=0;
    assert(!riscv_sv39_user_space_fork_locked(&child,&parent,NULL,NULL,NULL,NULL,&metadata,&changed));
    assert(changed && parent.cow_pages==count && child.cow_pages==count);
    changed=0;
    assert(!riscv_sv39_user_space_fork_locked(&again,&parent,NULL,NULL,NULL,NULL,&metadata,&changed));
    assert(!changed && parent.cow_pages==count && again.cow_pages==count);
    uint32_t refs;
    assert(!physical_page_reference_count(&pages,frame,&refs) && refs==3*count);
    for (unsigned i=0;i<count;i++) {
        struct arch_mmu_mapping page;
        assert(!arch_mmu_user_lookup(&parent,base+i*BOAROS_PAGE_SIZE,&page) &&
            !(page.permissions&ARCH_MMU_WRITE) && page.physical_address==frame);
    }
    assert(!arch_mmu_user_space_destroy(&again) && !arch_mmu_user_space_destroy(&child));
    assert(!physical_page_reference_count(&pages,frame,&refs) && refs==count);
    assert(!arch_mmu_user_space_destroy(&parent));
    puts("MM full-table fork preserves duplicate references and only protects new private leaves");
}
static void range_detach(void)
{
    struct arch_mmu_user_space space={0}, child={0};
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
    uint64_t start=UINT64_C(0x200000), end=start+600*BOAROS_PAGE_SIZE;
    for (uint64_t address=start-BOAROS_PAGE_SIZE;address<=end;address+=BOAROS_PAGE_SIZE) {
        assert(!arch_mmu_user_map_zeroed_page(&space,address,ARCH_MMU_READ|ARCH_MMU_WRITE));
        if ((address/BOAROS_PAGE_SIZE)%3==0) {
            unsigned before=fences;
            assert(!arch_mmu_user_protect_owned_page(&space,address,0) && fences==before);
        }
    }
    assert(!arch_mmu_user_space_fork_prepare(&child,&space,0,0,0));
    /* COW、PROT_NONE及部分覆盖的边界表都走同一个有界摘除路径。 */
    detach(&space,start,end,600);
    assert(space.leaf_pages+space.protected_pages==2 && space.table_pages>1);
    detach(&space,start-BOAROS_PAGE_SIZE,end+BOAROS_PAGE_SIZE,2);
    assert(!space.leaf_pages && !space.protected_pages && !space.cow_pages && space.table_pages==1);
    assert(!arch_mmu_user_space_destroy(&child) && !arch_mmu_user_space_destroy(&space));
}
static void detach_neighbor_publication(void)
{
    struct arch_mmu_user_space space={0};
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
    uint64_t neighbor=UINT64_C(0x400000), start=neighbor+BOAROS_PAGE_SIZE;
    uint64_t end=start+17*BOAROS_PAGE_SIZE;
    for (uint64_t at=start;at<end;at+=BOAROS_PAGE_SIZE)
        assert(!arch_mmu_user_map_zeroed_page(&space,at,ARCH_MMU_READ|ARCH_MMU_WRITE));
    struct kernel_mm_detach_cursor cursor={0};
    struct kernel_mm_retirement batch={0};
    assert(arch_mmu_user_detach_range(&space,start,end,&cursor,&batch,0,0)==ARCH_MMU_STATUS_OK);
    assert(batch.count);drain(&batch);
    /* Another range publishes behind the completed scan prefix. Its PTE and
     * physical owner must survive the first range's later table retirement. */
    assert(!arch_mmu_user_map_zeroed_page(&space,neighbor,ARCH_MMU_READ|ARCH_MMU_WRITE));
    struct arch_mmu_mapping mapping;
    assert(!arch_mmu_user_lookup(&space,neighbor,&mapping));
    *(uint64_t *)access(mapping.physical_address)=UINT64_C(0x5317c049);
    enum arch_mmu_status status;
    do {
        batch=(struct kernel_mm_retirement){0};
        status=arch_mmu_user_detach_range(&space,start,end,&cursor,&batch,0,0);
        assert(status==ARCH_MMU_STATUS_OK || status==ARCH_MMU_STATUS_NOT_MAPPED);
        if (batch.count) drain(&batch);
    } while (status==ARCH_MMU_STATUS_OK);
    assert(!arch_mmu_user_lookup(&space,neighbor,&mapping));
    assert(*(uint64_t *)access(mapping.physical_address)==UINT64_C(0x5317c049));
    assert(space.leaf_pages==1 && space.table_pages==3);
    detach(&space,neighbor,neighbor+BOAROS_PAGE_SIZE,1);
    assert(!arch_mmu_user_space_destroy(&space));
    puts("MM detach preserves a neighbor published behind an earlier scan prefix");
}

static void detach_sparse_leaf_window(void)
{
    struct arch_mmu_user_space space={0};
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
    const uint64_t start=UINT64_C(0x400000),page=BOAROS_PAGE_SIZE;
    assert(!arch_mmu_user_map_zeroed_page(&space,start+page,ARCH_MMU_READ));
    assert(!arch_mmu_user_map_zeroed_page(&space,start+63*page,ARCH_MMU_READ));
    struct kernel_mm_detach_cursor cursor={0};
    struct kernel_mm_retirement batch={0};
    enum arch_mmu_status status=arch_mmu_user_detach_range(&space,start,start+64*page,
        &cursor,&batch,0,0);
    assert(status==ARCH_MMU_STATUS_OK || status==ARCH_MMU_STATUS_NOT_MAPPED);
    assert(cursor.address==start+64*page && !space.leaf_pages);
    drain(&batch);
    detach(&space,start,start+64*page,0);
    assert(!arch_mmu_user_space_destroy(&space));
}

static void detach_parent_replacement(void)
{
    for (unsigned replace=0;replace<2;replace++) {
        struct arch_mmu_user_space space={0};
        assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
        uint64_t end=UINT64_C(0x200000), start=end-14*BOAROS_PAGE_SIZE;
        for (uint64_t at=start;at<end;at+=BOAROS_PAGE_SIZE)
            assert(!arch_mmu_user_map_zeroed_page(&space,at,ARCH_MMU_READ|ARCH_MMU_WRITE));
        struct kernel_mm_detach_cursor cursor={0};
        enum arch_mmu_status status;
        do {
            struct kernel_mm_retirement batch={0};
            status=arch_mmu_user_detach_range(&space,start,end,&cursor,&batch,0,0);
            assert(status==ARCH_MMU_STATUS_OK);
            if (batch.count) drain(&batch);
        } while (space.leaf_pages);
        assert(space.table_pages==2);
        /* A second range finishes the now-empty parent's retirement. The
         * suspended first cursor owns its VA position, never that old table. */
        uint64_t neighbor=BOAROS_PAGE_SIZE;
        detach(&space,neighbor,neighbor+BOAROS_PAGE_SIZE,0);
        assert(space.table_pages==1);
        if (replace) assert(!arch_mmu_user_map_zeroed_page(&space,neighbor,ARCH_MMU_READ|ARCH_MMU_WRITE));
        do {
            struct kernel_mm_retirement batch={0};
            status=arch_mmu_user_detach_range(&space,start,end,&cursor,&batch,0,0);
            assert(status==ARCH_MMU_STATUS_OK || status==ARCH_MMU_STATUS_NOT_MAPPED);
            if (batch.count) drain(&batch);
        } while (status==ARCH_MMU_STATUS_OK);
        if (replace) {
            struct arch_mmu_mapping mapping;
            assert(!arch_mmu_user_lookup(&space,neighbor,&mapping));
            detach(&space,neighbor,neighbor+BOAROS_PAGE_SIZE,1);
        }
        assert(space.table_pages==1 && !arch_mmu_user_space_destroy(&space));
    }
    puts("MM suspended detach accepts a retired or replaced parent table");
}
int main(void)
{
    mm_test_attach(0);
    struct boot_memory_layout layout = {0};
    layout.usable_count = 1; layout.usable[0].size = sizeof(pool);
    assert(!physical_page_allocator_init(&pages, &layout));
    assert(!physical_page_allocator_bind_access(&pages, access));
    assert(allocate() == 0); /* finalize 导入真实bootstrap零页owner。 */
    assert(!physical_page_allocator_finalize(&pages));
    /* 启动builder使用未分页物理直访；本模型只借用一个真实拥有的空template。 */
    kernel = (struct arch_mmu_page_table){.allocator = &pages, .root_address = allocate(),
        .table_pages = 1, .state = ARCH_MMU_STATE_ACTIVE};
    uint64_t baseline = physical_page_available(&pages) + 1;
    struct arch_mmu_user_space parent = {0}, child = {0};
    assert(!arch_mmu_user_space_init(&parent, &pages, &kernel));
    struct kernel_mm_leaf leaf;
    unsigned missing;
    assert(arch_mmu_user_leaf_probe(&parent,0x40000,&leaf,&missing)==ARCH_MMU_STATUS_NOT_MAPPED && missing==3);
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    prepared.tables[0] = 0; prepared.tables[1] = allocate();
    uint64_t data = allocate();
    assert(!arch_mmu_user_map_prepared_page(&parent, 0x40000, data,
        ARCH_MMU_READ | ARCH_MMU_WRITE, 0, &prepared));
    assert(arch_mmu_user_leaf_probe(&parent,0x200000,&leaf,&missing)==ARCH_MMU_STATUS_NOT_MAPPED && missing==2);
    assert(arch_mmu_user_leaf_probe(&parent,0x40000+BOAROS_PAGE_SIZE,&leaf,&missing)==ARCH_MMU_STATUS_NOT_MAPPED && !missing);
    assert(prepared.tables[0] == KERNEL_MM_NO_PAGE && prepared.tables[1] == KERNEL_MM_NO_PAGE);
    struct arch_mmu_mapping mapping;
    assert(!arch_mmu_user_lookup(&parent, 0x40000, &mapping) && mapping.physical_address == data);
    /* A ready leaf publishes readonly+COW in one transition, with no extra
     * page borrow. Conflict leaves both counters and the candidate untouched. */
    uint64_t cow_page=allocate();
    struct kernel_mm_leaf_preparation cow_tables=KERNEL_MM_LEAF_PREPARATION_INIT;
    unsigned cow_before=access_calls;
    const uint64_t next_page = 0x40000 + BOAROS_PAGE_SIZE;
    assert(!arch_mmu_user_map_prepared_page(&parent,next_page,cow_page,
        ARCH_MMU_READ|ARCH_MMU_WRITE,1,&cow_tables));
    unsigned cow_accesses=access_calls-cow_before;
    assert(parent.cow_pages==1 && !arch_mmu_user_lookup(&parent,next_page,&mapping) &&
        !(mapping.permissions&ARCH_MMU_WRITE));
    uint64_t prepared_cookie,prepared_physical;
    assert(!arch_mmu_user_cow_snapshot(&parent,next_page,&prepared_cookie,&prepared_physical) && prepared_physical==cow_page);
    assert(!arch_mmu_user_leaf_probe(&parent,next_page,&leaf,&missing) && !missing &&
        leaf.cow && leaf.cookie==prepared_cookie && leaf.physical_address==cow_page);
    assert(arch_mmu_user_map_prepared_page(&parent,next_page,cow_page,
        ARCH_MMU_READ,1,&cow_tables)==ARCH_MMU_STATUS_CONFLICT && parent.cow_pages==1);
    struct kernel_mm_retirement cow_retired={0};
    assert(!arch_mmu_user_cow_commit(&parent,next_page,prepared_cookie,KERNEL_MM_NO_PAGE,
        ARCH_MMU_READ|ARCH_MMU_WRITE,&cow_retired));
    assert(!cow_retired.count && !parent.cow_pages &&
        !arch_mmu_user_lookup(&parent,next_page,&mapping) && (mapping.permissions&ARCH_MMU_WRITE));
    printf("prepared COW page: direct physical accesses=%u; conflict and last-owner upgrade retain exact owners\n",cow_accesses);
    detach(&parent,next_page,next_page + BOAROS_PAGE_SIZE,1);
    const uint64_t far = UINT64_C(0x1000000000);
    assert(!arch_mmu_user_map_zeroed_page(&parent,far,ARCH_MMU_READ|ARCH_MMU_WRITE));
    assert(!arch_mmu_user_protect_owned_page(&parent,far,0));
    assert(!arch_mmu_user_leaf_probe(&parent,far,&leaf,&missing) && !missing && !leaf.permissions);
    uint64_t cursor = 0x40000, found;
    assert(!arch_mmu_user_next_owned(&parent,&cursor,next_page,&found) && found==0x40000);
    unsigned before = access_calls;
    assert(arch_mmu_user_next_owned(&parent,&cursor,next_page,&found)==ARCH_MMU_STATUS_NOT_MAPPED &&
           access_calls==before);
    cursor = next_page; before = access_calls;
    assert(arch_mmu_user_next_owned(&parent,&cursor,far,&found)==ARCH_MMU_STATUS_NOT_MAPPED &&
           cursor==far && access_calls-before<=3); /* 不进入 end 外的驻留子树。 */
    assert(!arch_mmu_user_next_owned(&parent,&cursor,far+BOAROS_PAGE_SIZE,&found) && found==far);
    assert(!arch_mmu_user_space_destroy(&parent));
    assert(physical_page_available(&pages) == baseline);

    dense_private_fork();
    full_table_fork();
    sparse_fork(2);
    sparse_fork(10);
    range_detach();
    assert(physical_page_available(&pages) == baseline);
    detach_parent_replacement();
    detach_neighbor_publication();
    detach_sparse_leaf_window();
    assert(physical_page_available(&pages) == baseline);

    take_zero();
    parent = (struct arch_mmu_user_space){0};
    assert(!arch_mmu_user_space_init(&parent, &pages, &kernel));
    assert(!arch_mmu_user_map_owned_page(&parent, 0x40000, 0, ARCH_MMU_READ | ARCH_MMU_WRITE));
    *(unsigned char *)access(0) = 19;
    assert(!arch_mmu_user_space_fork(&child, &parent, 0, 0));
    uint64_t cookie, original;
    assert(!arch_mmu_user_cow_snapshot(&parent, 0x40000, &cookie, &original) && original == 0);
    uint64_t replacement = allocate(); *(unsigned char *)access(replacement) = 31;
    struct kernel_mm_retirement batch = {0};
    assert(!arch_mmu_user_cow_commit(&parent, 0x40000, cookie, replacement,
        ARCH_MMU_READ | ARCH_MMU_WRITE, &batch));
    assert(batch.count == 1 && batch.pages[0] == 0); drain(&batch);
    assert(!arch_mmu_user_cow_snapshot(&child, 0x40000, &cookie, &original) && original == 0);
    assert(!arch_mmu_user_cow_commit(&child, 0x40000, cookie, KERNEL_MM_NO_PAGE,
        ARCH_MMU_READ | ARCH_MMU_WRITE, &batch) && !batch.count);
    assert(*(unsigned char *)access(0) == 19 && *(unsigned char *)access(replacement) == 31);
    assert(!arch_mmu_user_space_destroy(&child) && !arch_mmu_user_space_destroy(&parent));
    assert(physical_page_available(&pages) == baseline);

    take_zero();
    parent = (struct arch_mmu_user_space){0}; child = (struct arch_mmu_user_space){0};
    assert(!arch_mmu_user_space_init(&parent, &pages, &kernel));
    data = allocate(); *(unsigned char *)access(data) = 49;
    assert(!arch_mmu_user_map_owned_page(&parent, 0x40000, data, ARCH_MMU_READ | ARCH_MMU_WRITE));
    assert(!arch_mmu_user_space_fork(&child, &parent, 0, 0));
    assert(!arch_mmu_user_cow_snapshot(&parent, 0x40000, &cookie, &original));
    *(unsigned char *)access(0) = 77;
    assert(!arch_mmu_user_cow_commit(&parent, 0x40000, cookie, 0,
        ARCH_MMU_READ | ARCH_MMU_WRITE, &batch) && batch.count == 1); drain(&batch);
    assert(!arch_mmu_user_lookup(&parent, 0x40000, &mapping) && mapping.physical_address == 0);
    assert(*(unsigned char *)access(0) == 77 && *(unsigned char *)access(original) == 49);
    assert(!arch_mmu_user_space_destroy(&child) && !arch_mmu_user_space_destroy(&parent));
    assert(physical_page_available(&pages) == baseline && !physical_page_allocator_audit(&pages));
    puts("MM physical-zero prepared table, COW source/in-place/replacement and owners verified");
}
