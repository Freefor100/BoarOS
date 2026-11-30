/* 数字物理地址0的owner与空候选必须可区分；映射回独立宿主pool。 */
#include <kernel/mm_backend.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void mm_test_attach(unsigned);
static unsigned char pool[16 * 1024 * 1024] __attribute__((aligned(4096)));
static struct physical_page_allocator pages;
static struct arch_mmu_page_table kernel;
static unsigned access_calls, fences;
static uint64_t observed_root = UINT64_MAX;
static unsigned root_accesses;
static uint64_t observed_data = UINT64_MAX;
static unsigned data_accesses;
void mm_test_fence(uint64_t,int);
static void *access(uint64_t physical)
{
    access_calls++;
    if (physical == observed_root) root_accesses++;
    if (physical == observed_data) data_accesses++;
    return physical < sizeof(pool) ? pool + physical : 0;
}
void riscv_smp_sync_user(uint32_t targets,uint64_t address,uint64_t size,int instructions)
{ (void)targets;(void)size;mm_test_fence(address,instructions); }
void riscv_smp_sync_instructions(uint32_t targets)
{ (void)targets;mm_test_fence(0,1); }
void riscv_smp_sync_kernel(uint64_t address,uint64_t size)
{ (void)size;mm_test_fence(address,0); }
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
#define HUGE (UINT64_C(1)<<21)
static void exclusive_cow_neighbors(void)
{
    const uint64_t available = physical_page_available(&pages);
    struct arch_mmu_user_space space = {0};
    struct kernel_mm_leaf_preparation tables = KERNEL_MM_LEAF_PREPARATION_INIT;
    const uint64_t base = 0x400000, page_size = BOAROS_PAGE_SIZE;
    uint64_t frames[8], *slot;
    struct kernel_mm_leaf leaf;
    unsigned missing;
    assert(!arch_mmu_user_space_init(&space, &pages, &kernel));
    assert(!arch_mmu_user_leaf_missing(&space, base, &missing));
    for (unsigned i = 0; i < 2; ++i)
        if (missing & (1U << i)) tables.tables[i] = allocate();
    for (unsigned i = 0; i < 8; ++i) {
        frames[i] = allocate();
        assert(!arch_mmu_user_map_prepared_page(&space, base + i * page_size,
            frames[i], ARCH_MMU_READ | ARCH_MMU_WRITE,
            KERNEL_MM_LEAF_COW | (i == 6 ? KERNEL_MM_LEAF_FILE : 0), &tables));
    }
    assert(!physical_page_acquire(&pages, frames[3]));
    assert(!arch_mmu_user_protect_owned_page(&space, base + 4 * page_size, 0));
    assert(!arch_mmu_user_leaf_probe_slot(&space, base + 2 * page_size, &leaf, &missing, &slot));
    assert(!arch_mmu_user_cow_upgrade(&space, slot, leaf.cookie, ARCH_MMU_READ | ARCH_MMU_WRITE));
    assert(riscv_sv39_user_cow_reuse_neighbors(&space, slot, base + 2 * page_size,
        base + page_size, base + 7 * page_size) == 2);
    for (unsigned i = 0; i < 8; ++i) {
        assert(!arch_mmu_user_leaf_snapshot(&space, base + i * page_size, &leaf));
        assert(leaf.physical_address == frames[i]);
        assert(!!(leaf.permissions & ARCH_MMU_WRITE) == (i == 1 || i == 2 || i == 5));
    }
    assert(!physical_page_release(&pages, frames[3]));
    assert(!arch_mmu_user_space_destroy(&space));
    assert(physical_page_available(&pages) == available);
}
int main(void)
{
 mm_test_attach(0);struct boot_memory_layout layout={0};layout.usable_count=1;layout.usable[0].size=sizeof(pool);
 assert(!physical_page_allocator_init(&pages,&layout)&&!physical_page_allocator_bind_access(&pages,access)&&!physical_page_allocator_finalize(&pages));
 kernel=(struct arch_mmu_page_table){.allocator=&pages,.root_address=allocate(),.table_pages=1,.state=ARCH_MMU_STATE_ACTIVE};
 exclusive_cow_neighbors();
 uint64_t baseline=physical_page_available(&pages);struct arch_mmu_user_space space={0};
 assert(!arch_mmu_user_space_init(&space,&pages,&kernel));
 uint64_t va=0x300000,data=allocate();unsigned missing;
 assert(!arch_mmu_user_leaf_missing(&space,va,&missing));
 struct kernel_mm_leaf_preparation prepared=KERNEL_MM_LEAF_PREPARATION_INIT;
 unsigned table_pages=space.table_pages;
 assert(missing && arch_mmu_user_map_prepared_page(&space,va,data,ARCH_MMU_READ|ARCH_MMU_WRITE,0,&prepared)
        == ARCH_MMU_STATUS_NEED_TABLES);
 assert(prepared.table_mask==missing && space.table_pages==table_pages);
 for(unsigned i=0;i<2;i++)if(missing&(1U<<i))prepared.tables[i]=allocate();
 assert(!arch_mmu_user_map_prepared_page(&space,va,data,ARCH_MMU_READ|ARCH_MMU_WRITE,0,&prepared));
 assert(prepared.table_mask==missing && space.table_pages>table_pages);
 observed_root=space.root_address;
 struct kernel_mm_leaf leaf;assert(!arch_mmu_user_leaf_snapshot(&space,va+37,&leaf));
 assert(leaf.virtual_address==va&&leaf.physical_address==data&&!leaf.order);
 struct arch_mmu_mapping mapping;assert(!arch_mmu_user_lookup(&space,va+37,&mapping)&&mapping.physical_address==data+37);
 uint64_t next=allocate();
 assert(arch_mmu_user_map_prepared_page(&space,va,next,ARCH_MMU_READ,0,&prepared)==ARCH_MMU_STATUS_CONFLICT);
 table_pages=space.table_pages;
 assert(!arch_mmu_user_map_prepared_page(&space,va+BOAROS_PAGE_SIZE,next,ARCH_MMU_READ,0,&prepared));
 assert(!prepared.table_mask && space.table_pages==table_pages);
 assert(!root_accesses && "live lookup and publication must reuse the owned root mapping");
 observed_root=UINT64_MAX;
 observed_data=next;
 assert(!arch_mmu_user_protect_owned_page(&space,va+BOAROS_PAGE_SIZE,0));
 assert(arch_mmu_user_protect_resident_page(&space,va+2*BOAROS_PAGE_SIZE,0)==ARCH_MMU_STATUS_NOT_MAPPED);
 assert(!arch_mmu_user_protect_resident_page(&space,va+BOAROS_PAGE_SIZE,ARCH_MMU_READ));
 assert(!arch_mmu_user_protect_resident_page(&space,va+BOAROS_PAGE_SIZE,0));
 assert(!data_accesses && "protection changes only the published leaf, not its backing page");
 observed_data=UINT64_MAX;
 const unsigned window=65536/BOAROS_PAGE_SIZE;
 unsigned empty;
 access_calls=0;
 assert(!arch_mmu_user_empty_window(&space,va,window,&empty));
 assert(empty==(((1U<<window)-1U)&~3U));
 unsigned batch_visits=access_calls;
 access_calls=0;
 for(unsigned i=0;i<window;i++) (void)arch_mmu_user_lookup(&space,va+i*BOAROS_PAGE_SIZE,&mapping);
 assert(batch_visits<access_calls);
 printf("leaf-window resolver visits %u -> %u\n",access_calls,batch_visits);
 assert(!arch_mmu_user_space_destroy(&space));assert(physical_page_available(&pages)==baseline&&!physical_page_allocator_audit(&pages));
 printf("base leaf publication/snapshot use identical indices: page_shift=%u\n",BOAROS_PAGE_SHIFT);
}
