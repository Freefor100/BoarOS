# Host and RISC-V regression targets. Loaded by the root Makefile.

# Restrict guest memory for optional regression runs.
TEST_MEMORIES ?=
ifneq ($(filter-out 512M 1G,$(TEST_MEMORIES)),)
$(error TEST_MEMORIES must contain only 512M or 1G)
endif
TEST_MEMORY_ARGS := $(foreach memory,$(TEST_MEMORIES),--memory $(memory))

PAGE_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-page-rv
BLOCK_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-block-rv
VFS_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-vfs-rv
VFS_RECOVERY_TEST_KERNEL_RV := \
	$(BUILD_DIR)/tests/kernel-vfs-recovery-rv
FILES_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-files-rv
FILES_PARTIAL_WRITE_TEST_KERNEL_RV := \
	$(BUILD_DIR)/tests/kernel-files-partial-write-rv
SV39_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-sv39-rv
SV39_FAULT_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-sv39-fault-rv
STACK_GUARD_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-stack-guard-rv
MM_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-mm-rv
MM_FATAL_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-mm-fatal-rv
VMA_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-vma-rv
UACCESS_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-uaccess-rv
ROOT_INIT_PROGRAM_RV := $(BUILD_DIR)/tests/user/root-init-rv
ELF_RWX_PROGRAM_RV := $(BUILD_DIR)/tests/user/elf-rwx-rv
ROOT_ORPHAN_PROGRAM_RV := $(BUILD_DIR)/tests/user/root-orphan-rv
UACCESS_OOM_PROGRAM_RV := $(BUILD_DIR)/tests/user/uaccess-oom-rv
ROOT_EXEC_STAGE2_RV := $(BUILD_DIR)/tests/user/root-exec-stage2-rv
ROOT_EXEC_STAGE3_RV := $(BUILD_DIR)/tests/user/root-exec-stage3-rv
ROOT_EXEC_STAGE3_OOM_RV := \
	$(BUILD_DIR)/tests/user/root-exec-stage3-oom-rv
DEMAND_PAGE_OOM_TEST_KERNEL_RV := \
	$(BUILD_DIR)/tests/kernel-demand-page-oom-rv
ROOT_BOOT_CLEANUP_TEST_KERNEL_RV := \
	$(BUILD_DIR)/tests/kernel-root-boot-cleanup-rv
IGB_RX_TEST_KERNEL_RV := $(BUILD_DIR)/tests/kernel-igb-rx-rv
IGB_RX_TEST_INIT_RV := $(BUILD_DIR)/tests/user/igb-rx-init-rv

# 无根模块测试复用生产运行时，由各目标追加测试入口。
TEST_RUNTIME_C_SOURCES := $(filter-out arch/riscv/smp.c arch/riscv/smp_sync.c arch/riscv/root_boot.c \
    kernel/main.c kernel/boot_memory.c,\
    $(C_SOURCES))
TEST_RUNTIME_ASM_SOURCES := $(filter-out arch/riscv/secondary.S,$(ASM_SOURCES))
TEST_RUNTIME_OBJECTS := \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(TEST_RUNTIME_C_SOURCES)) \
	$(patsubst %.S,$(BUILD_DIR)/%.o,$(TEST_RUNTIME_ASM_SOURCES))
PAGE_TEST_C_SOURCES := \
	tests/riscv/physical_page_cases.c \
	tests/riscv/physical_page_main.c
PAGE_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(PAGE_TEST_C_SOURCES))
BLOCK_TEST_C_SOURCES := \
	tests/riscv/block_main.c
BLOCK_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(BLOCK_TEST_C_SOURCES))
VFS_TEST_C_SOURCES := \
	tests/riscv/vfs_main.c
VFS_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(VFS_TEST_C_SOURCES))
VFS_RECOVERY_TEST_MAIN_OBJECT := \
	$(BUILD_DIR)/tests/riscv/vfs_recovery_main.o
VFS_RECOVERY_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(VFS_RECOVERY_TEST_MAIN_OBJECT)
FILES_TEST_C_SOURCES := \
	tests/riscv/files_main.c
FILES_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(FILES_TEST_C_SOURCES))
FILES_PARTIAL_WRITE_TEST_MAIN_OBJECT := \
	$(BUILD_DIR)/tests/riscv/files_partial_write_main.o
FILES_PARTIAL_WRITE_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(FILES_PARTIAL_WRITE_TEST_MAIN_OBJECT)
SV39_TEST_C_SOURCES := \
	tests/riscv/direct_map_cases.c \
	tests/riscv/sv39_cases.c \
	tests/riscv/sv39_main.c
SV39_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(SV39_TEST_C_SOURCES))
SV39_FAULT_TEST_C_SOURCES := \
	kernel/boot_memory.c \
	tests/riscv/sv39_fault_main.c
SV39_FAULT_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(SV39_FAULT_TEST_C_SOURCES))
STACK_GUARD_TEST_C_SOURCES := \
	kernel/boot_memory.c \
	tests/riscv/stack_guard_main.c
STACK_GUARD_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(STACK_GUARD_TEST_C_SOURCES))
MM_TEST_C_SOURCES := \
	tests/riscv/mm_cases.c \
	tests/riscv/mm_cases_main.c
MM_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(MM_TEST_C_SOURCES))
MM_FATAL_TEST_OBJECTS := \
	$(filter-out $(BUILD_DIR)/tests/riscv/mm_cases_main.o,$(MM_TEST_OBJECTS)) \
	$(BUILD_DIR)/tests/riscv/mm_fatal_main.o
VMA_TEST_C_SOURCES := \
	tests/riscv/vma_cases.c \
	tests/riscv/vma_cases_main.c
VMA_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(VMA_TEST_C_SOURCES))
UACCESS_TEST_C_SOURCES := \
	tests/riscv/pin_observation.c \
	tests/riscv/uaccess_cases.c \
	tests/riscv/uaccess_main.c
UACCESS_TEST_OBJECTS := \
	$(TEST_RUNTIME_OBJECTS) \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(UACCESS_TEST_C_SOURCES))
ROOT_INIT_PROGRAM_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/root_init.o
ROOT_ORPHAN_PROGRAM_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/root_orphan_init.o
UACCESS_OOM_PROGRAM_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/uaccess_oom.o
ROOT_EXEC_STAGE2_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/root_exec_stage2.o
ROOT_EXEC_STAGE3_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/root_exec_stage3.o
ROOT_EXEC_STAGE3_OOM_OBJECT_RV := \
	$(BUILD_DIR)/tests/user/root_exec_stage3_oom.o
DEMAND_PAGE_OOM_TEST_OBJECT_RV := \
	$(BUILD_DIR)/tests/riscv/demand_page_oom.o
ROOT_BOOT_CLEANUP_TEST_OBJECT_RV := \
	$(BUILD_DIR)/tests/riscv/root_boot_cleanup_boot.o
IGB_RX_TEST_OBJECTS_RV := \
	$(BUILD_DIR)/tests/riscv/igb_rx_fixture.o
RV_TEST_DEPS := \
	$(PAGE_TEST_OBJECTS:.o=.d) \
	$(BLOCK_TEST_OBJECTS:.o=.d) \
	$(VFS_TEST_OBJECTS:.o=.d) \
	$(VFS_RECOVERY_TEST_MAIN_OBJECT:.o=.d) \
	$(FILES_TEST_OBJECTS:.o=.d) \
	$(FILES_PARTIAL_WRITE_TEST_MAIN_OBJECT:.o=.d) \
	$(SV39_TEST_OBJECTS:.o=.d) \
	$(SV39_FAULT_TEST_OBJECTS:.o=.d) \
	$(STACK_GUARD_TEST_OBJECTS:.o=.d) \
	$(MM_TEST_OBJECTS:.o=.d) \
	$(MM_FATAL_TEST_OBJECTS:.o=.d) \
	$(VMA_TEST_OBJECTS:.o=.d) \
	$(UACCESS_TEST_OBJECTS:.o=.d) \
	$(ROOT_INIT_PROGRAM_OBJECT_RV:.o=.d) \
	$(UACCESS_OOM_PROGRAM_OBJECT_RV:.o=.d) \
	$(ROOT_EXEC_STAGE2_OBJECT_RV:.o=.d) \
	$(ROOT_EXEC_STAGE3_OBJECT_RV:.o=.d) \
	$(ROOT_EXEC_STAGE3_OOM_OBJECT_RV:.o=.d) \
	$(DEMAND_PAGE_OOM_TEST_OBJECT_RV:.o=.d) \
	$(ROOT_BOOT_CLEANUP_TEST_OBJECT_RV:.o=.d) \
	$(IGB_RX_TEST_OBJECTS_RV:.o=.d)
-include $(RV_TEST_DEPS)

.PHONY: \
	test-root-init-riscv test-demand-page-riscv \
	test-root-boot-cleanup-riscv \
	test-uaccess-oom-riscv \
	test-files-riscv \
	test-files-partial-write-riscv \
	test-lwext4-host test-lwext4-recovery-host test-lwext4-rename-host \
	test-block-riscv test-page-riscv test-vfs-riscv \
	test-riscv \
	test-sv39-fault-riscv test-sv39-riscv test-stack-guard-riscv \
	test-mm-riscv \
	test-uaccess-riscv test-vma-riscv

test-init-config-riscv:
	python3 tests/riscv/init-config.py

test-lwext4-host:
	./tests/host/lwext4.sh

.PHONY: test-lwext4-instances-host
test-lwext4-instances-host:
	sh tests/host/lwext4-instances.sh

test-lwext4-rename-host:
	sh tests/host/lwext4-rename.sh

.PHONY: test-lwext4-metadata-host
test-lwext4-metadata-host:
	sh tests/host/lwext4-metadata.sh

.PHONY: test-lwext4-extent-host
test-lwext4-extent-host:
	sh tests/host/lwext4-metadata.sh extent

.PHONY: test-lwext4-checksum-host
test-lwext4-checksum-host:
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -DCONFIG_USE_DEFAULT_CFG=1 -Ithird_party/lwext4/include tests/host/lwext4_checksum.c third_party/lwext4/src/ext4_crc32.c -o build/host/lwext4-checksum
	build/host/lwext4-checksum
	python3 -B tests/userland/lwext4-checksum-read-host.py

.PHONY: test-string-host
test-string-host:
	sh tests/host/string.sh

.PHONY: test-lwext4-cache-host
.PHONY: test-lwext4-deep-truncate-host
test-lwext4-deep-truncate-host:
	sh tests/host/lwext4-deep-truncate.sh

.PHONY: test-lwext4-batch-read-host
test-lwext4-batch-read-host:
	sh tests/host/lwext4-batch-read.sh

.PHONY: test-lwext4-exclusion-host
test-lwext4-exclusion-host:
	sh tests/host/lwext4-exclusion.sh

.PHONY: test-lwext4-payload-host test-lwext4-memory-owner-host
test-lwext4-payload-host:
	sh tests/host/lwext4-payload.sh

test-lwext4-memory-owner-host:
	sh tests/host/lwext4-memory-owner.sh

test-lwext4-cache-host: test-lwext4-exclusion-host test-lwext4-payload-host test-lwext4-memory-owner-host
	sh tests/host/lwext4-cache.sh

.PHONY: test-lwext4-group-host
test-lwext4-group-host:
	sh tests/host/lwext4-group.sh

.PHONY: test-lwext4-operation-host test-lwext4-port-host test-lwext4-parallel-host test-ext4-backend-parallel-host
test-lwext4-operation-host:
	sh tests/host/lwext4-operation.sh

test-lwext4-port-host:
	sh tests/host/lwext4-port.sh

test-lwext4-parallel-host: test-lwext4-operation-host test-lwext4-port-host
	sh tests/host/lwext4-parallel.sh

test-ext4-backend-parallel-host:
	sh tests/host/ext4-backend-parallel.sh
	sh tests/host/namespace-parallel.sh
	sh tests/host/ext4-namespace-parallel.sh

.PHONY: test-ext4-timestamps-host
test-ext4-timestamps-host:
	sh tests/host/ext4-timestamps.sh

JOURNAL_GROUP_KERNEL := $(BUILD_DIR)/tests/kernel-journal-group-rv
JOURNAL_GROUP_RUNTIME_OBJECTS := $(filter-out $(BUILD_DIR)/fs/ext4_backend.o,$(TEST_RUNTIME_OBJECTS)) \
    $(BUILD_DIR)/tests/riscv/journal_group_backend.o
$(BUILD_DIR)/tests/riscv/journal_group_main.o: CPPFLAGS += -Ifs/lwext4_config -Ithird_party/lwext4/include -DCONFIG_USE_DEFAULT_CFG=0
$(BUILD_DIR)/tests/riscv/journal_group_backend.o: CPPFLAGS += -Ifs/lwext4_config -Ithird_party/lwext4/include -DCONFIG_USE_DEFAULT_CFG=0 -Dkernel_time_monotonic_ns=journal_group_time_monotonic_ns
$(BUILD_DIR)/tests/riscv/journal_group_backend.o: fs/ext4_backend.c $(BUILD_DIR)/generated/cost-config.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@
-include $(BUILD_DIR)/tests/riscv/journal_group_main.d
-include $(BUILD_DIR)/tests/riscv/journal_group_backend.d
$(JOURNAL_GROUP_KERNEL): $(JOURNAL_GROUP_RUNTIME_OBJECTS) $(BUILD_DIR)/tests/riscv/journal_group_main.o arch/riscv/linker.ld
	$(CC) -Wl,--defsym=__boaros_test_link_physical=1 $(LDFLAGS) -Wl,--wrap=kernel_wait_prepare -o $@ $(JOURNAL_GROUP_RUNTIME_OBJECTS) $(BUILD_DIR)/tests/riscv/journal_group_main.o
.PHONY: test-journal-group-riscv
test-journal-group-riscv: $(JOURNAL_GROUP_KERNEL)
	python3 -B tests/riscv/journal-group.py --kernel $< --qemu $(QEMU_RISCV64)
	python3 -B tests/riscv/journal-group.py --kernel $< --qemu $(QEMU_RISCV64) --nojournal

# Real volatile-storage power cuts, separate from normal QEMU shutdown tests.
test-lwext4-recovery-host:
	sh tests/host/lwext4-journal.sh
	sh tests/host/lwext4-ordered.sh
	sh tests/host/lwext4-orphan.sh
	sh tests/host/lwext4-truncate.sh
	sh tests/host/lwext4-recovery.sh
	sh tests/host/lwext4-reclaim.sh

