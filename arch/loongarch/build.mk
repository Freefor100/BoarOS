ifneq ($(wildcard build/tools/loongarch/bin/loongarch64-unknown-linux-gnu-gcc),)
export PATH := $(abspath build/tools/loongarch/bin):$(PATH)
endif
LA_CROSS_COMPILE ?= $(shell \
	if command -v loongarch64-unknown-linux-gnu-gcc >/dev/null 2>&1; then \
		printf '%s' loongarch64-unknown-linux-gnu-; \
	elif command -v loongarch64-linux-gnu-gcc >/dev/null 2>&1; then \
		printf '%s' loongarch64-linux-gnu-; \
	else \
		printf '%s' loongarch64-unknown-linux-gnu-; \
	fi)
QEMU_LOONGARCH64 ?= build/qemu-la-rtc/qemu-system-loongarch64
ifneq ($(filter $(LA_SMP_CPUS),2 4 8),$(LA_SMP_CPUS))
$(error LA_SMP_CPUS must be 2, 4 or 8)
endif
LA_SMP_TEST ?= 0
ifneq ($(filter $(LA_SMP_TEST),0 1 2 3 4 5),$(LA_SMP_TEST))
$(error LA_SMP_TEST must be 0..5)
endif
ifneq ($(LA_SMP_TEST),0)
ifneq ($(LA_SMP),1)
$(error LA_SMP_TEST requires LA_SMP=1)
endif
endif
ifneq ($(filter $(LA_SMP),0 1),$(LA_SMP))
$(error LA_SMP must be 0 or 1)
endif
ifeq ($(LA_SMP),1)
ifeq ($(LA_SMP_TEST),0)
LA_BUILD ?= build/loongarch-smp$(LA_SMP_CPUS)
else
LA_BUILD ?= build/loongarch-smp$(LA_SMP_CPUS)-test$(LA_SMP_TEST)
endif
KERNEL_LA ?= $(LA_BUILD)/kernel-la
LA_CPU_CAPACITY := $(LA_SMP_CPUS)
else
LA_BUILD ?= build/loongarch
KERNEL_LA ?= kernel-la
LA_CPU_CAPACITY := 1
endif
LA_CC := $(LA_CROSS_COMPILE)gcc
# Keep compiler-generated kernel code integer-only with both toolchains.
# Older GCC has no LSX/LASX switches, so disable auto-vectorization there.
LA_INTEGER_FLAGS := -march=loongarch64 -mabi=lp64s -msoft-float
LA_VECTOR_FLAGS := $(shell \
	if printf '%s\n' 'int probe;' | $(LA_CC) $(LA_INTEGER_FLAGS) \
		-mno-lsx -mno-lasx -x c -c -o /dev/null - >/dev/null 2>&1; then \
		printf '%s' '-mno-lsx -mno-lasx'; \
	else \
		printf '%s' '-fno-tree-vectorize -fno-tree-slp-vectorize'; \
	fi)
LA_FLAGS := $(LA_INTEGER_FLAGS) $(LA_VECTOR_FLAGS) -mcmodel=normal
LA_CPPFLAGS := -DBOAROS_LOCK_DEBUG=$(LOCK_DEBUG) -Iinclude -DBOAROS_ARCH_LOONGARCH=1 -DBOAROS_MAX_CPUS=$(LA_CPU_CAPACITY) -DBOAROS_USER_SMP=$(LA_SMP) -DBOAROS_LA_SMP_TEST=$(LA_SMP_TEST) -DBOAROS_PAGE_SHIFT=14 -DBOAROS_COST_DIAGNOSTICS=$(COST_DIAGNOSTICS) -DBOAROS_UTS_MACHINE=\"loongarch64\"
LA_CFLAGS := $(LA_FLAGS) -std=gnu11 -O2 -g3 -gdwarf-4 -gstrict-dwarf -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -ffunction-sections -fdata-sections -Wall -Wextra -Werror -fstack-usage -MMD -MP
LA_C_SOURCES := $(COMMON_C_SOURCES) \
    arch/loongarch/main.c arch/loongarch/smp.c arch/loongarch/mmu.c arch/loongarch/context.c arch/loongarch/ptrace.c \
    arch/loongarch/timer.c arch/loongarch/trap.c arch/loongarch/uaccess.c arch/loongarch/signal.c arch/loongarch/fpu.c platform/loongarch_virt.c \
    platform/loongarch_pci.c platform/loongarch_root.c platform/loongarch_rtc.c drivers/virtio/pci_block.c drivers/virtio/pci.c drivers/virtio/pci_rng.c drivers/virtio/pci_net.c
LA_ASM_SOURCES := arch/loongarch/boot.S arch/loongarch/secondary.S arch/loongarch/context_switch.S \
    arch/loongarch/tlb_refill.S arch/loongarch/trap_entry.S arch/loongarch/user_copy.S arch/loongarch/signal_trampoline.S arch/loongarch/fpu_state.S
LA_OBJECTS = $(patsubst %.c,$(LA_BUILD)/%.o,$(LA_C_SOURCES)) $(patsubst %.S,$(LA_BUILD)/%.o,$(LA_ASM_SOURCES))

$(LA_BUILD)/%.o: %.c arch/loongarch/build.mk $(LA_BUILD)/generated/lock-config.h
	@mkdir -p $(dir $@)
	$(LA_CC) $(LA_CPPFLAGS) $(LWEXT4_CPPFLAGS) $(LWIP_CPPFLAGS) $(LA_CFLAGS) $(DEP_TARGET_FLAGS) -c $< -o $@
