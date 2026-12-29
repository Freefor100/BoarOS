#include <kernel/heap.h>
#include <kernel/mm_retire.h>
#include <kernel/sync.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/console.h>
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned char pool[256 * BOAROS_PAGE_SIZE]
    __attribute__((aligned(BOAROS_PAGE_SIZE)));
static struct physical_page_allocator allocator;
static struct kernel_heap heap;
/* This standalone allocator fixture has one synchronous execution context. */
static struct kernel_io_context io_context;
struct kernel_io_context *kernel_io_context_current(void) { return &io_context; }

/* Replace only the hardware sink: the allocator emits the real diagnostic. */
static unsigned int console_characters;
static int emergency_selected;
void kernel_console_emergency_begin(void) { emergency_selected = 1; }
void kernel_console_putc(char character)
{
    assert(emergency_selected);
    console_characters++;
    assert(write(STDOUT_FILENO, &character, 1U) == 1);
}

#define TEST_SLAB_BITMAP_WORDS (((BOAROS_PAGE_SIZE >> KERNEL_HEAP_MIN_CLASS_SHIFT)+63U)/64U)
#define TEST_PAGE_STATE_FREE_HEAD 3U

/* These mirrors are used only to inject corruption into the metadata paths
 * whose invariants are part of the allocator contract. */
struct test_slab_header {
    uint64_t magic;
    struct kernel_heap *heap;
    struct test_slab_header *next;
    struct test_slab_header *previous;
    uint64_t allocated[TEST_SLAB_BITMAP_WORDS];
    uint32_t free_head;
    uint16_t class_index;
    uint16_t slot_count;
    uint16_t free_count;
    uint16_t slot_offset;
    uint32_t reserved;
};

struct test_page_metadata {
    uint32_t next;
    uint32_t previous;
    uint32_t reference_count;
    uint8_t order;
    uint8_t state;
    uint16_t cache_state;
};

struct test_page_root {
    uint64_t address, node_offset;
    uint32_t first_page_index, order, range_index, reserved;
};

static void corrupt_free_authority(uint64_t address)
{
    /* 只为故障注入解析私有编码；断言保护的是活跃owner损坏必须fatal。 */
    const struct test_page_root *roots = (const void *)allocator.roots;
    for (uint32_t i = 0; i < allocator.root_count; i++) {
        if (address < roots[i].address || address-roots[i].address >=
            ((UINT64_C(1) << roots[i].order) * BOAROS_PAGE_SIZE)) continue;
        uint64_t node = 0, offset = (address-roots[i].address)/BOAROS_PAGE_SIZE;
        unsigned order = roots[i].order;
        for (;;) {
            uint64_t bit = (roots[i].node_offset+node)*3, byte = bit/8;
            unsigned shift = bit%8, value = allocator.tree[byte];
            if (shift > 5) value |= (unsigned)allocator.tree[byte+1] << 8;
            unsigned state = (value >> shift) & 7U;
            if (state != 2) {
                assert(state == 1);
                value |= 7U << shift;
                allocator.tree[byte] = value;
                if (shift > 5) allocator.tree[byte+1] = value >> 8;
                return;
            }
            assert(order);
            node = node*2+1+((offset >> --order) & 1U);
        }
    }
    assert(0);
}

static int corrupt_allocated_ancestor(uint64_t address)
{
    const struct test_page_root *roots = (const void *)allocator.roots;
    for (uint32_t i = 0; i < allocator.root_count; i++) {
        if (address < roots[i].address || address-roots[i].address >=
            ((UINT64_C(1) << roots[i].order) * BOAROS_PAGE_SIZE)) continue;
        uint64_t node = 0, parent = UINT64_MAX;
        uint64_t offset = (address-roots[i].address)/BOAROS_PAGE_SIZE;
        unsigned order = roots[i].order;
        for (;;) {
            uint64_t bit = (roots[i].node_offset+node)*3, byte = bit/8;
            unsigned shift = bit%8, value = allocator.tree[byte];
            if (shift > 5) value |= (unsigned)allocator.tree[byte+1] << 8;
            unsigned state = (value >> shift) & 7U;
            if (state != 2) {
                assert(state == 3);
                if (parent == UINT64_MAX) return 0;
                /* 保留活动子owner，把祖先伪造为free；修改和审计仍必须fatal。 */
                bit = (roots[i].node_offset+parent)*3;
                byte = bit/8; shift = bit%8; value = allocator.tree[byte];
                if (shift > 5) value |= (unsigned)allocator.tree[byte+1] << 8;
                value = (value & ~(7U << shift)) | (1U << shift);
                allocator.tree[byte] = value;
                if (shift > 5) allocator.tree[byte+1] = value >> 8;
                return 1;
            }
            assert(order);
            parent = node;
            node = node*2+1+((offset >> --order) & 1U);
        }
    }
    assert(0);
    return 0;
}