$(PAGE_TEST_KERNEL_RV): $(PAGE_TEST_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,-Map,$(BUILD_DIR)/tests/kernel-page-rv.map \
		-o $@ $(PAGE_TEST_OBJECTS)

$(BLOCK_TEST_KERNEL_RV): $(BLOCK_TEST_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,-Map,$(BUILD_DIR)/tests/kernel-block-rv.map \
		-o $@ $(BLOCK_TEST_OBJECTS)

$(VFS_TEST_KERNEL_RV): $(VFS_TEST_OBJECTS) arch/riscv/linker.ld tests/build.mk
	$(CC) -Wl,--defsym=__boaros_test_link_physical=1 $(LDFLAGS) \
		-Wl,--wrap=ext4_orphan_free -Wl,--wrap=ext4_fclose -Wl,--wrap=kernel_heap_allocate \
		-Wl,--wrap=ext4_journal_start,--wrap=ext4_journal_start_clean \
		-Wl,--wrap=ext4_user_calloc -Wl,--wrap=ext4_mode_set -Wl,--wrap=kernel_rwlock_write \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-vfs-rv.map \
		-o $@ $(VFS_TEST_OBJECTS)

$(BUILD_DIR)/tests/riscv/vfs_main.o: CPPFLAGS += $(LWEXT4_CPPFLAGS)

$(VFS_RECOVERY_TEST_KERNEL_RV): $(VFS_RECOVERY_TEST_OBJECTS) \
		arch/riscv/linker.ld tests/build.mk
	$(CC) -Wl,--defsym=__boaros_test_link_physical=1 $(LDFLAGS) \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-vfs-recovery-rv.map \
		-o $@ $(VFS_RECOVERY_TEST_OBJECTS)

$(VFS_RECOVERY_TEST_MAIN_OBJECT): tests/riscv/vfs_main.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DVFS_EXPECT_RECOVERY \
		-MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(SV39_TEST_KERNEL_RV): $(SV39_TEST_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,-Map,$(BUILD_DIR)/tests/kernel-sv39-rv.map \
		-o $@ $(SV39_TEST_OBJECTS)

$(SV39_FAULT_TEST_KERNEL_RV): $(SV39_FAULT_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-sv39-fault-rv.map \
		-o $@ $(SV39_FAULT_TEST_OBJECTS)

$(STACK_GUARD_TEST_KERNEL_RV): $(STACK_GUARD_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-stack-guard-rv.map \
		-o $@ $(STACK_GUARD_TEST_OBJECTS)

$(MM_TEST_KERNEL_RV): $(MM_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_copy_to_user -Wl,-Map,$(BUILD_DIR)/tests/kernel-mm-rv.map \
		-o $@ $(MM_TEST_OBJECTS)

$(MM_FATAL_TEST_KERNEL_RV): $(MM_FATAL_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_copy_to_user -Wl,-Map,$(BUILD_DIR)/tests/kernel-mm-fatal-rv.map \
		-o $@ $(MM_FATAL_TEST_OBJECTS)

$(VMA_TEST_KERNEL_RV): $(VMA_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_heap_resize \
		-Wl,--wrap=physical_page_allocate \
		-Wl,--wrap=riscv_sv39_current_satp \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-vma-rv.map \
		-o $@ $(VMA_TEST_OBJECTS)

$(UACCESS_TEST_KERNEL_RV): $(UACCESS_TEST_OBJECTS) \
		arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_mm_pin_user_page,--wrap=kernel_mm_pin_user_pair \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-uaccess-rv.map \
		-o $@ $(UACCESS_TEST_OBJECTS)

$(FILES_TEST_KERNEL_RV): $(FILES_TEST_OBJECTS) arch/riscv/linker.ld
	$(CC) -Wl,--defsym=__boaros_test_link_physical=1 $(LDFLAGS) \
		-Wl,--wrap=kernel_open_file_prepare_mapping_page \
		-Wl,--wrap=kernel_open_file_release \
		-Wl,--wrap=kernel_heap_allocate \
		-Wl,--wrap=kernel_heap_allocate_zeroed \
		-Wl,--wrap=physical_page_allocate \
		-Wl,--wrap=virt_uart_rx_ready \
		-Wl,--wrap=virt_uart_getc \
		-Wl,--wrap=riscv_sv39_current_satp \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-files-rv.map \
		-o $@ $(FILES_TEST_OBJECTS)

$(FILES_PARTIAL_WRITE_TEST_KERNEL_RV): \
		$(FILES_PARTIAL_WRITE_TEST_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_open_file_prepare_mapping_page \
		-Wl,--wrap=kernel_open_file_release \
		-Wl,--wrap=kernel_heap_allocate_zeroed \
		-Wl,--wrap=physical_page_allocate \
		-Wl,--wrap=riscv_sv39_current_satp \
		-Wl,--wrap=ext4_fpwrite_batch \
		-Wl,--wrap=ext4_file_sync_metadata_prepare \
		-Wl,--wrap=kernel_lock_release \
		-Wl,--wrap=ext4_ftruncate \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-files-partial-write-rv.map \
		-o $@ $(FILES_PARTIAL_WRITE_TEST_OBJECTS)

$(FILES_PARTIAL_WRITE_TEST_MAIN_OBJECT): tests/riscv/files_main.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(LWEXT4_CPPFLAGS) $(CFLAGS) \
		-DFILES_PARTIAL_WRITE_TEST -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_INIT_PROGRAM_OBJECT_RV): tests/riscv/root_init.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_INIT_PROGRAM_RV): $(ROOT_INIT_PROGRAM_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(ROOT_INIT_PROGRAM_OBJECT_RV)

$(ROOT_ORPHAN_PROGRAM_OBJECT_RV): tests/riscv/root_orphan_init.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_ORPHAN_PROGRAM_RV): $(ROOT_ORPHAN_PROGRAM_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(ROOT_ORPHAN_PROGRAM_OBJECT_RV)

$(UACCESS_OOM_PROGRAM_OBJECT_RV): tests/riscv/uaccess_oom.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(UACCESS_OOM_PROGRAM_RV): $(UACCESS_OOM_PROGRAM_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(UACCESS_OOM_PROGRAM_OBJECT_RV)

$(ROOT_EXEC_STAGE2_OBJECT_RV): tests/riscv/root_exec_stage.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -DROOT_EXEC_STAGE=2 \
		-MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_EXEC_STAGE3_OBJECT_RV): tests/riscv/root_exec_stage.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -DROOT_EXEC_STAGE=3 \
		-MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_EXEC_STAGE3_OOM_OBJECT_RV): tests/riscv/root_exec_stage.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -DROOT_EXEC_STAGE=3 \
		-DROOT_FAULT_WAIT_STATUS=9 -DROOT_FAULT_INJECT_OOM=1 \
		-MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(ROOT_EXEC_STAGE2_RV): $(ROOT_EXEC_STAGE2_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(ROOT_EXEC_STAGE2_OBJECT_RV)

$(ROOT_EXEC_STAGE3_RV): $(ROOT_EXEC_STAGE3_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(ROOT_EXEC_STAGE3_OBJECT_RV)

$(ROOT_EXEC_STAGE3_OOM_RV): $(ROOT_EXEC_STAGE3_OOM_OBJECT_RV) \
		tests/riscv/user_elf.ld
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none \
		-Wl,--gc-sections -o $@ $(ROOT_EXEC_STAGE3_OOM_OBJECT_RV)

$(DEMAND_PAGE_OOM_TEST_KERNEL_RV): $(OBJECTS) \
		$(DEMAND_PAGE_OOM_TEST_OBJECT_RV) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) \
		-Wl,--wrap=kernel_scheduler_resolve_current_user_fault \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-demand-page-oom-rv.map \
		-o $@ $(OBJECTS) $(DEMAND_PAGE_OOM_TEST_OBJECT_RV)

$(ROOT_BOOT_CLEANUP_TEST_KERNEL_RV): $(OBJECTS) \
		$(ROOT_BOOT_CLEANUP_TEST_OBJECT_RV) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_fs_context_create \
		-Wl,--wrap=kernel_block_write_at \
		-Wl,--wrap=riscv_root_boot_cleanup \
		-Wl,-Map,$(BUILD_DIR)/tests/kernel-root-boot-cleanup-rv.map \
		-o $@ $(OBJECTS) $(ROOT_BOOT_CLEANUP_TEST_OBJECT_RV)

$(IGB_RX_TEST_KERNEL_RV): $(OBJECTS) $(IGB_RX_TEST_OBJECTS_RV) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_nvme_bus_start \
		-o $@ $(OBJECTS) $(IGB_RX_TEST_OBJECTS_RV)

$(IGB_RX_TEST_INIT_RV): tests/riscv/igb_rx_init.S tests/riscv/user_elf.ld
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
		-T tests/riscv/user_elf.ld -Wl,--build-id=none -o $@ $<

.NOTPARALLEL: test-riscv
test-riscv: test-page-riscv \
	test-block-riscv test-vfs-riscv test-files-riscv \
	test-files-partial-write-riscv \
	test-elf-rwx-riscv \
	test-mm-riscv test-vma-riscv test-uaccess-riscv \
	test-sv39-riscv test-sv39-fault-riscv test-stack-guard-riscv \
	test-root-init-riscv test-root-orphan-riscv \
	test-uaccess-oom-riscv \
	test-demand-page-riscv test-root-boot-cleanup-riscv

test-page-riscv: $(PAGE_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) PAGE_TEST_KERNEL_RV=$< \
		./tests/riscv/page.sh

test-block-riscv: $(BLOCK_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) BLOCK_TEST_KERNEL_RV=$< \
		./tests/riscv/block.sh

test-vfs-riscv: $(VFS_TEST_KERNEL_RV) $(VFS_RECOVERY_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) \
		VFS_TEST_KERNEL_RV=$(VFS_TEST_KERNEL_RV) \
		VFS_RECOVERY_TEST_KERNEL_RV=$(VFS_RECOVERY_TEST_KERNEL_RV) \
		./tests/riscv/vfs.sh

test-files-riscv: $(FILES_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) FILES_TEST_KERNEL_RV=$< \
		./tests/riscv/files.sh

test-files-partial-write-riscv: $(FILES_PARTIAL_WRITE_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) \
		FILES_TEST_KERNEL_RV=$< FILES_TEST_READONLY=off \
		FILES_TEST_EXPECT_CONSOLE_WRITES=0 \
		FILES_TEST_SUCCESS_MARKER='BoarOS: process files partial write tests passed' \
		./tests/riscv/files.sh

MUSL_TARBALL := references/musl/musl-1.2.5.tar.gz
MUSL_ROOT := $(BUILD_DIR)/musl-root
MUSL_STAMP := $(MUSL_ROOT)/.shared-built
MUSL_LDSO := $(MUSL_ROOT)/lib/ld-musl-riscv64.so.1
SQLITE_ARCHIVE := references/sqlite/sqlite-amalgamation-3530400.zip
SQLITE_SOURCE := $(BUILD_DIR)/sqlite/sqlite-amalgamation-3530400/sqlite3.c
SQLITE_ROLLBACK_RV := $(BUILD_DIR)/tests/user/sqlite-rollback-rv
SQLITE_CLI_STATIC_RV := $(BUILD_DIR)/tests/user/sqlite3-static-rv
SQLITE_CLI_DYNAMIC_RV := $(BUILD_DIR)/tests/user/sqlite3-dynamic-rv
SQLITE_CLI_INIT_RV := $(BUILD_DIR)/tests/user/sqlite-cli-init-rv
SQLITE_RECOVERY_RV := $(BUILD_DIR)/tests/user/sqlite-recovery-rv
SQLITE_WAL_RV := $(BUILD_DIR)/tests/user/sqlite-wal-rv
LOCK_LIFECYCLE_RV := $(BUILD_DIR)/tests/user/record-lock-lifecycle-rv
OFFLINE_C_RV := $(BUILD_DIR)/tests/user/offline-c-rv

$(SQLITE_SOURCE): $(SQLITE_ARCHIVE)
	@mkdir -p $(BUILD_DIR)/sqlite
	unzip -oq $< -d $(BUILD_DIR)/sqlite
	@test -f $@ && test -f $(dir $@)/shell.c
	@touch $@ $(dir $@)/shell.c

$(SQLITE_ROLLBACK_RV): tests/workloads/sqlite/rollback.c $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread \
		-I$(dir $(SQLITE_SOURCE)) -o $@ $< $(SQLITE_SOURCE) -ldl

$(SQLITE_CLI_STATIC_RV): $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread \
		-o $@ $(dir $(SQLITE_SOURCE))/shell.c $(SQLITE_SOURCE) -ldl

$(SQLITE_CLI_DYNAMIC_RV): $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -fPIE -pie -O2 -pthread \
		-Wl,--dynamic-linker=/lib/ld-musl-riscv64.so.1 \
		-o $@ $(dir $(SQLITE_SOURCE))/shell.c $(SQLITE_SOURCE) -ldl

$(SQLITE_CLI_INIT_RV): tests/workloads/sqlite/cli_init.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -o $@ $<

$(SQLITE_RECOVERY_RV): tests/workloads/sqlite/recovery.c $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread \
		-I$(dir $(SQLITE_SOURCE)) -o $@ $< $(SQLITE_SOURCE) -ldl

$(SQLITE_WAL_RV): tests/workloads/sqlite/wal.c $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread \
		-I$(dir $(SQLITE_SOURCE)) -o $@ $< $(SQLITE_SOURCE) -ldl

.PHONY: test-sqlite-wal-riscv
test-sqlite-wal-riscv: $(SQLITE_WAL_RV) $(KERNEL_RV)
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-wal.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_WAL_RV) \
		--qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)

$(LOCK_LIFECYCLE_RV): tests/workloads/locks/lifecycle.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread -o $@ $<

$(OFFLINE_C_RV): tests/workloads/toolchain/offline_c.c tests/workloads/toolchain/offline_poweroff.h $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -o $@ $<

.PHONY: prepare-offline-c-toolchain test-offline-c-baseline-riscv test-offline-c-riscv
prepare-offline-c-toolchain:
	python3 tests/workloads/toolchain/prepare_alpine.py

test-offline-c-baseline-riscv: $(OFFLINE_C_RV) $(KERNEL_RV)
	PYTHONDONTWRITEBYTECODE=1 python3 tests/userland/offline-c.py \
		--kernel $(KERNEL_RV) --program $(OFFLINE_C_RV) \
		$(if $(OFFLINE_C_LINUX_KERNEL),--linux-kernel $(OFFLINE_C_LINUX_KERNEL)) \
		--qemu $(QEMU_RISCV64) --expect-first-failure preprocess:exec:2

test-offline-c-riscv: $(OFFLINE_C_RV) $(KERNEL_RV) prepare-offline-c-toolchain
	PYTHONDONTWRITEBYTECODE=1 python3 tests/userland/offline-c.py \
		--kernel $(KERNEL_RV) --program $(OFFLINE_C_RV) \
		$(if $(OFFLINE_C_LINUX_KERNEL),--linux-kernel $(OFFLINE_C_LINUX_KERNEL)) \
		--qemu $(QEMU_RISCV64) \
		--toolchain-tree build/offline-c/alpine-tree

.PHONY: test-offline-c-tmpfs-riscv
test-offline-c-tmpfs-riscv: $(OFFLINE_C_RV) $(KERNEL_RV) prepare-offline-c-toolchain
	PYTHONDONTWRITEBYTECODE=1 python3 tests/userland/offline-c.py \
		--kernel $(KERNEL_RV) --program $(OFFLINE_C_RV) --tmpfs \
		$(if $(OFFLINE_C_LINUX_KERNEL),--linux-kernel $(OFFLINE_C_LINUX_KERNEL)) \
		--qemu $(QEMU_RISCV64) \
		--toolchain-tree build/offline-c/alpine-tree

.PHONY: test-sqlite-rollback-riscv
test-sqlite-rollback-riscv: $(SQLITE_ROLLBACK_RV) $(SQLITE_CLI_STATIC_RV) $(SQLITE_CLI_DYNAMIC_RV) $(SQLITE_CLI_INIT_RV) $(MUSL_LDSO) $(KERNEL_RV)
	SQLITE_ROLLBACK_RV=$(SQLITE_ROLLBACK_RV) \
	SQLITE_CLI_STATIC_RV=$(SQLITE_CLI_STATIC_RV) \
	SQLITE_CLI_DYNAMIC_RV=$(SQLITE_CLI_DYNAMIC_RV) \
	SQLITE_CLI_INIT_RV=$(SQLITE_CLI_INIT_RV) MUSL_LDSO=$(MUSL_LDSO) \
	SQLITE_SUPERVISOR_CC=$(CC) QEMU_RISCV64=$(QEMU_RISCV64) \
		./tests/riscv/sqlite-rollback.sh $(TEST_MEMORY_ARGS)
REAL_USERLAND_RV := $(BUILD_DIR)/tests/user/real-userland-rv
PTHREAD_USERLAND_RV := $(BUILD_DIR)/tests/user/pthread-userland-rv
PTHREAD_TLS_DSO_RV := $(BUILD_DIR)/tests/user/libboaros-tls.so

$(MUSL_STAMP): $(MUSL_TARBALL)
	@mkdir -p $(BUILD_DIR)/musl-src
	rm -rf $(BUILD_DIR)/musl-src/musl-1.2.5 $(MUSL_ROOT)
	tar -C $(BUILD_DIR)/musl-src -xzf $<
	cd $(BUILD_DIR)/musl-src/musl-1.2.5 && \
		CC=riscv64-linux-gnu-gcc AR=riscv64-linux-gnu-ar \
		RANLIB=riscv64-linux-gnu-ranlib ./configure \
			--target=riscv64-linux-musl \
			--prefix=$(abspath $(MUSL_ROOT)) \
			--syslibdir=$(abspath $(MUSL_ROOT))/lib && \
		make && make install
	touch $@

$(MUSL_LDSO): $(MUSL_STAMP)
	@test -f $@

MUSL_GCC_FLAGS ?= $(shell $(MUSL_ROOT)/bin/musl-gcc -fno-link-libatomic -E -x c /dev/null >/dev/null 2>&1 && echo -fno-link-libatomic)

$(REAL_USERLAND_RV): tests/userland/real.c tests/userland/truncate.h tests/userland/timestamps.h tests/userland/sync.h tests/userland/namespace.h tests/userland/metadata.h tests/userland/shared_mapping.h tests/userland/shared_futex.h tests/userland/tmpfs.h tests/userland/sysv_shm.h tests/userland/fault_signals.h tests/userland/write_operations.h $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 \
		-o $@ $<

$(PTHREAD_USERLAND_RV): tests/userland/pthread.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -fPIE -pie -O2 -pthread \
		-Wl,--dynamic-linker=/lib/ld-musl-riscv64.so.1 \
		-o $@ $< -ldl -lc

$(PTHREAD_TLS_DSO_RV): tests/userland/tls_dso.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -fPIC -shared -O2 \
		-Wl,-soname,libboaros-tls.so \
		-o $@ $< -lc

.PHONY: test-userland-riscv
test-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) \
		$(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO) kernel-rv
	QEMU_RISCV64=$(QEMU_RISCV64) REAL_USERLAND_RV=$(REAL_USERLAND_RV) \
		PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		./tests/riscv/userland.sh

.PHONY: test-glibc-riscv
test-glibc-riscv: $(KERNEL_RV)
	PYTHONDONTWRITEBYTECODE=1 python3 tests/userland/glibc/run.py \
		--kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64)

test-root-init-riscv: $(KERNEL_RV) $(ROOT_INIT_PROGRAM_RV) \
		$(ROOT_EXEC_STAGE2_RV) $(ROOT_EXEC_STAGE3_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		KERNEL_RV=$(KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(ROOT_INIT_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_RV) \
		./tests/riscv/root-init.sh
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		VIRTIO_MMIO_FORCE_LEGACY=false \
		KERNEL_RV=$(KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(ROOT_INIT_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_RV) \
		./tests/riscv/root-init.sh

MULTI_MOUNT_RV := $(BUILD_DIR)/tests/user/multi-mount-rv
MULTI_MOUNT_READONLY_RV := $(BUILD_DIR)/tests/user/multi-mount-readonly-rv

$(MULTI_MOUNT_RV): tests/userland/multi_mount.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror -o $@ $<

$(MULTI_MOUNT_READONLY_RV): tests/userland/multi_mount.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -DREAD_ONLY_BOOT=1 -static -O2 -Wall -Wextra -Werror -o $@ $<

.PHONY: test-root-multi-block-riscv
test-root-multi-block-riscv: $(KERNEL_RV) $(MULTI_MOUNT_RV) $(MULTI_MOUNT_READONLY_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		KERNEL_RV=$(KERNEL_RV) MULTI_MOUNT_RV=$(MULTI_MOUNT_RV) \
		MULTI_MOUNT_READONLY_RV=$(MULTI_MOUNT_READONLY_RV) \
		./tests/riscv/root-multi-block.sh

.PHONY: test-root-orphan-riscv
test-root-orphan-riscv: $(KERNEL_RV) $(ROOT_ORPHAN_PROGRAM_RV) \
		$(ROOT_EXEC_STAGE2_RV) $(ROOT_EXEC_STAGE3_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		KERNEL_RV=$(KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(ROOT_ORPHAN_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_RV) \
		./tests/riscv/root-init.sh

test-uaccess-oom-riscv: $(KERNEL_RV) $(UACCESS_OOM_PROGRAM_RV) \
		$(ROOT_EXEC_STAGE2_RV) $(ROOT_EXEC_STAGE3_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=64M \
		VIRTIO_MMIO_FORCE_LEGACY=false \
		KERNEL_RV=$(KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(UACCESS_OOM_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_RV) \
		./tests/riscv/uaccess-oom.sh

test-demand-page-riscv: test-root-init-riscv \
		$(DEMAND_PAGE_OOM_TEST_KERNEL_RV) $(ROOT_INIT_PROGRAM_RV) \
		$(ROOT_EXEC_STAGE2_RV) $(ROOT_EXEC_STAGE3_RV) \
		$(ROOT_EXEC_STAGE3_OOM_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		KERNEL_RV=$(DEMAND_PAGE_OOM_TEST_KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(ROOT_INIT_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_OOM_RV) \
		./tests/riscv/root-init.sh

.PHONY: test-igb-rx-riscv
test-igb-rx-riscv: $(IGB_RX_TEST_KERNEL_RV) $(IGB_RX_TEST_INIT_RV)
	python3 tests/userland/igb-rx.py --qemu $(QEMU_RISCV64) --kernel $< --program $(IGB_RX_TEST_INIT_RV)

test-root-boot-cleanup-riscv: $(ROOT_BOOT_CLEANUP_TEST_KERNEL_RV) \
		$(ROOT_INIT_PROGRAM_RV) $(ROOT_EXEC_STAGE2_RV) \
		$(ROOT_EXEC_STAGE3_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$(QEMU_MEMORY) \
		KERNEL_RV=$(ROOT_BOOT_CLEANUP_TEST_KERNEL_RV) \
		ROOT_INIT_PROGRAM_RV=$(ROOT_INIT_PROGRAM_RV) \
		ROOT_EXEC_STAGE2_RV=$(ROOT_EXEC_STAGE2_RV) \
		ROOT_EXEC_STAGE3_RV=$(ROOT_EXEC_STAGE3_RV) \
		ROOT_BOOT_ERROR_STATUS=0xb \
		./tests/riscv/root-init.sh

test-mm-riscv: $(MM_TEST_KERNEL_RV) $(MM_FATAL_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) MM_TEST_KERNEL_RV=$< \
		./tests/riscv/mm.sh
	QEMU_RISCV64=$(QEMU_RISCV64) \
		MM_FATAL_TEST_KERNEL_RV=$(MM_FATAL_TEST_KERNEL_RV) \
		./tests/riscv/mm-fatal.sh

test-vma-riscv: $(VMA_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) VMA_TEST_KERNEL_RV=$< \
		./tests/riscv/vma.sh

test-uaccess-riscv: $(UACCESS_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) UACCESS_TEST_KERNEL_RV=$< \
		./tests/riscv/uaccess.sh

test-sv39-riscv: $(SV39_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) SV39_TEST_KERNEL_RV=$< \
		./tests/riscv/sv39.sh

test-sv39-fault-riscv: $(SV39_FAULT_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) SV39_FAULT_TEST_KERNEL_RV=$< \
		./tests/riscv/sv39-fault.sh

test-stack-guard-riscv: $(STACK_GUARD_TEST_KERNEL_RV)
	QEMU_RISCV64=$(QEMU_RISCV64) STACK_GUARD_TEST_KERNEL_RV=$< \
		./tests/riscv/stack-guard.sh

.PHONY: test-riscv-timer-host
test-riscv-timer-host:
	python3 -B tests/host/riscv_timer_events.py

.PHONY: test-allocator-release-host
HOST_LWIP_PORT := build/host/lwip-port$(if $(LOOPBACK_TCP_MSS),-$(LOOPBACK_TCP_MSS))
$(HOST_LWIP_PORT): tests/host/lwip_port_test.c tests/host/lwip_shared_payload.h tests/host/lwip_receive_policy.h \
		tests/host/lwip_initial_namespace.h \
		third_party/lwip/src/include/lwip/priv/tcp_priv.h \
		net/lwip_port/include/lwipopts.h \
		net/lwip_port/port.c $(filter third_party/lwip/%,$(LWIP_SOURCES))
	@mkdir -p $(dir $@)
	cc -std=c11 -Wall -Wextra -Werror $(LWIP_CPPFLAGS) -idirafter include \
		tests/host/lwip_port_test.c net/lwip_port/port.c \
		$(filter third_party/lwip/%,$(LWIP_SOURCES)) -o $@

.PHONY: test-lwip-host
test-lwip-host: $(HOST_LWIP_PORT)
	$<
	python3 -B tests/host/network_owner.py --case all

HOST_CPU_SOURCES := kernel/cpu.c kernel/raw_lock.c tests/host/cpu_context.c

test-allocator-release-host:
	@mkdir -p build/host
	@for shift in 12 14; do \
		cc -std=c11 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/random -Iinclude \
			tests/host/allocator_release.c kernel/physical_page.c $(HOST_CPU_SOURCES) mm/heap.c -o build/host/allocator-release-$$shift && \
		build/host/allocator-release-$$shift || exit; \
	done

include tests/diff-abi/Makefile.inc

.PHONY: test-fat32-host
test-fat32-host:
	sh tests/host/fat32.sh

.PHONY: test-remount-host
test-remount-host:
	sh tests/host/remount.sh

.PHONY: test-madvise-remove-host
test-madvise-remove-host:
	sh tests/host/madvise-remove.sh

FAT32_USER_RV := $(BUILD_DIR)/tests/user/fat32-rv
$(FAT32_USER_RV): tests/userland/fat32.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror -o $@ $<
.PHONY: test-fat32-user-riscv
test-fat32-user-riscv: $(KERNEL_RV) $(FAT32_USER_RV)
	python3 -B tests/userland/fat32-user.py --arch riscv --kernel $(KERNEL_RV) \
		--program $(FAT32_USER_RV) --qemu $(QEMU_RISCV64)

.PHONY: test-block-host
test-block-host:
	mkdir -p build/host
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_flush.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-flush
	build/host/block-flush
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_registry.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-registry
	build/host/block-registry
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_window.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-window
	build/host/block-window
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_partitions.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-partitions
	build/host/block-partitions
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -DBOAROS_MAX_CPUS=2 -idirafter include tests/host/block_partitions.c kernel/block.c tests/host/block_runtime.c tests/host/sync/notifications.c -pthread -Itests/host/block_model -o build/host/block-partitions-smp
	build/host/block-partitions-smp
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_fault_test.c tests/host/block_fault.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-fault
	build/host/block-fault

.PHONY: test-record-lock-host
test-record-lock-host:
	mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -Itests/host/sync -idirafter include tests/host/record_lock_test.c -o build/host/record-lock
	build/host/record-lock

build/host/nbd-fault: tests/host/nbd_fault.c tests/host/block_fault.c tests/host/block_fault.h kernel/block.c tests/host/block_runtime.c tests/host/block_model/arch/context.h
	@mkdir -p $(dir $@)
	cc -DBOAROS_PAGE_SHIFT=12 -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/nbd_fault.c tests/host/block_fault.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o $@

.PHONY: test-nbd-host
test-nbd-host: build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/host/nbd_fault_test.py $<

.PHONY: test-sqlite-nbd-riscv
test-sqlite-nbd-riscv: $(SQLITE_ROLLBACK_RV) $(KERNEL_RV) build/host/nbd-fault
	SQLITE_ROLLBACK_RV=$(SQLITE_ROLLBACK_RV) KERNEL_RV=$(KERNEL_RV) \
	NBD_FAULT_SERVER=build/host/nbd-fault QEMU_RISCV64=$(QEMU_RISCV64) \
		./tests/riscv/sqlite-nbd.sh

.PHONY: test-sqlite-recovery-riscv
test-sqlite-recovery-riscv: $(SQLITE_RECOVERY_RV) $(KERNEL_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-recovery.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_RECOVERY_RV) \
		--server build/host/nbd-fault --qemu $(QEMU_RISCV64) --linux

.PHONY: test-record-lock-riscv
test-record-lock-riscv: $(LOCK_LIFECYCLE_RV) $(KERNEL_RV)
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/record-lock.py \
		--kernel $(KERNEL_RV) --program $(LOCK_LIFECYCLE_RV) \
		--qemu $(QEMU_RISCV64)

.PHONY: test-sqlite-recovery-matrix-riscv
test-sqlite-recovery-matrix-riscv: $(SQLITE_RECOVERY_RV) $(KERNEL_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-recovery.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_RECOVERY_RV) \
		--server build/host/nbd-fault --qemu $(QEMU_RISCV64) --matrix full

.PHONY: test-sqlite-wal-recovery-riscv test-sqlite-wal-recovery-matrix-riscv
test-sqlite-wal-recovery-riscv: $(SQLITE_RECOVERY_RV) $(KERNEL_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-recovery.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_RECOVERY_RV) \
		--server build/host/nbd-fault --qemu $(QEMU_RISCV64) --linux --journal wal

test-sqlite-wal-recovery-matrix-riscv: $(SQLITE_RECOVERY_RV) $(KERNEL_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-recovery.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_RECOVERY_RV) \
		--server build/host/nbd-fault --qemu $(QEMU_RISCV64) --journal wal --matrix full

# Rebuild only production code in isolation: stale .su files and boot-only
# test fixture frames cannot silently satisfy or distort this gate.
.PHONY: test-stack-usage
test-stack-usage:
	mkdir -p build/stack-usage
	$(MAKE) -B BUILD_DIR=build/stack-usage KERNEL_RV=build/stack-usage/kernel-rv all >build/stack-usage/build.log 2>&1
	cc $(CPPFLAGS) -std=c11 -Wall -Wextra -Werror tests/tools/stack-budget.c -o build/stack-usage/stack-budget
	python3 tests/tools/test-stack-usage.py
	python3 tests/tools/stack-usage.py build/stack-usage $$(build/stack-usage/stack-budget) >build/stack-usage/report.log
	cat build/stack-usage/report.log

.PHONY: test-stack-usage-aarch64
test-stack-usage-aarch64:
	mkdir -p build/aarch64-stack-usage
	$(MAKE) -B AARCH64_CPUS=8 AARCH64_USER_SMP=1 AARCH64_BUILD=build/aarch64-stack-usage \
	    kernel-aarch64 >build/aarch64-stack-usage/build.log 2>&1
	$(HOSTCC) -Iinclude $(filter -DBOAROS_ARCH_AARCH64=% -DBOAROS_PAGE_SHIFT=%,$(AARCH64_CPPFLAGS)) \
	    -std=c11 -Wall -Wextra -Werror \
	    tests/tools/stack-budget.c -o build/aarch64-stack-usage/stack-budget
	python3 -B tests/tools/stack-usage.py build/aarch64-stack-usage \
	    $$(build/aarch64-stack-usage/stack-budget) >build/aarch64-stack-usage/report.log
	cat build/aarch64-stack-usage/report.log

.PHONY: inventory-userland-riscv test-program-inventory-host
test-program-inventory-host:
	PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/userland/inventory -p 'test_*.py'

# Program incompatibilities remain inventory records unless --require-pass
# is requested; build and runner errors always fail.
inventory-userland-riscv: $(KERNEL_RV) $(MUSL_STAMP) test-program-inventory-host
	python3 tests/userland/inventory/run.py

include tests/userland/inventory/Makefile.inc

.PHONY: test-elf-tail-riscv
test-elf-tail-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	python3 tests/riscv/elf-tail.py

$(ELF_RWX_PROGRAM_RV): tests/riscv/elf_rwx_main.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -nostdlib -static -no-pie -Wl,--build-id=none \
		-Wl,-e,_start -Wl,-N -Wl,-Ttext=0x10000 -o $@ $<

.PHONY: test-elf-rwx-riscv
test-elf-rwx-riscv: $(KERNEL_RV) $(ELF_RWX_PROGRAM_RV)
	KERNEL_RV=$(KERNEL_RV) ELF_RWX_PROGRAM_RV=$(ELF_RWX_PROGRAM_RV) \
		QEMU_RISCV64=$(QEMU_RISCV64) ./tests/riscv/elf-rwx.sh

IO_SLEEP_OBJECTS := $(TEST_RUNTIME_OBJECTS) $(BUILD_DIR)/tests/riscv/io_sleep_main.o
-include $(BUILD_DIR)/tests/riscv/io_sleep_main.d
$(BUILD_DIR)/tests/riscv/io_sleep_main.o: CPPFLAGS += $(LWEXT4_CPPFLAGS)
$(BUILD_DIR)/tests/kernel-io-sleep-rv: $(IO_SLEEP_OBJECTS) arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_vfs_node_pread_batch -Wl,--wrap=kernel_vfs_node_writeback,--wrap=ext4_fpwrite_batch -Wl,--wrap=kernel_open_file_sync_range -Wl,--wrap=kernel_open_file_release -Wl,--wrap=kernel_copy_from_user -Wl,--wrap=kernel_uaccess_write_cursor_copy -Wl,--wrap=kernel_uaccess_pin_user_page -o $@ $(IO_SLEEP_OBJECTS)
.PHONY: test-io-sleep-riscv
test-io-sleep-riscv: $(BUILD_DIR)/tests/kernel-io-sleep-rv build/host/nbd-fault
	python3 tests/riscv/io-sleep.py --kernel $< --qemu $(QEMU_RISCV64)

SQLITE_SECOND_DISK_RV := $(BUILD_DIR)/tests/user/sqlite-second-disk-rv
$(SQLITE_SECOND_DISK_RV): tests/workloads/sqlite/wal.c $(SQLITE_SOURCE) $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -pthread \
		-DSQLITE_SECOND_DISK -I$(dir $(SQLITE_SOURCE)) -o $@ $< $(SQLITE_SOURCE) -ldl
.PHONY: test-sqlite-second-disk-riscv
test-sqlite-second-disk-riscv: $(SQLITE_SECOND_DISK_RV) $(KERNEL_RV)
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/sqlite-wal.py \
		--kernel $(KERNEL_RV) --program $(SQLITE_SECOND_DISK_RV) \
		--qemu $(QEMU_RISCV64) --second-disk

MULTI_DISK_IO_RV := $(BUILD_DIR)/tests/user/multi-disk-io-rv
$(MULTI_DISK_IO_RV): tests/userland/multi_disk_io.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -o $@ $<
.PHONY: test-multi-disk-io-riscv
test-multi-disk-io-riscv: $(KERNEL_RV) $(MULTI_DISK_IO_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/multi-disk-io.py \
		--kernel $(KERNEL_RV) --program $(MULTI_DISK_IO_RV) --qemu $(QEMU_RISCV64)

.PHONY: test-pid-object-host test-pidfd-host test-ioprio-host test-random-host
test-pidfd-host:
	sh tests/host/pidfd.sh

test-ioprio-host:
	sh tests/host/ioprio.sh

test-pid-object-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -Iinclude tests/host/pid-object.c kernel/pid.c -o build/host/pid-object-test
	build/host/pid-object-test
	@set -e; for shift in 12 14; do \
	cc -std=c11 -O2 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=$$shift \
		-DBOAROS_COST_DIAGNOSTICS=0 -Itests/host/random -idirafter include \
		tests/host/pid_allocation.c kernel/pid.c kernel/physical_page.c $(HOST_CPU_SOURCES) mm/heap.c \
		-o build/host/pid-allocation-$$shift; \
		build/host/pid-allocation-$$shift; \
	done

test-random-host:
	PYTHONDONTWRITEBYTECODE=1 python3 tests/host/random_vectors.py

RNG_USER_RV := $(BUILD_DIR)/tests/user/rng-rv
$(RNG_USER_RV): tests/userland/rng.c $(MUSL_STAMP)
	@mkdir -p $(@D)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror -o $@ $<

.PHONY: test-rng-riscv test-virtio-rng-host
test-rng-riscv: $(KERNEL_RV) $(RNG_USER_RV)
	python3 -B tests/userland/rng.py --kernel $(KERNEL_RV) --program $(RNG_USER_RV) --qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)

test-virtio-rng-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/random -Iinclude \
		tests/host/virtio_rng_test.c arch/riscv/virtio_mmio_rng.c drivers/virtio/rng.c drivers/virtio/mmio.c drivers/virtio/transport.c drivers/virtio/split_queue.c -o build/host/virtio-rng
	build/host/virtio-rng
	build/host/virtio-rng --generic
	cc -std=c11 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=14 -Itests/host/random -Iinclude \
		tests/host/virtio_rng_test.c arch/riscv/virtio_mmio_rng.c drivers/virtio/rng.c drivers/virtio/mmio.c drivers/virtio/transport.c drivers/virtio/split_queue.c -o build/host/virtio-rng-16k
	build/host/virtio-rng-16k --generic

.PHONY: test-sched-policy-host
test-sched-policy-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude \
		tests/host/sched_policy_test.c kernel/sched/policy.c -o build/host/sched-policy
	build/host/sched-policy
	cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -Iinclude \
		tests/host/sched_runqueue_test.c kernel/sched/runqueue.c kernel/sched/policy.c -o build/host/sched-runqueue
	build/host/sched-runqueue
	cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -Iinclude \
		-Wl,--gc-sections -Wl,--wrap=kernel_task_sched_get -Wl,--wrap=kernel_task_sched_set -Wl,--wrap=kernel_task_priority -Wl,--wrap=kernel_task_sched_setattr \
		tests/host/sched_syscall_test.c kernel/syscall/sched.c kernel/sched/policy.c \
		kernel/sched/scheduling.c kernel/sched/accounting.c kernel/cpu.c kernel/raw_lock.c kernel/credentials.c -o build/host/sched-syscall
	build/host/sched-syscall

.PHONY: test-multi-disk-rt-riscv
test-multi-disk-rt-riscv: $(KERNEL_RV) $(MULTI_DISK_IO_RV) build/host/nbd-fault
	PYTHONDONTWRITEBYTECODE=1 python3 tests/riscv/multi-disk-io.py \
		--kernel $(KERNEL_RV) --program $(MULTI_DISK_IO_RV) --qemu $(QEMU_RISCV64) --rt-load

.PHONY: test-sched-bandwidth-riscv
test-sched-bandwidth-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	KERNEL_RV=$(KERNEL_RV) QEMU_RISCV64=$(QEMU_RISCV64) sh tests/riscv/sched-bandwidth.sh

.PHONY: test-log-host
test-log-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
		cc -D_GNU_SOURCE -DBOAROS_PAGE_SHIFT=$$shift -std=c11 -Wall -Wextra -Werror \
		    -Itests/host/random -idirafter include tests/host/kernel_log.c kernel/log.c -o build/host/log-test-$$shift; \
		build/host/log-test-$$shift; \
	done

.PHONY: test-environment-riscv
test-environment-riscv: $(KERNEL_RV)
	@if [ -n '$(TEST_MEMORIES)' ]; then \
		for memory in $(TEST_MEMORIES); do \
			KERNEL_RV=$(KERNEL_RV) QEMU_RISCV64=$(QEMU_RISCV64) QEMU_MEMORY=$$memory sh tests/riscv/environment.sh || exit; \
		done; \
	else \
		KERNEL_RV=$(KERNEL_RV) QEMU_RISCV64=$(QEMU_RISCV64) sh tests/riscv/environment.sh; \
	fi

.PHONY: test-platform-profile-host
test-platform-profile-host:
	python3 -B tests/host/qemu_cache.py
	python3 -B tests/host/platform_memory.py

.PHONY: test-rtc-host
test-rtc-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/random -idirafter include tests/host/rtc_device.c fs/rtc_device.c -o build/host/rtc-test
	build/host/rtc-test

.PHONY: test-network-riscv
test-network-riscv: kernel-rv
	python3 -B tests/userland/run.py $(TEST_MEMORY_ARGS)

.PHONY: test-virtio-net-host test-lwip-reassembly-host test-ethernet-worker-host test-network-external-riscv
test-virtio-net-host:
	python3 -B tests/host/virtio_net.py
test-lwip-reassembly-host:
	sh tests/host/lwip_reassembly.sh

test-ethernet-worker-host:
	python3 -B tests/host/ethernet_worker.py
test-network-external-riscv: $(KERNEL_RV)
	python3 -B tests/userland/network-external.py --kernel $(KERNEL_RV) --transport both

.PHONY: test-allocator-preemption-host
test-allocator-preemption-host:
	mkdir -p build/host/allocator
	cc -std=c11 -O1 -fno-inline -finstrument-functions -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/allocator -Iinclude -c kernel/physical_page.c -o build/host/allocator/page.o
	cc -std=c11 -O1 -fno-inline -finstrument-functions -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/allocator -Iinclude -c mm/heap.c -o build/host/allocator/heap.o
	cc -std=c11 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/allocator -Iinclude $(HOST_CPU_SOURCES) tests/host/allocator_preemption.c build/host/allocator/page.o build/host/allocator/heap.o -Wl,--wrap=kernel_raw_lock_acquire,--wrap=physical_page_allocation_order -o build/host/allocator/preemption
	build/host/allocator/preemption

.PHONY: test-fifo-riscv
test-fifo-riscv: $(KERNEL_RV)
	python3 -B tests/riscv/fifo.py --kernel $(KERNEL_RV)

OFFLINE_PROJECT_RV := $(BUILD_DIR)/tests/user/offline-project-rv
$(OFFLINE_PROJECT_RV): tests/workloads/toolchain/project.c tests/workloads/toolchain/offline_poweroff.h $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-offline-project-riscv test-offline-project-tmpfs-riscv
test-offline-project-riscv: $(OFFLINE_PROJECT_RV) $(KERNEL_RV) prepare-offline-c-toolchain
	python3 -B tests/userland/offline-c.py --project lua --kernel $(KERNEL_RV) --program $(OFFLINE_PROJECT_RV) --toolchain-tree build/offline-c/alpine-tree --timeout 900

test-offline-project-tmpfs-riscv: $(OFFLINE_PROJECT_RV) $(KERNEL_RV) prepare-offline-c-toolchain
	python3 -B tests/userland/offline-c.py --project lua --kernel $(KERNEL_RV) --program $(OFFLINE_PROJECT_RV) --toolchain-tree build/offline-c/alpine-tree --timeout 900 --tmpfs --performance

AARCH64_GIC_ARGS := --gic-version $(AARCH64_GIC_VERSION)

.PHONY: test-aarch64-gicv3 test-aarch64-boot
test-aarch64-gicv3:
	$(MAKE) AARCH64_GIC_VERSION=3 test-aarch64-boot test-aarch64-scheduler test-aarch64-block \
	    test-aarch64-user-smp test-pci-aarch64 test-rtc-aarch64

test-aarch64-boot: $(AARCH64_BUILD)/Image
	python3 -B tests/aarch64/boot.py --kernel $< --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)

.PHONY: test-aarch64-user
AARCH64_SHARED_USER_CHECK_OBJECTS := $(addprefix $(AARCH64_BUILD)/,mm/mm.o kernel/elf_image.o kernel/exec_image.o)
test-aarch64-user: $(AARCH64_SHARED_USER_CHECK_OBJECTS)
	$(MAKE) AARCH64_USER_TEST=1 AARCH64_BUILD=$(AARCH64_BUILD)/user-test kernel-aarch64
	python3 -B tests/aarch64/boot.py --user --kernel $(AARCH64_BUILD)/user-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)
	python3 -B tests/aarch64/boot.py --user --kernel $(AARCH64_BUILD)/user-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu max --pie --gcs-pages
	python3 -B tests/aarch64/boot.py --user --kernel $(AARCH64_BUILD)/user-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu max --pie --gcs-pages --mte

-include $(AARCH64_SHARED_USER_CHECK_OBJECTS:.o=.d)

.PHONY: test-aarch64-scheduler
test-aarch64-scheduler:
	$(MAKE) AARCH64_SCHED_TEST=1 AARCH64_BUILD=$(AARCH64_BUILD)/scheduler-test kernel-aarch64
	python3 -B tests/aarch64/boot.py --scheduler --kernel $(AARCH64_BUILD)/scheduler-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)
	python3 -B tests/aarch64/boot.py --scheduler --kernel-pauth --cpu max \
	    --kernel $(AARCH64_BUILD)/scheduler-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)

.PHONY: test-aarch64-block
test-aarch64-block:
	$(MAKE) AARCH64_BLOCK_TEST=1 AARCH64_BUILD=$(AARCH64_BUILD)/block-test \
	    kernel-aarch64 $(AARCH64_BUILD)/block-test/disk-init.elf
	python3 -B tests/aarch64/boot.py --block --kernel $(AARCH64_BUILD)/block-test/Image --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)

.PHONY: test-aarch64-shell
test-aarch64-shell: $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img
	python3 -B tests/aarch64/shell.py --kernel $< --disk $(word 2,$^) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)

$(AARCH64_BUILD)/devices-test/rng-probe: tests/userland/rng.c
	@mkdir -p $(@D)
	$(AARCH64_CC) -O2 -static -no-pie -Wl,-z,max-page-size=4096 -o $@ $<

.PHONY: test-aarch64-devices test-aarch64-rng
test-aarch64-devices: $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img $(AARCH64_BUILD)/devices-test/rng-probe
	python3 -B tests/aarch64/shell.py --kernel $< --disk $(word 2,$^) --rng-probe $(word 3,$^) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS)

test-aarch64-rng: $(AARCH64_BUILD)/Image $(AARCH64_BUILD)/devices-test/rng-probe
	python3 -B tests/aarch64/rng-lifecycle.py --kernel $< --program $(word 2,$^) --qemu "$(QEMU_AARCH64)"

.PHONY: test-aarch64-smp
test-aarch64-smp: $(ROOTFS_DIR)/aarch64.img
	$(MAKE) AARCH64_CPUS=8 AARCH64_SMP_TEST=1 AARCH64_BUILD=$(AARCH64_BUILD)/smp-test kernel-aarch64
	python3 -B tests/aarch64/shell.py --smp-check --kernel $(AARCH64_BUILD)/smp-test/Image --disk $< --qemu "$(QEMU_AARCH64)" --cpu "$(AARCH64_CPU)" $(AARCH64_GIC_ARGS)

$(AARCH64_BUILD)/user-smp-check/user-suite: tests/userland/user_smp.c tests/aarch64/user_smp_probe.S tests/userland/user_smp_many.h
	@mkdir -p $(@D)
	$(AARCH64_CC) -O2 -pthread -static -no-pie -Wl,-z,max-page-size=4096 -o $@ $(wordlist 1,2,$^)

$(AARCH64_BUILD)/user-smp-check/code-sync: tests/aarch64/code_sync.c
	@mkdir -p $(@D)
	$(AARCH64_CC) -O2 -pthread -static -no-pie -Wl,-z,max-page-size=4096 -o $@ $<

.PHONY: prepare-aarch64-user-smp-test test-aarch64-user-smp
prepare-aarch64-user-smp-test:
	$(MAKE) AARCH64_CPUS=8 AARCH64_USER_SMP=1 AARCH64_BUILD=$(AARCH64_BUILD)/user-smp-check/kernel kernel-aarch64

test-aarch64-user-smp: $(AARCH64_BUILD)/user-smp-check/user-suite $(AARCH64_BUILD)/user-smp-check/code-sync prepare-aarch64-user-smp-test
	python3 -B tests/aarch64/user-smp.py --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --program $< \
	    --code-sync $(word 2,$^) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)"

AARCH64_DYNAMIC := $(AARCH64_BUILD)/dynamic-runtime
AARCH64_MUSL_ROOT := $(abspath $(AARCH64_DYNAMIC)/root)
AARCH64_MUSL_STAMP := $(AARCH64_MUSL_ROOT)/.shared-built
AARCH64_MUSL_OPTION = $(shell $(AARCH64_CC) -fno-link-libatomic -E -x c /dev/null >/dev/null 2>&1 && printf '%s' -fno-link-libatomic)
AARCH64_MUSL_CC = $(AARCH64_MUSL_ROOT)/bin/musl-gcc -mno-outline-atomics $(AARCH64_MUSL_OPTION)
AARCH64_DYNAMIC_SOURCES := tests/userland/user_smp.c tests/aarch64/user_smp_probe.S tests/userland/user_smp_many.h
AARCH64_DYNAMIC_LD := -Wl,-z,max-page-size=4096
AARCH64_OFFLINE_C := $(AARCH64_BUILD)/offline-c/offline-c
AARCH64_OFFLINE_PROJECT := $(AARCH64_BUILD)/offline-c/offline-project
AARCH64_OFFLINE_TOOLS := build/aarch64/offline-c/alpine-tree

.PHONY: prepare-offline-c-toolchain-aarch64 test-offline-c-aarch64 test-offline-c-tmpfs-aarch64
.PHONY: test-offline-project-aarch64
prepare-offline-c-toolchain-aarch64:
	python3 -B tests/workloads/toolchain/prepare_alpine.py --arch aarch64

$(AARCH64_OFFLINE_C): tests/workloads/toolchain/offline_c.c tests/workloads/toolchain/offline_poweroff.h $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -DBOAROS_OFFLINE_POWER_OFF -static -O2 $(AARCH64_DYNAMIC_LD) -o $@ $<

$(AARCH64_OFFLINE_PROJECT): tests/workloads/toolchain/project.c tests/workloads/toolchain/offline_poweroff.h $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -DBOAROS_OFFLINE_POWER_OFF -static -O2 $(AARCH64_DYNAMIC_LD) -o $@ $<

test-offline-c-tmpfs-aarch64: private AARCH64_OFFLINE_FLAGS := --tmpfs
test-offline-c-aarch64 test-offline-c-tmpfs-aarch64: $(AARCH64_OFFLINE_C) $(AARCH64_BUILD)/Image prepare-offline-c-toolchain-aarch64
	@set -e; for entry in 1 2; do \
	    python3 -B tests/userland/offline-c.py --arch aarch64 --entry-el $$entry \
	        --program $(AARCH64_OFFLINE_C) --kernel $(AARCH64_BUILD)/Image \
	        --qemu "$(QEMU_AARCH64)" --toolchain-tree $(AARCH64_OFFLINE_TOOLS) $(AARCH64_OFFLINE_FLAGS); \
	done

test-offline-project-aarch64: $(AARCH64_OFFLINE_PROJECT) $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img prepare-offline-c-toolchain-aarch64
	python3 -B tests/userland/offline-c.py --arch aarch64 --project lua \
	    --program $(AARCH64_OFFLINE_PROJECT) --kernel $(AARCH64_BUILD)/Image \
	    --busybox-image $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" --toolchain-tree $(AARCH64_OFFLINE_TOOLS) --timeout 900

.PHONY: inventory-userland-aarch64 test-user-smp-programs-aarch64
inventory-userland-aarch64: $(AARCH64_MUSL_STAMP) test-program-inventory-host
	$(MAKE) AARCH64_CPUS=1 AARCH64_BUILD=build/aarch64/program-inventory-kernel kernel-aarch64
	python3 -B tests/userland/inventory/run.py --arch aarch64 --qemu "$(QEMU_AARCH64)" $(AARCH64_INVENTORY_ARGS)

test-user-smp-programs-aarch64: $(AARCH64_MUSL_STAMP) prepare-aarch64-user-smp-test test-program-inventory-host
	python3 -B tests/userland/inventory/run.py --arch aarch64 --execution-profile aarch64-user-smp \
	    --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --require-pass $(AARCH64_INVENTORY_ARGS)

$(AARCH64_MUSL_STAMP): $(MUSL_TARBALL)
	@mkdir -p $(AARCH64_DYNAMIC)/source $(AARCH64_DYNAMIC)/build
	tar -C $(AARCH64_DYNAMIC)/source -xzf $<
	cd $(AARCH64_DYNAMIC)/build && CC=$(AARCH64_CC) AR=$(AARCH64_CROSS_COMPILE)ar \
	    RANLIB=$(AARCH64_CROSS_COMPILE)ranlib LDFLAGS=$(AARCH64_DYNAMIC_LD) \
	    ../source/musl-1.2.5/configure --target=aarch64-linux-musl --prefix="$(AARCH64_MUSL_ROOT)" \
	    --syslibdir="$(AARCH64_MUSL_ROOT)/lib" --enable-shared --enable-gcc-wrapper
	$(MAKE) -C $(AARCH64_DYNAMIC)/build
	$(MAKE) -C $(AARCH64_DYNAMIC)/build install
	touch $@

$(AARCH64_DYNAMIC)/musl/libboaros-tls.so: tests/userland/tls_dso.c $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -O2 -fPIC -shared $(AARCH64_DYNAMIC_LD) -Wl,-soname,libboaros-tls.so -o $@ $<

$(AARCH64_DYNAMIC)/glibc/libboaros-tls.so: tests/userland/tls_dso.c
	@mkdir -p $(@D)
	$(AARCH64_CC) -O2 -fPIC -shared $(AARCH64_DYNAMIC_LD) -Wl,-soname,libboaros-tls.so -o $@ $<

$(AARCH64_DYNAMIC)/musl/user-suite $(AARCH64_DYNAMIC)/glibc/user-suite: AARCH64_DYNAMIC_TYPE := -fPIE -pie
$(AARCH64_DYNAMIC)/musl/user-exec $(AARCH64_DYNAMIC)/glibc/user-exec: AARCH64_DYNAMIC_TYPE := -fno-pie -no-pie

$(AARCH64_DYNAMIC)/musl/user-suite $(AARCH64_DYNAMIC)/musl/user-exec: $(AARCH64_DYNAMIC_SOURCES) $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -DBOAROS_SMP_DYNAMIC=1 -O2 -pthread $(AARCH64_DYNAMIC_TYPE) \
	    $(AARCH64_DYNAMIC_LD) -Wl,--dynamic-linker=/lib/ld-musl-aarch64.so.1 -o $@ $(wordlist 1,2,$^) -ldl

$(AARCH64_DYNAMIC)/glibc/user-suite $(AARCH64_DYNAMIC)/glibc/user-exec: $(AARCH64_DYNAMIC_SOURCES)
	@mkdir -p $(@D)
	$(AARCH64_CC) -DBOAROS_SMP_DYNAMIC=1 -DBOAROS_SMP_DYNAMIC_CASE='"dynamic-glibc-dlopen-tls"' \
	    -O2 -pthread $(AARCH64_DYNAMIC_TYPE) $(AARCH64_DYNAMIC_LD) -o $@ $(wordlist 1,2,$^) -ldl

.PHONY: test-aarch64-dynamic
test-aarch64-dynamic: prepare-aarch64-user-smp-test $(addprefix $(AARCH64_DYNAMIC)/musl/,user-suite user-exec libboaros-tls.so) \
    $(addprefix $(AARCH64_DYNAMIC)/glibc/,user-suite user-exec libboaros-tls.so)
	python3 -B tests/aarch64/user-smp.py --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)" --runtime musl --program $(AARCH64_DYNAMIC)/musl/user-suite --exec-program $(AARCH64_DYNAMIC)/musl/user-exec \
	    --library "ld-musl-aarch64.so.1=$(AARCH64_MUSL_ROOT)/lib/libc.so" \
	    --library "libboaros-tls.so=$(AARCH64_DYNAMIC)/musl/libboaros-tls.so"
	python3 -B tests/aarch64/user-smp.py --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)" --runtime glibc --program $(AARCH64_DYNAMIC)/glibc/user-suite --exec-program $(AARCH64_DYNAMIC)/glibc/user-exec \
	    $(foreach lib,ld-linux-aarch64.so.1 libc.so.6 libgcc_s.so.1,--library "$(lib)=$(shell $(AARCH64_CC) -print-file-name=$(lib))") \
	    --library "libboaros-tls.so=$(AARCH64_DYNAMIC)/glibc/libboaros-tls.so"

$(AARCH64_DYNAMIC)/busybox-root.img: $(AARCH64_MUSL_STAMP) tools/mkrootfs.py references/sources.tsv
	rm -f -- "$@.pending"
	python3 -B tools/mkrootfs.py aarch64 "$@.pending" --dynamic-musl-loader "$(AARCH64_MUSL_ROOT)/lib/libc.so"
	mv -- "$@.pending" "$@"

.PHONY: test-aarch64-dynamic-busybox
test-aarch64-dynamic-busybox: $(AARCH64_BUILD)/Image $(AARCH64_DYNAMIC)/busybox-root.img
	python3 -B tests/aarch64/shell.py --kernel $< --disk $(word 2,$^) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) \
	    --output $(AARCH64_DYNAMIC)/busybox-test

AARCH64_ABI := $(AARCH64_BUILD)/abi-validation
AARCH64_ABI_LINUX := $(AARCH64_BUILD)/abi-linux
AARCH64_ABI_ARGS = --linux-build "$(AARCH64_ABI_LINUX)" --cross "$(AARCH64_CROSS_COMPILE)"

AARCH64_PCI := $(AARCH64_BUILD)/pci-validation
$(AARCH64_PCI)/nvme-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -DBOAR_NVME_URING_TEST=1 $< -o $@
$(AARCH64_PCI)/nvme-fs-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -DBOAR_NVME_FS_TEST=1 $< -o $@
$(AARCH64_PCI)/fat32-probe: tests/userland/fat32.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-pci-aarch64 test-aarch64-virtio-msix test-aarch64-igb-msix test-nvme-aarch64 test-aarch64-nvme-msix test-fat32-user-aarch64
test-pci-aarch64: $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img $(AARCH64_BUILD)/devices-test/rng-probe \
    prepare-aarch64-user-smp-test
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    $(AARCH64_GIC_ARGS) --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network virtio --output $(AARCH64_PCI)/virtio
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    $(AARCH64_GIC_ARGS) --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network igb --output $(AARCH64_PCI)/igb

test-aarch64-virtio-msix: AARCH64_MSIX_NET = virtio
test-aarch64-igb-msix: AARCH64_MSIX_NET = igb
test-aarch64-virtio-msix test-aarch64-igb-msix: $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img $(AARCH64_BUILD)/devices-test/rng-probe \
    prepare-aarch64-user-smp-test
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network $(AARCH64_MSIX_NET) --pci-msix \
	    --output $(AARCH64_PCI)/$(AARCH64_MSIX_NET)-msix

$(AARCH64_PCI)/igb-zcrx: tests/userland/zcrx.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-aarch64-igb-zcrx
test-aarch64-igb-zcrx: $(AARCH64_PCI)/igb-zcrx prepare-aarch64-user-smp-test
	python3 -B tests/userland/igb-zcrx.py --arch aarch64 --cpus 2 --qemu "$(QEMU_AARCH64)" \
	    --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --program $<
	python3 -B tests/userland/igb-zcrx.py --arch aarch64 --cpus 2 --qemu "$(QEMU_AARCH64)" --smmuv3 \
	    --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --program $<

NVME_QUEUE_FLAGS := -static -O2 -Wall -Wextra -Werror -DBOAR_NVME_URING_TEST=1 -DBOAR_NVME_QUEUE_TEST=1
NVME_RV_BUILD := build/riscv-user-smp4
NVME_LA_BUILD := build/loongarch-smp8
NVME_RV_USER_CC ?= riscv64-linux-gnu-gcc

$(NVME_RV_BUILD)/nvme-queue-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(NVME_RV_USER_CC) $(NVME_QUEUE_FLAGS) $< -o $@

$(NVME_LA_BUILD)/nvme-queue-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(LA_CC) -Wl,-z,max-page-size=16384 $(NVME_QUEUE_FLAGS) $< -o $@

.PHONY: test-nvme-msix-riscv test-nvme-msix-loongarch
test-nvme-msix-riscv: $(NVME_RV_BUILD)/nvme-queue-probe
	$(MAKE) SMP_CPUS=4 USER_SMP_BUILD=$(NVME_RV_BUILD) kernel-rv-user-smp
	python3 -B tests/userland/nvme.py --arch riscv --qemu "$(QEMU_RISCV64)" --kernel $(NVME_RV_BUILD)/kernel-rv \
	    --cpus 2 --msix --multi-queue --queue-test --uring --program $<
	python3 -B tests/userland/nvme.py --arch riscv --qemu "$(QEMU_RISCV64)" --kernel $(NVME_RV_BUILD)/kernel-rv \
	    --cpus 4 --msix --queue-test --uring --program $<
	python3 -B tests/userland/nvme.py --arch riscv --qemu "$(QEMU_RISCV64)" --kernel $(NVME_RV_BUILD)/kernel-rv \
	    --cpus 4 --msix --multi-queue --queue-test --uring --program $<

test-nvme-msix-loongarch: $(NVME_LA_BUILD)/nvme-queue-probe
	$(MAKE) LA_SMP=1 LA_SMP_CPUS=8 LA_BUILD=$(NVME_LA_BUILD) kernel-la
	python3 -B tests/userland/nvme.py --arch loongarch --qemu "$(QEMU_LOONGARCH64)" --kernel $(NVME_LA_BUILD)/kernel-la \
	    --cpus 2 --msix --multi-queue --queue-test --uring --program $<
	python3 -B tests/userland/nvme.py --arch loongarch --qemu "$(QEMU_LOONGARCH64)" --kernel $(NVME_LA_BUILD)/kernel-la \
	    --cpus 4 --msix --queue-test --uring --program $<
	python3 -B tests/userland/nvme.py --arch loongarch --qemu "$(QEMU_LOONGARCH64)" --kernel $(NVME_LA_BUILD)/kernel-la \
	    --cpus 4 --msix --multi-queue --queue-test --uring --program $<
	python3 -B tests/userland/nvme.py --arch loongarch --qemu "$(QEMU_LOONGARCH64)" --kernel $(NVME_LA_BUILD)/kernel-la \
	    --cpus 8 --msix --multi-queue --queue-test --uring --program $<

$(AARCH64_PCI)/nvme-queue-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(NVME_QUEUE_FLAGS) $< -o $@

$(AARCH64_PCI)/nvme-reset-probe: tests/userland/nvme.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -DBOAR_NVME_URING_TEST=1 -DBOAR_NVME_RESET_TEST=1 $< -o $@

.PHONY: test-aarch64-nvme-reset
test-aarch64-nvme-reset: $(AARCH64_PCI)/nvme-reset-probe prepare-aarch64-user-smp-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --multi-queue --timeout-reset --program $<

test-nvme-aarch64: $(AARCH64_BUILD)/Image $(AARCH64_PCI)/nvme-probe $(AARCH64_PCI)/nvme-fs-probe prepare-aarch64-user-smp-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/Image --qemu "$(QEMU_AARCH64)" \
	    --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --cpus 2 --pci-root --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --cpus 2 --pci-root --program $(AARCH64_PCI)/nvme-fs-probe --fs-batch

test-aarch64-nvme-msix: $(AARCH64_BUILD)/Image $(AARCH64_PCI)/nvme-probe $(AARCH64_PCI)/nvme-fs-probe \
    $(AARCH64_PCI)/nvme-queue-probe prepare-aarch64-user-smp-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --msix --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --pci-root --program $(AARCH64_PCI)/nvme-fs-probe --fs-batch
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 4 --msix --program $(AARCH64_PCI)/nvme-queue-probe --uring --queue-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 4 --msix --multi-queue --program $(AARCH64_PCI)/nvme-queue-probe --uring --queue-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 8 --msix --multi-queue --program $(AARCH64_PCI)/nvme-queue-probe --uring --queue-test
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --multi-queue --max-io-queues 1 --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --multi-queue --msix-vectors 1 --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --msi-off --program $(AARCH64_PCI)/nvme-probe --uring

.PHONY: test-aarch64-smmuv3 test-aarch64-smmuv3-isolation
test-aarch64-smmuv3-isolation:
	$(MAKE) AARCH64_CPUS=1 AARCH64_SMMUV3_TEST=1 AARCH64_BUILD=$(AARCH64_BUILD)/smmuv3-isolation kernel-aarch64
	python3 -B tests/aarch64/smmuv3.py --kernel $(AARCH64_BUILD)/smmuv3-isolation/Image --qemu "$(QEMU_AARCH64)"

test-aarch64-smmuv3: $(AARCH64_BUILD)/Image $(ROOTFS_DIR)/aarch64.img $(AARCH64_BUILD)/devices-test/rng-probe \
    $(AARCH64_PCI)/nvme-probe $(AARCH64_PCI)/nvme-reset-probe prepare-aarch64-user-smp-test
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network virtio --pci-msix --smmuv3 \
	    --output $(AARCH64_PCI)/smmuv3
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network igb --pci-msix --smmuv3 \
	    --output $(AARCH64_PCI)/smmuv3/igb
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --pci-root --smmuv3 --program $(AARCH64_PCI)/nvme-probe --uring
	python3 -B tests/userland/nvme.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gic-version 3 --cpus 2 --msix --multi-queue --smmuv3 --timeout-reset --program $(AARCH64_PCI)/nvme-reset-probe
	python3 -B tests/aarch64/shell.py --kernel $(AARCH64_BUILD)/Image \
	    --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --disk $(ROOTFS_DIR)/aarch64.img --qemu "$(QEMU_AARCH64)" \
	    --gic-version 2 --rng-probe $(AARCH64_BUILD)/devices-test/rng-probe --pci-network virtio --smmuv3 \
	    --output $(AARCH64_PCI)/smmuv3/legacy-irqs
	$(MAKE) test-aarch64-smmuv3-isolation

test-fat32-user-aarch64: $(AARCH64_BUILD)/Image $(AARCH64_PCI)/fat32-probe prepare-aarch64-user-smp-test
	python3 -B tests/userland/fat32-user.py --arch aarch64 --kernel $(AARCH64_BUILD)/Image --qemu "$(QEMU_AARCH64)" \
	    --gpt --program $(AARCH64_PCI)/fat32-probe --output $(AARCH64_PCI)/fat32-1cpu
	python3 -B tests/userland/fat32-user.py --arch aarch64 --kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --qemu "$(QEMU_AARCH64)" \
	    --gpt --cpus 2 --program $(AARCH64_PCI)/fat32-probe --output $(AARCH64_PCI)/fat32-2cpu

$(AARCH64_ABI)/futex2: ABI_SELECTION := FUTEX2
$(AARCH64_ABI)/futex2: tests/diff-abi/futex_shared.c
$(AARCH64_ABI)/selected: ABI_SELECTION := SELECTED
$(AARCH64_ABI)/selected: tests/diff-abi/selected.c
$(AARCH64_ABI)/boundary: ABI_SELECTION := BOUNDARY
$(AARCH64_ABI)/boundary: tests/diff-abi/boundaries.c
$(AARCH64_ABI)/futex2 $(AARCH64_ABI)/selected $(AARCH64_ABI)/boundary: tests/diff-abi/start.S \
    tests/diff-abi/cases.c tests/diff-abi/abi.h tests/common/raw_syscall.h tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -march=armv8-a -mno-outline-atomics -DABI_$(ABI_SELECTION)_ONLY -Wno-unused-function -O2 -Wall -Wextra -Werror \
	    -ffreestanding -fno-builtin -fno-stack-protector -ffunction-sections -fdata-sections -nostdlib -static -no-pie \
	    -Wl,--build-id=none,--gc-sections,-z,max-page-size=4096 -o $@ $(filter %.c %.S,$^)

.PHONY: prepare-aarch64-abi-linux test-futex2-aarch64 test-abi-boundary-aarch64 test-abi-selected-aarch64
prepare-aarch64-abi-linux:
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --prepare-linux

test-futex2-aarch64: $(AARCH64_ABI)/futex2 tests/diff-abi/futex2-cases.txt
test-abi-boundary-aarch64: $(AARCH64_ABI)/boundary tests/diff-abi/boundary-cases.txt
test-abi-selected-aarch64: $(AARCH64_ABI)/selected tests/diff-abi/selected-cases.txt
test-futex2-aarch64: private AARCH64_ABI_CASE := futex2
test-abi-boundary-aarch64: private AARCH64_ABI_CASE := boundary
test-abi-selected-aarch64: private AARCH64_ABI_CASE := selected
test-futex2-aarch64 test-abi-boundary-aarch64 test-abi-selected-aarch64: $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $(AARCH64_ABI)/$(AARCH64_ABI_CASE) --manifest tests/diff-abi/$(AARCH64_ABI_CASE)-cases.txt \
	    --output $(AARCH64_ABI)

AARCH64_ABI_TOPICS := common-io path credentials faccessat2 credential-consumers mremap \
    resource-limits signal-wait sigreturn waitid usage exec-boundary fault-count
AARCH64_ABI_STACK_VARIANTS := stack-rwx stack-rw stack-absent
AARCH64_ABI_CASES := $(AARCH64_ABI_TOPICS) $(AARCH64_ABI_STACK_VARIANTS)
AARCH64_ABI_TOPIC_TESTS := $(addprefix test-abi-,$(addsuffix -aarch64,$(AARCH64_ABI_CASES)))
AARCH64_ABI_TOPIC_PROGRAMS := $(addprefix $(AARCH64_ABI)/,$(AARCH64_ABI_CASES))
AARCH64_ABI_SHARED_OBJECTS := $(patsubst tests/diff-abi/%.c,$(AARCH64_ABI)/shared/%.o,\
    $(filter %.c,$(filter-out tests/diff-abi/cases.c,$(DIFF_ABI_SOURCES)))) $(AARCH64_ABI)/shared/start.o
AARCH64_ABI_TOPIC_FLAGS := -march=armv8-a -mno-outline-atomics -O2 -Wall -Wextra -Werror \
    -ffreestanding -fno-builtin -fno-stack-protector -ffunction-sections -fdata-sections
AARCH64_ABI_TOPIC_LINUX_ARGS := --linux-build "$(AARCH64_BUILD)/inventory-linux" --cross "$(AARCH64_CROSS_COMPILE)" \
    --extra-linux-config tests/userland/inventory/linux-aarch64.config

$(AARCH64_ABI)/shared/%.o: tests/diff-abi/%.c tests/diff-abi/abi.h tests/common/raw_syscall.h tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ABI_TOPIC_FLAGS) -MMD -MP -c $< -o $@

$(AARCH64_ABI)/shared/start.o: tests/diff-abi/start.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) $(AARCH64_ABI_TOPIC_FLAGS) -c $< -o $@

-include $(AARCH64_ABI_SHARED_OBJECTS:.o=.d)

AARCH64_ABI_TOPIC_DEFINE = $(shell printf '%s' '$*' | tr 'a-z-' 'A-Z_')
$(addprefix $(AARCH64_ABI)/,$(AARCH64_ABI_STACK_VARIANTS)): private AARCH64_ABI_TOPIC_DEFINE := STACK
$(AARCH64_ABI)/stack-rwx: private AARCH64_ABI_STACK_FLAGS := 7
$(AARCH64_ABI)/stack-rw: private AARCH64_ABI_STACK_FLAGS := 6
$(AARCH64_ABI)/stack-rwx $(AARCH64_ABI)/stack-rw: private AARCH64_ABI_TOPIC_LINK = -Wl,-T,tests/diff-abi/stack.ld,--defsym=STACK_FLAGS=$(AARCH64_ABI_STACK_FLAGS)
$(AARCH64_ABI)/stack-rwx $(AARCH64_ABI)/stack-rw: tests/diff-abi/stack.ld
$(AARCH64_ABI)/stack-absent: private AARCH64_ABI_TOPIC_LINK := -Wl,-T,tests/common/user.ld
$(AARCH64_ABI)/stack-absent: tests/common/user.ld

$(AARCH64_ABI_TOPIC_PROGRAMS): $(AARCH64_ABI)/%: tests/diff-abi/cases.c tests/diff-abi/abi.h \
    tests/common/raw_syscall.h $(AARCH64_ABI_SHARED_OBJECTS) tests/build.mk
	$(AARCH64_CC) $(AARCH64_ABI_TOPIC_FLAGS) -Wno-unused-function \
	    -DABI_$(AARCH64_ABI_TOPIC_DEFINE)_ONLY -DABI_QUIET_CONSOLE -nostdlib -static -no-pie \
	    -Wl,--build-id=none,--gc-sections,-z,max-page-size=4096 $(AARCH64_ABI_TOPIC_LINK) \
	    -o $@ $< $(AARCH64_ABI_SHARED_OBJECTS)

.PHONY: prepare-aarch64-abi-user-linux test-abi-shared-aarch64 test-elf-boundary-aarch64 $(AARCH64_ABI_TOPIC_TESTS)
prepare-aarch64-abi-user-linux:
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_TOPIC_LINUX_ARGS) --prepare-linux

test-abi-shared-aarch64: $(AARCH64_ABI_TOPIC_TESTS)
test-elf-boundary-aarch64: test-abi-exec-boundary-aarch64 $(filter test-abi-stack-%,$(AARCH64_ABI_TOPIC_TESTS))

test-abi-resource-limits-aarch64: private AARCH64_ABI_TOPIC_MANIFEST := build/diff-abi/resource-limits-cases.txt
test-abi-resource-limits-aarch64: build/diff-abi/resource-limits-cases.txt
$(filter test-abi-stack-%,$(AARCH64_ABI_TOPIC_TESTS)): private AARCH64_ABI_TOPIC_MANIFEST := tests/diff-abi/stack-cases.txt
$(filter test-abi-stack-%,$(AARCH64_ABI_TOPIC_TESTS)): tests/diff-abi/stack-cases.txt
$(filter-out test-abi-resource-limits-aarch64 test-abi-stack-%,$(AARCH64_ABI_TOPIC_TESTS)): test-abi-%-aarch64: tests/diff-abi/%-cases.txt
$(AARCH64_ABI_TOPIC_TESTS): test-abi-%-aarch64: $(AARCH64_ABI)/% $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-user-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_TOPIC_LINUX_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $(AARCH64_ABI)/$* --manifest $(or $(AARCH64_ABI_TOPIC_MANIFEST),tests/diff-abi/$*-cases.txt) \
	    --timeout 120 --output $(AARCH64_ABI)

$(AARCH64_ABI)/rtc: tests/aarch64/rtc.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-rtc-aarch64
test-rtc-aarch64: $(AARCH64_ABI)/rtc $(AARCH64_BUILD)/Image prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $(AARCH64_ABI)/rtc --manifest tests/aarch64/rtc-cases.txt --output $(AARCH64_ABI) \
	    --rtc base=2026-12-31T23:59:58,clock=vm --minimum-rtc-irqs 3

$(AARCH64_ABI)/user-features: tests/aarch64/user_features.c tests/aarch64/sve_feature_probe.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics $(wordlist 1,2,$^) -o $@

.PHONY: test-aarch64-user-features
test-aarch64-user-features: $(AARCH64_ABI)/user-features $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 neoverse-v1 max,sve=off,sme=off max,sve-max-vq=4 max; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/user-features --manifest tests/aarch64/user-features-cases.txt \
	        --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/remote-cow: tests/aarch64/remote_cow.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics $< -o $@

$(AARCH64_ABI)/pauth: tests/aarch64/pauth.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics \
	    -mbranch-protection=none -pthread $< -o $@

AARCH64_BTI := $(AARCH64_ABI)/bti-fixtures
AARCH64_BTI_BINARIES := $(addprefix $(AARCH64_BTI)/,guarded guarded-main bti-ld-plain plain-main bti-ld-guarded)
$(AARCH64_BTI)/guarded: private BTI_LINK := -no-pie -static -DBTI_PROPERTY=1
$(AARCH64_BTI)/guarded-main: private BTI_LINK := -pie -DBTI_PROPERTY=1 -Wl,--dynamic-linker=/bti-ld-plain
$(AARCH64_BTI)/plain-main: private BTI_LINK := -pie -Wl,--dynamic-linker=/bti-ld-guarded
$(AARCH64_BTI)/bti-ld-plain: private BTI_LINK := -shared -DBTI_JUMP_TO_ENTRY=1
$(AARCH64_BTI)/bti-ld-guarded: private BTI_LINK := -shared -DBTI_PROPERTY=1
$(AARCH64_BTI_BINARIES): tests/aarch64/bti_exec.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -march=armv8-a -nostdlib $(BTI_LINK) -Wl,-e,_start,-z,max-page-size=4096 $< -o $@

$(AARCH64_ABI)/bti: tests/aarch64/bti.c tests/aarch64/bti_assets.S $(AARCH64_BTI_BINARIES) tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics \
	    -mbranch-protection=none -Wa,-I,$(AARCH64_BTI) $(wordlist 1,2,$^) -o $@

.PHONY: test-aarch64-bti
test-aarch64-bti: $(AARCH64_ABI)/bti $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/bti --manifest tests/aarch64/bti-cases.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/pmu: tests/aarch64/pmu.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics $< -o $@

$(AARCH64_ABI)/secretmem: tests/aarch64/secretmem.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

$(AARCH64_ABI)/tagged: tests/aarch64/tagged.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -pthread $< -o $@

.PHONY: test-aarch64-tagged
test-aarch64-tagged: $(AARCH64_ABI)/tagged $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/tagged --manifest tests/aarch64/tagged-cases.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/mte: tests/aarch64/mte.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-aarch64-mte
test-aarch64-mte: $(AARCH64_ABI)/mte $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for profile in max:off max:on cortex-a710:on; do \
	    mte=''; if [ "$${profile#*:}" = on ]; then mte=--mte; fi; \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$${profile%:*}" $$mte \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/mte --manifest tests/aarch64/mte-cases.txt --output $(AARCH64_ABI); \
	done

.PHONY: test-aarch64-secretmem
test-aarch64-secretmem: $(AARCH64_ABI)/secretmem $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $(AARCH64_ABI)/secretmem --manifest tests/aarch64/secretmem-cases.txt --output $(AARCH64_ABI)

.PHONY: test-aarch64-pmu
test-aarch64-pmu: $(AARCH64_ABI)/pmu $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max,pmu=off; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/pmu --manifest tests/aarch64/pmu-cases.txt --output $(AARCH64_ABI); \
	done
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu max --icount \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $(AARCH64_ABI)/pmu --manifest tests/aarch64/pmu-cases.txt --output $(AARCH64_ABI)

.PHONY: test-aarch64-pauth
test-aarch64-pauth: $(AARCH64_ABI)/pauth $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max,pauth=off max max,pauth-qarma3=on; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/pauth --manifest tests/aarch64/pauth-cases.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/sve: tests/aarch64/sve.c tests/aarch64/sve_probe.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -march=armv8-a -mno-outline-atomics -pthread $(wordlist 1,2,$^) -o $@

.PHONY: test-aarch64-sve
test-aarch64-sve: $(AARCH64_ABI)/sve $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in max,sve-max-vq=4 max; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/sve --manifest tests/aarch64/sve-cases.txt --output $(AARCH64_ABI); \
	done

AARCH64_SME_CHECK := $(AARCH64_BUILD)/sme-context
AARCH64_SME_LINUX_ARGS := --linux-sme --linux-build "$(AARCH64_SME_CHECK)/linux" --cross "$(AARCH64_CROSS_COMPILE)"

.PHONY: prepare-aarch64-sme-linux
prepare-aarch64-sme-linux:
	python3 -B tests/aarch64/abi.py $(AARCH64_SME_LINUX_ARGS) --prepare-linux

$(AARCH64_SME_CHECK)/sme-context: tests/aarch64/sme-context.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -mgeneral-regs-only -mno-outline-atomics $< -o $@

.PHONY: test-aarch64-sme-context
test-aarch64-sme-context: $(AARCH64_SME_CHECK)/sme-context $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-sme-linux
	@set -e; for cpu in cortex-a57 max max,sme_fa64=off max,sve=off; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_SME_LINUX_ARGS) \
	        --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" --kernel $(AARCH64_BUILD)/Image \
	        --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --program $< --manifest tests/aarch64/sme-context-cases.txt \
	        --output $(AARCH64_SME_CHECK); \
	done

