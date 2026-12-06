#include <kernel/dtb.h>
#include <kernel/nvme.h>
#include <platform/riscv_pci.h>
#include <string.h>

#include <stddef.h>
#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedU
#define FDT_HEADER_SIZE 40U
#define FDT_VERSION 17U

#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE 2U
#define FDT_PROP 3U
#define FDT_NOP 4U
#define FDT_END 9U

#define FDT_HEADER_MAGIC 0U
#define FDT_HEADER_TOTAL_SIZE 4U
#define FDT_HEADER_STRUCT_OFFSET 8U
#define FDT_HEADER_STRINGS_OFFSET 12U
#define FDT_HEADER_RESERVE_OFFSET 16U
#define FDT_HEADER_VERSION 20U
#define FDT_HEADER_LAST_COMPATIBLE_VERSION 24U
#define FDT_HEADER_STRINGS_SIZE 32U
#define FDT_HEADER_STRUCT_SIZE 36U

#define DTB_DISCOVERY_MAX_DEPTH 16U

static uint32_t read_be32(const unsigned char *bytes)
{
    return ((uint32_t)bytes[0] << 24) |
           ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) |
           (uint32_t)bytes[3];
}

static uint64_t read_be64(const unsigned char *bytes)
{
    return ((uint64_t)read_be32(bytes) << 32) |
           read_be32(bytes + 4U);
}

static int reserve_entry_is_terminator(const unsigned char *entry)
{
    return read_be32(entry) == 0U &&
           read_be32(entry + 4U) == 0U &&
           read_be32(entry + 8U) == 0U &&
           read_be32(entry + 12U) == 0U;
}

static int range_is_inside(uint32_t total_size,
                           uint32_t offset,
                           uint32_t size)
{
    return offset <= total_size && size <= total_size - offset;
}

static int align_to_u32(uint32_t value, uint32_t *aligned)
{
    if (value > UINT32_MAX - 3U) {
        return 0;
    }

    *aligned = (value + 3U) & ~3U;
    return 1;
}

static int bounded_string_length(const unsigned char *bytes,
                                 uint32_t available,
                                 uint32_t *length)
{
    uint32_t index;

    for (index = 0U; index < available; index++) {
        if (bytes[index] == '\0') {
            *length = index;
            return 1;
        }
    }

    return 0;
}

static int bytes_equal_string(const unsigned char *bytes,
                              uint32_t length,
                              const char *expected)
{
    uint32_t index;

    for (index = 0U; index < length; index++) {
        if (expected[index] == '\0' ||
            bytes[index] != (unsigned char)expected[index]) {
            return 0;
        }
    }

    return expected[length] == '\0';
}

static int property_value_is_one_string(const unsigned char *value,
                                        uint32_t length)
{
    uint32_t string_length;

    return bounded_string_length(value, length, &string_length) &&
           string_length + 1U == length;
}

static int classify_memory_node_name(const unsigned char *name,
                                     uint32_t length)
{
    static const char prefix[] = "memory";
    uint32_t index;

    if (length < sizeof(prefix) - 1U) {
        return 0;
    }

    for (index = 0U; index < sizeof(prefix) - 1U; index++) {
        if (name[index] != (unsigned char)prefix[index]) {
            return 0;
        }
    }

    if (length == sizeof(prefix) - 1U) {
        return 1;
    }
    if (name[sizeof(prefix) - 1U] != '@') {
        return 0;
    }

    return length > sizeof(prefix) ? 1 : -1;
}

static enum dtb_status property_name(const unsigned char *strings,
                                     uint32_t strings_size,
                                     uint32_t name_offset,
                                     const unsigned char **name,
                                     uint32_t *name_length)
{
    if (name_offset >= strings_size ||
        !bounded_string_length(strings + name_offset,
                               strings_size - name_offset,
                               name_length)) {
        return DTB_STATUS_INVALID;
    }

    *name = strings + name_offset;
    return DTB_STATUS_OK;
}

static uint64_t read_cells(const unsigned char *value, uint32_t cell_count)
{
    uint64_t result = 0U;
    uint32_t index;

    for (index = 0U; index < cell_count; index++) {
        result = (result << 32) + read_be32(value + index * 4U);
    }

    return result;
}

static enum dtb_status read_memory_reg(const unsigned char *value,
                                       uint32_t length,
                                       uint32_t address_cells,
                                       uint32_t size_cells,
                                       struct dtb_boot_info *info,
                                       int *found)
{
    uint32_t tuple_cells = address_cells + size_cells;
    uint32_t tuple_size = tuple_cells * 4U;
    uint32_t offset;

    if (tuple_size == 0U || length == 0U || length % tuple_size != 0U) {
        return DTB_STATUS_INVALID;
    }

    for (offset = 0U; offset < length; offset += tuple_size) {
        uint64_t size = read_cells(value + offset + address_cells * 4U,
                                   size_cells);

        if (size != 0U) {
            uint64_t base = read_cells(value + offset, address_cells);
            if (base > UINT64_MAX - size) return DTB_STATUS_INVALID;
            if (info->memory_count == DTB_MAX_MEMORY_RANGES)
                return DTB_STATUS_UNSUPPORTED;
            struct dtb_memory_range range = {base, size};
            info->memories[info->memory_count++] = range;
            if (!*found) {
                info->memory = range;
                *found = 1;
            }
        }
    }

    return DTB_STATUS_OK;
}

static enum dtb_status append_reserved_reg(
    const unsigned char *value,
    uint32_t length,
    uint32_t address_cells,
    uint32_t size_cells,
    struct dtb_boot_info *info)
{
    uint32_t tuple_cells = address_cells + size_cells;
    uint32_t tuple_size = tuple_cells * 4U;
    uint32_t offset;

    if (tuple_size == 0U || length == 0U || length % tuple_size != 0U) {
        return DTB_STATUS_INVALID;
    }

    for (offset = 0U; offset < length; offset += tuple_size) {
        uint64_t size = read_cells(value + offset + address_cells * 4U,
                                   size_cells);

        if (size == 0U) {
            continue;
        }
        if (info->reserved_count == DTB_MAX_RESERVED_RANGES) {
            return DTB_STATUS_UNSUPPORTED;
        }

        info->reserved[info->reserved_count].base =
            read_cells(value + offset, address_cells);
        info->reserved[info->reserved_count].size = size;
        info->reserved_count++;
    }

    return DTB_STATUS_OK;
}

struct dtb_discovery_node {
    const unsigned char *ranges;
    const unsigned char *reg;
    uint32_t ranges_length;
    uint32_t reg_length;
    uint32_t child_address_cells;
    uint32_t child_size_cells;
    uint8_t parent_enabled;
    uint8_t enabled;
    uint8_t children_started;
    uint8_t address_cells_seen;
    uint8_t size_cells_seen;
    uint8_t ranges_seen;
    uint8_t reg_seen;
    uint8_t compatible_seen;
    uint8_t compatible_virtio_mmio;
    uint8_t compatible_pci_ecam;
    uint8_t status_seen;
#if defined(BOAROS_ARCH_AARCH64)
    const unsigned char *redistributor_stride;
    const unsigned char *redistributor_count;
    const unsigned char *msi_map, *iommu_map;
    uint32_t msi_map_length, msi_map_mask, phandle;
    uint32_t iommu_map_length, iommu_map_mask, iommu_cells;
    uint8_t irq_controller;
    uint8_t gic_version;
    uint8_t its, msi_controller;
    uint8_t smmuv3, dma_coherent;
#endif
};

static int string_list_contains(const unsigned char *value,
                                uint32_t length,
                                const char *expected,
                                int *contains)
{
    uint32_t position = 0U;
    int result = 0;

    if (length == 0U) {
        return 0;
    }
    while (position < length) {
        uint32_t string_length;

        if (!bounded_string_length(value + position,
                                   length - position,
                                   &string_length) ||
            string_length == 0U) {
            return 0;
        }
        if (bytes_equal_string(value + position,
                               string_length,
                               expected)) {
            result = 1;
        }
        position += string_length + 1U;
    }

    *contains = result;
    return 1;
}

static int status_is_available(const unsigned char *value,
                               uint32_t length,
                               int *available)
{
    uint32_t string_length;

    if (!property_value_is_one_string(value, length) || length <= 1U) {
        return 0;
    }
    string_length = length - 1U;
    *available = bytes_equal_string(value, string_length, "okay") ||
                 bytes_equal_string(value, string_length, "ok");
    return 1;
}

