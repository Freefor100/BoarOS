AARCH64_CROSS_COMPILE ?= aarch64-linux-gnu-
AARCH64_CC := $(AARCH64_CROSS_COMPILE)gcc
AARCH64_OBJCOPY := $(AARCH64_CROSS_COMPILE)objcopy
AARCH64_LD := $(AARCH64_CROSS_COMPILE)ld
AARCH64_CPUS ?= 1
AARCH64_USER_SMP ?= $(if $(filter-out 1,$(AARCH64_CPUS)),1,0)
ifneq ($(filter $(AARCH64_CPUS),1 2 4 8),$(AARCH64_CPUS))
$(error AARCH64_CPUS must be 1, 2, 4 or 8)
endif
AARCH64_BUILD ?= build/aarch64$(if $(filter-out 1,$(AARCH64_CPUS)),-smp$(AARCH64_CPUS))
AARCH64_USER_TEST ?= 0
AARCH64_SCHED_TEST ?= 0
AARCH64_BLOCK_TEST ?= 0
AARCH64_SMP_TEST ?= 0
AARCH64_SMMUV3_TEST ?= 0
QEMU_AARCH64 ?= qemu-system-aarch64
AARCH64_CPU ?= cortex-a57
AARCH64_GIC_VERSION ?= 2
AARCH64_MTE ?= off
AARCH64_IOMMU ?= none
AARCH64_MACHINE = virt,gic-version=$(AARCH64_GIC_VERSION),mte=$(AARCH64_MTE),iommu=$(AARCH64_IOMMU)

AARCH64_CPPFLAGS := -Iinclude -DBOAROS_ARCH_AARCH64=1 -DBOAROS_PAGE_SHIFT=12 \
    -DBOAROS_MAX_CPUS=$(AARCH64_CPUS) -DBOAROS_USER_SMP=$(AARCH64_USER_SMP)
AARCH64_ARCH_FLAGS := -march=armv8-a -mgeneral-regs-only -mno-outline-atomics -mstrict-align
AARCH64_CFLAGS := -O2 -g -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
    -ffunction-sections -fdata-sections -fstack-usage -Wall -Wextra -Werror
AARCH64_LDFLAGS := -nostdlib -static -no-pie -T arch/aarch64/linker.ld -Wl,--build-id=none,--gc-sections
AARCH64_SOURCES := arch/aarch64/main.c arch/aarch64/mmu.c arch/aarch64/mte.c arch/aarch64/context.c arch/aarch64/features.c platform/aarch64_virt.c \
    platform/aarch64_uart.c \
    kernel/dtb.c kernel/boot_memory.c kernel/physical_page.c $(CPU_C_SOURCES) lib/string.c
AARCH64_OBJECTS := $(addprefix $(AARCH64_BUILD)/,$(AARCH64_SOURCES:.c=.o) arch/aarch64/boot.o \
    arch/aarch64/user.o arch/aarch64/context_switch.o arch/aarch64/user_copy.o)
ifneq ($(AARCH64_CPUS),1)
ifneq ($(filter 1,$(AARCH64_USER_TEST) $(AARCH64_SCHED_TEST) $(AARCH64_BLOCK_TEST)),)
$(error The AArch64 user, scheduler and block probes require AARCH64_CPUS=1)
endif
AARCH64_OBJECTS += $(AARCH64_BUILD)/arch/aarch64/smp.o
endif
ifeq ($(AARCH64_SMP_TEST),1)
ifeq ($(AARCH64_CPUS),1)
$(error AARCH64_SMP_TEST requires multiple CPUs)
endif
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_SMP_TEST=1
AARCH64_OBJECTS += $(AARCH64_BUILD)/tests/aarch64/smp.o
endif
ifeq ($(AARCH64_SMMUV3_TEST),1)
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_SMMUV3_TEST=1
AARCH64_OBJECTS += $(AARCH64_BUILD)/tests/aarch64/smmuv3.o
endif
ifeq ($(AARCH64_USER_TEST),1)
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_USER_TEST=1
AARCH64_OBJECTS += $(addprefix $(AARCH64_BUILD)/,tests/aarch64/user.o tests/aarch64/user_blob.o \
    tests/aarch64/mte_pages.o tests/aarch64/gcs_pages.o kernel/elf64.o kernel/read_source.o)