$(AARCH64_ABI)/fp8: tests/aarch64/fp8.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -mgeneral-regs-only -mno-outline-atomics $< -o $@

.PHONY: test-aarch64-fp8
test-aarch64-fp8: $(AARCH64_ABI)/fp8 $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-sme-linux
	@set -e; for cpu in cortex-a57 max max,sve=off,sme=off; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_SME_LINUX_ARGS) \
	        --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" --kernel $(AARCH64_BUILD)/Image \
	        --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image --program $< --manifest tests/aarch64/fp8-cases.txt \
	        --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/mops: tests/aarch64/mops.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -mno-outline-atomics -pthread $< -o $@

.PHONY: test-aarch64-mops
test-aarch64-mops: $(AARCH64_ABI)/mops $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for profile in cortex-a57:off max:off max:on; do \
	    mte=; if test "$${profile##*:}" = on; then mte=--mte; fi; \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) \
	        --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$${profile%:*}" $$mte \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $< --manifest tests/aarch64/mops-cases.txt --output $(AARCH64_ABI); \
	done

.PHONY: test-aarch64-remote-cow
test-aarch64-remote-cow: $(AARCH64_ABI)/remote-cow $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $(AARCH64_ABI)/remote-cow --manifest tests/aarch64/remote-cow-cases.txt \
	        --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/shadow-stack: tests/aarch64/shadow-stack.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-aarch64-shadow-stack
