#include <arch/context.h>
#include <arch/aarch64/features.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/smp.h>
#include <kernel/boot_memory.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/physical_page.h>
#if defined(BOAROS_AARCH64_SCHED_TEST)
int aarch64_test_scheduler(struct physical_page_allocator *, uint32_t frequency);
#endif
#if defined(BOAROS_AARCH64_BLOCK_TEST)
int aarch64_test_block(struct physical_page_allocator *, const struct dtb_boot_info *, uint32_t frequency);
#endif
#include <platform/aarch64_virt.h>

extern unsigned char __kernel_image_start[], __kernel_end[];
#ifdef BOAROS_AARCH64_USER_TEST
int aarch64_test_user(struct physical_page_allocator *);
#endif

#if !defined(BOAROS_AARCH64_SCHEDULER)
static struct kernel_cpu boot_cpu;
#endif
static struct dtb_boot_info boot_info;
static struct boot_memory_layout boot_layout;
static struct physical_page_allocator page_allocator;
static uint64_t user_hwcap;

static void print_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    aarch64_virt_puts("0x");
    for (unsigned bits = 64; bits; bits -= 4)
        kernel_console_putc(digits[(value >> (bits - 4)) & 15]);
}

static _Noreturn void halt(void)
{
    for (;;) arch_cpu_wait();
}

static _Noreturn void boot_fail(const char *stage, unsigned status)
{
    aarch64_virt_puts("AArch64 boot failed at ");
    aarch64_virt_puts(stage);
    aarch64_virt_puts(" status=");
    print_hex(status);
    kernel_console_putc('\n');
    halt();
}

_Noreturn void aarch64_boot_exception(uint64_t syndrome, uint64_t pc, uint64_t address)
{
    aarch64_virt_console_init();
    aarch64_virt_puts("AArch64 boot exception: ESR=");
    print_hex(syndrome);
    aarch64_virt_puts(" ELR=");
    print_hex(pc);
    aarch64_virt_puts(" FAR=");
    print_hex(address);
    kernel_console_putc('\n');
    halt();
}

static void *boot_page_access(uint64_t address)
{
    return aarch64_direct_pointer(address);
}

void aarch64_enable_user_features(void)
{
    const uint64_t cache_access = (UINT64_C(1) << 14) | /* SCTLR_EL1.DZE */
                                  (UINT64_C(1) << 15) | /* SCTLR_EL1.UCT */
                                  (UINT64_C(1) << 26);  /* SCTLR_EL1.UCI */
    const uint64_t kernel_timer_access = (UINT64_C(1) << 0) | /* CNTKCTL_EL1.EL0PCTEN */
                                         (UINT64_C(1) << 8) | /* CNTKCTL_EL1.EL0VTEN */
                                         (UINT64_C(1) << 9);  /* CNTKCTL_EL1.EL0PTEN */
    uint64_t access;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(access));
    access |= UINT64_C(3) << 20;
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(access) : "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(access));
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(access | cache_access) : "memory");
    __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(access));
    /* Permit EL0 reads of the virtual counter, reserving timer programming to EL1. */
    access = (access & ~kernel_timer_access) | (UINT64_C(1) << 1); /* EL0VCTEN */
    __asm__ volatile("msr cntkctl_el1, %0\n\tisb" :: "r"(access) : "memory");

    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    unsigned aes = (isar0 >> 4) & 15;
    uint64_t caps = AARCH64_HWCAP_FP | AARCH64_HWCAP_ASIMD;
    if (aes >= 1) caps |= AARCH64_HWCAP_AES;
    if (aes >= 2) caps |= AARCH64_HWCAP_PMULL;
    if ((isar0 >> 8) & 15) caps |= AARCH64_HWCAP_SHA1;
    if ((isar0 >> 12) & 15) caps |= AARCH64_HWCAP_SHA2;
    if ((isar0 >> 16) & 15) caps |= AARCH64_HWCAP_CRC32;
    if (((isar0 >> 20) & 15) >= 2) caps |= AARCH64_HWCAP_ATOMICS;
    /* Every secondary contributes before any user image is built. */
#if BOAROS_MAX_CPUS > 1
    if (kernel_cpu_current()->logical_id) {
        __atomic_fetch_and(&user_hwcap, caps, __ATOMIC_RELAXED);
        return;
    }
#endif
    __atomic_store_n(&user_hwcap, caps, __ATOMIC_RELAXED);
}

uint64_t aarch64_user_hwcap(void)
{
    return __atomic_load_n(&user_hwcap, __ATOMIC_RELAXED);
}