static void *access_page(uint64_t address) { return (void *)(uintptr_t)address; }
static int page_address(const void *pointer, uint64_t *address)
{
    uintptr_t value = (uintptr_t)pointer;
    if (value < (uintptr_t)pool || value >= (uintptr_t)pool + sizeof(pool))
        return 0;
    *address = value;
    return 1;
}
static void setup(void)
{
    struct boot_memory_layout layout = {0};
    layout.usable_count = 1;
    layout.usable[0].base = (uintptr_t)pool;
    layout.usable[0].size = sizeof(pool);
    assert(physical_page_allocator_init(&allocator, &layout) == 0);
    assert(physical_page_allocator_bind_access(&allocator, access_page) == 0);
    assert(physical_page_allocator_finalize(&allocator) == 0);
    assert(kernel_heap_init(&heap, &allocator, page_address) == 0);
}
static uint32_t test_page_index(uint64_t address)
{
    uint32_t index;

    for (index = 0U; index < allocator.range_count; index++) {
        const struct physical_page_range *range = &allocator.ranges[index];

        if (address >= range->base && address < range->end) {
            return range->first_page_index +
                   (uint32_t)((address - range->base) >> BOAROS_PAGE_SHIFT);
        }
    }
    assert(0);
    return 0U;
}

static void invalid_release(unsigned int which, uint64_t page, void *object)
{
    uint32_t references;
    switch (which) {
    case 33: {
        uint64_t base;
        assert(!physical_page_allocate_contiguous(&allocator,3,&base));
        uint64_t batch[]={base,base+5*BOAROS_PAGE_SIZE};
        /* Previous and next page share a root, but the next lower branch
         * must still be checked all the way back to the shared prefix. */
        assert(corrupt_allocated_ancestor(batch[1]));
        physical_page_release_batch(&allocator,batch,2);
        break;
    }
    case 30: {
        uint8_t order = 0;
        physical_page_release_order_batch(&allocator, &page, &order, 1); break;
    }
    case 31: {
        uint8_t order = PHYSICAL_PAGE_MAX_ORDER + 1;
        physical_page_release_order_batch(&allocator, &page, &order, 1); break;
    }
    case 32: {
        struct kernel_mm_retirement batch = {0};
        kernel_mm_retirement_add_order(&batch, page, 1, 1); break;
    }
    case 0: physical_page_release_order(&allocator, page, 0); break;
    case 1: physical_page_release_order(&allocator, page + BOAROS_PAGE_SIZE, 1); break;
    case 2: physical_page_release_order(&allocator, page, 1);
            physical_page_release_order(&allocator, page, 1); break;
    case 3: physical_page_release(&allocator, page + 1); break;
    case 4: kernel_heap_release(&heap, (char *)object + 1); break;
    case 5: kernel_heap_release(&heap, object);
            kernel_heap_release(&heap, object); break;
    case 6: physical_page_release(0, page); break;
    case 7: allocator.available_pages = allocator.total_pages + 1;
            physical_page_release_order(&allocator, page, 1); break;
    case 8: physical_page_release_order(&allocator, page, 1);
            physical_page_acquire(&allocator, page); break;
    case 9: physical_page_release_order(&allocator, page, 1);
            physical_page_reference_count(&allocator, page, &references); break;
    case 10: {
        void *other;
        struct test_slab_header *slab;

        assert(kernel_heap_allocate(&heap, 32, &other) == 0);
        slab = (void *)((uintptr_t)object & ~BOAROS_PAGE_MASK);
        assert(slab->heap==&heap && slab->class_index<KERNEL_HEAP_SIZE_CLASS_COUNT &&
            heap.partial_slabs[slab->class_index]==slab && slab->free_count>0);
        slab->free_count++;
        kernel_heap_release(&heap, object);
        break;
    }
    case 11: {
        uint64_t pages[128];
        uint32_t page_count = 0U;
        uint32_t first;
        uint32_t second;
        struct test_page_metadata *metadata;

        while (page_count < 128U &&
               physical_page_allocate_order(&allocator,
                                             0U,
                                             &pages[page_count]) == 0) {
            page_count++;
        }
        for (first = 0U; first < page_count; first++) {
            for (second = first + 1U; second < page_count; second++) {
                if ((pages[first] ^ BOAROS_PAGE_SIZE) == pages[second]) {
                    metadata = (struct test_page_metadata *)allocator.metadata;
                    physical_page_release_order(&allocator, pages[first], 0U);
                    assert(metadata[test_page_index(pages[first])].state ==
                           TEST_PAGE_STATE_FREE_HEAD);
                    metadata[test_page_index(pages[first])].order = 1U;
                    physical_page_release_order(&allocator, pages[second], 0U);
                    break;
                }
            }
            if (second < page_count) {
                break;
            }
        }
        assert(0);
        break;
    }
    case 12: {
        uint64_t pages[64];
        uint32_t page_count = 0U;
        uint32_t first;
        uint32_t second;

        while (page_count < 64U &&
               physical_page_allocate_order(&allocator,
                                             1U,
                                             &pages[page_count]) == 0) {
            page_count++;
        }
        for (first = 0U; first < page_count; first++) {
            for (second = first + 1U; second < page_count; second++) {
                if ((pages[first] ^
                     (2U * BOAROS_PAGE_SIZE)) == pages[second]) {
                    physical_page_release_order(&allocator, pages[first], 1U);
                    corrupt_free_authority(pages[first]);
                    physical_page_release_order(&allocator, pages[second], 1U);
                    break;
                }
            }
            if (second < page_count) {
                break;
            }
        }
        assert(0);
        break;
    }
    case 24: physical_page_acquire_order(&allocator, page, 0); break;
    case 25: physical_page_acquire_order(&allocator, page + BOAROS_PAGE_SIZE, 1); break;
    case 26:
        ((struct test_page_metadata *)allocator.metadata)[test_page_index(page)].reference_count = UINT32_MAX;
        physical_page_acquire_order(&allocator, page, 1); break;
    case 27: physical_page_cow_borrow_order(&allocator, page, 0); break;
    case 28: physical_page_cow_borrow(&allocator, page); break;
    case 29:
        physical_page_release_order(&allocator, page, 1);
        physical_page_acquire_order(&allocator, page, 1); break;
    case 13: physical_page_acquire(&allocator, page); break;
    case 14: {
        uint64_t single;
        assert(physical_page_allocate(&allocator, &single) == 0);
        ((struct test_page_metadata *)allocator.metadata)[test_page_index(single)].reference_count = UINT32_MAX;
        physical_page_acquire(&allocator, single);
        break;
    }
    case 15: physical_page_release(&allocator, allocator.metadata_address); break;
    case 16:
        ((struct test_page_metadata *)allocator.metadata)[test_page_index(page)].reference_count = 0;
        physical_page_release_order(&allocator, page, 1);
        break;
    case 17:
        physical_page_release_order(&allocator, page, 1);
        corrupt_free_authority(page);
        (void)physical_page_allocator_audit(&allocator);
        break;
    case 21: {
        uint32_t references;
        physical_page_reference_count(&allocator, page + BOAROS_PAGE_SIZE, &references);
        break;
    }
    case 22: kernel_heap_release(0, object); break;
    case 23: {
        struct kernel_heap other;
        assert(!kernel_heap_init(&other, &allocator, page_address));
        kernel_heap_release(&other, object);
        break;
    }
    case 18:
    case 19:
    case 20: {
        uint64_t single;
        while (physical_page_allocate(&allocator, &single) == 0) {
            if (!corrupt_allocated_ancestor(single)) continue;
            if (which == 18) physical_page_release(&allocator, single);
            else if (which == 19) {
                /* PFN引用不遍历祖先；末次归还仍必须发现损坏的buddy身份。 */
                assert(!physical_page_acquire(&allocator, single));
                assert(!physical_page_release(&allocator, single));
                physical_page_release(&allocator, single);
            }
            else (void)physical_page_allocator_audit(&allocator);
            assert(0);
        }
        assert(0);
        break;
    }
    }
}