test-aarch64-shadow-stack: $(AARCH64_ABI)/shadow-stack $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    manifest=shadow-stack-cases; if test "$$cpu" = cortex-a57; then manifest=shadow-stack-unavailable-cases; fi; \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $< --manifest tests/aarch64/$$manifest.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/gcs-thread: tests/aarch64/gcs-thread.c tests/aarch64/gcs-thread-entry.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -pthread $(filter %.c %.S,$^) -o $@

.PHONY: test-aarch64-gcs-thread
test-aarch64-gcs-thread: $(AARCH64_ABI)/gcs-thread $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    manifest=gcs-thread-cases; if test "$$cpu" = cortex-a57; then manifest=gcs-thread-unavailable-cases; fi; \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $< --manifest tests/aarch64/$$manifest.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/gcs-regset: tests/aarch64/gcs-regset.c tests/aarch64/gcs-thread-entry.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -pthread $(filter %.c %.S,$^) -o $@

.PHONY: test-aarch64-gcs-regset
test-aarch64-gcs-regset: $(AARCH64_ABI)/gcs-regset $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	@set -e; for cpu in cortex-a57 max; do \
	    manifest=gcs-regset-cases; if test "$$cpu" = cortex-a57; then manifest=gcs-regset-unavailable-cases; fi; \
	    python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$$cpu" \
	        --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	        --program $< --manifest tests/aarch64/$$manifest.txt --output $(AARCH64_ABI); \
	done