static enum dtb_status translate_bus_address(
    const struct dtb_discovery_node *bus,
    uint32_t parent_address_cells,
    uint64_t address,
    uint64_t size,
    uint64_t *translated)
{
    uint32_t tuple_cells;
    uint32_t tuple_size;
    uint32_t position;

    if (!bus->ranges_seen) {
        return DTB_STATUS_UNSUPPORTED;
    }
    if (bus->ranges_length == 0U) {
        *translated = address;
        return DTB_STATUS_OK;
    }
    if (bus->child_address_cells == 0U ||
        bus->child_address_cells > 2U ||
        parent_address_cells == 0U || parent_address_cells > 2U ||
        bus->child_size_cells > 2U) {
        return DTB_STATUS_UNSUPPORTED;
    }

    tuple_cells = bus->child_address_cells + parent_address_cells +
                  bus->child_size_cells;
    if (tuple_cells == 0U || tuple_cells > UINT32_MAX / 4U) {
        return DTB_STATUS_INVALID;
    }
    tuple_size = tuple_cells * 4U;
    if (bus->ranges_length % tuple_size != 0U) {
        return DTB_STATUS_INVALID;
    }

    for (position = 0U; position < bus->ranges_length;
         position += tuple_size) {
        const unsigned char *tuple = bus->ranges + position;
        uint64_t child_base = read_cells(tuple,
                                         bus->child_address_cells);
        uint64_t parent_base = read_cells(
            tuple + bus->child_address_cells * 4U,
            parent_address_cells);
        uint64_t range_size = bus->child_size_cells == 0U ?
                                  UINT64_MAX :
                                  read_cells(tuple +
                                                 (bus->child_address_cells +
                                                  parent_address_cells) * 4U,
                                             bus->child_size_cells);
        uint64_t offset;

        if (address < child_base) {
            continue;
        }
        offset = address - child_base;
        if (offset >= range_size || size > range_size - offset) {
            continue;
        }
        if (offset > UINT64_MAX - parent_base) {
            return DTB_STATUS_INVALID;
        }
        *translated = parent_base + offset;
        return DTB_STATUS_OK;
    }

    return DTB_STATUS_UNSUPPORTED;
}

static enum dtb_status insert_virtio_mmio(
    struct dtb_boot_info *info,
    uint64_t base,
    uint64_t size)
{
    uint32_t position;

    if (size == 0U || size > UINT64_MAX - base) {
        return DTB_STATUS_INVALID;
    }
    if (info->virtio_mmio_count == DTB_MAX_VIRTIO_MMIO_RANGES) {
        return DTB_STATUS_UNSUPPORTED;
    }

    position = info->virtio_mmio_count;
    while (position > 0U && info->virtio_mmio[position - 1U].base > base) {
        info->virtio_mmio[position] = info->virtio_mmio[position - 1U];
        position--;
    }
    info->virtio_mmio[position].base = base;
    info->virtio_mmio[position].size = size;
    info->virtio_mmio_count++;

    if ((position > 0U &&
         info->virtio_mmio[position - 1U].size >
             base - info->virtio_mmio[position - 1U].base) ||
        (position + 1U < info->virtio_mmio_count &&
         size > info->virtio_mmio[position + 1U].base - base)) {
        return DTB_STATUS_INVALID;
    }

    return DTB_STATUS_OK;
}

#if defined(BOAROS_ARCH_AARCH64)
static enum dtb_status discover_arm_gic(const struct dtb_discovery_node *node,
    unsigned address_cells, unsigned size_cells, struct dtb_arm_gic *gic)
{
    const unsigned tuple_bytes = (address_cells + size_cells) * 4U;
    if (!node->irq_controller || gic->version || node->reg_length % tuple_bytes)
        return DTB_STATUS_INVALID;

    uint32_t regions = 0;
    uint64_t stride = 0;
    if (node->gic_version == 3) {
        regions = node->redistributor_count ? read_be32(node->redistributor_count) : 1;
        if (!regions) return DTB_STATUS_INVALID;
        if (regions > DTB_ARM_GIC_MAX_REDISTRIBUTOR_REGIONS) return DTB_STATUS_UNSUPPORTED;
        if (node->redistributor_stride) {
            stride = read_cells(node->redistributor_stride, 2);
            if (stride < 0x20000 || (stride & 0xffffU)) return DTB_STATUS_INVALID;
        }
    }

    const unsigned required = regions ? 1U + regions : 2U;
    if (node->reg_length / tuple_bytes < required) return DTB_STATUS_INVALID;
    for (unsigned i = 0; i < required; ++i) {
        const unsigned char *tuple = node->reg + i * tuple_bytes;
        uint64_t base = read_cells(tuple, address_cells);
        uint64_t size = read_cells(tuple + address_cells * 4U, size_cells);
        uint64_t minimum = regions ? (i ? 0x20000U : 0x10000U) : 0x1000U;
        uint64_t alignment = regions ? 0x10000U : 0x1000U;
        if (size < minimum || ((base | size) & (alignment - 1)) || size > UINT64_MAX - base)
            return DTB_STATUS_INVALID;
        struct dtb_memory_range range = {base, size};
        if (!i) gic->distributor = range;
        else if (regions) gic->redistributors[i - 1] = range;
        else gic->cpu_interface = range;
    }
    gic->redistributor_count = regions;
    gic->redistributor_stride = stride;
    gic->version = node->gic_version;
    return DTB_STATUS_OK;
}

static enum dtb_status discover_arm_pci(const struct dtb_discovery_node *node,
    uint32_t parent_cells, uint64_t ecam, uint64_t size, struct dtb_boot_info *info)
{
    const uint64_t bus_bytes = UINT64_C(1) << 20;
    const unsigned tuple_bytes = 7 * 4;
    const uint64_t low_limit = UINT64_C(1) << 32;
    if (info->pci_ecam.size || !ecam || (ecam | size) % bus_bytes || size > 256 * bus_bytes ||
        !node->ranges_seen || node->child_address_cells != 3 || parent_cells != 2 ||
        node->child_size_cells != 2 || node->ranges_length % tuple_bytes)
        return DTB_STATUS_UNSUPPORTED;

    /* QEMU virt exposes memory BARs through an identity-mapped 32-bit aperture. */
    for (uint32_t offset = 0; offset < node->ranges_length; offset += tuple_bytes) {
        const unsigned char *range = node->ranges + offset;
        if ((read_be32(range) & 0x03000000U) != 0x02000000U) continue;
        uint64_t child = read_cells(range + 4, 2);
        uint64_t parent = read_cells(range + 12, 2);
        uint64_t length = read_cells(range + 20, 2);
        if (!child || child != parent || child >= low_limit || !length || length > low_limit - child)
            return DTB_STATUS_UNSUPPORTED;
        info->pci_ecam = (struct dtb_memory_range){ecam, size};
        info->pci_memory = (struct dtb_memory_range){parent, length};
        /* virt maps the PCI requester ID unchanged to the MSI controller. */
        if (node->msi_map_length == 16 && node->msi_map_mask == UINT32_MAX &&
            !read_be32(node->msi_map) && !read_be32(node->msi_map + 8) &&
            read_be32(node->msi_map + 12) == 0x10000U)
            info->pci_msi_phandle = read_be32(node->msi_map + 4);
        if (node->iommu_map) {
            /* virt preserves the root bus requester ID as the stream ID. */
            if (node->iommu_map_length != 16 || (node->iommu_map_mask & 0xff) != 0xff ||
                read_be32(node->iommu_map) || read_be32(node->iommu_map + 8) ||
                read_be32(node->iommu_map + 12) < 256)
                return DTB_STATUS_UNSUPPORTED;
            info->pci_iommu_phandle = read_be32(node->iommu_map + 4);
            if (!info->pci_iommu_phandle) return DTB_STATUS_INVALID;
        }
        return DTB_STATUS_OK;
    }
    return DTB_STATUS_UNSUPPORTED;
}
#endif

static enum dtb_status finish_discovery_node(
    struct dtb_discovery_node *nodes,
    uint32_t depth,
    struct dtb_boot_info *info)
{
    struct dtb_discovery_node *node = &nodes[depth - 1U];
    const struct dtb_discovery_node *parent;
    uint32_t address_cells;
    uint32_t size_cells;
    uint32_t tuple_cells;
    uint32_t tuple_size;
    uint64_t address;
    uint64_t size;
    uint32_t bus_index;