_Noreturn void aarch64_kernel_main(uint64_t dtb_address, unsigned entry_el)
{
    aarch64_virt_console_init();
    aarch64_virt_puts("BoarOS: AArch64 QEMU virt, entry EL");
    kernel_console_putc((char)('0' + entry_el));
    kernel_console_putc('\n');

    uint64_t affinity, timer_frequency;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    affinity &= AARCH64_MPIDR_AFFINITY;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timer_frequency));
#if defined(BOAROS_AARCH64_SCHEDULER)
    kernel_cpu_boot_initialize(affinity);
#else
    kernel_cpu_initialize(&boot_cpu, affinity, 0);
    arch_current_cpu_set(&boot_cpu);
#endif
    if (!timer_frequency) boot_fail("counter frequency", 0);

    const void *dtb = aarch64_direct_pointer(dtb_address);
    enum dtb_status dtb_status = dtb_read_boot_info(dtb, &boot_info);
    if (dtb_status != DTB_STATUS_OK) boot_fail("device tree", dtb_status);
    if (!boot_info.gic.version) boot_fail("interrupt controller device tree", 0);
#if BOAROS_MAX_CPUS > 1
    if (aarch64_smp_discover(dtb)) boot_fail("CPU topology", 0);
#endif
    enum boot_memory_status memory_status = boot_memory_build(&boot_info,
        aarch64_direct_physical(__kernel_image_start), aarch64_direct_physical(__kernel_end),
        dtb_address, &boot_layout);
    if (memory_status != BOOT_MEMORY_STATUS_OK) boot_fail("memory reservations", memory_status);

    enum physical_page_status page_status = physical_page_allocator_init(&page_allocator, &boot_layout);
    if (page_status == PHYSICAL_PAGE_STATUS_OK)
        page_status = physical_page_allocator_bind_access(&page_allocator, boot_page_access);
    if (page_status == PHYSICAL_PAGE_STATUS_OK)
        page_status = physical_page_allocator_finalize(&page_allocator);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) boot_fail("physical page allocator", page_status);
    static const uintptr_t devices[] = {
        AARCH64_VIRT_UART_BASE, AARCH64_VIRT_RTC_BASE,
    };
    if (!aarch64_boot_mmu_enable(&page_allocator, &boot_info,
                                devices, sizeof(devices) / sizeof(devices[0])))
        boot_fail("kernel page tables", 0);
    enum arch_mmu_status stack_status = aarch64_kernel_stack_window_init(&page_allocator);
    if (stack_status != ARCH_MMU_STATUS_OK) boot_fail("kernel stack window", stack_status);

    if (!aarch64_virt_irq_init(&boot_info.gic)) boot_fail("interrupt controller", boot_info.gic.version);
    aarch64_virt_puts("AArch64 GICv");
    kernel_console_putc((char)('0' + boot_info.gic.version));
    kernel_console_putc('\n');
    if (!aarch64_virt_timer_check(timer_frequency)) boot_fail("virtual timer interrupt", 0);
    aarch64_enable_user_features();

    aarch64_virt_puts("AArch64 boot memory ready: MMU on, counter Hz=");
    print_hex(timer_frequency);
    aarch64_virt_puts(" free pages=");
    print_hex(physical_page_available(&page_allocator));
    kernel_console_putc('\n');
    aarch64_virt_puts("AArch64 virtual timer interrupt received\n");
#ifdef BOAROS_AARCH64_USER_TEST
    if (!aarch64_test_user(&page_allocator)) boot_fail("user execution", 0);
#endif
#ifdef BOAROS_AARCH64_SCHED_TEST
    int scheduler_status = aarch64_test_scheduler(&page_allocator, timer_frequency);
    if (scheduler_status) boot_fail("scheduler", scheduler_status);
    aarch64_virt_puts("AArch64 scheduled user tasks, timed wakeup and timer preemption passed\n");
#endif
#ifdef BOAROS_AARCH64_BLOCK_TEST
    int disk_status = aarch64_test_block(&page_allocator, &boot_info, timer_frequency);
    if (disk_status) boot_fail("VirtIO block and ext4", disk_status);
    aarch64_virt_puts("AArch64 VirtIO block IRQ, read/write, flush and ext4 init passed\n");
#endif
#ifdef BOAROS_AARCH64_ROOT
    int root_status = aarch64_virt_root_boot(&boot_info, &page_allocator, timer_frequency, entry_el);
    if (root_status) boot_fail("root boot setup", root_status);
#endif
    halt();
}