$(AARCH64_ABI)/single-step: tests/aarch64/single-step.c tests/aarch64/single-step-entry.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $(filter %.c %.S,$^) -o $@

.PHONY: test-aarch64-single-step
test-aarch64-single-step: $(AARCH64_ABI)/single-step $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)" \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $< --manifest tests/aarch64/single-step-cases.txt --output $(AARCH64_ABI)

$(AARCH64_ABI)/hwdebug: tests/aarch64/hwdebug.c tests/aarch64/hwdebug-entry.S tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror $(filter %.c %.S,$^) -o $@

.PHONY: test-aarch64-hwdebug
test-aarch64-hwdebug: $(AARCH64_ABI)/hwdebug $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)" \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $< --manifest tests/aarch64/hwdebug-cases.txt --output $(AARCH64_ABI)

$(AARCH64_ABI)/perf-breakpoint: tests/aarch64/perf-breakpoint.c tests/build.mk
	@mkdir -p $(@D)
	$(AARCH64_CC) -static -O2 -Wall -Wextra -Werror -pthread -o $@ $<

.PHONY: test-aarch64-perf-breakpoint
test-aarch64-perf-breakpoint: $(AARCH64_ABI)/perf-breakpoint $(AARCH64_BUILD)/Image \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
	python3 -B tests/aarch64/abi.py $(AARCH64_ABI_ARGS) --qemu "$(QEMU_AARCH64)" $(AARCH64_GIC_ARGS) --cpu "$(AARCH64_CPU)" \
	    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
	    --program $< --manifest tests/aarch64/perf-breakpoint-cases.txt --output $(AARCH64_ABI)