    int recognized = node->compatible_virtio_mmio || node->compatible_pci_ecam;
#if defined(BOAROS_ARCH_AARCH64)
    recognized |= node->gic_version != 0 || node->its || node->smmuv3;
#endif
    if (!node->enabled || !recognized) {
        return DTB_STATUS_OK;
    }
    if (depth < 2U || !node->reg_seen || node->reg == 0) {
        return DTB_STATUS_INVALID;
    }

    parent = &nodes[depth - 2U];
    address_cells = parent->child_address_cells;
    size_cells = parent->child_size_cells;
    if (address_cells == 0U || address_cells > 2U ||
        size_cells == 0U || size_cells > 2U) {
        return DTB_STATUS_UNSUPPORTED;
    }
#if defined(BOAROS_ARCH_AARCH64)
    if (node->gic_version) {
        if (depth != 2U) return DTB_STATUS_UNSUPPORTED;
        return discover_arm_gic(node, address_cells, size_cells, &info->gic);
    }
#endif
    tuple_cells = address_cells + size_cells;
    tuple_size = tuple_cells * 4U;
    if (node->reg_length != tuple_size) {
        return DTB_STATUS_INVALID;
    }

    address = read_cells(node->reg, address_cells);
    size = read_cells(node->reg + address_cells * 4U, size_cells);
    if (size == 0U || size > UINT64_MAX - address) {
        return DTB_STATUS_INVALID;
    }

    bus_index = depth - 2U;
    while (bus_index > 0U) {
        enum dtb_status status = translate_bus_address(
            &nodes[bus_index],
            nodes[bus_index - 1U].child_address_cells,
            address,
            size,
            &address);

        if (status != DTB_STATUS_OK) {
            return status;
        }
        bus_index--;
    }

    if (node->compatible_virtio_mmio)
        return insert_virtio_mmio(info, address, size);
#if defined(BOAROS_ARCH_AARCH64)
    if (node->smmuv3) {
        if (depth != 2 || !node->dma_coherent || node->iommu_cells != 1 ||
            !node->phandle || info->smmuv3.size || size < 0x20000 ||
            ((address | size) & 0xfff))
            return DTB_STATUS_UNSUPPORTED;
        info->smmuv3 = (struct dtb_memory_range){address, size};
        info->smmuv3_phandle = node->phandle;
        return DTB_STATUS_OK;
    }
    if (node->its) {
        if (depth == 3 && parent->gic_version == 3 && node->msi_controller &&
            node->phandle && !info->gic.its.size && size >= 0x20000 && !((address | size) & 0xffffU)) {
            info->gic.its = (struct dtb_memory_range){address, size};
            info->gic.its_phandle = node->phandle;
        }
        return DTB_STATUS_OK;
    }
    if (depth == 2U) return discover_arm_pci(node, address_cells, address, size, info);
#else
    /* These apertures and legacy interrupt swizzles are QEMU virt board
     * wiring. Other ECAM hosts require their individual device-tree setup. */
    if (address == RISCV_VIRT_PCI_ECAM_BASE && size == RISCV_VIRT_PCI_ECAM_SIZE)
        info->qemu_virt_pci = 1;
#endif
    return DTB_STATUS_OK;
}

static enum dtb_status discover_virtio_mmio(
    const unsigned char *structure,
    uint32_t structure_size,
    const unsigned char *strings,
    uint32_t strings_size,
    struct dtb_boot_info *info)
{
    struct dtb_discovery_node nodes[DTB_DISCOVERY_MAX_DEPTH];
    uint32_t position = 0U;
    uint32_t depth = 0U;
    int saw_root = 0;

    info->virtio_mmio_count = 0U;