static const char *diagnostic_field(const char *diagnostic, const char *field)
{
    const char *start = diagnostic;
    size_t length = strlen(field);

    for (; *diagnostic != '\0'; diagnostic++) {
        if ((diagnostic == start || diagnostic[-1] == ' ') &&
            strncmp(diagnostic, field, length) == 0) {
            return diagnostic;
        }
    }
    return 0;
}

static uint64_t diagnostic_number(const char *diagnostic, const char *field)
{
    const char *value = diagnostic_field(diagnostic, field);
    uint64_t result = 0U;
    unsigned int digits = 0U;

    assert(value != 0);
    value += strlen(field);
    assert(value[0] == '0' && value[1] == 'x');
    value += 2;
    while ((*value >= '0' && *value <= '9') ||
           (*value >= 'a' && *value <= 'f')) {
        unsigned int digit = *value <= '9' ? (unsigned int)(*value - '0') :
                                             (unsigned int)(*value - 'a' + 10);
        assert(digits++ < 16U);
        result = (result << 4U) | digit;
        value++;
    }
    assert(digits != 0U && (*value == ' ' || *value == '\n'));
    return result;
}

static void check_release_diagnostic(unsigned int which, const char *diagnostic,
                                    uint64_t allocated_page)
{
    static const struct {
        const char *reason;
        unsigned int order;
        int metadata;
    } cases[] = {
        {"reason=wrong-order ", 0U, 1},
        {"reason=not-allocated-head ", 1U, 1},
        {"reason=already-free ", 1U, 1},
        {"reason=unaligned-address ", 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {"reason=allocator-state ", 0U, 0},
        {"reason=available-count ", 1U, 1},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {"reason=buddy-free-block ", 0U, 1},
        {"reason=buddy-free-block ", 1U, 1},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
        {0, 0U, 0},
    };
    uint64_t address;

    if (which >= sizeof(cases)/sizeof(cases[0]) || cases[which].reason == 0) {
        return;
    }
    if (diagnostic_field(diagnostic, cases[which].reason) == 0) {
        fprintf(stderr, "release case %u missing guard reason: %s\n",
                which, diagnostic);
        assert(0);
    }
    address = diagnostic_number(diagnostic, "address=");
    assert(address >= (uintptr_t)pool &&
           address < (uintptr_t)pool + sizeof(pool));
    if (which <= 7U) {
        uint64_t expected_address = allocated_page;

        if (which == 1U) expected_address += BOAROS_PAGE_SIZE;
        if (which == 3U) expected_address++;
        assert(address == expected_address);
    }
    assert(diagnostic_number(diagnostic, "requested_order=") ==
           cases[which].order);
    if (cases[which].metadata) {
        assert(diagnostic_number(diagnostic, "page_index=") < 256U);
        (void)diagnostic_number(diagnostic, "state=");
        (void)diagnostic_number(diagnostic, "stored_order=");
        (void)diagnostic_number(diagnostic, "references=");
        (void)diagnostic_number(diagnostic, "next=");
        (void)diagnostic_number(diagnostic, "previous=");
        (void)diagnostic_number(diagnostic, "cache_state=");
    } else {
        assert(diagnostic_field(diagnostic, "page_index=") == 0);
        assert(diagnostic_field(diagnostic, "state=") == 0);
        assert(diagnostic_field(diagnostic, "references=") == 0);
    }
    if (which == 0U) {
        assert(diagnostic_number(diagnostic, "stored_order=") == 1U);
        assert(diagnostic_number(diagnostic, "references=") == 1U);
    }
    if (which == 7U) {
        assert(diagnostic_number(diagnostic, "available=") >
               diagnostic_number(diagnostic, "total="));
    }
    if (which == 11U || which == 12U) {
        uint64_t inspected = diagnostic_number(diagnostic, "metadata_address=");
        assert(inspected >= (uintptr_t)pool &&
               inspected < (uintptr_t)pool + sizeof(pool));
        assert(inspected != address);
        assert(inspected ==
               (address ^ ((UINT64_C(1) << cases[which].order) *
                            BOAROS_PAGE_SIZE)));
    }
}

static void test_legal_release_is_silent(void)
{
    uint64_t page;
    uint64_t available;
    void *small;
    void *large;
    struct kernel_heap_statistics statistics;

    setup();
    available = physical_page_available(&allocator);
    assert(physical_page_allocate(&allocator, &page) == 0);
    assert(physical_page_acquire(&allocator, page) == 0);
    assert(physical_page_release_allocation(&allocator, page) == 0);
    assert(physical_page_available(&allocator) == available - 1U);
    assert(physical_page_release(&allocator, page) == 0);
    assert(physical_page_allocate_order(&allocator, 1U, &page) == 0);
    assert(physical_page_release_allocation(&allocator, page) == 1U);
    assert(physical_page_available(&allocator) == available);
    assert(!kernel_heap_allocate(&heap, 32, &small));
    assert(!kernel_heap_allocate(&heap, 3 * BOAROS_PAGE_SIZE, &large));
    kernel_heap_release(&heap, small);
    kernel_heap_release(&heap, large);
    kernel_heap_release(&heap, 0);
    assert(!kernel_heap_allocate(&heap, 32, &small));
    assert(!kernel_heap_resize(&heap, small, 0, &small) && !small);
    kernel_heap_get_statistics(&heap, &statistics);
    assert(!statistics.live_allocations && !statistics.current_pages);
    assert(physical_page_available(&allocator) == available);
    assert(console_characters == 0U);
}

static void test_retired_payload_is_not_owner(void)
{
    uint64_t page;
    uint32_t order = UINT32_MAX;
    void *pointer;
    setup();
    uint64_t initial = physical_page_available(&allocator);
    assert(physical_page_allocate_order(&allocator, 1, &page) == 0);
    struct test_page_metadata *metadata = (void *)allocator.metadata;
    /* 非活动尾载荷不属于权威；伪造完整head hint，活动树节点仍须拒绝它。 */
    metadata[test_page_index(page + BOAROS_PAGE_SIZE)] = metadata[test_page_index(page)];
    metadata[test_page_index(page + BOAROS_PAGE_SIZE)].order = 0;
    assert(physical_page_resolve(&allocator, page + BOAROS_PAGE_SIZE, &pointer) == 0);
    assert(pointer == (void *)(uintptr_t)(page + BOAROS_PAGE_SIZE));
    assert(physical_page_allocation_order(&allocator, page + BOAROS_PAGE_SIZE, &order) == PHYSICAL_PAGE_STATUS_INVALID);
    assert(order == UINT32_MAX);
    assert(physical_page_allocator_audit(&allocator) == 0);
    assert(physical_page_release_order(&allocator, page, 1) == 0);
    assert(physical_page_available(&allocator) == initial);
    assert(physical_page_allocator_audit(&allocator) == 0);
}

static unsigned unexpected_reclaim;
static uint64_t no_sleep_reclaim(void *context, uint64_t wanted)
{ (void)context; (void)wanted; unexpected_reclaim++; return 0; }
static void test_no_sleep_allocation(void)
{
    setup();
    uint64_t initial=physical_page_available(&allocator), pages[256];
    struct physical_page_reclaim_hooks hooks={.reclaim=no_sleep_reclaim};
    assert(!physical_page_allocator_set_reclaimer(&allocator,&hooks));
    void *small=0,*large=0;
    kernel_preempt_disable();
    assert(!kernel_heap_allocate_nosleep(&heap,48,&small));
    assert(!kernel_heap_allocate_zeroed_nosleep(&heap,2,BOAROS_PAGE_SIZE,&large));
    for (unsigned i=0;i<2*BOAROS_PAGE_SIZE;i++) assert(!((unsigned char *)large)[i]);
    kernel_heap_release(&heap,small);kernel_heap_release(&heap,large);
    unsigned count=0;
    while(count<256 && !physical_page_allocate_order_nosleep(&allocator,0,&pages[count])) count++;
    assert(count && count<256);
    small=(void *)(uintptr_t)0x1234;
    assert(kernel_heap_allocate_nosleep(&heap,48,&small)==KERNEL_HEAP_STATUS_EMPTY);
    assert(small==(void *)(uintptr_t)0x1234 && !unexpected_reclaim);
    while(count) assert(!physical_page_release(&allocator,pages[--count]));
    kernel_preempt_enable();
    assert(!physical_page_allocator_clear_reclaimer(&allocator));
    assert(physical_page_available(&allocator)==initial);
    assert(!physical_page_allocator_audit(&allocator));
}

static void test_batch_allocation(void)
{
    setup();
    uint64_t initial=physical_page_available(&allocator),pages[272];
    struct physical_page_reclaim_hooks hooks={.reclaim=no_sleep_reclaim};
    assert(!physical_page_allocator_set_reclaimer(&allocator,&hooks));
    unsigned count=physical_page_allocate_batch(&allocator,pages,7);
    assert(count==7);
    for(unsigned i=0;i<count;i++) {
        uint32_t order,references;
        assert(!physical_page_allocation_order(&allocator,pages[i],&order) && !order);
        assert(!physical_page_reference_count(&allocator,pages[i],&references) && references==1);
        for(unsigned j=0;j<i;j++)assert(pages[j]!=pages[i]);
    }
    assert(physical_page_available(&allocator)==initial-7);
    while(count<initial) {
        unsigned wanted=initial-count>16?16:(unsigned)(initial-count);
        unsigned n=physical_page_allocate_batch(&allocator,pages+count,16);
        assert(n==wanted);count+=n;
    }
    uint64_t unchanged=UINT64_C(0x716153);
    assert(!physical_page_allocate_batch(&allocator,&unchanged,1) && unchanged==UINT64_C(0x716153));
    uint64_t low = pages[0], high = pages[0];
    for (unsigned i = 1; i < count; i++) {
        if (pages[i] < low) low = pages[i];
        if (pages[i] > high) high = pages[i];
    }
    const uint64_t borrowed[] = {low, high, low};
    uint32_t references;
    physical_page_acquire_batch(&allocator, borrowed, 3);
    assert(!physical_page_reference_count(&allocator, low, &references) && references == 3);
    assert(!physical_page_reference_count(&allocator, high, &references) && references == 2);
    physical_page_release_batch(&allocator, borrowed, 3);
    assert(!unexpected_reclaim);
    /* Fragmented free pages remain usable; a batch does not require one
     * physically contiguous block and never consumes a hidden spare page. */
    for(unsigned i=0;i<count;i+=2)assert(!physical_page_release(&allocator,pages[i]));
    uint64_t fragmented[16];
    assert(physical_page_allocate_batch(&allocator,fragmented,16)==16);
    physical_page_release_batch(&allocator,fragmented,16);
    for(unsigned i=1;i<count;i+=2)assert(!physical_page_release(&allocator,pages[i]));
    assert(physical_page_available(&allocator)==initial && !physical_page_allocator_audit(&allocator));
    assert(!physical_page_allocator_clear_reclaimer(&allocator));
    for (unsigned borrowed=0;borrowed<2;borrowed++) {
        uint64_t first;
        assert(!physical_page_allocate_contiguous(&allocator,1,&first));
        uint64_t pair[]={first+BOAROS_PAGE_SIZE,first};
        if (borrowed) assert(!physical_page_acquire(&allocator,first));
        physical_page_release_batch(&allocator,pair,2);
        assert(physical_page_available(&allocator)==initial-borrowed);
        if (borrowed) {
            uint32_t remaining;
            assert(!physical_page_reference_count(&allocator,first,&remaining) && remaining==1);
            assert(!physical_page_release(&allocator,first));
        }
        assert(!physical_page_allocator_audit(&allocator));
    }
    /* A packed level may start or end in the byte of another subtree. */
    for (unsigned order=2;order<=4;order++) {
        unsigned n=1U<<order;
        for (unsigned pattern=0;pattern<3;pattern++) {
            for (unsigned borrowed=0;borrowed<2;borrowed++) {
                uint64_t first,run[16],neighbor;
                assert(!physical_page_allocate_contiguous(&allocator,order,&first));
                assert(!physical_page_allocate(&allocator,&neighbor));
                for (unsigned i=0;i<n;i++) {
                    unsigned index=pattern==2?(i*3U)%n:pattern==1?n-1U-i:i;
                    run[i]=first+index*BOAROS_PAGE_SIZE;
                }
                if (borrowed) assert(!physical_page_acquire(&allocator,run[n/2]));
                physical_page_release_batch(&allocator,run,n);
                assert(physical_page_available(&allocator)==initial-borrowed-1);
                uint32_t remaining;
                assert(!physical_page_reference_count(&allocator,neighbor,&remaining) && remaining==1);
                if (borrowed) {
                    assert(!physical_page_reference_count(&allocator,run[n/2],&remaining) && remaining==1);
                    assert(!physical_page_release(&allocator,run[n/2]));
                }
                assert(!physical_page_release(&allocator,neighbor));
                assert(!physical_page_allocator_audit(&allocator));
            }
        }
    }
    void *slots[16];
    assert(kernel_heap_allocate_zeroed_batch_nosleep(&heap, 16, 512, slots) == 16);
    for (unsigned i = 0; i < 16; i++) {
        for (unsigned j = 0; j < i; j++) assert(slots[i] != slots[j]);
        for (unsigned j = 0; j < 512; j++) assert(!((unsigned char *)slots[i])[j]);
    }
    kernel_heap_release_small_batch(&heap, slots, 16);
    assert(physical_page_available(&allocator)==initial && !physical_page_allocator_audit(&allocator));
}

static void test_fault_reserve(void)
{
    setup();
    uint64_t initial = physical_page_available(&allocator), pages[256];
    assert(physical_page_try_base(&allocator, &pages[0]));
    assert(physical_page_available(&allocator) == initial - PHYSICAL_PAGE_BASE_BATCH);
    assert(physical_page_try_base(&allocator, &pages[1]) && pages[0] != pages[1]);
    assert(physical_page_available(&allocator) == initial - PHYSICAL_PAGE_BASE_BATCH);
    unsigned count = 2;
    while (count < initial && !physical_page_allocate(&allocator, &pages[count])) count++;
    assert(count == initial); /* Exhaustion of the buddy lists releases the spare owners. */
    uint64_t kept = UINT64_C(0x7184);
    assert(!physical_page_try_base(&allocator, &kept) && kept == UINT64_C(0x7184));
    while (count) assert(!physical_page_release(&allocator, pages[--count]));

    uint64_t page;
    uint32_t references;
    assert(physical_page_try_base(&allocator, &page));
    const uint64_t pair[] = {page, page};
    physical_page_acquire_batch(&allocator, pair, 2);
    physical_page_release_batch(&allocator, pair, 2);
    assert(!physical_page_reference_count(&allocator, page, &references) && references == 1);
    assert(!physical_page_acquire(&allocator, page));
    physical_page_release_batch(&allocator, pair, 2);
    physical_page_drain_base_spares(&allocator);
    assert(physical_page_available(&allocator) == initial && !physical_page_allocator_audit(&allocator));
}

struct recycle_test { uint64_t head; unsigned calls, retained; };
static int retain_compound(void *context, uint64_t head, uint32_t order)
{
    struct recycle_test *test=context;
    test->calls++;
    if (head!=test->head) return 0;
    assert(order==4 && !test->retained);
    test->retained=1;
    return 1;
}
static void test_compound_recycler(void)
{
    setup();
    uint64_t initial=physical_page_available(&allocator), other, single;
    struct recycle_test test={0};
    assert(!physical_page_allocate_order(&allocator,4,&test.head));
    struct physical_page_compound_recycler hooks={&test,retain_compound};
    assert(!physical_page_allocator_set_compound_recycler(&allocator,&hooks));
    assert(physical_page_allocator_set_compound_recycler(&allocator,&hooks)==PHYSICAL_PAGE_STATUS_STATE);
    assert(physical_page_allocator_clear_compound_recycler(&allocator,&allocator)==PHYSICAL_PAGE_STATUS_STATE);
    assert(!physical_page_allocate(&allocator,&single));
    assert(!physical_page_release(&allocator,single) && !test.calls);
    assert(!physical_page_acquire_order(&allocator,test.head,4));
    assert(!physical_page_release_order(&allocator,test.head,4) && !test.calls);
    assert(physical_page_release_allocation(&allocator,test.head)==4 && test.retained);
    uint32_t refs;
    assert(!physical_page_reference_count(&allocator,test.head,&refs) && refs==1);
    assert(physical_page_available(&allocator)==initial-16);
    assert(!physical_page_allocate_order(&allocator,2,&other));
    assert(!physical_page_release_order(&allocator,other,2) && test.calls==2);
    /* Pool transfers its sole reference without adding a hidden COW owner. */
    test.retained=0;
    assert(physical_page_cow_borrow_order(&allocator,test.head,4)==1);
    const uint8_t orders[]={4};
    physical_page_release_order_batch(&allocator,&test.head,orders,1);
    assert(test.retained && test.calls==3);
    assert(!physical_page_allocator_clear_compound_recycler(&allocator,&test));
    assert(!physical_page_release_order(&allocator,test.head,4));
    assert(physical_page_available(&allocator)==initial && !physical_page_allocator_audit(&allocator));
}

static void test_compound_retirement(void)
{
    setup();
    uint64_t initial = physical_page_available(&allocator), block, table;
    struct kernel_mm_retirement batch = {0};
    assert(!physical_page_allocate_order(&allocator, 4, &block));
    assert(!physical_page_allocate(&allocator, &table));
    /* A pin outlives two aliases that transfer owners to the retire batch. */
    assert(!physical_page_acquire_order(&allocator, block, 4));
    assert(!physical_page_acquire_order(&allocator, block, 4));
    kernel_mm_retirement_add_order(&batch, block, 4, 0);
    kernel_mm_retirement_add(&batch, table, 1);
    kernel_mm_retirement_add_order(&batch, block, 4, 0);
    assert(batch.count == 3 && batch.nonleaf && batch.compound);
    assert(physical_page_available(&allocator) == initial - 17);
    /* Simulate the caller's completed invalidation before returning owners. */
    kernel_mm_retirement_release(&allocator, &batch);
    uint32_t refs;
    assert(!batch.count && !batch.nonleaf && !batch.compound);
    assert(!physical_page_reference_count(&allocator, block, &refs) && refs == 1);
    assert(physical_page_available(&allocator) == initial - 16);
    assert(!physical_page_release_order(&allocator, block, 4));
    assert(physical_page_available(&allocator) == initial);
    assert(!physical_page_allocator_audit(&allocator));
}

static void test_compound_references(void)
{
    setup();
    uint64_t initial = physical_page_available(&allocator);
    for (unsigned order = 0; order <= 5; order++) {
        uint64_t address;
        uint32_t count, actual;
        assert(!physical_page_allocate_order(&allocator, order, &address));
        uint64_t remaining = initial - (UINT64_C(1) << order);
        assert(physical_page_available(&allocator) == remaining);
        assert(physical_page_cow_borrow_order(&allocator, address, order) == 1);
        assert(!physical_page_reference_count(&allocator, address, &count) && count == 1);
        assert(!physical_page_acquire_order(&allocator, address, order));
        assert(!physical_page_reference_count(&allocator, address, &count) && count == 2);
        assert(physical_page_cow_borrow_order(&allocator, address, order) == 2);
        assert(!physical_page_reference_count(&allocator, address, &count) && count == 3);
        assert(!physical_page_allocator_audit(&allocator));
        /* Mapping and COW source are separate whole-block owners. Neither
         * dropping the mapping nor dropping a source pin releases tail pages. */
        assert(!physical_page_release_order(&allocator, address, order));
        assert(physical_page_release_allocation(&allocator, address) == order);
        assert(physical_page_available(&allocator) == remaining);
        assert(!physical_page_allocation_order(&allocator, address, &actual) && actual == order);
        assert(!physical_page_reference_count(&allocator, address, &count) && count == 1);
        assert(!physical_page_release_order(&allocator, address, order));
        assert(physical_page_available(&allocator) == initial);
        assert(!physical_page_allocator_audit(&allocator));
    }
}

static void test_intermediate_slots(void)
{
    setup();
    const unsigned sizes[] = {513, 768, 769, 1025, 1792, 1793};
    const unsigned strides[] = {768, 768, 1024, 1792, 1792, 2048};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        uint64_t before = physical_page_available(&allocator);
        unsigned n = (BOAROS_PAGE_SIZE - sizeof(struct test_slab_header)) / strides[i];
        void *slots[24];
        assert(n && n < 24);
        for (unsigned j = 0; j <= n; ++j) {
            assert(!kernel_heap_allocate(&heap, sizes[i], &slots[j]));
            assert(!((uintptr_t)slots[j] & (KERNEL_HEAP_ALIGNMENT - 1)));
            memset(slots[j], j + 1, sizes[i]);
            assert(physical_page_available(&allocator) == before - 1 - (j == n));
        }
        for (unsigned j = 0; j <= n; ++j) {
            assert(((unsigned char *)slots[j])[sizes[i]-1] == j+1);
            kernel_heap_release(&heap, slots[j]);
        }
        assert(physical_page_available(&allocator) == before);
    }
}