AARCH64_PTY := $(AARCH64_BUILD)/pty-validation
AARCH64_PTY_BUSYBOX := $(AARCH64_PTY)/busybox-source
AARCH64_PTY_ARGS = --arch aarch64 $(AARCH64_ABI_ARGS) --musl "$(AARCH64_MUSL_ROOT)" --qemu "$(QEMU_AARCH64)" \
    --kernel $(AARCH64_BUILD)/Image --smp-kernel $(AARCH64_BUILD)/user-smp-check/kernel/Image \
    --output $(AARCH64_PTY)

$(AARCH64_PTY_BUSYBOX)/busybox: tests/aarch64/pty-busybox.config references/sources.tsv tests/build.mk
	@mkdir -p $(@D)
	@revision=$$(awk -F '\t' '$$2 == "oscomp-testsuits" {print $$5}' references/sources.tsv); \
	    test -n "$$revision" && git -C references/oscomp-testsuits cat-file -e "$$revision:busybox" && \
	    git -C references/oscomp-testsuits archive "$$revision:busybox" | tar -x -C $(@D)
	$(MAKE) -C $(@D) CROSS_COMPILE=$(AARCH64_CROSS_COMPILE) allnoconfig > $(AARCH64_PTY)/busybox-config.log 2>&1
	cp $(@D)/.config $(AARCH64_PTY)/busybox-base.config
	KCONFIG_CONFIG=$(abspath $(@D)/.config) sh references/linux/scripts/kconfig/merge_config.sh -m \
	    $(AARCH64_PTY)/busybox-base.config $< > $(AARCH64_PTY)/busybox-merge.log
	yes '' 2>/dev/null | $(MAKE) -C $(@D) CROSS_COMPILE=$(AARCH64_CROSS_COMPILE) oldconfig >> $(AARCH64_PTY)/busybox-config.log 2>&1
	@while IFS= read -r setting; do rg -qFx "$$setting" $(@D)/.config || { printf 'BusyBox missing %s\n' "$$setting"; exit 1; }; done < $<
	$(MAKE) -C $(@D) CROSS_COMPILE=$(AARCH64_CROSS_COMPILE) busybox > $(AARCH64_PTY)/busybox-build.log 2>&1

.PHONY: test-pty-aarch64 test-pty-apps-aarch64
test-pty-aarch64 test-pty-apps-aarch64: $(AARCH64_BUILD)/Image $(AARCH64_MUSL_STAMP) \
    prepare-aarch64-user-smp-test prepare-aarch64-abi-linux
test-pty-aarch64:
	python3 -B tests/userland/tty/pty_riscv.py $(AARCH64_PTY_ARGS) --case core
test-pty-apps-aarch64: $(AARCH64_PTY_BUSYBOX)/busybox
	python3 -B tests/userland/tty/pty_riscv.py $(AARCH64_PTY_ARGS) --case libc
	python3 -B tests/userland/tty/pty_riscv.py $(AARCH64_PTY_ARGS) --case script --busybox $(AARCH64_PTY_BUSYBOX)/busybox

.PHONY: test-uart-host
test-uart-host:
	python3 -B tests/host/dtb_uart_test.py
	./tests/host/uart.sh

.PHONY: test-tty-host
test-tty-host:
	@mkdir -p build/host/tty
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/random -idirafter include -fsanitize=address,undefined tests/host/tty/core.c fs/tty.c -o build/host/tty/core
	build/host/tty/core
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -DBOAROS_MAX_CPUS=8 -DBOAROS_USER_SMP=1 -Itests/host/random -idirafter include -fsanitize=address,undefined tests/host/tty/endpoints.c fs/tty.c -o build/host/tty/endpoints
	build/host/tty/endpoints
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/random -idirafter include -fsanitize=address,undefined tests/host/tty/flags.c fs/tty.c -o build/host/tty/flags
	build/host/tty/flags
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined tests/host/tty/group.c kernel/sched/tty.c kernel/pid.c kernel/cpu.c kernel/raw_lock.c -o build/host/tty/group
	build/host/tty/group

TTY_PROBE_RV := $(BUILD_DIR)/tests/user/tty-probe-rv
TTY_JOBCTRL_RV := $(BUILD_DIR)/tests/user/tty-jobctrl-rv
TTY_TERMIOS2_RV := $(BUILD_DIR)/tests/user/tty-termios2-probe-rv
$(TTY_PROBE_RV): tests/workloads/tty/probe.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -pthread -O2 -Wall -Wextra -Werror $< -o $@
$(TTY_JOBCTRL_RV): tests/workloads/tty/jobctrl_probe.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror $< -o $@
$(TTY_TERMIOS2_RV): tests/workloads/tty/termios2_probe.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -Wall -Wextra -Werror $< -o $@

.PHONY: test-tty-riscv test-tty-diff-riscv
test-tty-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	python3 -B tests/userland/tty/riscv.py --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)
test-tty-diff-riscv: $(KERNEL_RV) $(TTY_PROBE_RV) $(TTY_JOBCTRL_RV)
	python3 -B tests/userland/tty/riscv.py --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) --probe $(TTY_PROBE_RV) $(TEST_MEMORY_ARGS)
	python3 -B tests/userland/tty/riscv.py --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) --probe $(TTY_JOBCTRL_RV) --no-ctty $(TEST_MEMORY_ARGS)

.PHONY: test-pty-host
test-pty-host:
	@mkdir -p build/host/tty
	cc -std=c11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -idirafter include -fsanitize=address,undefined tests/host/devpts_test.c -o build/host/tty/devpts
	build/host/tty/devpts
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -Itests/host/random -idirafter include -fsanitize=address,undefined tests/host/tty/transport.c fs/tty.c fs/pty.c -o build/host/tty/pty-transport
	build/host/tty/pty-transport

.PHONY: test-tty-termios2-riscv
test-tty-termios2-riscv: $(KERNEL_RV) $(TTY_TERMIOS2_RV)
	python3 -B tests/userland/tty/riscv.py --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) --probe $(TTY_TERMIOS2_RV) $(TEST_MEMORY_ARGS)

.PHONY: test-pty-riscv test-pty-apps-riscv
test-pty-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	python3 -B tests/userland/tty/pty_riscv.py --case core --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)
test-pty-apps-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	python3 -B tests/userland/tty/pty_riscv.py --case libc --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)
	python3 -B tests/userland/tty/pty_riscv.py --case script --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64) $(TEST_MEMORY_ARGS)

.PHONY: test-poll-host
test-poll-host:
	@mkdir -p build/host
	cc -std=c11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 \
		-DBOAROS_MAX_CPUS=2 -DBOAROS_USER_SMP=1 \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -idirafter include \
		-fsanitize=address,undefined tests/host/poll_snapshot.c -o build/host/poll-snapshot
	build/host/poll-snapshot

.PHONY: test-epoll-host test-epoll-riscv
EPOLL_HOST_FLAGS := -std=c11 -O1 -g -Wall -Wextra -Werror -DBOAROS_HOST_IRQ_STATE=1 -DBOAROS_PAGE_SHIFT=12 \
	-ffunction-sections -fdata-sections -Wl,--gc-sections -Itests/host/random -idirafter include \
	-fsanitize=address,undefined -Wl,--wrap=kernel_raw_lock_acquire
EPOLL_HOST_SOURCES := tests/host/epoll_delivery.c kernel/raw_lock.c tests/host/cpu_context.c
test-epoll-host:
	@mkdir -p build/host
	cc $(EPOLL_HOST_FLAGS) -DBOAROS_MAX_CPUS=2 -DBOAROS_USER_SMP=1 $(EPOLL_HOST_SOURCES) -o build/host/epoll-delivery
	build/host/epoll-delivery
	cc $(EPOLL_HOST_FLAGS) -DBOAROS_MAX_CPUS=1 -DBOAROS_LOCK_DEBUG=1 $(EPOLL_HOST_SOURCES) -o build/host/epoll-delivery-up
	build/host/epoll-delivery-up stale-stream
test-epoll-riscv: $(KERNEL_RV) $(MUSL_STAMP)
	python3 -B tests/riscv/epoll.py --kernel $(KERNEL_RV) --qemu $(QEMU_RISCV64)


include tests/loongarch/build.mk

.PHONY: test-elf-layout-host
test-elf-layout-host:
	sh tests/host/elf-layout.sh

.PHONY: test-virtio-block-host
.PHONY: test-virtio-framework-host
test-virtio-framework-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -Itests/host/random -Iinclude tests/host/virtio_framework.c drivers/virtio/transport.c drivers/virtio/split_queue.c -o build/host/virtio-framework
	build/host/virtio-framework
	cc -std=c11 -Wall -Wextra -Werror -Itests/host/random -Iinclude tests/host/virtio_adapters.c drivers/virtio/transport.c drivers/virtio/mmio.c drivers/virtio/pci.c kernel/pci.c -o build/host/virtio-adapters
	build/host/virtio-adapters
test-virtio-block-host:
	python3 -B tests/host/virtio_block_diagnostics.py
	HOST_ALTERNATE_TRANSPORT=1 python3 -B tests/host/virtio_block_diagnostics.py

.PHONY: test-lwext4-dir-empty-host
test-lwext4-dir-empty-host:
	python3 -B tests/userland/lwext4-dir-empty-host.py --sanitize

.PHONY: test-sync-host
test-sync-host:
	@mkdir -p build/host
	@set -e; for cpus in 1 2; do for debug in 0 1; do \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=$$cpus -DBOAROS_PAGE_SHIFT=12 -DBOAROS_LOCK_DEBUG=$$debug \
		-Itests/host/sync -idirafter include tests/host/sync.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c -o build/host/sync-$$cpus-$$debug; \
		build/host/sync-$$cpus-$$debug; \
	done; done

.PHONY: test-mm-pin-host test-memory-object-concurrency-host test-mm-shared-concurrency-host test-file-mapping-concurrency-host
test-file-mapping-concurrency-host:
	@mkdir -p build/host/mm
	@set -e; for shift in 12 14; do \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -DBOAROS_LOCK_DEBUG=1 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=$$shift -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/file_mapping_concurrency.c tests/host/mm/context.c fs/file_mapping.c fs/vfs.c kernel/posix_acl.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c kernel/physical_page.c mm/heap.c \
		-Wl,--gc-sections -o build/host/mm/file-mapping-$$shift; \
		timeout 30s build/host/mm/file-mapping-$$shift || exit $$?; \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=$$shift -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/memory_file_source.c tests/host/mm/context.c tests/host/mm/file_unavailable.c \
		fs/vfs.c kernel/credentials.c kernel/posix_acl.c fs/tmpfs.c fs/open_file.c fs/block_file.c kernel/block.c fs/file_mapping.c fs/record_lock.c fs/flock.c kernel/namespace.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/hugetlb.c \
		-Wl,--gc-sections,--wrap=kernel_heap_allocate_zeroed -o build/host/mm/file-source-$$shift; \
		timeout 30s build/host/mm/file-source-$$shift; \
	done
test-memory-object-concurrency-host:
	@mkdir -p build/host/mm
	@set -e; for shift in 12 14; do \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=$$shift -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/memory_object_concurrency.c tests/host/mm/context.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c \
		-Wl,--gc-sections,--wrap=physical_page_allocate_two_references,--wrap=physical_page_allocate,--wrap=physical_page_resolve,--wrap=kernel_heap_allocate_zeroed \
		-o build/host/mm/object-$$shift; \
		timeout 30s build/host/mm/object-$$shift; \
	done

test-mm-pin-host:
	@mkdir -p build/host/mm
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_pin.c tests/host/mm/unavailable.c tests/host/mm/context.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c \
		-Wl,--gc-sections,--wrap=kernel_mm_pin_user_page,--wrap=kernel_raw_lock_acquire,--wrap=physical_page_resolve -o build/host/mm/pin
	build/host/mm/pin

.PHONY: test-mm-activity-host
test-mm-activity-host:
	sh tests/host/mm-activity.sh

.PHONY: test-mm-concurrency-host
test-mm-concurrency-host:
	@mkdir -p build/host/mm
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_concurrency.c tests/host/mm/unavailable.c tests/host/mm/context.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c \
		-Wl,--gc-sections,--wrap=physical_page_allocate,--wrap=kernel_raw_lock_acquire,--wrap=kernel_heap_allocate_nosleep -o build/host/mm/concurrency
	timeout 30s build/host/mm/concurrency
	sh tests/host/mm-activity.sh
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_zero.c tests/host/mm/unavailable.c tests/host/mm/context.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c arch/riscv/sv39.c -Wl,--gc-sections -o build/host/mm/zero
	timeout 30s build/host/mm/zero

.PHONY: test-futex-host
test-futex-host:
	sh tests/host/futex.sh

.PHONY: test-mm-remap-host
test-mm-remap-host:
	sh tests/host/mm-remap.sh

test-mm-shared-concurrency-host:
	@mkdir -p build/host/mm
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_shared.c tests/host/mm/unavailable.c tests/host/mm/context.c \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c \
		-Wl,--gc-sections,--wrap=kernel_memory_object_prepare_fault -o build/host/mm/shared
	timeout 30s build/host/mm/shared


.PHONY: test-mm-file-concurrency-host
.PHONY: test-page-cache-concurrency-host
test-page-cache-concurrency-host:
	sh tests/host/page-cache-concurrency.sh

.PHONY: test-tmpfs-host
test-tmpfs-host:
	sh tests/host/tmpfs.sh

test-mm-file-concurrency-host:
	@mkdir -p build/host/mm
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_file.c tests/host/mm/context.c tests/host/mm/file_unavailable.c \
		fs/vfs.c kernel/posix_acl.c fs/tmpfs.c fs/open_file.c fs/block_file.c kernel/block.c fs/file_mapping.c fs/record_lock.c fs/flock.c kernel/namespace.c \
		kernel/cpu.c kernel/raw_lock.c kernel/credentials.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c \
		-Wl,--gc-sections,--wrap=kernel_lock_release,--wrap=kernel_open_file_prepare_mapping_page,--wrap=kernel_memory_object_prepare_fault,--wrap=kernel_rwlock_write,--wrap=physical_page_allocate,--wrap=kernel_heap_allocate_zeroed -o build/host/mm/file-concurrency
	timeout 30s build/host/mm/file-concurrency
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections \
		-DBOAROS_PAGE_SHIFT=12 -Itests/host/mm -Itests/host/sync -idirafter include \
		tests/host/mm_file_single_wait.c tests/host/mm/context.c tests/host/mm/file_unavailable.c \
		fs/vfs.c kernel/posix_acl.c fs/tmpfs.c fs/open_file.c fs/block_file.c kernel/block.c fs/file_mapping.c fs/record_lock.c fs/flock.c kernel/namespace.c \
		kernel/cpu.c kernel/raw_lock.c kernel/credentials.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
		kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c \
		-Wl,--gc-sections,--wrap=kernel_open_file_prepare_mapping_page,--wrap=kernel_rwlock_read,--wrap=kernel_rwlock_try_read -o build/host/mm/file-single-wait
	timeout 30s build/host/mm/file-single-wait
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -DMM_TEST_ELF_SOURCE=1 -Itests/host/mm -Itests/host/sync -idirafter include tests/host/mm_source_release.c kernel/read_source.c kernel/elf64.c kernel/elf64_source.c kernel/namespace.c tests/host/mm/context.c tests/host/mm/file_unavailable.c fs/vfs.c kernel/posix_acl.c fs/tmpfs.c fs/open_file.c fs/block_file.c kernel/block.c fs/file_mapping.c fs/record_lock.c fs/flock.c kernel/cpu.c kernel/raw_lock.c kernel/credentials.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c -Wl,--gc-sections,--wrap=kernel_open_file_release,--wrap=kernel_vfs_close,--wrap=kernel_file_mapping_register,--wrap=kernel_file_mapping_drain,--wrap=kernel_heap_release,--wrap=kernel_vma_set_backing_in_use,--wrap=physical_page_allocate,--wrap=kernel_vfs_file_mincore_allowed,--wrap=kernel_open_file_prepare_mapping_page,--wrap=kernel_lock_release,--wrap=kernel_elf64_source_page -o build/host/mm/source-release
	timeout 30s build/host/mm/source-release

.PHONY: test-allocator-concurrency-host
test-allocator-concurrency-host:
	@mkdir -p build/host
	@for shift in 12 14; do \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=4 -DBOAROS_PAGE_SHIFT=$$shift \
			-DBOAROS_USER_SMP=1 -ffunction-sections -Wl,--gc-sections \
			-Itests/host/sync -idirafter include tests/host/allocator_concurrency.c \
			kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/physical_page.c mm/heap.c -o build/host/allocator-concurrency-$$shift && \
		build/host/allocator-concurrency-$$shift || exit; \
	done

$(BUILD_DIR)/sync-%.o: tests/common/sync.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -DBOAROS_SYNC_CASE=$* -c $< -o $@
$(BUILD_DIR)/sync-%: $(OBJECTS) $(BUILD_DIR)/sync-%.o arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_main -o $@ $(OBJECTS) $(BUILD_DIR)/sync-$*.o
.PHONY: test-sync-riscv
test-sync-riscv: $(foreach case,0 1 2 3 4,$(BUILD_DIR)/sync-$(case))
	python3 -B tests/common/sync.py --arch riscv --qemu $(QEMU_RISCV64) --kernel-dir $(BUILD_DIR)
test-riscv: test-sync-riscv

.PHONY: test-wait-host
test-wait-host:
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include tests/host/wait.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/park.c kernel/sched/runqueue.c -Wl,--wrap=kernel_raw_lock_acquire,--wrap=kernel_raw_lock_release -o build/host/wait
	build/host/wait

$(BUILD_DIR)/wait-native.o: tests/common/wait.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@
$(BUILD_DIR)/wait-native: $(OBJECTS) $(BUILD_DIR)/wait-native.o arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_scheduler_init,--wrap=kernel_wait_backend_switch,--wrap=kernel_wait_backend_switch_locked -o $@ $(OBJECTS) $(BUILD_DIR)/wait-native.o
.PHONY: test-wait-riscv
test-wait-riscv: $(BUILD_DIR)/wait-native
	python3 -B tests/common/wait.py --arch riscv --qemu $(QEMU_RISCV64) --kernel-dir $(BUILD_DIR)