    while (position < structure_size) {
        uint32_t token;

        if (structure_size - position < 4U) {
            return DTB_STATUS_INVALID;
        }
        token = read_be32(structure + position);
        position += 4U;

        if (token == FDT_BEGIN_NODE) {
            const unsigned char *name = structure + position;
            uint32_t name_length;
            uint32_t next_position;
            struct dtb_discovery_node node;

            if (!bounded_string_length(name,
                                       structure_size - position,
                                       &name_length) ||
                !align_to_u32(position + name_length + 1U,
                              &next_position) ||
                next_position > structure_size) {
                return DTB_STATUS_INVALID;
            }
            if (depth == DTB_DISCOVERY_MAX_DEPTH) {
                return DTB_STATUS_UNSUPPORTED;
            }
            if (depth == 0U) {
                if (saw_root || name_length != 0U) {
                    return DTB_STATUS_INVALID;
                }
                saw_root = 1;
            } else {
                nodes[depth - 1U].children_started = 1U;
            }

            node.ranges = 0;
            node.reg = 0;
            node.ranges_length = 0U;
            node.reg_length = 0U;
            node.child_address_cells = 2U;
            node.child_size_cells = 1U;
            node.parent_enabled = depth == 0U ?
                                      1U : nodes[depth - 1U].enabled;
            node.enabled = node.parent_enabled;
            node.children_started = 0U;
            node.address_cells_seen = 0U;
            node.size_cells_seen = 0U;
            node.ranges_seen = 0U;
            node.reg_seen = 0U;
            node.compatible_seen = 0U;
            node.compatible_virtio_mmio = 0U;
            node.compatible_pci_ecam = 0U;
            node.status_seen = 0U;
#if defined(BOAROS_ARCH_AARCH64)
            node.redistributor_stride = NULL;
            node.redistributor_count = NULL;
            node.msi_map = NULL;
            node.msi_map_length = 0;
            node.msi_map_mask = UINT32_MAX;
            node.iommu_map = NULL;
            node.iommu_map_length = 0;
            node.iommu_map_mask = UINT32_MAX;
            node.iommu_cells = 0;
            node.phandle = 0;
            node.irq_controller = 0;
            node.gic_version = 0;
            node.its = 0;
            node.msi_controller = 0;
            node.smmuv3 = 0;
            node.dma_coherent = 0;
#endif
            nodes[depth] = node;
            depth++;
            position = next_position;
        } else if (token == FDT_END_NODE) {
            enum dtb_status status;

            if (depth == 0U) {
                return DTB_STATUS_INVALID;
            }
            status = finish_discovery_node(nodes, depth, info);
            if (status != DTB_STATUS_OK) {
                return status;
            }
            depth--;
        } else if (token == FDT_PROP) {
            const unsigned char *name;
            const unsigned char *value;
            struct dtb_discovery_node *node;
            uint32_t length;
            uint32_t name_offset;
            uint32_t name_length;
            uint32_t padded_length;
            enum dtb_status status;

            if (depth == 0U || structure_size - position < 8U) {
                return DTB_STATUS_INVALID;
            }
            node = &nodes[depth - 1U];
            if (node->children_started) {
                return DTB_STATUS_INVALID;
            }

            length = read_be32(structure + position);
            name_offset = read_be32(structure + position + 4U);
            position += 8U;
            if (!align_to_u32(length, &padded_length) ||
                padded_length > structure_size - position) {
                return DTB_STATUS_INVALID;
            }
            value = structure + position;
            position += padded_length;
            status = property_name(strings,
                                   strings_size,
                                   name_offset,
                                   &name,
                                   &name_length);
            if (status != DTB_STATUS_OK) {
                return status;
            }

            if (bytes_equal_string(name, name_length, "#address-cells")) {
                if (node->address_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                node->address_cells_seen = 1U;
                node->child_address_cells = read_be32(value);
            } else if (bytes_equal_string(name,
                                          name_length,
                                          "#size-cells")) {
                if (node->size_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                node->size_cells_seen = 1U;
                node->child_size_cells = read_be32(value);
            } else if (bytes_equal_string(name, name_length, "ranges")) {
                if (node->ranges_seen) {
                    return DTB_STATUS_INVALID;
                }
                node->ranges_seen = 1U;
                node->ranges = value;
                node->ranges_length = length;
            } else if (bytes_equal_string(name, name_length, "reg")) {
                if (node->reg_seen) {
                    return DTB_STATUS_INVALID;
                }
                node->reg_seen = 1U;
                node->reg = value;
                node->reg_length = length;
            } else if (bytes_equal_string(name,
                                          name_length,
                                          "compatible")) {
                int compatible;

                if (node->compatible_seen ||
                    !string_list_contains(value,
                                          length,
                                          "virtio,mmio",
                                          &compatible)) {
                    return DTB_STATUS_INVALID;
                }
                node->compatible_seen = 1U;
                node->compatible_virtio_mmio = (uint8_t)compatible;
                if (!string_list_contains(value, length, "pci-host-ecam-generic", &compatible))
                    return DTB_STATUS_INVALID;
                node->compatible_pci_ecam = (uint8_t)compatible;
#if defined(BOAROS_ARCH_AARCH64)
                if (!string_list_contains(value, length, "arm,cortex-a15-gic", &compatible))
                    return DTB_STATUS_INVALID;
                if (compatible) node->gic_version = 2;
                if (!string_list_contains(value, length, "arm,gic-v3", &compatible))
                    return DTB_STATUS_INVALID;
                if (compatible) node->gic_version = 3;
                if (!string_list_contains(value, length, "arm,gic-v3-its", &compatible))
                    return DTB_STATUS_INVALID;
                node->its = (uint8_t)compatible;
                if (!string_list_contains(value, length, "arm,smmu-v3", &compatible))
                    return DTB_STATUS_INVALID;
                node->smmuv3 = (uint8_t)compatible;
            } else if (bytes_equal_string(name, name_length, "phandle")) {
                if (node->phandle || length != 4) return DTB_STATUS_INVALID;
                node->phandle = read_be32(value);
            } else if (bytes_equal_string(name, name_length, "msi-controller")) {
                if (node->msi_controller || length) return DTB_STATUS_INVALID;
                node->msi_controller = 1;
            } else if (bytes_equal_string(name, name_length, "msi-map")) {
                if (node->msi_map) return DTB_STATUS_INVALID;
                node->msi_map = value;
                node->msi_map_length = length;
            } else if (bytes_equal_string(name, name_length, "msi-map-mask")) {
                if (length != 4) return DTB_STATUS_INVALID;
                node->msi_map_mask = read_be32(value);
            } else if (bytes_equal_string(name, name_length, "iommu-map")) {
                if (node->iommu_map) return DTB_STATUS_INVALID;
                node->iommu_map = value;
                node->iommu_map_length = length;
            } else if (bytes_equal_string(name, name_length, "iommu-map-mask")) {
                if (length != 4) return DTB_STATUS_INVALID;
                node->iommu_map_mask = read_be32(value);
            } else if (bytes_equal_string(name, name_length, "#iommu-cells")) {
                if (length != 4) return DTB_STATUS_INVALID;
                node->iommu_cells = read_be32(value);
            } else if (bytes_equal_string(name, name_length, "dma-coherent")) {
                if (length) return DTB_STATUS_INVALID;
                node->dma_coherent = 1;
            } else if (bytes_equal_string(name, name_length, "interrupt-controller")) {
                if (node->irq_controller || length) return DTB_STATUS_INVALID;
                node->irq_controller = 1;
            } else if (bytes_equal_string(name, name_length, "#redistributor-regions")) {
                if (node->redistributor_count || length != 4) return DTB_STATUS_INVALID;
                node->redistributor_count = value;
            } else if (bytes_equal_string(name, name_length, "redistributor-stride")) {
                if (node->redistributor_stride || length != 8) return DTB_STATUS_INVALID;
                node->redistributor_stride = value;
#endif
            } else if (bytes_equal_string(name, name_length, "status")) {
                int available;

                if (node->status_seen ||
                    !status_is_available(value, length, &available)) {
                    return DTB_STATUS_INVALID;
                }
                node->status_seen = 1U;
                node->enabled = (uint8_t)(node->parent_enabled && available);
            }
        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            if (!saw_root || depth != 0U || position != structure_size) {
                return DTB_STATUS_INVALID;
            }
            return DTB_STATUS_OK;
        } else {
            return DTB_STATUS_INVALID;
        }
    }

    return DTB_STATUS_INVALID;
}

static enum dtb_status read_boot_info(const void *dtb, struct dtb_boot_info *info,
                                      int discover_devices)
{
    const unsigned char *blob = dtb;
    const unsigned char *structure;
    const unsigned char *strings;
    const unsigned char *memory_reg = NULL;
    const unsigned char *reserved_reg = NULL;
    uint32_t memory_reg_length = 0U;
    uint32_t reserved_reg_length = 0U;
    uint32_t total_size;
    uint32_t structure_offset;
    uint32_t structure_size;
    uint32_t strings_offset;
    uint32_t strings_size;
    uint32_t reserve_offset;
    uint32_t reserve_position;
    uint32_t version;
    uint32_t last_compatible_version;
    uint32_t position = 0U;
    uint32_t depth = 0U;
    uint32_t property_depth = 0U;
    uint32_t address_cells = 2U;
    uint32_t size_cells = 1U;
    uint32_t reserved_address_cells = 0U;
    uint32_t reserved_size_cells = 0U;
    struct dtb_boot_info result = {0};
    int saw_root = 0;
    int address_cells_seen = 0;
    int size_cells_seen = 0;
    int memory_name = 0;
    int memory_type = 0;
    int memory_type_seen = 0;
    int found = 0;
    int memory_reg_seen = 0;
    int reserved_node = 0;
    int reserved_node_seen = 0;
    int reserved_address_cells_seen = 0;
    int reserved_size_cells_seen = 0;
    int reserved_ranges_seen = 0;
    int reserved_child = 0;
    int reserved_reg_seen = 0;
    int reserved_size_seen = 0;
    int cpus_node = 0;
    int chosen_node = 0;
    int rng_seed_seen = 0;
    int timebase_frequency_seen = 0;

    if (blob == NULL || info == NULL) {
        return DTB_STATUS_INVALID;
    }

    if (read_be32(blob + FDT_HEADER_MAGIC) != FDT_MAGIC) {
        return DTB_STATUS_INVALID;
    }

    total_size = read_be32(blob + FDT_HEADER_TOTAL_SIZE);
    if (total_size < FDT_HEADER_SIZE) {
        return DTB_STATUS_INVALID;
    }

    structure_offset = read_be32(blob + FDT_HEADER_STRUCT_OFFSET);
    strings_offset = read_be32(blob + FDT_HEADER_STRINGS_OFFSET);
    reserve_offset = read_be32(blob + FDT_HEADER_RESERVE_OFFSET);
    version = read_be32(blob + FDT_HEADER_VERSION);
    last_compatible_version =
        read_be32(blob + FDT_HEADER_LAST_COMPATIBLE_VERSION);
    strings_size = read_be32(blob + FDT_HEADER_STRINGS_SIZE);
    structure_size = read_be32(blob + FDT_HEADER_STRUCT_SIZE);

    if (version < FDT_VERSION || last_compatible_version > FDT_VERSION) {
        return DTB_STATUS_UNSUPPORTED;
    }

    if (reserve_offset < FDT_HEADER_SIZE ||
        structure_offset < FDT_HEADER_SIZE ||
        strings_offset < FDT_HEADER_SIZE ||
        reserve_offset > structure_offset ||
        structure_offset > strings_offset ||
        (structure_offset & 3U) != 0U ||
        (structure_size & 3U) != 0U ||
        (reserve_offset & 7U) != 0U ||
        structure_size > strings_offset - structure_offset ||
        !range_is_inside(total_size, strings_offset, strings_size)) {
        return DTB_STATUS_INVALID;
    }

    result.dtb_size = total_size;
    result.rng_seed_size = 0U;
    reserve_position = reserve_offset;
    for (;;) {
        if (reserve_position > structure_offset ||
            structure_offset - reserve_position < 16U) {
            return DTB_STATUS_INVALID;
        }

        if (reserve_entry_is_terminator(blob + reserve_position)) {
            break;
        }

        if (read_be64(blob + reserve_position + 8U) != 0U) {
            if (result.reserved_count == DTB_MAX_RESERVED_RANGES) {
                return DTB_STATUS_UNSUPPORTED;
            }
            result.reserved[result.reserved_count].base =
                read_be64(blob + reserve_position);
            result.reserved[result.reserved_count].size =
                read_be64(blob + reserve_position + 8U);
            result.reserved_count++;
        }
        reserve_position += 16U;
    }

    structure = blob + structure_offset;
    strings = blob + strings_offset;

    while (position < structure_size) {
        uint32_t token;

        if (structure_size - position < 4U) {
            return DTB_STATUS_INVALID;
        }

        token = read_be32(structure + position);
        position += 4U;

        if (token == FDT_BEGIN_NODE) {
            const unsigned char *name = structure + position;
            uint32_t name_length;
            uint32_t next_position;

            if (!bounded_string_length(name,
                                       structure_size - position,
                                       &name_length) ||
                !align_to_u32(position + name_length + 1U,
                              &next_position) ||
                next_position > structure_size) {
                return DTB_STATUS_INVALID;
            }

            if (depth == 0U) {
                if (saw_root || name_length != 0U) {
                    return DTB_STATUS_INVALID;
                }
                saw_root = 1;
            }

            depth++;
            property_depth = depth;
            position = next_position;

            if (depth == 2U) {
                cpus_node = bytes_equal_string(name, name_length, "cpus");
                chosen_node = bytes_equal_string(name, name_length, "chosen");
                memory_name = classify_memory_node_name(name, name_length);
                if (memory_name < 0) {
                    return DTB_STATUS_INVALID;
                }
                memory_type = 0;
                memory_type_seen = 0;
                memory_reg = NULL;
                memory_reg_length = 0U;
                memory_reg_seen = 0;

                reserved_node = bytes_equal_string(name,
                                                   name_length,
                                                   "reserved-memory");
                if (reserved_node) {
                    if (reserved_node_seen) {
                        return DTB_STATUS_INVALID;
                    }
                    reserved_node_seen = 1;
                    reserved_address_cells_seen = 0;
                    reserved_size_cells_seen = 0;
                    reserved_ranges_seen = 0;
                }
            } else if (depth == 3U && reserved_node) {
                if (!reserved_address_cells_seen ||
                    !reserved_size_cells_seen || !reserved_ranges_seen) {
                    return DTB_STATUS_INVALID;
                }
                reserved_child = 1;
                reserved_reg = NULL;
                reserved_reg_length = 0U;
                reserved_reg_seen = 0;
                reserved_size_seen = 0;
            }
        } else if (token == FDT_END_NODE) {
            enum dtb_status status;

            if (depth == 0U) {
                return DTB_STATUS_INVALID;
            }

            if (depth == 2U && memory_name) {
                if (!memory_type_seen || !memory_type ||
                    !memory_reg_seen || memory_reg == NULL) {
                    return DTB_STATUS_INVALID;
                }
                status = read_memory_reg(memory_reg,
                                         memory_reg_length,
                                         address_cells,
                                         size_cells,
                                         &result,
                                         &found);
                if (status != DTB_STATUS_OK) {
                    return status;
                }
            }

            if (depth == 3U && reserved_child) {
                if (reserved_reg_seen && reserved_size_seen) {
                    return DTB_STATUS_INVALID;
                }
                if (!reserved_reg_seen) {
                    return reserved_size_seen ? DTB_STATUS_UNSUPPORTED
                                              : DTB_STATUS_INVALID;
                }
                status = append_reserved_reg(reserved_reg,
                                             reserved_reg_length,
                                             reserved_address_cells,
                                             reserved_size_cells,
                                             &result);
                if (status != DTB_STATUS_OK) {
                    return status;
                }
                reserved_child = 0;
            } else if (depth == 2U && reserved_node) {
                if (!reserved_address_cells_seen ||
                    !reserved_size_cells_seen || !reserved_ranges_seen ||
                    reserved_address_cells != address_cells ||
                    reserved_size_cells != size_cells) {
                    return DTB_STATUS_INVALID;
                }
                reserved_node = 0;
            }

            if (depth == 2U) {
                cpus_node = 0;
                chosen_node = 0;
            }

            if (property_depth == depth) {
                property_depth = 0U;
            }
            depth--;
        } else if (token == FDT_PROP) {
            const unsigned char *name;
            const unsigned char *value;
            uint32_t length;
            uint32_t name_offset;
            uint32_t name_length;
            uint32_t padded_length;
            enum dtb_status status;

            if (depth == 0U || property_depth != depth ||
                structure_size - position < 8U) {
                return DTB_STATUS_INVALID;
            }

            length = read_be32(structure + position);
            name_offset = read_be32(structure + position + 4U);
            position += 8U;

            if (!align_to_u32(length, &padded_length) ||
                padded_length > structure_size - position) {
                return DTB_STATUS_INVALID;
            }

            value = structure + position;
            position += padded_length;
            status = property_name(strings,
                                   strings_size,
                                   name_offset,
                                   &name,
                                   &name_length);
            if (status != DTB_STATUS_OK) {
                return status;
            }

            if (((depth == 2U && (memory_name || reserved_node)) ||
                 (depth == 3U && reserved_child)) &&
                bytes_equal_string(name, name_length, "status")) {
                return DTB_STATUS_UNSUPPORTED;
            } else if (depth == 2U && cpus_node &&
                       bytes_equal_string(name,
                                          name_length,
                                          "timebase-frequency")) {
                if (timebase_frequency_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                result.timebase_frequency = read_be32(value);
                if (result.timebase_frequency == 0U) {
                    return DTB_STATUS_INVALID;
                }
                timebase_frequency_seen = 1;
            } else if (depth == 2U && chosen_node &&
                       bytes_equal_string(name, name_length, "bootargs")) {
                result.nvme_multiqueue = kernel_nvme_parse_multiqueue((const char *)value, length);
            } else if (depth == 2U && chosen_node &&
                       bytes_equal_string(name, name_length, "rng-seed")) {
                uint32_t copy_size;

                if (rng_seed_seen || length < DTB_RNG_SEED_SIZE) {
                    return length < DTB_RNG_SEED_SIZE
                               ? DTB_STATUS_UNSUPPORTED
                               : DTB_STATUS_INVALID;
                }
                copy_size = DTB_RNG_SEED_SIZE;
                for (uint32_t seed_index = 0U;
                     seed_index < copy_size;
                     seed_index++) {
                    result.rng_seed[seed_index] = value[seed_index];
                }
                result.rng_seed_size = copy_size;
                rng_seed_seen = 1;
            } else if (depth == 1U &&
                bytes_equal_string(name, name_length, "#address-cells")) {
                if (address_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                address_cells_seen = 1;
                address_cells = read_be32(value);
                if (address_cells == 0U || address_cells > 2U) {
                    return DTB_STATUS_UNSUPPORTED;
                }
            } else if (depth == 1U &&
                       bytes_equal_string(name,
                                          name_length,
                                          "#size-cells")) {
                if (size_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                size_cells_seen = 1;
                size_cells = read_be32(value);
                if (size_cells == 0U || size_cells > 2U) {
                    return DTB_STATUS_UNSUPPORTED;
                }
            } else if (depth == 2U && reserved_node &&
                       bytes_equal_string(name,
                                          name_length,
                                          "#address-cells")) {
                if (reserved_address_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                reserved_address_cells_seen = 1;
                reserved_address_cells = read_be32(value);
                if (reserved_address_cells == 0U ||
                    reserved_address_cells > 2U) {
                    return DTB_STATUS_UNSUPPORTED;
                }
            } else if (depth == 2U && reserved_node &&
                       bytes_equal_string(name,
                                          name_length,
                                          "#size-cells")) {
                if (reserved_size_cells_seen || length != 4U) {
                    return DTB_STATUS_INVALID;
                }
                reserved_size_cells_seen = 1;
                reserved_size_cells = read_be32(value);
                if (reserved_size_cells == 0U ||
                    reserved_size_cells > 2U) {
                    return DTB_STATUS_UNSUPPORTED;
                }
            } else if (depth == 2U && reserved_node &&
                       bytes_equal_string(name, name_length, "ranges")) {
                if (reserved_ranges_seen || length != 0U) {
                    return DTB_STATUS_INVALID;
                }
                reserved_ranges_seen = 1;
            } else if (depth == 3U && reserved_child &&
                       bytes_equal_string(name, name_length, "reg")) {
                if (reserved_reg_seen) {
                    return DTB_STATUS_INVALID;
                }
                reserved_reg_seen = 1;
                reserved_reg = value;
                reserved_reg_length = length;
            } else if (depth == 3U && reserved_child &&
                       bytes_equal_string(name, name_length, "size")) {
                if (reserved_size_seen) {
                    return DTB_STATUS_INVALID;
                }
                reserved_size_seen = 1;
            } else if (depth == 2U && memory_name &&
                       bytes_equal_string(name,
                                          name_length,
                                          "device_type")) {
                if (memory_type_seen) {
                    return DTB_STATUS_INVALID;
                }
                memory_type_seen = 1;
                if (!property_value_is_one_string(value, length)) {
                    return DTB_STATUS_INVALID;
                }
                memory_type = bytes_equal_string(value,
                                                 length - 1U,
                                                 "memory");
            } else if (depth == 2U && memory_name &&
                       bytes_equal_string(name, name_length, "reg")) {
                if (memory_reg_seen) {
                    return DTB_STATUS_INVALID;
                }
                memory_reg_seen = 1;
                memory_reg = value;
                memory_reg_length = length;
            }
        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            if (!saw_root || depth != 0U || position != structure_size) {
                return DTB_STATUS_INVALID;
            }

            if (!found) {
                return DTB_STATUS_NOT_FOUND;
            }

            if (discover_devices) {
                enum dtb_status status = discover_virtio_mmio(
                    structure,
                    structure_size,
                    strings,
                    strings_size,
                    &result);

                if (status != DTB_STATUS_OK) {
                    return status;
                }
#if defined(BOAROS_ARCH_AARCH64)
                if (result.pci_iommu_phandle && result.pci_iommu_phandle != result.smmuv3_phandle)
                    return DTB_STATUS_UNSUPPORTED;
#endif
            }

            *info = result;
            return DTB_STATUS_OK;
        } else {
            return DTB_STATUS_INVALID;
        }
    }

    return DTB_STATUS_INVALID;
}

enum dtb_status dtb_read_boot_info(const void *dtb, struct dtb_boot_info *info)
{
    return read_boot_info(dtb, info, 1);
}

enum dtb_status dtb_read_memory_info(const void *dtb, struct dtb_boot_info *info)
{
    return read_boot_info(dtb, info, 0);
}

/* IRQ discovery follows validated FDT structure, in two passes so provider
 * phandles need not precede consumers. Keep only the selected hart's intc. */
struct irq_node {
    struct dtb_discovery_node bus;
    const unsigned char *extended;
    uint32_t extended_length, phandle, parent, source, ndev, intcells;
    uint32_t clock, shift, width, layout_seen, msi_parent, interrupt_flags, interrupt_length;
    int cpu, intc, plic, aplic, imsic, pci, has_children, virtio, uart, big_endian;
};
static enum dtb_status irq_discover(const unsigned char *blob, uint64_t hart,
                                   struct dtb_irq_info *out)
{
    struct irq_node stack[DTB_DISCOVERY_MAX_DEPTH];
    const unsigned char *structure = blob + read_be32(blob + FDT_HEADER_STRUCT_OFFSET);
    const unsigned char *strings = blob + read_be32(blob + FDT_HEADER_STRINGS_OFFSET);
    uint32_t cpu_intc = 0, external_phandle = 0;
    uint32_t aplic_msi = 0, imsic_phandle = 0, pci_msi = 0;
    const unsigned char *imsic_links = 0;
    unsigned imsic_seen = 0;
    int context_found = 0;
    *out = (struct dtb_irq_info){0};
    for (unsigned pass = 0; pass < 2; pass++) {
        uint32_t pos = 0, depth = 0;
        for (;;) {
            uint32_t token = read_be32(structure + pos); pos += 4;
            if (token == FDT_BEGIN_NODE) {
                uint32_t len = 0;
                while (structure[pos + len]) len++;
                pos = (pos + len + 4) & ~3U;
                struct irq_node *n = &stack[depth];
                *n = (struct irq_node){0};
                n->width = 1;
                n->bus.enabled = depth ? stack[depth - 1].bus.enabled : 1;
                n->parent = depth ? stack[depth - 1].parent : 0;
                n->bus.child_address_cells = 2; n->bus.child_size_cells = 1;
                depth++;
            } else if (token == FDT_PROP) {
                uint32_t len = read_be32(structure + pos);
                const unsigned char *name = strings + read_be32(structure + pos + 4);
                uint32_t nl = 0; while (name[nl]) nl++;
                const unsigned char *v = structure + pos + 8;
                pos += 8 + ((len + 3) & ~3U);
                struct irq_node *n = &stack[depth - 1];
#define IRQ_PROP(key) bytes_equal_string(name, nl, key)
                if (IRQ_PROP("#address-cells")) n->bus.child_address_cells = read_be32(v);
                else if (IRQ_PROP("clock-frequency") || IRQ_PROP("reg-shift") || IRQ_PROP("reg-io-width")) {
                    if (len != 4) return DTB_STATUS_INVALID;
                    unsigned bit = IRQ_PROP("clock-frequency") ? 1 : IRQ_PROP("reg-shift") ? 2 : 4;
                    if (n->layout_seen & bit) return DTB_STATUS_INVALID;
                    n->layout_seen |= bit;
                    if (IRQ_PROP("clock-frequency")) n->clock = read_be32(v);
                    else if (IRQ_PROP("reg-shift")) n->shift = read_be32(v);
                    else n->width = read_be32(v);
                } else if (IRQ_PROP("big-endian") || IRQ_PROP("native-endian")) n->big_endian = 1;
                else if (IRQ_PROP("#size-cells")) n->bus.child_size_cells = read_be32(v);
                else if (IRQ_PROP("ranges")) { n->bus.ranges_seen = 1; n->bus.ranges = v; n->bus.ranges_length = len; }
                else if (IRQ_PROP("reg")) { n->bus.reg = v; n->bus.reg_length = len; }
                else if (IRQ_PROP("status")) {
                    int enabled;
                    if (!status_is_available(v, len, &enabled)) return DTB_STATUS_INVALID;
                    n->bus.enabled = enabled && (depth == 1 || stack[depth - 2].bus.enabled);
                } else if (IRQ_PROP("device_type")) n->cpu = len == 4 && bytes_equal_string(v, 3, "cpu");
                else if (IRQ_PROP("compatible")) {
                    int a, b;
                    if (!string_list_contains(v, len, "riscv,plic0", &a) ||
                        !string_list_contains(v, len, "sifive,plic-1.0.0", &b)) return DTB_STATUS_INVALID;
                    n->plic = a || b;
                    if (!string_list_contains(v, len, "riscv,aplic", &n->aplic) ||
                        !string_list_contains(v, len, "riscv,imsics", &n->imsic) ||
                        !string_list_contains(v, len, "pci-host-ecam-generic", &n->pci))
                        return DTB_STATUS_INVALID;
                    if (!string_list_contains(v, len, "ns16550a", &a) ||
                        !string_list_contains(v, len, "ns16550", &b)) return DTB_STATUS_INVALID;
                    n->uart = a || b;
                    if (!string_list_contains(v, len, "riscv,cpu-intc", &n->intc) ||
                        !string_list_contains(v, len, "virtio,mmio", &n->virtio)) return DTB_STATUS_INVALID;
                } else if (IRQ_PROP("interrupts-extended")) {
                    n->extended = v; n->extended_length = len;
                } else if (IRQ_PROP("interrupts")) {
                    n->interrupt_length = len;
                    if (len == 4 || len == 8) n->source = read_be32(v);
                    if (len == 8) n->interrupt_flags = read_be32(v + 4);
                } else if (IRQ_PROP("riscv,children")) n->has_children = 1;
                else if (IRQ_PROP("msi-parent")) {
                    if (len == 4) n->msi_parent = read_be32(v);
                } else if (IRQ_PROP("phandle") || IRQ_PROP("linux,phandle") || IRQ_PROP("interrupt-parent") ||
                           IRQ_PROP("riscv,num-sources") || IRQ_PROP("riscv,num-ids") || IRQ_PROP("riscv,ndev") || IRQ_PROP("#interrupt-cells")) {
                    if (len != 4) return DTB_STATUS_UNSUPPORTED;
                    uint32_t value = read_be32(v);
                    if (IRQ_PROP("phandle") || IRQ_PROP("linux,phandle")) {
                        if (!value || (n->phandle && n->phandle != value)) return DTB_STATUS_INVALID;
                        n->phandle = value;
                    } else if (IRQ_PROP("interrupt-parent")) n->parent = value;
                    else if (IRQ_PROP("#interrupt-cells")) n->intcells = value;
                    else n->ndev = value;
                }
#undef IRQ_PROP
            } else if (token == FDT_END_NODE) {
                struct irq_node *n = &stack[depth - 1];
                if (n->bus.enabled && n->intc && depth >= 3 && stack[depth - 2].cpu) {
                    struct dtb_discovery_node *cpu = &stack[depth - 2].bus;
                    uint32_t ac = stack[depth - 3].bus.child_address_cells;
                    if (ac == 0 || ac > 2 || cpu->reg_length != 4 * ac || n->intcells != 1)
                        return DTB_STATUS_UNSUPPORTED;
                    uint64_t hardware_id = read_cells(cpu->reg, ac);
                    if (pass && imsic_links) {
                        for (unsigned i = 0; i < out->imsic_count; i++) {
                            if (read_be32(imsic_links + i * 8) != n->phandle) continue;
                            if (imsic_seen & (1U << i)) return DTB_STATUS_INVALID;
                            imsic_seen |= 1U << i;
                            out->imsic_harts[i] = hardware_id;
                            if (hardware_id == hart) {
                                out->context = i;
                                context_found = 1;
                            }
                        }
                    }
                    if (hardware_id == hart && pass == 0) {
                        if (cpu_intc || !n->phandle) return DTB_STATUS_INVALID;
                        cpu_intc = n->phandle;
                    }
                }
                if (n->bus.enabled && n->pci && !pass) pci_msi = n->msi_parent;
                int supervisor_aplic = n->aplic && n->msi_parent && !n->has_children;
                int supervisor_imsic = n->imsic && n->extended_length >= 8 &&
                                       read_be32(n->extended + 4) == 9;
                if (n->bus.enabled && (n->plic || n->virtio || n->uart ||
                                       supervisor_aplic || supervisor_imsic)) {
                    if (depth < 2) return DTB_STATUS_INVALID;
                    uint32_t ac = stack[depth - 2].bus.child_address_cells;
                    uint32_t sc = stack[depth - 2].bus.child_size_cells;
                    if (!ac || ac > 2 || !sc || sc > 2 || n->bus.reg_length != 4 * (ac + sc))
                        return DTB_STATUS_UNSUPPORTED;
                    uint64_t address = read_cells(n->bus.reg, ac);
                    uint64_t size = read_cells(n->bus.reg + 4 * ac, sc);
                    if (!size || address > UINT64_MAX - size) return DTB_STATUS_INVALID;
                    for (uint32_t i = depth - 2; i > 0; i--) {
                        enum dtb_status status = translate_bus_address(&stack[i].bus,
                            stack[i - 1].bus.child_address_cells, address, size, &address);
                        if (status != DTB_STATUS_OK) return status;
                    }
                    if (n->plic) {
                        if (!n->phandle || !n->ndev || n->intcells != 1 || n->extended_length % 8)
                            return DTB_STATUS_INVALID;
                        if (!pass) {
                            if (external_phandle) return DTB_STATUS_UNSUPPORTED;
                            external_phandle = n->phandle;
                            out->plic = (struct dtb_memory_range){address, size};
                            out->source_count = n->ndev;
                        } else for (uint32_t i = 0; i < n->extended_length; i += 8) {
                            if (read_be32(n->extended + i) == cpu_intc &&
                                read_be32(n->extended + i + 4) == 9) {
                                if (context_found) return DTB_STATUS_INVALID;
                                out->context = i / 8; context_found = 1;
                            }
                        }
                    } else if (supervisor_aplic) {
                        if (!pass) {
                            if (external_phandle || !n->phandle || !n->ndev || n->intcells != 2)
                                return DTB_STATUS_UNSUPPORTED;
                            out->aplic = (struct dtb_memory_range){address, size};
                            out->source_count = n->ndev;
                            external_phandle = n->phandle;
                            aplic_msi = n->msi_parent;
                        }
                    } else if (supervisor_imsic) {
                        if (!pass) {
                            unsigned files = n->extended_length / 8;
                            /* QEMU virt puts one 4 KiB supervisor file per hart in one region. */
                            if (imsic_links || n->extended_length % 8 || files > DTB_MAX_CPUS ||
                                size != (uint64_t)files * 4096 || (address & 4095) || !n->phandle)
                                return DTB_STATUS_UNSUPPORTED;
                            for (unsigned i = 0; i < files; i++)
                                if (!read_be32(n->extended + i * 8) ||
                                    read_be32(n->extended + i * 8 + 4) != 9) return DTB_STATUS_UNSUPPORTED;
                            out->imsic = (struct dtb_memory_range){address, size};
                            out->imsic_count = files;
                            out->imsic_ids = n->ndev;
                            imsic_links = n->extended;
                            imsic_phandle = n->phandle;
                        }
                    } else if (pass) {
                        if (n->parent != external_phandle || !n->source || n->source > out->source_count ||
                            (out->aplic.size ? n->interrupt_length != 8 || n->interrupt_flags != 4 :
                                               n->interrupt_length != 4))
                            return DTB_STATUS_UNSUPPORTED;
                        if (n->uart) {
                            if (out->uart.registers.size) return DTB_STATUS_UNSUPPORTED;
                            if (n->big_endian || !n->clock || n->shift > 4 || (n->width != 1 && n->width != 4) ||
                                size < (7ULL << n->shift) + n->width ||
                                (n->width == 4 && (n->shift < 2 || (address & 3))))
                                return DTB_STATUS_UNSUPPORTED;
                            out->uart = (struct dtb_uart_info){{address, size}, n->clock, n->source, n->shift, n->width};
                            depth--; continue;
                        }
                        if (out->route_count == DTB_MAX_VIRTIO_MMIO_RANGES) return DTB_STATUS_UNSUPPORTED;
                        out->routes[out->route_count].base = address;
                        out->routes[out->route_count++].source = n->source;
                    }
                }
                depth--;
            } else if (token == FDT_END) break;
        }
        if (!cpu_intc || !external_phandle) return DTB_STATUS_NOT_FOUND;
    }
    if (out->aplic.size &&
        (!imsic_links || aplic_msi != imsic_phandle || pci_msi != imsic_phandle ||
         imsic_seen != (1U << out->imsic_count) - 1))
        return DTB_STATUS_UNSUPPORTED;
    return context_found ? DTB_STATUS_OK : DTB_STATUS_NOT_FOUND;
}
enum dtb_status dtb_read_irq_info(const void *dtb, uint64_t boot_hart,
                                  struct dtb_irq_info *info)
{
    struct dtb_boot_info validated;
    if (!info) return DTB_STATUS_INVALID;
    enum dtb_status status = dtb_read_boot_info(dtb, &validated);
    if (status != DTB_STATUS_OK) return status;
    struct dtb_irq_info result;
    status = irq_discover(dtb, boot_hart, &result);
    if (status == DTB_STATUS_OK) *info = result;
    return status;
}

static int isa_has_extension(const unsigned char *isa,uint32_t length,const char *name)
{
    if (length<4 || isa[0]!='r' || isa[1]!='v' || isa[2]!='6' || isa[3]!='4') return 0;
    uint32_t name_length = (uint32_t)strlen(name);
    uint32_t i=4;
    while (i<length) {
        if (isa[i]=='_') {i++;continue;}
        uint32_t begin=i++;
        int multi=isa[begin]=='s' || isa[begin]=='z' || isa[begin]=='x';
        if (multi) while (i<length && isa[i]!='_') i++;
        else {
            while (i<length && isa[i]>='0' && isa[i]<='9') i++;
            if (i<length && isa[i]=='p') {
                i++;
                while (i<length && isa[i]>='0' && isa[i]<='9') i++;
            }
        }
        if (i-begin < name_length || !bytes_equal_string(isa+begin,name_length,name) ||
            (multi && name_length == 1)) continue;
        uint32_t version=begin+name_length;
        if (version==i) return 1;
        if (isa[version]<'1' || isa[version]>'9') continue;
        if (name[0]=='v' && name_length==1 && isa[version]!='1') continue;
        while (version<i && isa[version]>='0' && isa[version]<='9') version++;
        if (version==i) return 1;
        if (isa[version++]!='p' || version==i) continue;
        while (version<i && isa[version]>='0' && isa[version]<='9') version++;
        if (version==i) return 1;
    }
    return 0;
}

static int dtb_probe_extension(const unsigned char *extensions, uint32_t extensions_length,
    const unsigned char *isa, uint32_t isa_length, const char *name, int *supported)
{
    *supported = 0;
    if (extensions)
        return string_list_contains(extensions, extensions_length, name, supported);
    if (isa) {
        if (!property_value_is_one_string(isa, isa_length))
            return 0;
        *supported = isa_has_extension(isa, isa_length-1, name);
    }
    return 1;
}

static enum dtb_status read_cpu_info(const void *dtb,uint64_t boot_hart,
    struct dtb_cpu_info *info,int boot_only)
{
    struct dtb_boot_info validated;
    if (!info) return DTB_STATUS_INVALID;
    enum dtb_status status = dtb_read_boot_info(dtb, &validated);
    if (status != DTB_STATUS_OK) return status;

    struct cpu_node {
        uint32_t address_cells, seen;
        const unsigned char *reg, *isa, *extensions;
        uint32_t reg_length, isa_length, extensions_length, cboz_bytes;
        unsigned enabled, cpus, cpu, cpu_named;
    } stack[DTB_DISCOVERY_MAX_DEPTH];
    struct dtb_cpu_info result = {0};
    const unsigned char *blob = dtb;
    const unsigned char *structure = blob + read_be32(blob + FDT_HEADER_STRUCT_OFFSET);
    const unsigned char *strings = blob + read_be32(blob + FDT_HEADER_STRINGS_OFFSET);
    uint32_t pos = 0, depth = 0, cpus_seen = 0;
    /* 结构及字符串边界已由boot读取器验证；这里只发布完整CPU快照。 */
    for (;;) {
        uint32_t token = read_be32(structure + pos);
        pos += 4;
        if (token == FDT_BEGIN_NODE) {
            uint32_t len = 0;
            while (structure[pos + len]) len++;
            if (depth == DTB_DISCOVERY_MAX_DEPTH) return DTB_STATUS_UNSUPPORTED;
            struct cpu_node *node = &stack[depth];
            *node = (struct cpu_node){.address_cells = 2,
                .enabled = depth ? stack[depth - 1].enabled : 1};
            node->cpus = depth == 1 && bytes_equal_string(structure + pos, len, "cpus");
            node->cpu_named = depth == 2 && stack[1].cpus && len >= 4 &&
                structure[pos] == 'c' && structure[pos + 1] == 'p' &&
                structure[pos + 2] == 'u' && structure[pos + 3] == '@';
            if (node->cpus && cpus_seen++) return DTB_STATUS_INVALID;
            pos = (pos + len + 4) & ~3U;
            depth++;
        } else if (token == FDT_PROP) {
            uint32_t len = read_be32(structure + pos);
            const unsigned char *name = strings + read_be32(structure + pos + 4);
            const unsigned char *value = structure + pos + 8;
            uint32_t nl = 0;
            while (name[nl]) nl++;
            pos += 8 + ((len + 3) & ~3U);
            struct cpu_node *node = &stack[depth - 1];
            unsigned bit = 0;
            if (bytes_equal_string(name, nl, "#address-cells")) {
                bit = 1;
                if (len != 4) return DTB_STATUS_INVALID;
                node->address_cells = read_be32(value);
            } else if (bytes_equal_string(name, nl, "status")) {
                int available;
                bit = 2;
                if (!status_is_available(value, len, &available)) return DTB_STATUS_INVALID;
                node->enabled = available && (depth == 1 || stack[depth - 2].enabled);
            } else if (depth == 3 && stack[1].cpus &&
                       bytes_equal_string(name, nl, "device_type")) {
                bit = 4;
                if (len != 4 || !bytes_equal_string(value, 3, "cpu"))
                    return DTB_STATUS_INVALID;
                node->cpu = 1;
            } else if (bytes_equal_string(name, nl, "reg")) {
                bit = 8;
                node->reg = value;
                node->reg_length = len;
            } else if (bytes_equal_string(name,nl,"riscv,isa")) {
                bit=16;node->isa=value;node->isa_length=len;
            } else if (bytes_equal_string(name,nl,"riscv,isa-extensions")) {
                bit=32;node->extensions=value;node->extensions_length=len;
            } else if (depth == 3 && stack[1].cpus &&
                       bytes_equal_string(name,nl,"riscv,cboz-block-size")) {
                bit = 64;
                if (len == 4) node->cboz_bytes = read_be32(value);
            }
            if (bit && (node->seen & bit)) return DTB_STATUS_INVALID;
            node->seen |= bit;
        } else if (token == FDT_END_NODE) {
            struct cpu_node *node = &stack[depth - 1];
            if (depth == 3 && stack[1].cpus && node->enabled &&
                (node->cpu || node->cpu_named)) {
                uint32_t ac = stack[1].address_cells;
                if (!node->cpu || !node->reg || !ac || ac > 2 ||
                    node->reg_length != ac * 4) return DTB_STATUS_INVALID;
                uint64_t hart = read_cells(node->reg, ac);
                if (!boot_only || hart==boot_hart) {
                    /* This parser also runs at the physical boot address. The
                     * array must not contain high-half virtual pointers. */
                    static const struct { char name[8]; uint32_t feature; } probes[] = {
                        {"svvptc", DTB_CPU_MMU_SVVPTC}, {"v", DTB_CPU_ISA_V},
                        {"zicboz", DTB_CPU_ZICBOZ_64}, {"c", DTB_CPU_ISA_C},
                        {"zba", DTB_CPU_ZBA}, {"zbb", DTB_CPU_ZBB}, {"zbs", DTB_CPU_ZBS},
                    };
                    uint32_t features = 0;
                    for (unsigned i=0; i<sizeof(probes)/sizeof(probes[0]); i++) {
                        int found;
                        if (!dtb_probe_extension(node->extensions,node->extensions_length,
                                node->isa,node->isa_length,probes[i].name,&found))
                            return DTB_STATUS_INVALID;
                        if (found) features |= probes[i].feature;
                    }
                    int f, d, g;
                    if (!dtb_probe_extension(node->extensions,node->extensions_length,
                            node->isa,node->isa_length,"f",&f) ||
                        !dtb_probe_extension(node->extensions,node->extensions_length,
                            node->isa,node->isa_length,"d",&d) ||
                        !dtb_probe_extension(node->extensions,node->extensions_length,
                            node->isa,node->isa_length,"g",&g)) return DTB_STATUS_INVALID;
                    if ((f && d) || g) features |= DTB_CPU_ISA_FD;
                    if (node->cboz_bytes != 64) features &= ~DTB_CPU_ZICBOZ_64;
                    for (uint32_t i=0;i<result.count;i++)
                        if (result.hart_ids[i]==hart) return DTB_STATUS_INVALID;
                    if (result.count==DTB_MAX_CPUS) return DTB_STATUS_UNSUPPORTED;
                    result.features=result.count ? result.features&features : features;
                    result.hart_ids[result.count]=hart;
                    result.hart_features[result.count++]=features;
                }
            }
            depth--;
        } else if (token == FDT_END) break;
    }
    uint32_t boot = result.count;
    for (uint32_t i = 0; i < result.count; i++)
        if (result.hart_ids[i] == boot_hart) boot = i;
    if (boot == result.count) return DTB_STATUS_NOT_FOUND;
    uint32_t boot_features=result.hart_features[boot];
    result.hart_features[boot]=result.hart_features[0];
    result.hart_features[0]=boot_features;
    result.hart_ids[boot] = result.hart_ids[0];
    result.hart_ids[0] = boot_hart;
    for (uint32_t i = 2; i < result.count; i++) {
        uint64_t hart = result.hart_ids[i];
        uint32_t features=result.hart_features[i];
        uint32_t j = i;
        while (j > 1 && result.hart_ids[j - 1] > hart) {
            result.hart_ids[j] = result.hart_ids[j - 1];
            result.hart_features[j] = result.hart_features[j-1];
            j--;
        }
        result.hart_ids[j] = hart;
        result.hart_features[j] = features;
    }
    *info = result;
    return DTB_STATUS_OK;
}


enum dtb_status dtb_read_cpu_info(const void *dtb,uint64_t boot_hart,struct dtb_cpu_info *info)
{ return read_cpu_info(dtb,boot_hart,info,0); }

enum dtb_status dtb_read_boot_cpu_features(const void *dtb,uint64_t boot_hart,uint32_t *features)
{
    if (!features) return DTB_STATUS_INVALID;
    struct dtb_cpu_info info;
    enum dtb_status status=read_cpu_info(dtb,boot_hart,&info,1);
    if (!status) *features=info.features;
    return status;
}