$(AARCH64_BUILD)/user.elf: tests/aarch64/user_program.S tests/aarch64/user_program.ld arch/aarch64/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) -nostdlib -static -no-pie \
	    -T tests/aarch64/user_program.ld -Wl,-z,max-page-size=4096,--build-id=none -o $@ $<

$(AARCH64_BUILD)/tests/aarch64/user_blob.o: tests/aarch64/user_blob.S $(AARCH64_BUILD)/user.elf
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) -DAARCH64_TEST_ELF='"$(word 2,$^)"' -c -o $@ $<
endif

ifeq ($(filter 1,$(AARCH64_USER_TEST) $(AARCH64_SCHED_TEST) $(AARCH64_BLOCK_TEST)),)
AARCH64_ROOT := 1
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_ROOT=1
AARCH64_CFLAGS += -gdwarf-4 -gstrict-dwarf
AARCH64_OBJECTS += $(addprefix $(AARCH64_BUILD)/,platform/aarch64_root.o platform/aarch64_virtio.o \
    platform/aarch64_pci.o platform/aarch64_its.o platform/aarch64_smmuv3.o \
    drivers/virtio/pci.o drivers/virtio/pci_block.o drivers/virtio/pci_net.o drivers/virtio/pci_rng.o)

$(AARCH64_BUILD)/generated/init-config.h: force-init-config $(INIT_CONFIG) tools/init-config.py
	python3 tools/init-config.py $(INIT_CONFIG) $@
$(AARCH64_BUILD)/platform/aarch64_root.o: $(AARCH64_BUILD)/generated/init-config.h
$(AARCH64_BUILD)/platform/aarch64_root.o: AARCH64_CPPFLAGS += -I$(AARCH64_BUILD)/generated

AARCH64_BTF_BASE := $(AARCH64_BUILD)/btf/kernel-base.elf
AARCH64_BTF_DATA := $(AARCH64_BUILD)/btf/vmlinux.btf
AARCH64_BTF_SOURCE := $(AARCH64_BUILD)/btf/vmlinux.S
AARCH64_BTF_OBJECT := $(AARCH64_BUILD)/btf/vmlinux.o
AARCH64_BTF_LINK := -Wl,--undefined=__boaros_btf_start
endif

ifneq ($(filter 1,$(AARCH64_ROOT) $(AARCH64_SCHED_TEST) $(AARCH64_BLOCK_TEST)),)
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_SCHEDULER=1 -DBOAROS_UTS_MACHINE=\"aarch64\" \
    $(LWEXT4_CPPFLAGS) $(LWIP_CPPFLAGS)
AARCH64_CFLAGS += -mbranch-protection=pac-ret
AARCH64_SCHED_SOURCES := $(filter-out $(AARCH64_SOURCES),$(COMMON_C_SOURCES)) \
    arch/aarch64/task.c arch/aarch64/trap.c arch/aarch64/signal.c arch/aarch64/ptrace.c arch/aarch64/sve.c \
    arch/aarch64/sme.c arch/aarch64/pauth.c arch/aarch64/pmu.c arch/aarch64/gcs.c arch/aarch64/hwdebug.c
AARCH64_OBJECTS += $(addprefix $(AARCH64_BUILD)/,$(AARCH64_SCHED_SOURCES:.c=.o) \
    arch/aarch64/signal_trampoline.o arch/aarch64/sve_regs.o arch/aarch64/sme_regs.o)

$(eval $(call build_net_config,$(AARCH64_BUILD)))
$(AARCH64_BUILD)/net/ethernet.o: $(AARCH64_BUILD)/generated/net-config.h
$(AARCH64_BUILD)/net/ethernet.o: AARCH64_CPPFLAGS += -I$(AARCH64_BUILD)/generated
$(eval $(call build_proc_config,$(AARCH64_BUILD),ARM64,$(AARCH64_CPUS),12,$(AARCH64_USER_SMP),$(AARCH64_SOURCES) $(AARCH64_SCHED_SOURCES),0,0))
$(AARCH64_BUILD)/fs/procfs.o: AARCH64_CPPFLAGS += -DBOAROS_PROC_CONFIG -I$(AARCH64_BUILD)/generated
$(addprefix $(AARCH64_BUILD)/,$(LWEXT4_SOURCES:.c=.o)): AARCH64_CFLAGS += \
    -Wno-unused-but-set-variable -Wno-stringop-truncation