$(LA_BUILD)/%.o: %.S arch/loongarch/build.mk $(LA_BUILD)/generated/lock-config.h
	@mkdir -p $(dir $@)
	$(LA_CC) $(LA_CPPFLAGS) $(LA_FLAGS) -g3 -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@
LA_BTF_BASE := $(LA_BUILD)/btf/kernel-base.elf
LA_BTF_DATA := $(LA_BUILD)/btf/vmlinux.btf
LA_BTF_SOURCE := $(LA_BUILD)/btf/vmlinux.S
LA_BTF_OBJECT := $(LA_BUILD)/btf/vmlinux.o
$(LA_BTF_BASE): $(LA_OBJECTS) arch/loongarch/linker.ld $(LA_BUILD)/generated/link-config
	@mkdir -p $(dir $@)
	$(LA_CC) $(LA_FLAGS) -nostdlib -nostartfiles -static -no-pie -T arch/loongarch/linker.ld -Wl,--build-id=none,--gc-sections -o $@ $(LA_OBJECTS) -lgcc
$(LA_BTF_DATA): $(LA_BTF_BASE) $(PAHOLE_DEP)
	@rm -f $@.tmp
	$(PAHOLE) --btf_encode_detached=$@.tmp $<
	@test -s $@.tmp
	mv $@.tmp $@
$(LA_BTF_SOURCE): $(LA_BTF_DATA) tools/embed-btf.py
	python3 -B tools/embed-btf.py $< $@
$(LA_BTF_OBJECT): $(LA_BTF_SOURCE) $(LA_BTF_DATA) $(LA_BUILD)/generated/lock-config.h
	$(LA_CC) $(LA_FLAGS) -g3 -c $< -o $@
$(KERNEL_LA): $(LA_OBJECTS) $(LA_BTF_OBJECT) arch/loongarch/linker.ld $(LA_BUILD)/generated/link-config
	$(LA_CC) $(LA_FLAGS) -nostdlib -nostartfiles -static -no-pie -T arch/loongarch/linker.ld -Wl,--build-id=none,--gc-sections,--undefined=__boaros_btf_start -Wl,-Map,$(LA_BUILD)/kernel.map -o $@ $(LA_OBJECTS) $(LA_BTF_OBJECT) -lgcc

ifneq ($(KERNEL_LA),kernel-la)
.PHONY: kernel-la
kernel-la: $(KERNEL_LA)
endif

.PHONY: prepare-la-tools
prepare-la-tools:
	python3 -B tests/loongarch/qemu_rtc.py

$(LA_BUILD)/generated/init-config.h: force-init-config $(INIT_CONFIG_LA) tools/init-config.py
	python3 -B tools/init-config.py $(INIT_CONFIG_LA) $@ --page-size 16384
$(LA_BUILD)/platform/loongarch_root.o: $(LA_BUILD)/generated/init-config.h $(LA_BUILD)/generated/lock-config.h
$(LA_BUILD)/platform/loongarch_root.o: LA_CPPFLAGS += -I$(LA_BUILD)/generated

$(eval $(call build_proc_config,$(LA_BUILD),LOONGARCH,$(LA_CPU_CAPACITY),14,$(LA_SMP),$(LA_C_SOURCES),$(LOCK_DEBUG),$(COST_DIAGNOSTICS)))
$(LA_BUILD)/fs/procfs.o: LA_CPPFLAGS += -DBOAROS_PROC_CONFIG -I$(LA_BUILD)/generated

# Capture globals before target-specific include paths are inherited by prerequisites.
LA_CONFIG_CC := $(LA_CC)
LA_CONFIG_FLAGS := $(LA_FLAGS) $(LA_CPPFLAGS) $(LA_CFLAGS) $(LWEXT4_CPPFLAGS) $(LWIP_CPPFLAGS)
LA_CONFIG_OBJECTS = $(LA_OBJECTS) $(LA_TEST_OBJECTS)
$(LA_BUILD)/generated/lock-config.h: force-cost-config Makefile arch/loongarch/build.mk
	@mkdir -p $(dir $@)
	@{ printf '#define BOAROS_LOCK_DEBUG %s\n/* compile inputs\n' '$(LOCK_DEBUG)'; \
	  printf '%s\n' $(call build-quote,$(LA_CONFIG_CC)) $(call build-quote,$(LA_CONFIG_FLAGS)); \
	  $(LA_CONFIG_CC) --version; sha256sum Makefile arch/loongarch/build.mk; printf '*/\n'; } > $@.tmp
	@cmp -s $@ $@.tmp && rm $@.tmp || mv $@.tmp $@
$(LA_BUILD)/generated/link-config: force-cost-config Makefile arch/loongarch/build.mk
	@mkdir -p $(dir $@)
	@{ printf '%s\n' $(call build-quote,$(LA_CONFIG_CC)) $(call build-quote,$(LA_CONFIG_FLAGS)) $(call build-quote,$(LA_CONFIG_OBJECTS)); \
	  sha256sum Makefile arch/loongarch/build.mk; } > $@.tmp
	@cmp -s $@ $@.tmp && rm $@.tmp || mv $@.tmp $@

-include $(LA_OBJECTS:.o=.d)