$(BUILD_DIR)/sched-lifecycle-native.o: tests/common/wait.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -DBOAROS_SCHED_LIFECYCLE=1 -c $< -o $@
$(BUILD_DIR)/sched-lifecycle-native: $(OBJECTS) $(BUILD_DIR)/sched-lifecycle-native.o arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -Wl,--wrap=kernel_scheduler_init,--wrap=kernel_wait_backend_switch,--wrap=kernel_wait_backend_switch_locked -o $@ $(OBJECTS) $(BUILD_DIR)/sched-lifecycle-native.o
.PHONY: test-sched-lifecycle-riscv
test-sched-lifecycle-riscv: $(BUILD_DIR)/sched-lifecycle-native
	python3 -B tests/common/wait.py --arch riscv --qemu $(QEMU_RISCV64) --kernel-dir $(BUILD_DIR) --case sched-lifecycle
-include $(BUILD_DIR)/sched-lifecycle-native.d
test-riscv: test-sched-lifecycle-riscv

.PHONY: test-sleep-lock-host
test-sleep-lock-host:
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=12 -DBOAROS_TEST_IRQ_RESTORE=1 -Itests/host/sync -idirafter include tests/host/sleep_lock.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/park.c kernel/sched/sync.c kernel/time.c -Wl,--wrap=kernel_raw_lock_release,--wrap=kernel_raw_lock_acquire -o build/host/sleep-lock
	build/host/sleep-lock

test-riscv: test-wait-riscv

$(BUILD_DIR)/sync-%.d: ;
-include $(BUILD_DIR)/wait-native.d $(wildcard $(BUILD_DIR)/sync-*.d)

.PHONY: test-files-concurrency-host
.PHONY: test-directory-batch-host
test-directory-batch-host:
	FILE_IO_DIRECTORIES_ONLY=1 FILE_IO_HOST_TCP=0 sh tests/host/file-io-concurrency.sh

.PHONY: test-file-io-concurrency-host
test-file-io-concurrency-host:
	sh tests/host/file-io-concurrency.sh

.PHONY: test-write-target-host test-readahead-host
test-write-target-host:
	sh tests/host/write-target.sh

test-readahead-host:
	sh tests/host/readahead.sh

.PHONY: test-ext4-node-resource-host
test-ext4-node-resource-host:
	FILE_IO_HOST_BUILD=$${FILE_IO_HOST_BUILD:-build/host/ext4-node-resource} \
	FILE_IO_HOST_TEST_SOURCE=tests/host/ext4_node_resource.c FILE_IO_HOST_TCP=0 \
	FILE_IO_HOST_LDFLAGS='-Wl,--wrap=kernel_heap_release,--wrap=ext4_fs_set_inode_checksum,--wrap=jbd_trans_set_block_dirty_range,--wrap=boaros_lwext4_inode_get,--wrap=ext4_metadata_execute,--wrap=ext4_fclose' \
	sh tests/host/file-io-concurrency.sh

.PHONY: test-ext4-acl-xattr-host
test-ext4-acl-xattr-host:
	FILE_IO_HOST_BUILD=$${FILE_IO_HOST_BUILD:-build/host/ext4-acl-xattr} \
	FILE_IO_HOST_TEST_SOURCE=tests/host/ext4_acl_xattr.c FILE_IO_HOST_TCP=0 \
	FILE_IO_HOST_LDFLAGS='-Wl,--wrap=ext4_balloc_alloc_block,--wrap=ext4_trans_block_get' \
	sh tests/host/file-io-concurrency.sh
	FILE_IO_HOST_BUILD=$${FILE_IO_HOST_BUILD:-build/host/ext4-acl-xattr} \
	sh tests/host/ext4-acl-nojournal.sh

.PHONY: test-posix-acl-host
test-posix-acl-host:
	@mkdir -p build/host
	cc -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/host/posix_acl.c kernel/posix_acl.c -o build/host/posix-acl
	build/host/posix-acl

test-files-concurrency-host:
	sh tests/host/files-concurrency.sh

.PHONY: test-mqueue-host test-netlink-notify-host
test-mqueue-host:
	sh tests/host/mqueue.sh

test-netlink-notify-host:
	sh tests/host/netlink-notify.sh

.PHONY: test-pipe-concurrency-host
test-pipe-concurrency-host:
	sh tests/host/pipe-concurrency.sh

.PHONY: test-scheduler-stack-slots-host
test-scheduler-stack-slots-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do for cores in 1 4; do \
		out=build/host/kernel-stack-slots-$$shift-$$cores; \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
			-DBOAROS_PAGE_SHIFT=$$shift -DBOAROS_MAX_CPUS=$$cores -DBOAROS_USER_SMP=$$((cores>1)) \
			-Itests/host/sync -idirafter include tests/host/kernel_stack_slots.c kernel/credentials.c \
			kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/park.c -Wl,--gc-sections -o $$out; \
		$$out; \
	done; done

.PHONY: test-scheduler-handoff-host
test-scheduler-handoff-host: test-scheduler-stack-slots-host
	@mkdir -p build/host
	@set -e; for shift in 12 14; do for debug in 0 1; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -DBOAROS_LOCK_DEBUG=$$debug -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/sync -idirafter include tests/host/sched_handoff.c kernel/credentials.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/park.c kernel/sched/wait.c kernel/sched/core.c kernel/sched/process.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/rlimit.c kernel/seccomp.c kernel/sched/cgroup.c fs/cgroupfs.c kernel/sched/seccomp.c kernel/sched/lifetime.c kernel/sched/identity.c kernel/pid.c kernel/sched/policy.c kernel/sched/runqueue.c -Wl,--gc-sections,--wrap=scheduler_switch_claimed,--wrap=kernel_raw_lock_acquire,--wrap=kernel_wait_backend_quiesce -o build/host/scheduler-handoff-$$shift-$$debug; \
		build/host/scheduler-handoff-$$shift-$$debug; \
	done; done

.PHONY: test-cgroup-pid-view-host
test-cgroup-pid-view-host:
	@mkdir -p build/host/cgroup-pid-view
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -fno-omit-frame-pointer -fsanitize=address,undefined -ffunction-sections -fdata-sections -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/sync -idirafter include tests/host/cgroup_pid_view.c kernel/sched/identity.c kernel/pid.c kernel/cpu.c kernel/raw_lock.c -Wl,--gc-sections -o build/host/cgroup-pid-view/owner-$$shift; \
	build/host/cgroup-pid-view/owner-$$shift; done

.PHONY: test-posix-timer-host
test-posix-timer-host:
	@mkdir -p build/host/posix-timer
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -DBOAROS_HOST_IRQ_STATE=1 -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/random -idirafter include -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined tests/host/posix_timer.c kernel/credentials.c kernel/sched/posix_timer.c kernel/signal_pending.c kernel/raw_lock.c tests/host/cpu_context.c -o build/host/posix-timer/owner-$$shift; \
	build/host/posix-timer/owner-$$shift; done

.PHONY: test-signal-pending-host
test-signal-pending-host:
	@mkdir -p build/host/signal-pending
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -DBOAROS_HOST_IRQ_STATE=1 -DBOAROS_PAGE_SHIFT=$$shift -DBOAROS_MAX_CPUS=2 -Itests/host/random -idirafter include -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined tests/host/signal_pending.c kernel/credentials.c kernel/signal_pending.c kernel/raw_lock.c tests/host/cpu_context.c -o build/host/signal-pending/cases-$$shift; \
	build/host/signal-pending/cases-$$shift; done

.PHONY: test-signal-stack-host
test-signal-stack-host:
	@mkdir -p build/host
	@for shift in 12 14; do \
		cc -std=gnu11 -O2 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/random -idirafter include tests/host/signal_stack.c kernel/signal_stack.c -o build/host/signal-stack-$$shift && build/host/signal-stack-$$shift || exit 1; \
	done

.PHONY: test-sched-concurrency-host
.PHONY: test-task-request-cleanup-host
test-task-request-cleanup-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/sync -idirafter include tests/host/task_request_cleanup.c -Wl,--gc-sections -o build/host/task-request-cleanup-$$shift; \
	build/host/task-request-cleanup-$$shift; done

.PHONY: test-proc-index-host
.PHONY: test-proc-sysvipc-host
test-proc-sysvipc-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=$$shift -ffunction-sections -fdata-sections -Itests/host/sync -idirafter include tests/host/proc_sysvipc.c -Wl,--gc-sections -o build/host/proc-sysvipc-$$shift; \
	build/host/proc-sysvipc-$$shift; done

.PHONY: test-proc-maps-host
test-proc-maps-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=$$shift -ffunction-sections -fdata-sections -Itests/host/sync -idirafter include tests/host/proc_maps.c -Wl,--gc-sections -o build/host/proc-maps-$$shift; \
	build/host/proc-maps-$$shift; done

test-proc-index-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -DBOAROS_LOCK_DEBUG=1 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=$$shift -Itests/host/sync -idirafter include tests/host/proc_index.c kernel/credentials.c kernel/user_namespace.c kernel/sched/identity.c kernel/pid.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c -Wl,--gc-sections -o build/host/proc-index-$$shift; \
	build/host/proc-index-$$shift; build/host/proc-index-$$shift snapshot; build/host/proc-index-$$shift remote-mm; build/host/proc-index-$$shift comm; done

test-sched-concurrency-host:
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include tests/host/sched_concurrency.c tests/host/signal_owner.c tests/host/pid_namespace_shutdown.c kernel/namespace.c kernel/signal_pending.c kernel/reboot.c kernel/credentials.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/park.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/rlimit.c kernel/seccomp.c kernel/sched/cgroup.c kernel/sched/seccomp.c fs/cgroupfs.c kernel/sched/lifetime.c tests/host/pid_namespace_ptrace.c kernel/sched/exec.c kernel/sched/proc.c kernel/sched/identity.c kernel/pid.c kernel/sched/futex_pi.c kernel/sched/policy.c kernel/sched/runqueue.c -Wl,--gc-sections,--wrap=kernel_sched_policy_charge,--wrap=kernel_sched_policy_set,--wrap=kernel_raw_lock_acquire,--wrap=kernel_raw_lock_release -o build/host/sched-concurrency
	build/host/sched-concurrency
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include tests/host/process_child_links.c kernel/sched/identity.c kernel/pid.c kernel/cpu.c kernel/raw_lock.c -Wl,--gc-sections -o build/host/process-child-links
	build/host/process-child-links

test-riscv: test-scheduler-handoff-riscv

.PHONY: test-smp-host test-smp-riscv test-user-smp-host
# Reuse the real scheduler model for protocol-local qualification and owner handoff.
.PHONY: test-socket-protocol-host
test-socket-protocol-host:
	@mkdir -p $(or $(SOCKET_PROTOCOL_HOST_BUILD),build/host/socket-protocol)
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -include sys/types.h -include limits.h -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -DBOAROS_USER_SMP=1 -DSOCKET_PROTOCOL_CASES -Itests/host/sync -idirafter include -idirafter net/lwip_port/include -idirafter third_party/lwip/src/include tests/host/user_smp.c tests/host/user_stop.c kernel/signal_pending.c kernel/credentials.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c kernel/sched/wait.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/rlimit.c kernel/seccomp.c kernel/sched/seccomp.c kernel/sched/lifetime.c kernel/sched/policy.c kernel/sched/runqueue.c third_party/lwip/src/core/ip.c third_party/lwip/src/core/stats.c -Wl,--gc-sections,--wrap=kernel_raw_lock_acquire,--wrap=kernel_raw_lock_release,--wrap=kernel_scheduler_wake_signal,--wrap=kernel_wait_backend_quiesce,--wrap=kernel_rwlock_write,--wrap=kernel_rwlock_try_write -o $(or $(SOCKET_PROTOCOL_HOST_BUILD),build/host/socket-protocol)/scope
	$(or $(SOCKET_PROTOCOL_HOST_BUILD),build/host/socket-protocol)/scope

USER_SMP_HOST_BUILD = cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=$(1) -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -DBOAROS_USER_SMP=1 -Itests/host/sync -idirafter include tests/host/user_smp.c tests/host/user_stop.c kernel/signal_pending.c kernel/credentials.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c kernel/sched/wait.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/rlimit.c kernel/seccomp.c kernel/sched/seccomp.c kernel/sched/lifetime.c kernel/sched/policy.c kernel/sched/runqueue.c -Wl,--gc-sections,--wrap=kernel_raw_lock_acquire,--wrap=kernel_raw_lock_release,--wrap=kernel_scheduler_wake_signal,--wrap=kernel_wait_backend_quiesce -o $(2)

.PHONY: user-smp-host test-user-smp-fair-host test-user-smp-rt-host
user-smp-host:
	@mkdir -p build/host
	$(call USER_SMP_HOST_BUILD,2,build/host/user-smp)

test-user-smp-rt-host:
	@mkdir -p build/host
	$(call USER_SMP_HOST_BUILD,4,build/host/user-smp-rt)
	build/host/user-smp-rt --rt-balance-only

test-user-smp-fair-host: user-smp-host
	build/host/user-smp --fair-balance-only

test-user-smp-host: user-smp-host
	@mkdir -p build/host/mm
	$(MAKE) test-service-scope-host
	build/host/user-smp
	python3 -B tests/smp/test_user.py
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -DBOAROS_USER_SMP=1 -DREMOTE_USER_CASE=1 -Itests/host/mm -Itests/host/sync -idirafter include tests/host/mm_activity.c tests/host/mm/unavailable.c tests/host/mm/context.c kernel/sched/proc.c kernel/sched/accounting.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c kernel/physical_page.c mm/heap.c mm/memory_object.c mm/vma.c mm/hugetlb.c mm/mm.c mm/uaccess.c arch/riscv/sv39.c -Wl,--gc-sections,--wrap=riscv_sv39_user_detach_range,--wrap=physical_page_try_base,--wrap=physical_page_allocate,--wrap=physical_page_map_owned -o build/host/mm/remote-user
	timeout 30s build/host/mm/remote-user

.PHONY: test-user-smp-fair-riscv
FAIR_BALANCE_ELF := $(USER_SMP_BUILD)/fair-balance-rv
$(FAIR_BALANCE_ELF): tests/workloads/smp/fair_balance.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -o $@ $<

test-user-smp-fair-riscv: $(FAIR_BALANCE_ELF)
	$(MAKE) kernel-rv-user-smp
	python3 -B tests/smp/fair_balance.py --kernel $(USER_SMP_BUILD)/kernel-rv --program $(FAIR_BALANCE_ELF) --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE)

.PHONY: test-user-smp-rt-riscv
RT_BALANCE_ELF := $(USER_SMP_BUILD)/rt-balance-rv
$(RT_BALANCE_ELF): tests/workloads/smp/rt_balance.c $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(MUSL_GCC_FLAGS) -static -O2 -o $@ $<

test-user-smp-rt-riscv: $(RT_BALANCE_ELF)
	$(MAKE) kernel-rv-user-smp
	python3 -B tests/smp/rt_balance.py --kernel $(USER_SMP_BUILD)/kernel-rv --program $(RT_BALANCE_ELF) --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE)

.PHONY: test-user-smp-riscv
USER_SMP_ELF := build/riscv-user-smp$(SMP_BUILD_SUFFIX)/user-smp-rv
$(USER_SMP_ELF): tests/userland/user_smp.c tests/userland/user_smp_many.h tests/userland/user_smp_probe.S $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(shell $(MUSL_ROOT)/bin/musl-gcc -fno-link-libatomic -E -x c /dev/null >/dev/null 2>&1 && echo -fno-link-libatomic) -static -O2 -pthread -Wall -Wextra -Werror -o $@ tests/userland/user_smp.c tests/userland/user_smp_probe.S
USER_SMP_DYNAMIC_ELF := build/riscv-user-smp$(SMP_BUILD_SUFFIX)/user-smp-dynamic-rv
$(USER_SMP_DYNAMIC_ELF): tests/userland/user_smp.c tests/userland/user_smp_many.h tests/userland/user_smp_probe.S $(MUSL_LDSO)
	@mkdir -p $(dir $@)
	$(MUSL_ROOT)/bin/musl-gcc $(shell $(MUSL_ROOT)/bin/musl-gcc -fno-link-libatomic -E -x c /dev/null >/dev/null 2>&1 && echo -fno-link-libatomic) -DBOAROS_SMP_DYNAMIC=1 -Wl,--dynamic-linker=/lib/ld-musl-riscv64.so.1 -fPIC -pie -O2 -pthread -Wall -Wextra -Werror -o $@ tests/userland/user_smp.c tests/userland/user_smp_probe.S
test-user-smp-riscv: $(USER_SMP_ELF) $(USER_SMP_DYNAMIC_ELF) $(PTHREAD_TLS_DSO_RV)
	$(MAKE) kernel-rv-user-smp
	python3 -B tests/smp/user.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(USER_SMP_BUILD)/kernel-rv --program $(USER_SMP_ELF) $(if $(filter 8,$(SMP_CPUS)),--cpus 8,$(if $(filter 4,$(SMP_CPUS)),--cpus 4 --cpus 2 --cpus 1,)) $(TEST_MEMORY_ARGS)
	python3 -B tests/smp/user.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(USER_SMP_BUILD)/kernel-rv $(if $(filter 8,$(SMP_CPUS)),--cpus 8,$(if $(filter 4,$(SMP_CPUS)),--cpus 4 --cpus 2 --cpus 1,)) --program $(USER_SMP_DYNAMIC_ELF) --loader $(MUSL_LDSO) --library $(PTHREAD_TLS_DSO_RV) $(TEST_MEMORY_ARGS)
.PHONY: test-user-smp-runtime-riscv
.PHONY: test-user-smp-programs-riscv
.PHONY: test-user-smp-composition-host test-user-smp-composition-riscv test-wait-process-smp-riscv
COMPOSITION_ELF := build/riscv-user-smp$(SMP_BUILD_SUFFIX)-composition/composition-rv
$(COMPOSITION_ELF): tests/userland/user_smp_composition.c tests/smp/composition_protocol.h $(MUSL_STAMP)
	@mkdir -p $(dir $@)
	build/riscv/musl-root/bin/musl-gcc $(shell build/riscv/musl-root/bin/musl-gcc -fno-link-libatomic -E -x c /dev/null >/dev/null 2>&1 && echo -fno-link-libatomic) -static -O2 -pthread -Wall -Wextra -Werror -o $@ tests/userland/user_smp_composition.c
test-user-smp-composition-host:
	python3 -B tests/smp/test_composition.py
test-user-smp-composition-riscv: $(COMPOSITION_ELF) $(SQLITE_ROLLBACK_RV) $(SQLITE_WAL_RV) $(SQLITE_CLI_INIT_RV) $(SQLITE_CLI_STATIC_RV) $(SQLITE_CLI_DYNAMIC_RV) $(MUSL_LDSO) test-user-smp-composition-host
	python3 -B tests/smp/composition.py --firmware $(QEMU_RISCV_FIRMWARE) --qemu $(QEMU_RISCV64) --program $(COMPOSITION_ELF) $(TEST_MEMORY_ARGS)
test-wait-process-smp-riscv: $(COMPOSITION_ELF) test-user-smp-composition-host
	python3 -B tests/smp/composition.py --scene wait --firmware $(QEMU_RISCV_FIRMWARE) --qemu $(QEMU_RISCV64) --program $(COMPOSITION_ELF) $(TEST_MEMORY_ARGS)