endif

ifeq ($(AARCH64_SCHED_TEST),1)
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_SCHED_TEST=1
AARCH64_OBJECTS += $(addprefix $(AARCH64_BUILD)/,tests/aarch64/scheduler.o tests/aarch64/scheduled_program.o)
endif

ifeq ($(AARCH64_BLOCK_TEST),1)
AARCH64_CPPFLAGS += -DBOAROS_AARCH64_BLOCK_TEST=1
AARCH64_OBJECTS += $(addprefix $(AARCH64_BUILD)/,platform/aarch64_virtio.o tests/aarch64/block.o)

$(AARCH64_BUILD)/disk-init.elf: tests/aarch64/disk_program.S arch/aarch64/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) -nostdlib -static -no-pie \
	    -Wl,-z,max-page-size=4096,--build-id=none -o $@ $<
endif

$(AARCH64_BUILD)/build-config: force-cost-config arch/aarch64/build.mk
	@mkdir -p $(@D)
	@{ printf '%s\n' $(call build-quote,$(AARCH64_CC)) $(call build-quote,$(AARCH64_OBJCOPY)) \
	    $(call build-quote,$(AARCH64_CPPFLAGS) $(AARCH64_ARCH_FLAGS) $(AARCH64_CFLAGS)); \
	    $(AARCH64_CC) --version; $(AARCH64_OBJCOPY) --version; sha256sum arch/aarch64/build.mk; } > $@.tmp
	@cmp -s $@ $@.tmp && rm $@.tmp || mv $@.tmp $@

$(AARCH64_BUILD)/%.o: %.c $(AARCH64_BUILD)/build-config
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_CPPFLAGS) $(AARCH64_ARCH_FLAGS) $(AARCH64_CFLAGS) -MMD -MP -c -o $@ $<

$(AARCH64_BUILD)/%.o: %.S $(AARCH64_BUILD)/build-config
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_CPPFLAGS) $(AARCH64_ARCH_FLAGS) -g -MMD -MP -c -o $@ $<

ifeq ($(AARCH64_ROOT),1)
$(AARCH64_BTF_BASE): $(AARCH64_OBJECTS) arch/aarch64/linker.ld
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) $(AARCH64_LDFLAGS) -o $@ $(AARCH64_OBJECTS)
$(AARCH64_BTF_DATA): $(AARCH64_BTF_BASE) $(PAHOLE_DEP)
	@rm -f $@.tmp
	$(PAHOLE) --btf_encode_detached=$@.tmp $<
	@test -s $@.tmp
	mv $@.tmp $@
$(AARCH64_BTF_SOURCE): $(AARCH64_BTF_DATA) tools/embed-btf.py
	python3 -B tools/embed-btf.py $< $@
$(AARCH64_BTF_OBJECT): $(AARCH64_BTF_SOURCE) $(AARCH64_BTF_DATA)
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) -c $< -o $@
endif

$(AARCH64_BUILD)/kernel.elf: $(AARCH64_OBJECTS) $(AARCH64_BTF_OBJECT) arch/aarch64/linker.ld
	$(AARCH64_CC) $(AARCH64_ARCH_FLAGS) $(AARCH64_LDFLAGS) $(AARCH64_BTF_LINK) -o $@ \
	    $(AARCH64_OBJECTS) $(AARCH64_BTF_OBJECT)

$(AARCH64_BUILD)/Image: $(AARCH64_BUILD)/kernel.elf
	$(AARCH64_OBJCOPY) -O binary $< $@

.PHONY: kernel-aarch64 run-aarch64
kernel-aarch64: $(AARCH64_BUILD)/Image

run-aarch64: $(AARCH64_BUILD)/Image
	$(QEMU_AARCH64) -machine "$(AARCH64_MACHINE)" -cpu "$(AARCH64_CPU)" -smp $(AARCH64_CPUS) -m $(QEMU_MEMORY) \
	    -kernel $< -nographic -no-reboot -nic none

-include $(AARCH64_OBJECTS:.o=.d)