int main(void)
{
    struct rlimit limit = {0, 0};
    assert(setrlimit(RLIMIT_CORE, &limit) == 0);
    test_compound_recycler();
    test_compound_retirement();
    test_compound_references();
    test_no_sleep_allocation();
    test_batch_allocation();
    test_intermediate_slots();
    test_fault_reserve();
    test_legal_release_is_silent();
    test_retired_payload_is_not_owner();
    for (unsigned int i = 0; i < 34; i++) {
        int output[2];
        char diagnostic[2048];
        size_t length = 0U;
        ssize_t bytes;
        uint64_t page;
        void *object;

        setup();
        assert(physical_page_allocate_order(&allocator, 1U, &page) == 0);
        assert(kernel_heap_allocate(&heap, 32U, &object) == 0);
        assert(pipe(output) == 0);
        pid_t child = fork();
        int status;
        assert(child >= 0);
        if (child == 0) {
            close(output[0]);
            assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
            close(output[1]);
            invalid_release(i, page, object);
            _exit(0);
        }
        close(output[1]);
        while ((bytes = read(output[0], diagnostic + length,
                             sizeof(diagnostic) - 1U - length)) > 0) {
            length += (size_t)bytes;
            assert(length < sizeof(diagnostic) - 1U);
        }
        assert(bytes == 0);
        close(output[0]);
        diagnostic[length] = '\0';
        assert(waitpid(child, &status, 0) == child);
        if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGILL) {
            fprintf(stderr, "invalid release case %u returned instead of trapping (status=%d)\n", i, status);
            return 1;
        }
        check_release_diagnostic(i, diagnostic, page);
    }
    puts("allocator fatal-release tests passed");
    return 0;
}