AARCH64_COMPOSITION := $(AARCH64_BUILD)/composition
AARCH64_COMPOSITION_PROGRAMS := supervisor sqlite-wal sqlite-delete sqlite-cli-init sqlite3-static sqlite3-dynamic

$(AARCH64_COMPOSITION)/supervisor: tests/userland/user_smp_composition.c tests/smp/composition_protocol.h $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -static -O2 -pthread -Wall -Wextra -Werror $(AARCH64_DYNAMIC_LD) -o $@ $<

$(AARCH64_COMPOSITION)/sqlite3.o: $(SQLITE_SOURCE) $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -O2 -pthread -fPIC -c -o $@ $<

$(AARCH64_COMPOSITION)/sqlite-wal: tests/workloads/sqlite/wal.c
$(AARCH64_COMPOSITION)/sqlite-delete: tests/workloads/sqlite/rollback.c
$(AARCH64_COMPOSITION)/sqlite-wal $(AARCH64_COMPOSITION)/sqlite-delete: $(AARCH64_COMPOSITION)/sqlite3.o
	$(AARCH64_MUSL_CC) -static -O2 -pthread $(AARCH64_DYNAMIC_LD) -I$(dir $(SQLITE_SOURCE)) -o $@ $^ -ldl

$(AARCH64_COMPOSITION)/sqlite-cli-init: tests/workloads/sqlite/cli_init.c $(AARCH64_MUSL_STAMP)
	@mkdir -p $(@D)
	$(AARCH64_MUSL_CC) -static -O2 $(AARCH64_DYNAMIC_LD) -o $@ $<

$(AARCH64_COMPOSITION)/sqlite3-static: private AARCH64_COMPOSITION_LINK := -static
$(AARCH64_COMPOSITION)/sqlite3-dynamic: private AARCH64_COMPOSITION_LINK := -fPIE -pie -Wl,--dynamic-linker=/lib/ld-musl-aarch64.so.1
$(AARCH64_COMPOSITION)/sqlite3-static $(AARCH64_COMPOSITION)/sqlite3-dynamic: $(AARCH64_COMPOSITION)/sqlite3.o
	$(AARCH64_MUSL_CC) -O2 -pthread $(AARCH64_COMPOSITION_LINK) $(AARCH64_DYNAMIC_LD) \
	    -o $@ $(dir $(SQLITE_SOURCE))/shell.c $< -ldl

.PHONY: prepare-aarch64-composition-kernel test-user-smp-composition-aarch64
prepare-aarch64-composition-kernel:
	$(MAKE) AARCH64_CPUS=8 AARCH64_USER_SMP=1 AARCH64_BUILD=$(AARCH64_COMPOSITION)/kernel \
	    INIT_CONFIG=tests/smp/composition-init.json kernel-aarch64

test-user-smp-composition-aarch64: $(addprefix $(AARCH64_COMPOSITION)/,$(AARCH64_COMPOSITION_PROGRAMS)) \
    prepare-aarch64-composition-kernel prepare-aarch64-abi-linux test-user-smp-composition-host
	python3 -B tests/aarch64/composition-run.py $(AARCH64_ABI_ARGS) $(AARCH64_GIC_ARGS) --qemu "$(QEMU_AARCH64)" \
	    --cpu "$(AARCH64_CPU)" --inputs $(AARCH64_COMPOSITION) --kernel $(AARCH64_COMPOSITION)/kernel/Image \
	    --loader $(AARCH64_MUSL_ROOT)/lib/ld-musl-aarch64.so.1 $(TEST_MEMORY_ARGS)

test-user-smp-programs-riscv: test-program-inventory-host
	$(MAKE) kernel-rv-user-smp
	python3 -B tests/userland/inventory/run.py --execution-profile rv-user-smp --firmware $(QEMU_RISCV_FIRMWARE) --qemu $(QEMU_RISCV64) --reuse-builds $(TEST_MEMORY_ARGS)
test-user-smp-runtime-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO) build/diff-abi/selected-rv
	$(MAKE) kernel-rv-user-smp
	python3 -B tests/smp/user.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(USER_SMP_BUILD)/kernel-rv --program build/diff-abi/selected-rv --manifest tests/diff-abi/selected-cases.txt $(TEST_MEMORY_ARGS)
	python3 -B tests/smp/runtime.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(USER_SMP_BUILD)/kernel-rv --program $(REAL_USERLAND_RV) --pthread-program $(PTHREAD_USERLAND_RV) --tls $(PTHREAD_TLS_DSO_RV) --loader $(MUSL_LDSO) $(TEST_MEMORY_ARGS)
.PHONY: test-mm-smp-riscv
test-mm-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm --qemu $(QEMU_RISCV64) \
		--firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv \
		--output build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/runs
	@set -e; for profile in rfence-error mm-fence-i; do \
		$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 SMP_TEST_PROFILE=$$profile COST_DIAGNOSTICS=0 all; \
		python3 -B tests/smp/riscv.py --contract mm --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/$$profile/kernel-rv --profile $$profile --output build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/runs/$$profile; \
	done
.PHONY: test-riscv-rfence-host
test-riscv-rfence-host:
	sh tests/host/riscv-rfence.sh
test-smp-host: test-riscv-rfence-host
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=4 -Itests/host/sync -idirafter include tests/host/cpu_events.c -o build/host/cpu-events
	build/host/cpu-events
	python3 -B tests/host/smp_dtb_test.py
	python3 -B tests/smp/mm_contract_test.py
	@mkdir -p build/host
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=2 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include tests/host/smp_sched.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/wait.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/sched/policy.c kernel/sched/runqueue.c -Wl,--gc-sections -o build/host/smp-sched
	build/host/smp-sched
	cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=4 -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=12 -Itests/host/sync -idirafter include tests/host/smp_sched.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c kernel/sched/wait.c kernel/sched/scheduling.c kernel/sched/accounting.c kernel/sched/policy.c kernel/sched/runqueue.c -Wl,--gc-sections -o build/host/smp-sched4
	build/host/smp-sched4
test-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 SMP_TEST_PROFILE=normal COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-smp$(SMP_BUILD_SUFFIX)-test/kernel-rv $(if $(filter 8,$(SMP_CPUS)),--cpus 8,$(if $(filter 4,$(SMP_CPUS)),--cpus 4 --cpus 2 --cpus 1,))
	@set -e; for profile in missing-rfence denied-start handshake-timeout guard denied-stop rfence-error; do \
		$(MAKE) SMP=1 SMP_TEST=1 SMP_TEST_PROFILE=$$profile COST_DIAGNOSTICS=0 all; \
		python3 -B tests/smp/riscv.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-smp$(SMP_BUILD_SUFFIX)-test/$$profile/kernel-rv --profile $$profile $(if $(filter 4 8,$(SMP_CPUS)),--cpus $(SMP_CPUS),) --output build/riscv-smp$(SMP_BUILD_SUFFIX)/runs/$$profile; \
	done

.PHONY: test-smp-fpu-setup-riscv
test-smp-fpu-setup-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 COST_DIAGNOSTICS=0 BUILD_DIR=build/riscv-smp$(SMP_BUILD_SUFFIX)-test/fpu-setup/riscv KERNEL_RV=build/riscv-smp$(SMP_BUILD_SUFFIX)-test/fpu-setup/kernel-rv CFLAGS_EXTRA=-DBOAROS_SMP_FPU_SETUP_TEST=1 all
	python3 -B tests/smp/riscv.py --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-smp$(SMP_BUILD_SUFFIX)-test/fpu-setup/kernel-rv --output build/riscv-smp$(SMP_BUILD_SUFFIX)/runs/fpu-setup --require-fpu-setup

.PHONY: test-smp-userland-riscv
.PHONY: test-mm-smp-userland-riscv
test-mm-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(CURDIR)/build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(CURDIR)/build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done
test-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 SMP_TEST_PROFILE=normal COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(CURDIR)/build/riscv-smp$(SMP_BUILD_SUFFIX)/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(CURDIR)/build/riscv-smp$(SMP_BUILD_SUFFIX)-test/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done

.PHONY: test-mm-shared-smp-riscv test-mm-shared-smp-userland-riscv
test-mm-shared-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm-shared --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv --output build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/runs
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 SMP_TEST_PROFILE=rfence-error COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm-shared --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/rfence-error/kernel-rv --profile rfence-error --output build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/runs/rfence-error

test-mm-shared-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(CURDIR)/build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(CURDIR)/build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done


.PHONY: test-mm-file-smp-riscv test-mm-file-smp-userland-riscv
test-mm-file-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm-file --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv --output build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/runs
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 SMP_TEST_PROFILE=rfence-error COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm-file --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/rfence-error/kernel-rv --profile rfence-error --output build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/runs/rfence-error

test-mm-file-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(CURDIR)/build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(CURDIR)/build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done

.PHONY: test-mm-disk-concurrency-host test-mm-disk-smp-riscv test-mm-disk-smp-userland-riscv
test-mm-disk-concurrency-host:
	sh tests/host/mm-disk-concurrency.sh

test-mm-disk-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	$(CC) $(CPPFLAGS) $(CFLAGS) -nostdlib -static -Wl,-e,_start tests/riscv/mm_disk_init.S -o build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/init
	python3 -B tests/smp/riscv.py --contract mm-disk --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv --init build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/init --output build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/runs
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 SMP_TEST_PROFILE=rfence-error COST_DIAGNOSTICS=0 all
	python3 -B tests/smp/riscv.py --contract mm-disk --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/rfence-error/kernel-rv --init build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/init --profile rfence-error --output build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/runs/rfence-error

test-mm-disk-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_DISK=1 BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(CURDIR)/build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(CURDIR)/build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done

.PHONY: test-file-io-smp-riscv test-file-io-smp-userland-riscv
test-file-io-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 FILES_SMP_TEST=1 FILE_IO_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	$(CC) $(CPPFLAGS) $(CFLAGS) -nostdlib -static -Wl,-e,_start tests/riscv/mm_disk_init.S -o $(FILE_IO_SMP_BUILD)/init
	python3 -B tests/smp/riscv.py --contract file-io --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(FILE_IO_SMP_BUILD)/kernel-rv --init $(FILE_IO_SMP_BUILD)/init --output $(FILE_IO_SMP_BUILD)/runs

test-file-io-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 FILES_SMP_TEST=1 FILE_IO_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_FILE_IO=1 BOAROS_SMP_FILES=1 BOAROS_SMP_DISK=1 BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(abspath $(FILE_IO_SMP_BUILD))/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(abspath $(FILE_IO_SMP_BUILD))/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done

.PHONY: test-files-smp-riscv test-files-smp-userland-riscv
test-files-smp-riscv:
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 FILES_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	$(CC) $(CPPFLAGS) $(CFLAGS) -nostdlib -static -Wl,-e,_start tests/riscv/mm_disk_init.S -o $(FILES_SMP_BUILD)/init
	python3 -B tests/smp/riscv.py --contract files --qemu $(QEMU_RISCV64) --firmware $(QEMU_RISCV_FIRMWARE) --kernel $(FILES_SMP_BUILD)/kernel-rv --init $(FILES_SMP_BUILD)/init --output $(FILES_SMP_BUILD)/runs

test-files-smp-userland-riscv: $(REAL_USERLAND_RV) $(PTHREAD_USERLAND_RV) $(PTHREAD_TLS_DSO_RV) $(MUSL_LDSO)
	$(MAKE) SMP=1 SMP_TEST=1 MM_SMP_TEST=1 MM_SHARED_SMP_TEST=1 MM_FILE_SMP_TEST=1 MM_DISK_SMP_TEST=1 FILES_SMP_TEST=1 COST_DIAGNOSTICS=0 all
	@set -e; for memory in 512M 1G; do \
		BOAROS_SMP_FILES=1 BOAROS_SMP_DISK=1 BOAROS_SMP_QEMU=$(QEMU_RISCV64) BOAROS_SMP_FIRMWARE=$(QEMU_RISCV_FIRMWARE) \
		BOAROS_SMP_OUTPUT=$(abspath $(FILES_SMP_BUILD))/runs/user-$$memory \
		QEMU_RISCV64=$(CURDIR)/tests/smp/qemu.py KERNEL_RV=$(abspath $(FILES_SMP_BUILD))/kernel-rv \
		REAL_USERLAND_RV=$(REAL_USERLAND_RV) PTHREAD_USERLAND_RV=$(PTHREAD_USERLAND_RV) \
		PTHREAD_TLS_DSO_RV=$(PTHREAD_TLS_DSO_RV) MUSL_LDSO=$(MUSL_LDSO) \
		QEMU_MEMORY=$$memory USERLAND_TIMEOUT=185s tests/riscv/userland.sh; \
	done

.PHONY: test-instruction-sync-host
test-instruction-sync-host:
	python3 -B tests/userland/test-instruction-sync.py

.PHONY: test-service-scope-host
test-service-scope-host:
	@mkdir -p build/host/scope
	@for mode in 0 1; do \
	  cc -std=gnu11 -O2 -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=12 -DBOAROS_MAX_CPUS=2 -DBOAROS_USER_SMP=$$mode -Itests/host/sync -idirafter include tests/host/service_scope.c -o build/host/scope/service-$$mode || exit; \
	  build/host/scope/service-$$mode || exit; \
	done

.PHONY: test-event-fd-host
test-event-fd-host:
	@mkdir -p build/host/event-fd
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread \
		-DBOAROS_HOST_IRQ_STATE=1 -DBOAROS_PAGE_SHIFT=$$shift -DBOAROS_MAX_CPUS=2 \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Itests/host/random -idirafter include \
		-fsanitize=address,undefined tests/host/event_fd.c kernel/raw_lock.c tests/host/cpu_context.c \
		-o build/host/event-fd/cases-$$shift; \
	build/host/event-fd/cases-$$shift; done

.PHONY: test-rt-limits-host
test-rt-limits-host:
	sh tests/host/rt-limits.sh

.PHONY: test-pi-priority-host
test-pi-priority-host:
	sh tests/host/pi-priority.sh

.PHONY: test-pi-exit-host
test-pi-exit-host:
	sh tests/host/pi-exit.sh

.PHONY: test-bpf-host
test-bpf-host:
	sh tests/host/bpf-vm.sh
	sh tests/host/bpf-maps.sh
	sh tests/host/bpf-btf.sh
	sh tests/host/bpf-filesystems.sh
	sh tests/host/bpf-metadata-io.sh
	sh tests/host/bpf-test-run.sh
	sh tests/host/bpf-trace.sh
	sh tests/host/bpf-mmap.sh
	python3 -B tests/host/bpf-socket-ingress.py

.PHONY: test-async-io-host test-inotify-async-host test-fanotify-host
test-async-io-host:
	sh tests/host/async-io.sh
test-inotify-async-host:
	sh tests/host/inotify-async.sh
test-fanotify-host:
	@mkdir -p build/host
	@set -eu; for shift in 12 14; do \
		cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread \
		    -DBOAROS_MAX_CPUS=4 -DBOAROS_LOCK_DEBUG=1 -DBOAROS_PAGE_SHIFT=$$shift \
		    -ffunction-sections -fdata-sections -Itests/host/sync -idirafter include \
		    -fsanitize=address,undefined tests/host/fanotify_index.c kernel/raw_lock.c kernel/sched/park.c \
		    -Wl,--gc-sections -o build/host/fanotify-$$shift; \
		timeout -k 2s 30s build/host/fanotify-$$shift; \
	done

.PHONY: test-gpt-host
test-gpt-host:
	@mkdir -p build/host
	cc -std=c11 -Wall -Wextra -Werror -idirafter include tests/host/block_gpt.c kernel/block.c tests/host/block_runtime.c -pthread -Itests/host/block_model -o build/host/block-gpt
	build/host/block-gpt build/host/gpt.img
	python3 tests/host/gpt-blkid.py build/host/gpt.img

.PHONY: test-seccomp-host
test-seccomp-host:
	sh tests/host/seccomp.sh

.PHONY: test-huge-riscv test-mm-huge-host
test-mm-huge-host:
	sh tests/host/mm-base-leaf.sh
	sh tests/host/mm-huge.sh

$(BUILD_DIR)/tests/kernel-huge-rv: $(filter-out $(BUILD_DIR)/tests/riscv/sv39_main.o,$(SV39_TEST_OBJECTS)) $(BUILD_DIR)/tests/riscv/huge_main.o arch/riscv/linker.ld
	$(CC) $(LDFLAGS) -o $@ $(filter %.o,$^)

test-huge-riscv: $(BUILD_DIR)/tests/kernel-huge-rv
	QEMU_RISCV64=$(QEMU_RISCV64) HUGE_TEST_KERNEL_RV=$< sh tests/riscv/huge.sh

.PHONY: test-hugetlb-host
test-hugetlb-host:
	sh tests/host/shm-hugetlb.sh
	sh tests/host/hugetlb.sh
	sh tests/host/mm-hugetlb.sh
	sh tests/host/proc-hugetlb.sh

.PHONY: test-riscv-vector-host
test-riscv-vector-host:
	mkdir -p build/host
	@set -e; for shift in 12 14; do \
		$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror \
		-ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT=$$shift -DBOAROS_MAX_CPUS=1 \
		-Itests/host/sync -idirafter include tests/host/riscv_vector.c arch/riscv/vector.c \
		-Wl,--gc-sections -o build/host/riscv-vector-$$shift; \
		build/host/riscv-vector-$$shift; \
	done
	python3 -B tests/host/smp_dtb_test.py

.PHONY: test-pid-namespace-host
test-pid-namespace-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=c11 -O1 -g -Wall -Wextra -Werror -DBOAROS_PAGE_SHIFT=$$shift \
		-idirafter include -fsanitize=address,undefined tests/host/pid-namespace.c \
		kernel/pid.c -o build/host/pid-namespace-$$shift; \
	build/host/pid-namespace-$$shift; done

.PHONY: test-pid-namespace-concurrency-host
test-pid-namespace-concurrency-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -DBOAROS_PAGE_SHIFT=$$shift \
		-DBOAROS_MAX_CPUS=4 -DBOAROS_LOCK_DEBUG=1 -Itests/host/sync -idirafter include \
		-fsanitize=address,undefined tests/host/pid-namespace-concurrency.c \
		kernel/pid.c kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c -o build/host/pid-namespace-concurrency-$$shift; \
	build/host/pid-namespace-concurrency-$$shift; done

.PHONY: test-pid-namespace-lifecycle-host
test-pid-namespace-lifecycle-host:
	@mkdir -p build/host
	@set -e; for shift in 12 14; do \
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread -DBOAROS_MAX_CPUS=4 \
		-DBOAROS_PAGE_SHIFT=$$shift -ffunction-sections -fdata-sections \
		-Itests/host/sync -idirafter include -fsanitize=address,undefined \
		tests/host/pid-namespace-lifecycle.c kernel/sched/lifetime.c kernel/sched/identity.c kernel/sched/process.c kernel/pid.c kernel/namespace.c kernel/user_namespace.c kernel/credentials.c kernel/uts.c kernel/ipc_namespace.c -DBOAROS_UTS_MACHINE=\"host\" \
		kernel/cpu.c kernel/raw_lock.c tests/host/sync/notifications.c \
		-Wl,--gc-sections -o build/host/pid-namespace-lifecycle-$$shift; \
	build/host/pid-namespace-lifecycle-$$shift; done

.PHONY: test-clone3-import-host
test-clone3-import-host:
	@mkdir -p build/host
	@cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DBOAROS_MAX_CPUS=4 -DBOAROS_PAGE_SHIFT=12 \
		-ffunction-sections -fdata-sections -Itests/host/sync -idirafter include \
		-fsanitize=address,undefined tests/host/clone3-import.c kernel/syscall/process.c \
		-Wl,--gc-sections -o build/host/clone3-import
	@build/host/clone3-import
