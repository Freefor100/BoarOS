#ifndef BOAROS_KERNEL_DTB_H
#define BOAROS_KERNEL_DTB_H

#include <stdint.h>

#define DTB_RNG_SEED_SIZE 32U

#define DTB_MAX_RESERVED_RANGES 16U
#define DTB_MAX_MEMORY_RANGES 16U
#if defined(BOAROS_ARCH_AARCH64)
/* QEMU Arm virt advertises all 32 transports, including empty slots. */
#define DTB_MAX_VIRTIO_MMIO_RANGES 32U
#else
#define DTB_MAX_VIRTIO_MMIO_RANGES 16U
#endif
#define DTB_MAX_CPUS 8U
#define DTB_CPU_MMU_SVVPTC UINT32_C(1)
#define DTB_CPU_ISA_V UINT32_C(2)
#define DTB_CPU_ZICBOZ_64 UINT32_C(4)
#define DTB_CPU_ISA_FD UINT32_C(8)
#define DTB_CPU_ISA_C UINT32_C(16)
#define DTB_CPU_ZBA UINT32_C(32)
#define DTB_CPU_ZBB UINT32_C(64)
#define DTB_CPU_ZBS UINT32_C(128)

struct dtb_cpu_info {
    uint64_t hart_ids[DTB_MAX_CPUS];
    uint32_t hart_features[DTB_MAX_CPUS];
    uint32_t count;
    uint32_t features; /* Intersection over the enabled harts. */
};

enum dtb_status {
    DTB_STATUS_OK = 0,
    DTB_STATUS_INVALID,
    DTB_STATUS_NOT_FOUND,
    DTB_STATUS_UNSUPPORTED,
};

struct dtb_memory_range {
    uint64_t base;
    uint64_t size;
};

#if defined(BOAROS_ARCH_AARCH64)
/* QEMU virt can place a second redistributor region above low MMIO. */
#define DTB_ARM_GIC_MAX_REDISTRIBUTOR_REGIONS 2U
struct dtb_arm_gic {
    struct dtb_memory_range distributor, cpu_interface;
    struct dtb_memory_range redistributors[DTB_ARM_GIC_MAX_REDISTRIBUTOR_REGIONS];
    struct dtb_memory_range its;
    uint64_t redistributor_stride;
    uint32_t redistributor_count;
    uint32_t its_phandle;
    uint8_t version;
};
#endif

struct dtb_boot_info {
    struct dtb_memory_range memory;
    uint32_t memory_count;
    struct dtb_memory_range memories[DTB_MAX_MEMORY_RANGES];
    uint32_t dtb_size;
    uint32_t timebase_frequency;
    uint32_t reserved_count;
    uint32_t virtio_mmio_count;
    struct dtb_memory_range reserved[DTB_MAX_RESERVED_RANGES];
    struct dtb_memory_range virtio_mmio[DTB_MAX_VIRTIO_MMIO_RANGES];
    uint8_t rng_seed[DTB_RNG_SEED_SIZE];
    uint32_t rng_seed_size;
    uint8_t qemu_virt_pci;
    uint8_t nvme_multiqueue;
#if defined(BOAROS_ARCH_AARCH64)
    struct dtb_memory_range pci_ecam, pci_memory;
    uint32_t pci_msi_phandle;
    struct dtb_memory_range smmuv3;
    uint32_t smmuv3_phandle, pci_iommu_phandle;
    struct dtb_arm_gic gic;
#endif
};

struct dtb_uart_info {
    struct dtb_memory_range registers;
    uint32_t clock, source, shift, width;
};

struct dtb_irq_info {
    struct dtb_memory_range plic, aplic, imsic;
    uint64_t imsic_harts[DTB_MAX_CPUS];
    uint32_t imsic_count, imsic_ids;
    uint32_t context;
    uint32_t source_count;
    uint32_t route_count;
    struct { uint64_t base; uint32_t source; } routes[DTB_MAX_VIRTIO_MMIO_RANGES];
    struct dtb_uart_info uart;
};

enum dtb_status dtb_read_irq_info(const void *dtb, uint64_t boot_hart,
                                  struct dtb_irq_info *info);

enum dtb_status dtb_read_boot_info(const void *dtb,
                                   struct dtb_boot_info *info);
/* Parse RAM, reservations and boot metadata before platform device discovery. */
enum dtb_status dtb_read_memory_info(const void *dtb, struct dtb_boot_info *info);

/* 独立快照：boot hart 为逻辑0，其余可用hart排序；失败不发布。 */
enum dtb_status dtb_read_cpu_info(const void *dtb, uint64_t boot_hart,
                                struct dtb_cpu_info *info);
/* UP selects only the boot hart, without imposing a secondary capacity. */
enum dtb_status dtb_read_boot_cpu_features(const void *,uint64_t,uint32_t *);

#endif
