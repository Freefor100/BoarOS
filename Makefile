.DEFAULT_GOAL := all

include config/default.mk

CROSS_COMPILE ?= $(shell \
	if command -v riscv64-unknown-elf-gcc >/dev/null 2>&1; then \
		printf '%s' riscv64-unknown-elf-; \
	elif command -v riscv64-elf-gcc >/dev/null 2>&1; then \
		printf '%s' riscv64-elf-; \
	else \
		printf '%s' riscv64-unknown-elf-; \
	fi)

CC := $(CROSS_COMPILE)gcc
NM := $(CROSS_COMPILE)nm
OBJDUMP := $(CROSS_COMPILE)objdump
READELF := $(CROSS_COMPILE)readelf
HOSTCC ?= cc
ifeq ($(origin PAHOLE),undefined)
PAHOLE := build/tools/pahole/pahole
PAHOLE_DEP := $(PAHOLE)
.PHONY: force-pahole
force-pahole:
$(PAHOLE): force-pahole tools/build-pahole.py tools/pahole-elfutils-const.patch references/sources.tsv \
		third_party/sources/dwarves-1.28.tar.xz third_party/sources/elfutils-0.192.tar.bz2
	python3 -B tools/build-pahole.py --cc '$(HOSTCC)'
endif
QEMU_RISCV64 ?= qemu-system-riscv64
QEMU_MEMORY ?= 1G

ifneq ($(filter $(SMP_CPUS),2 4 8),$(SMP_CPUS))
$(error SMP_CPUS must be 2, 4 or 8)
endif
SMP_BUILD_SUFFIX := $(if $(filter 2,$(SMP_CPUS)),,$(SMP_CPUS))
USER_SMP_BUILD ?= build/riscv-user-smp$(SMP_BUILD_SUFFIX)
USER_SMP_COMPOSITION ?= 0
ifneq ($(filter $(USER_SMP_COMPOSITION),0 1),$(USER_SMP_COMPOSITION))
$(error USER_SMP_COMPOSITION must be 0 or 1)
endif
ifeq ($(USER_SMP_COMPOSITION),1)
ifneq ($(SMP)$(USER_SMP),11)
$(error USER_SMP_COMPOSITION requires SMP=1 USER_SMP=1)
endif
endif
ifneq ($(filter $(USER_SMP),0 1),$(USER_SMP))
$(error USER_SMP must be 0 or 1)
endif
ifeq ($(USER_SMP),1)
ifneq ($(SMP),1)
$(error USER_SMP requires SMP=1)
endif
endif
SMP_TEST ?= 0
MM_SMP_TEST ?= 0
MM_SHARED_SMP_TEST ?= 0
MM_FILE_SMP_TEST ?= 0
MM_DISK_SMP_TEST ?= 0
FILES_SMP_TEST ?= 0
FILES_SMP_BUILD ?= build/riscv-files-smp-test$(SMP_BUILD_SUFFIX)
FILE_IO_SMP_TEST ?= 0
FILE_IO_SMP_BUILD ?= build/riscv-file-io-smp-test$(SMP_BUILD_SUFFIX)
SMP_TEST_PROFILE ?= normal
ifneq ($(filter $(SMP_TEST_PROFILE),normal missing-rfence denied-start handshake-timeout guard denied-stop rfence-error mm-fence-i),$(SMP_TEST_PROFILE))
$(error invalid SMP_TEST_PROFILE)
endif
SMP_TEST_SUFFIX := $(if $(filter normal,$(SMP_TEST_PROFILE)),,$(SMP_TEST_PROFILE)/)
SMP_NEGATIVE := $(if $(filter handshake-timeout,$(SMP_TEST_PROFILE)),7,$(if $(filter missing-rfence,$(SMP_TEST_PROFILE)),1,$(if $(filter denied-start,$(SMP_TEST_PROFILE)),2,$(if $(filter guard,$(SMP_TEST_PROFILE)),3,$(if $(filter denied-stop,$(SMP_TEST_PROFILE)),4,$(if $(filter rfence-error,$(SMP_TEST_PROFILE)),5,$(if $(filter mm-fence-i,$(SMP_TEST_PROFILE)),6,0)))))))
ifneq ($(filter $(SMP_TEST),0 1),$(SMP_TEST))
$(error SMP_TEST must be 0 or 1)
endif
ifeq ($(SMP_TEST_PROFILE),mm-fence-i)
ifneq ($(MM_SMP_TEST),1)
$(error mm-fence-i requires MM_SMP_TEST=1)
endif
endif
ifneq ($(filter $(SMP),0 1),$(SMP))
$(error SMP must be 0 or 1)
endif
ifeq ($(SMP_TEST),1)
ifeq ($(SMP),0)
$(error SMP_TEST requires SMP=1)
endif
endif
ifneq ($(filter $(MM_SMP_TEST),0 1),$(MM_SMP_TEST))
$(error MM_SMP_TEST must be 0 or 1)
endif
ifeq ($(MM_SMP_TEST),1)
ifneq ($(SMP)$(SMP_TEST),11)
$(error MM_SMP_TEST requires SMP=1 SMP_TEST=1)
endif
ifneq ($(filter $(SMP_TEST_PROFILE),normal rfence-error mm-fence-i),$(SMP_TEST_PROFILE))
$(error MM_SMP_TEST profile must be normal, rfence-error or mm-fence-i)
endif
endif
ifneq ($(filter $(MM_SHARED_SMP_TEST),0 1),$(MM_SHARED_SMP_TEST))
$(error MM_SHARED_SMP_TEST must be 0 or 1)
endif
ifeq ($(MM_SHARED_SMP_TEST),1)
ifneq ($(MM_SMP_TEST),1)
$(error MM_SHARED_SMP_TEST requires MM_SMP_TEST=1)
endif
ifneq ($(filter $(SMP_TEST_PROFILE),normal rfence-error),$(SMP_TEST_PROFILE))
$(error MM_SHARED_SMP_TEST profile must be normal or rfence-error)
endif
endif
ifneq ($(filter $(MM_FILE_SMP_TEST),0 1),$(MM_FILE_SMP_TEST))
$(error MM_FILE_SMP_TEST must be 0 or 1)
endif
ifneq ($(filter $(MM_DISK_SMP_TEST),0 1),$(MM_DISK_SMP_TEST))
$(error MM_DISK_SMP_TEST must be 0 or 1)
endif
ifeq ($(MM_DISK_SMP_TEST),1)
ifneq ($(MM_FILE_SMP_TEST),1)
$(error MM_DISK_SMP_TEST requires MM_FILE_SMP_TEST=1)
endif
endif
ifeq ($(MM_FILE_SMP_TEST),1)
ifneq ($(MM_SHARED_SMP_TEST),1)
$(error MM_FILE_SMP_TEST requires MM_SHARED_SMP_TEST=1)
endif
endif
ifneq ($(filter $(FILES_SMP_TEST),0 1),$(FILES_SMP_TEST))
$(error FILES_SMP_TEST must be 0 or 1)
endif
ifeq ($(FILES_SMP_TEST),1)
ifneq ($(MM_DISK_SMP_TEST),1)
$(error FILES_SMP_TEST requires the controlled disk MM fixture)
endif
endif
ifneq ($(filter $(FILE_IO_SMP_TEST),0 1),$(FILE_IO_SMP_TEST))
$(error FILE_IO_SMP_TEST must be 0 or 1)
endif
ifeq ($(FILE_IO_SMP_TEST),1)
ifneq ($(FILES_SMP_TEST),1)
$(error FILE_IO_SMP_TEST requires the controlled FD fixture)
endif
endif
ifneq ($(filter $(COST_DIAGNOSTICS),0 1),$(COST_DIAGNOSTICS))
$(error COST_DIAGNOSTICS must be 0 or 1)
endif
ifeq ($(COST_DIAGNOSTICS),1)
BUILD_DIR := build/cost/riscv
KERNEL_RV := build/cost/kernel-rv
else
BUILD_DIR := build/riscv
KERNEL_RV := kernel-rv
endif
ifeq ($(SMP),1)
BUILD_DIR := build/riscv-smp$(SMP_BUILD_SUFFIX)/riscv
KERNEL_RV := build/riscv-smp$(SMP_BUILD_SUFFIX)/kernel-rv
CPU_CAPACITY := $(SMP_CPUS)
else
CPU_CAPACITY := 1
endif
ifeq ($(SMP_TEST),1)
BUILD_DIR := build/riscv-smp$(SMP_BUILD_SUFFIX)-test/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := build/riscv-smp$(SMP_BUILD_SUFFIX)-test/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(MM_SMP_TEST),1)
BUILD_DIR := build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := build/riscv-mm-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(MM_SHARED_SMP_TEST),1)
BUILD_DIR := build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := build/riscv-mm-shared-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(MM_FILE_SMP_TEST),1)
BUILD_DIR := build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := build/riscv-mm-file-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(MM_DISK_SMP_TEST),1)
BUILD_DIR := build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := build/riscv-mm-disk-smp-test$(SMP_BUILD_SUFFIX)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(FILES_SMP_TEST),1)
BUILD_DIR := $(FILES_SMP_BUILD)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := $(FILES_SMP_BUILD)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(FILE_IO_SMP_TEST),1)
BUILD_DIR := $(FILE_IO_SMP_BUILD)/$(SMP_TEST_SUFFIX)riscv
KERNEL_RV := $(FILE_IO_SMP_BUILD)/$(SMP_TEST_SUFFIX)kernel-rv
endif
ifeq ($(USER_SMP),1)
BUILD_DIR := $(USER_SMP_BUILD)/riscv
KERNEL_RV := $(USER_SMP_BUILD)/kernel-rv
endif
ifeq ($(SMP)$(COST_DIAGNOSTICS),11)
BUILD_DIR := build/cost-smp$(SMP_BUILD_SUFFIX)/riscv
KERNEL_RV := build/cost-smp$(SMP_BUILD_SUFFIX)/kernel-rv
endif

# A build cache may be named by an absolute or repository-relative path.
# Both target spellings must receive the same generated header dependencies.
DEP_TARGET_FLAGS = -MQ '$(abspath $@)' -MQ '$(patsubst $(CURDIR)/%,%,$(abspath $@))'

RISCV_EXPLICIT_MARCH := rv64imac_zicsr_zifencei
RISCV_MARCH_FLAGS := $(shell \
	if printf '%s\n' 'void probe(void) { __asm__ volatile("csrr a0, sstatus\n\tfence.i" ::: "a0"); }' | \
		$(CC) -march=$(RISCV_EXPLICIT_MARCH) -mabi=lp64 -x c -c -o /dev/null - >/dev/null 2>&1; then \
		printf '%s' -march=$(RISCV_EXPLICIT_MARCH); \
	elif printf '%s\n' 'csrr a0, sstatus' 'fence.i' | \
		$(CC) -march=rv64imac -Wa,-march=$(RISCV_EXPLICIT_MARCH) -mabi=lp64 -x assembler -c -o /dev/null - >/dev/null 2>&1; then \
		printf '%s' '-march=rv64imac -Wa,-march=$(RISCV_EXPLICIT_MARCH)'; \
	else \
		printf '%s' -march=rv64imac; \
	fi)
ARCH_FLAGS := $(RISCV_MARCH_FLAGS) -mabi=lp64 -mcmodel=medany
RISCV_AS_EXTENSIONS := $(shell \
	printf '%s\n' '.option arch,+f,+d,+v' 'fld f0,0(a0)' 'vs8r.v v0,(t0)' | \
		$(CC) $(ARCH_FLAGS) -x assembler -c -o /dev/null - >/dev/null 2>&1 && \
		printf '%s' -DBOAROS_RISCV_AS_EXTENSIONS=1)
CPPFLAGS := -DBOAROS_LOCK_DEBUG=$(LOCK_DEBUG) -DBOAROS_COST_DIAGNOSTICS=$(COST_DIAGNOSTICS) -Iinclude -DBOAROS_PAGE_SHIFT=12 \
	-DBOAROS_UTS_MACHINE=\"riscv64\"
CPPFLAGS += $(RISCV_AS_EXTENSIONS)
CPPFLAGS += -DBOAROS_MAX_CPUS=$(CPU_CAPACITY)
CPPFLAGS += -DBOAROS_USER_SMP=$(USER_SMP)
CPPFLAGS += -DBOAROS_USER_SMP_COMPOSITION=$(USER_SMP_COMPOSITION)
CPPFLAGS += -DBOAROS_SMP_TEST=$(SMP_TEST) -DBOAROS_MM_DISK_TEST=$(MM_DISK_SMP_TEST)
# BTF has no atomic qualifier; strict DWARF4 retains the actual member layouts
# without DW_TAG_atomic_type, which pahole cannot encode.
CFLAGS := $(ARCH_FLAGS) -std=gnu11 -O2 -g3 -gdwarf-4 -gstrict-dwarf \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-ffunction-sections -fdata-sections -Wall -Wextra -Werror
CFLAGS += -fstack-usage $(CFLAGS_EXTRA)
ASFLAGS := $(ARCH_FLAGS) -g3
LDFLAGS := $(ARCH_FLAGS) -nostdlib -nostartfiles -static -no-pie \
	-T arch/riscv/linker.ld -Wl,--build-id=none -Wl,--gc-sections

LWEXT4_CPPFLAGS := -Ifs/lwext4_config -Ithird_party/lwext4/include \
	-DCONFIG_USE_DEFAULT_CFG=0
LWEXT4_SOURCES := \
	third_party/lwext4/src/ext4.c \
	third_party/lwext4/src/ext4_balloc.c \
	third_party/lwext4/src/ext4_bcache.c \
	third_party/lwext4/src/ext4_bitmap.c \
	third_party/lwext4/src/ext4_block_group.c \
	third_party/lwext4/src/ext4_blockdev.c \
	third_party/lwext4/src/ext4_crc32.c \
	third_party/lwext4/src/ext4_debug.c \
	third_party/lwext4/src/ext4_dir.c \
	third_party/lwext4/src/ext4_dir_idx.c \
	third_party/lwext4/src/ext4_extent.c \
	third_party/lwext4/src/ext4_fs.c \
	third_party/lwext4/src/ext4_hash.c \
	third_party/lwext4/src/ext4_xattr.c \
	third_party/lwext4/src/ext4_ialloc.c \
	third_party/lwext4/src/ext4_inode.c \
	third_party/lwext4/src/ext4_journal.c \
	third_party/lwext4/src/ext4_journal_memory.c \
	third_party/lwext4/src/ext4_orphan.c \
	third_party/lwext4/src/ext4_super.c \
	third_party/lwext4/src/ext4_trans.c \
	third_party/lwext4/src/ext4_truncate.c

LWIP_CPPFLAGS := -Inet/lwip_port/include -Ithird_party/lwip/src/include
ifneq ($(LOOPBACK_TCP_MSS),)
ifeq ($(filter $(LOOPBACK_TCP_MSS),8192 16384),)
$(error LOOPBACK_TCP_MSS must be 8192 or 16384 bytes)
endif
LWIP_CPPFLAGS += -DBOAROS_LWIP_LOOPBACK_MSS=$(LOOPBACK_TCP_MSS)
endif
LWIP_SOURCES := \
	third_party/lwip/src/core/def.c \
	third_party/lwip/src/core/inet_chksum.c \
	third_party/lwip/src/core/init.c \
	third_party/lwip/src/core/ip.c \
	third_party/lwip/src/core/mem.c \
	third_party/lwip/src/core/memp.c \
	third_party/lwip/src/core/netif.c \
	third_party/lwip/src/core/pbuf.c \
	third_party/lwip/src/core/raw.c \
	third_party/lwip/src/core/stats.c \
	third_party/lwip/src/core/sys.c \
	third_party/lwip/src/core/tcp.c \
	third_party/lwip/src/core/tcp_in.c \
	third_party/lwip/src/core/tcp_out.c \
	third_party/lwip/src/core/timeouts.c \
	third_party/lwip/src/core/udp.c \
	third_party/lwip/src/netif/ethernet.c \
	third_party/lwip/src/core/ipv4/etharp.c \
	third_party/lwip/src/core/ipv4/icmp.c \
	third_party/lwip/src/core/ipv4/igmp.c \
	third_party/lwip/src/core/ipv4/ip4.c \
	third_party/lwip/src/core/ipv4/ip4_addr.c \
	third_party/lwip/src/core/ipv4/ip4_frag.c \
	third_party/lwip/src/core/ipv6/ethip6.c \
	third_party/lwip/src/core/ipv6/icmp6.c \
	third_party/lwip/src/core/ipv6/ip6.c \
	third_party/lwip/src/core/ipv6/ip6_addr.c \
	third_party/lwip/src/core/ipv6/nd6.c \
	third_party/lwip/src/core/ipv6/mld6.c \
	net/lwip_port/port.c

CPU_C_SOURCES := kernel/cpu.c kernel/raw_lock.c
COMMON_C_SOURCES := \
	$(CPU_C_SOURCES) \
	kernel/pci.c \
	kernel/seccomp.c kernel/seccomp_notify.c kernel/sched/seccomp.c kernel/bpf/vm.c kernel/bpf/verify.c kernel/bpf/classic.c \
	kernel/bpf/maps.c kernel/bpf/ringbuf.c kernel/bpf/objects.c \
	kernel/bpf/syscall.c kernel/bpf/program.c kernel/bpf/runtime.c \
	kernel/bpf/btf.c kernel/bpf/trace.c kernel/bpf/perf_ring.c kernel/bpf/info.c \
	kernel/elf_image.c \
	kernel/exec_image.c \
	mm/hugetlb.c mm/mm.c mm/userfaultfd.c \
	mm/uaccess.c \
	drivers/serial/ns16550.c \
	drivers/virtio/block.c \
	drivers/virtio/transport.c \
	drivers/virtio/split_queue.c \
	drivers/virtio/mmio.c \
	drivers/virtio/rng.c \
	drivers/virtio/net.c \
	drivers/nvme/pci.c \
	drivers/net/igb.c \
	fs/lwext4_port.c \
	fs/files/table.c \
	fs/files/locks.c \
	fs/files/io.c \
	fs/files/transfer.c \
	fs/files/range.c \
	fs/files/path.c \
	fs/files/metadata.c \
	fs/files/console.c \
	fs/files/poll.c \
	fs/files/epoll.c \
	fs/event_fd.c \
	fs/inotify.c \
	fs/fanotify.c \
	fs/mqueue.c \
	fs/signal_fd.c \
	fs/files/socket.c \
	fs/fs_context.c \
	fs/mount_context.c \
	fs/char_device.c \
	fs/tty.c \
	fs/devpts.c \
	fs/pty.c \
	fs/rtc_device.c \
	fs/open_file.c \
	fs/block_file.c \
	fs/loop.c \
	fs/pipe.c \
	fs/record_lock.c \
	fs/flock.c \
	fs/async_io.c \
	fs/files/flock.c \
	fs/page_cache.c \
	fs/vfs.c \
	fs/file_mapping.c \
	fs/procfs.c fs/nsfs.c \
	fs/bpffs.c fs/tracefs.c fs/sysfs.c fs/cgroupfs.c \
	fs/tmpfs.c \
	fs/overlay.c \
	fs/disk_mount.c \
	fs/fat32.c \
	fs/ext4_backend.c \
	kernel/boot_memory.c \
	kernel/block.c \
	kernel/dtb.c \
	kernel/elf64.c \
	kernel/elf64_source.c \
	kernel/exec.c \
	kernel/exec_credentials.c \
	kernel/pid.c \
	kernel/physical_page.c \
	kernel/read_source.c \
	kernel/random.c \
	kernel/log.c \
	kernel/blake2s.c \
	kernel/sched/core.c kernel/sched/cgroup.c \
	kernel/sched/policy.c \
	kernel/sched/runqueue.c \
	kernel/sched/scheduling.c kernel/sched/accounting.c kernel/sched/process_acct.c kernel/sched/cpu_clock.c \
	kernel/sched/posix_timer.c \
	kernel/sched/lifetime.c \
	kernel/sched/identity.c \
	kernel/sched/pidfd.c \
	kernel/sched/ioprio.c \
	kernel/sched/kcmp.c \
	kernel/sched/exec.c \
	kernel/sched/process.c \
	kernel/sched/coredump.c \
	kernel/sched/ptrace.c \
	kernel/sched/proc.c \
	kernel/sched/signal.c \
	kernel/signal_stack.c \
	kernel/signal_pending.c \
	kernel/sched/tty.c \
	kernel/sched/wait.c \
	kernel/sched/park.c \
	kernel/sched/sync.c \
	kernel/sched/futex.c kernel/sched/futex_waitv.c \
	kernel/sched/futex_pi.c \
	kernel/syscall/dispatch.c \
	kernel/syscall/file.c \
	kernel/syscall/mount.c \
	kernel/syscall/memory.c \
	kernel/syscall/process.c \
	kernel/syscall/process_vm.c \
	kernel/syscall/signal.c \
	kernel/syscall/socket.c \
	kernel/syscall/socket_control.c \
	kernel/syscall/shm.c \
	kernel/syscall/sem.c \
	kernel/syscall/msg.c \
	kernel/syscall/mqueue.c \
	kernel/syscall/time.c \
	kernel/syscall/membarrier.c \
	kernel/syscall/rseq.c \
	kernel/syscall/aio.c \
	kernel/syscall/io_uring.c \
	kernel/syscall/io_uring_files.c \
	kernel/syscall/io_uring_zcrx.c \
	mm/secretmem.c \
	kernel/syscall/keys.c \
	kernel/syscall/uts.c \
	kernel/syscall/event.c \
	kernel/credentials.c \
	kernel/posix_acl.c \
	kernel/rlimit.c \
	kernel/syscall/credentials.c \
	kernel/syscall/capability.c \
	kernel/syscall/random.c \
	kernel/syscall/log.c \
	kernel/syscall/sched.c \
	kernel/tick.c \
	kernel/time.c \
	kernel/uts.c \
	kernel/namespace.c \
	kernel/user_namespace.c \
	kernel/ipc_namespace.c \
	kernel/reboot.c \
	kernel/cost.c \
	kernel/sched/cost.c \
	net/socket.c net/packet_ring.c net/net_namespace.c \
	net/ethernet.c \
	lib/qsort.c \
	lib/string.c \
	mm/vma.c \
	mm/memory_object.c \
	mm/shm.c \
	kernel/sem.c \
	kernel/msg.c \
	kernel/mqueue.c \
	mm/heap.c \
	$(LWEXT4_SOURCES) \
	$(LWIP_SOURCES)

RV_C_SOURCES := \
	arch/riscv/smp.c \
	arch/riscv/smp_sync.c \
	arch/riscv/context.c \
	arch/riscv/direct_map.c \
	arch/riscv/elf_image.c \
	arch/riscv/exec.c \
	arch/riscv/process.c \
	arch/riscv/ptrace.c \
	arch/riscv/vector.c \
	arch/riscv/mm.c \
	arch/riscv/uaccess.c \
	arch/riscv/root_boot.c \
	platform/riscv_pci.c \
	arch/riscv/sbi.c \
	arch/riscv/hwprobe.c \
	arch/riscv/sv39.c \
	arch/riscv/timer.c \
	arch/riscv/trap.c \
	arch/riscv/virt_rtc.c \
	arch/riscv/virt_uart.c \
	arch/riscv/uart_tty.c \
	arch/riscv/virtio_mmio_block.c \
	arch/riscv/virtio_mmio_rng.c \
	arch/riscv/virtio_mmio_net.c \
	arch/riscv/plic.c \
	kernel/main.c \
	arch/riscv/signal.c

# CPU 与架构/MM 后端相邻；共用源只维护一次，不把它们移到整个通用内核之后。
C_SOURCES := $(CPU_C_SOURCES) $(RV_C_SOURCES) $(filter-out $(CPU_C_SOURCES),$(COMMON_C_SOURCES))
ASM_SOURCES := \
	arch/riscv/boot.S \
	arch/riscv/secondary.S \
	arch/riscv/context_switch.S \
	arch/riscv/fpu.S \
	arch/riscv/vector_state.S \
	arch/riscv/trap_entry.S \
	arch/riscv/hwprobe_copy.S \
	arch/riscv/user_copy.S \
	arch/riscv/signal_trampoline.S

ifeq ($(ROOT_DRAIN_FIXTURE),1)
C_SOURCES += tests/riscv/root_drain_fixture.c
LDFLAGS += -Wl,--wrap=kernel_vfs_unmount
endif

OBJECTS := \
	$(patsubst %.c,$(BUILD_DIR)/%.o,$(C_SOURCES)) \
	$(patsubst %.S,$(BUILD_DIR)/%.o,$(ASM_SOURCES))
ifeq ($(RISCV_VECTOR_OOM_FIXTURE),1)
OBJECTS += $(BUILD_DIR)/tests/riscv/vector_oom.o
LDFLAGS += -Wl,--wrap=riscv_vector_clone,--wrap=riscv_vector_first_use,--wrap=kernel_heap_allocate_zeroed_nosleep
endif
ifeq ($(USER_SMP_COMPOSITION),1)
OBJECTS += $(BUILD_DIR)/tests/riscv/user_smp_composition.o
LDFLAGS += -Wl,--wrap=kernel_pipe_readv,--wrap=kernel_pipe_writev,--wrap=kernel_open_file_poll,--wrap=kernel_event_fd_io,--wrap=syscall_handle_timerfd,--wrap=kernel_timer_fd_expire
LDFLAGS += -Wl,--wrap=kernel_signal_queue_info,--wrap=kernel_signal_wait_take,--wrap=kernel_signal_fd_take,--wrap=kernel_signal_fd_poll,--wrap=signal_pending_prepare,--wrap=kernel_signal_release_table
LDFLAGS += -Wl,--wrap=kernel_mm_prepare_futex
LDFLAGS += -Wl,--wrap=syscall_handle_posix_timer,--wrap=posix_timer_record_complete,--wrap=kernel_posix_timer_expire,--wrap=scheduler_cpu_timer_expire
LDFLAGS += -Wl,--wrap=kernel_signal_stack_prepare,--wrap=riscv_signal_restore_current
LDFLAGS += -Wl,--wrap=kernel_socket_reserve_read,--wrap=kernel_socket_stream_reserve,--wrap=kernel_socket_write_datagram,--wrap=kernel_socket_write_unix,--wrap=kernel_socket_wait_ready,--wrap=kernel_socket_service_owned,--wrap=kernel_copy_from_user,--wrap=kernel_wait_cursor_wake,--wrap=kernel_wait_backend_quiesce
LDFLAGS += -Wl,--wrap=ns16550_stop_report,--wrap=scheduler_group_usage_snapshot,--wrap=virtio_split_enqueue
LDFLAGS += -Wl,--wrap=kernel_mm_resolve_owned_user_fault
LDFLAGS += -Wl,--wrap=physical_page_allocate,--wrap=physical_page_allocate_order,--wrap=kernel_mm_munmap,--wrap=kernel_open_file_prepare_mapping_page,--wrap=kernel_vfs_node_pread_batch,--wrap=riscv_smp_sync_user,--wrap=kernel_wait_park,--wrap=kernel_copy_to_user,--wrap=kernel_mm_resolve_user_fault,--wrap=kernel_mm_resolve_user_pin,--wrap=virt_uart_puts,--wrap=kernel_tty_service_output,--wrap=kernel_mm_pin_user_page,--wrap=kernel_uaccess_write_cursor_copy,--wrap=kernel_mm_fork
endif
ifeq ($(SMP_TEST),1)
ifeq ($(MM_SMP_TEST),1)
OBJECTS += $(BUILD_DIR)/tests/riscv/mm_smp.o $(BUILD_DIR)/tests/riscv/mm_smp_probe.o
LDFLAGS += -Wl,--wrap=riscv_trap_dispatch,--wrap=sbi_remote_sfence,--wrap=sbi_remote_fence_i,--wrap=physical_page_allocate,--wrap=physical_page_allocate_order,--wrap=kernel_memory_object_prepare_page,--wrap=kernel_open_file_prepare_mapping_page
else
OBJECTS += $(BUILD_DIR)/tests/riscv/smp_cases.o
OBJECTS += $(BUILD_DIR)/tests/riscv/smp_registers.o
LDFLAGS += -Wl,--wrap=riscv_context_switch,--wrap=sbi_remote_sfence
LDFLAGS += -Wl,--wrap=sbi_probe_extension,--wrap=sbi_hart_start,--wrap=sbi_hart_status
LDFLAGS += -Wl,--wrap=physical_page_allocate
$(BUILD_DIR)/tests/riscv/smp_cases.o: CPPFLAGS += -DBOAROS_SMP_NEGATIVE=$(SMP_NEGATIVE)
$(BUILD_DIR)/arch/riscv/timer.o: CPPFLAGS += -DBOAROS_RISCV_TIMER_TEST=1
endif
ifeq ($(FILES_SMP_TEST),1)
OBJECTS += $(BUILD_DIR)/tests/riscv/files_smp.o
LDFLAGS += -Wl,--wrap=kernel_wait_park
endif
ifeq ($(FILE_IO_SMP_TEST),1)
OBJECTS += $(BUILD_DIR)/tests/riscv/file_io_smp.o
$(BUILD_DIR)/tests/riscv/file_io_smp.o: CPPFLAGS += $(LWEXT4_CPPFLAGS)
LDFLAGS += -Wl,--wrap=kernel_page_cache_run_cpu0,--wrap=kernel_copy_from_user,--wrap=riscv_plic_in_interrupt,--wrap=kernel_uaccess_write_cursor_copy,--wrap=kernel_vfs_node_pread_batch
LDFLAGS += -Wl,--wrap=ext4_file_prepare_write,--wrap=ext4_ftruncate,--wrap=ext4_fallocate,--wrap=ext4_file_sync_metadata_prepare
LDFLAGS += -Wl,--wrap=virtio_split_enqueue
LDFLAGS += -Wl,--wrap=ext4_file_lookup_child,--wrap=ext4_create_child,--wrap=ext4_unlink_child_resolved,--wrap=ext4_rename_child,--wrap=ext4_dir_iterate
endif
$(BUILD_DIR)/tests/riscv/mm_smp.o: CPPFLAGS += -DBOAROS_FILE_IO_SMP_TEST=$(FILE_IO_SMP_TEST)
$(BUILD_DIR)/tests/riscv/mm_smp.o: CPPFLAGS += -DBOAROS_FILES_SMP_TEST=$(FILES_SMP_TEST) -DBOAROS_SMP_NEGATIVE=$(SMP_NEGATIVE) -DBOAROS_MM_SHARED_TEST=$(MM_SHARED_SMP_TEST) -DBOAROS_MM_FILE_TEST=$(MM_FILE_SMP_TEST)
endif

.PHONY: all clean kernel-rv-smp kernel-rv-user-smp
OSCOMP_GROUPS ?= basic busybox cyclictest iozone iperf libcbench libctest lmbench lua netperf ltp
OSCOMP_CASE_TIMEOUT ?= 180
OSCOMP_DIAGNOSTIC_EXCLUDE ?=
OSCOMP_LOCAL_CACHE ?= build/tools/oscomp-local
OSCOMP_LOCAL_ARGS = --cache '$(OSCOMP_LOCAL_CACHE)'
OSCOMP_FINAL_IMAGES ?=
OSCOMP_FINAL_ARCH ?= both
all: prepare-oscomp-local-riscv prepare-oscomp-local-loongarch
OSCOMP_CASE := build/riscv/oscomp/case
OSCOMP_INIT := $(BUILD_DIR)/oscomp/init.json
OSCOMP_CASE_LA := build/loongarch/oscomp/case
OSCOMP_INIT_LA := build/loongarch/oscomp/init.json
OSCOMP_RUNTIME_LA := build/loongarch/oscomp/linux-sched.so

$(OSCOMP_CASE): tests/oscomp/case.c tests/common/raw_syscall.h tests/riscv/user_elf.ld force-oscomp-init
	@mkdir -p $(@D)
	$(CC) $(ARCH_FLAGS) -O2 -ffreestanding -fno-builtin -fno-stack-protector \
		-nostdlib -static -s -Wall -Wextra -Werror -Wl,--build-id=none \
		-Wl,-T,tests/riscv/user_elf.ld -o $@ $<

$(OSCOMP_CASE_LA): tests/oscomp/case.c tests/common/raw_syscall.h tests/loongarch/user.ld force-oscomp-init
	@mkdir -p $(@D)
	$(LA_CC) $(LA_FLAGS) -O2 -ffreestanding -fno-builtin -fno-stack-protector \
		-nostdlib -static -s -Wall -Wextra -Werror -Wl,--build-id=none \
		-Wl,-z,max-page-size=16384 -Wl,-T,tests/loongarch/user.ld -o $@ $<

$(OSCOMP_RUNTIME_LA): tests/oscomp/sched_compat.c Makefile force-oscomp-init
	@mkdir -p $(@D)
	$(LA_CC) -march=loongarch64 -mabi=lp64d -O2 -fno-builtin \
		-fno-tree-vectorize -fno-tree-slp-vectorize -fno-stack-protector \
		-nostdlib -shared -fPIC -s -Wall -Wextra -Werror \
		-Wl,--build-id=none,-soname,boaros-linux-sched.so \
		-Wl,-z,max-page-size=16384 -o $@ $<

.PHONY: force-oscomp-init
force-oscomp-init:

$(OSCOMP_INIT): force-oscomp-init $(OSCOMP_CASE) tests/oscomp/init.sh tests/oscomp/ltp-hook.sh tests/oscomp/libctest-hook.sh tests/oscomp/ltp-case.sh tests/oscomp/ltp-skips.tsv tests/oscomp/inputs.json tests/oscomp/prepare.py
	python3 -B tests/oscomp/prepare.py --arch riscv --case $(OSCOMP_CASE) --output $@ \
		--groups '$(OSCOMP_GROUPS)' --case-timeout $(OSCOMP_CASE_TIMEOUT) \
		--diagnostic-exclude '$(OSCOMP_DIAGNOSTIC_EXCLUDE)'

$(OSCOMP_INIT_LA): force-oscomp-init $(OSCOMP_CASE_LA) $(OSCOMP_RUNTIME_LA) tests/oscomp/init.sh tests/oscomp/ltp-hook.sh tests/oscomp/libctest-hook.sh tests/oscomp/ltp-case.sh tests/oscomp/ltp-skips.tsv tests/oscomp/inputs.json tests/oscomp/prepare.py
	python3 -B tests/oscomp/prepare.py --arch loongarch --case $(OSCOMP_CASE_LA) --runtime $(OSCOMP_RUNTIME_LA) --output $@ \
		--groups '$(OSCOMP_GROUPS)' --case-timeout $(OSCOMP_CASE_TIMEOUT) \
		--diagnostic-exclude '$(OSCOMP_DIAGNOSTIC_EXCLUDE)'

.PHONY: prepare-oscomp-local-riscv prepare-oscomp-local-loongarch
prepare-oscomp-local-riscv: $(OSCOMP_CASE)
	python3 -B tests/oscomp/local_disks.py --arch riscv $(OSCOMP_LOCAL_ARGS) --delivery disk.img

prepare-oscomp-local-loongarch: $(OSCOMP_CASE_LA) $(OSCOMP_RUNTIME_LA)
	python3 -B tests/oscomp/local_disks.py --arch loongarch $(OSCOMP_LOCAL_ARGS) --delivery disk-la.img

all: $(KERNEL_RV) kernel-la

# 显式共同配置覆盖两侧；默认评测配置各自依赖目标架构helper。
ifneq ($(origin INIT_CONFIG),undefined)
override INIT_CONFIG_RV := $(INIT_CONFIG)
override INIT_CONFIG_LA := $(INIT_CONFIG)
else
INIT_CONFIG_RV ?= $(OSCOMP_INIT)
INIT_CONFIG_LA ?= $(OSCOMP_INIT_LA)
endif

.PHONY: force-init-config
force-init-config:

$(BUILD_DIR)/generated/init-config.h: force-init-config $(INIT_CONFIG_RV) tools/init-config.py include/kernel/exec_image.h include/kernel/fs_context.h
	python3 tools/init-config.py $(INIT_CONFIG_RV) $@

$(BUILD_DIR)/arch/riscv/root_boot.o: $(BUILD_DIR)/generated/init-config.h
$(BUILD_DIR)/arch/riscv/root_boot.o: CPPFLAGS += -I$(BUILD_DIR)/generated

define build_proc_config
$(1)/generated/proc-config.h: force-cost-config tools/proc-config.py
	python3 -B tools/proc-config.py $$@ $(2) $(3) $(4) $(5) $(7) $(8) $(6)
$(1)/fs/procfs.o: $(1)/generated/proc-config.h
endef
$(eval $(call build_proc_config,$(BUILD_DIR),RISCV,$(CPU_CAPACITY),12,$(USER_SMP),$(C_SOURCES),$(LOCK_DEBUG),$(COST_DIAGNOSTICS)))
$(BUILD_DIR)/fs/procfs.o: CPPFLAGS += -DBOAROS_PROC_CONFIG -I$(BUILD_DIR)/generated

RV_BTF_BASE := $(BUILD_DIR)/btf/kernel-base.elf
RV_BTF_DATA := $(BUILD_DIR)/btf/vmlinux.btf
RV_BTF_SOURCE := $(BUILD_DIR)/btf/vmlinux.S
RV_BTF_OBJECT := $(BUILD_DIR)/btf/vmlinux.o

# BTF describes the real production kernel's DWARF. Test kernels keep their
# existing single link and the weak BTF symbols remain undefined in the base ELF.
$(RV_BTF_BASE): $(OBJECTS) arch/riscv/linker.ld $(BUILD_DIR)/generated/link-config
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS)
$(RV_BTF_DATA): $(RV_BTF_BASE) $(PAHOLE_DEP)
	# pahole can report an encoding error with status 0 and no output file.
	@rm -f $@.tmp
	$(PAHOLE) --btf_encode_detached=$@.tmp $<
	@test -s $@.tmp
	mv $@.tmp $@
$(RV_BTF_SOURCE): $(RV_BTF_DATA) tools/embed-btf.py
	python3 -B tools/embed-btf.py $< $@
$(RV_BTF_OBJECT): $(RV_BTF_SOURCE) $(RV_BTF_DATA) $(BUILD_DIR)/generated/cost-config.h
	$(CC) $(ASFLAGS) -c $< -o $@

$(KERNEL_RV): $(OBJECTS) $(RV_BTF_OBJECT) arch/riscv/linker.ld $(BUILD_DIR)/generated/link-config
	$(CC) $(LDFLAGS) -Wl,-Map,$(BUILD_DIR)/kernel-rv.map \
		-Wl,--undefined=__boaros_btf_start -o $@ $(OBJECTS) $(RV_BTF_OBJECT)

$(BUILD_DIR)/%.o: %.c $(BUILD_DIR)/generated/cost-config.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(BUILD_DIR)/fs/lwext4_port.o $(BUILD_DIR)/fs/ext4_backend.o $(BUILD_DIR)/fs/page_cache.o: \
	CPPFLAGS += $(LWEXT4_CPPFLAGS)

$(BUILD_DIR)/third_party/lwip/src/core/%.o \
$(BUILD_DIR)/net/lwip_port/%.o \
$(BUILD_DIR)/net/socket.o \
$(BUILD_DIR)/net/net_namespace.o \
$(BUILD_DIR)/net/ethernet.o \
$(BUILD_DIR)/third_party/lwip/src/netif/ethernet.o: CPPFLAGS += $(LWIP_CPPFLAGS)

$(BUILD_DIR)/third_party/lwext4/src/%.o: \
		third_party/lwext4/src/%.c $(BUILD_DIR)/generated/cost-config.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(LWEXT4_CPPFLAGS) $(CFLAGS) \
		-Wno-unused-but-set-variable -Wno-stringop-truncation \
		-MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.S $(BUILD_DIR)/generated/cost-config.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP $(DEP_TARGET_FLAGS) -c $< -o $@

# Cost variants never reuse objects compiled with a different observation flag.
.PHONY: force-cost-config
force-cost-config:
# Shared prerequisite content must not depend on whichever target reaches it first.
build-quote = '$(subst ','"'"',$(1))'
BUILD_CONFIG_CC := $(CC)
BUILD_CONFIG_FLAGS := $(CPPFLAGS) $(CFLAGS) $(ASFLAGS) $(LWEXT4_CPPFLAGS) $(LWIP_CPPFLAGS)
BUILD_CONFIG_LINK := $(LDFLAGS) $(OBJECTS)
$(BUILD_DIR)/generated/cost-config.h: force-cost-config Makefile
	@mkdir -p $(dir $@)
	@{ printf '#define BOAROS_COST_DIAGNOSTICS %s\n#define BOAROS_LOCK_DEBUG %s\n/* compile inputs\n' '$(COST_DIAGNOSTICS)' '$(LOCK_DEBUG)'; \
	  printf '%s\n' $(call build-quote,$(BUILD_CONFIG_CC)) $(call build-quote,$(BUILD_CONFIG_FLAGS)); \
	  $(BUILD_CONFIG_CC) --version; sha256sum Makefile; printf '*/\n'; } > $@.tmp
	@cmp -s $@ $@.tmp && rm $@.tmp || mv $@.tmp $@
$(BUILD_DIR)/generated/link-config: force-cost-config Makefile
	@mkdir -p $(dir $@)
	@printf '%s\n' $(call build-quote,$(BUILD_CONFIG_CC)) $(call build-quote,$(BUILD_CONFIG_LINK)) > $@.tmp
	@cmp -s $@ $@.tmp && rm $@.tmp || mv $@.tmp $@

.PHONY: force-net-config
force-net-config:
define build_net_config
$(1)/generated/net-config.h: force-net-config
	@mkdir -p $$(dir $$@)
	@printf '#define BOAROS_NET_IPV4 %sU\n#define BOAROS_NET_NETMASK %sU\n' '$(NET_IPV4)' '$(NET_NETMASK)' > $$@.tmp
	@cmp -s $$@ $$@.tmp && rm $$@.tmp || mv $$@.tmp $$@
endef
$(eval $(call build_net_config,$(BUILD_DIR)))
$(BUILD_DIR)/net/ethernet.o: $(BUILD_DIR)/generated/net-config.h
$(BUILD_DIR)/net/ethernet.o: CPPFLAGS += -I$(BUILD_DIR)/generated

-include $(OBJECTS:.o=.d)

clean:
	$(RM) -r -- $(BUILD_DIR) $(KERNEL_RV)

kernel-rv-user-smp:
	$(MAKE) SMP=1 USER_SMP=1 COST_DIAGNOSTICS=0 all

kernel-rv-smp:
	$(MAKE) SMP=1 SMP_TEST=0 COST_DIAGNOSTICS=0 all

include arch/loongarch/build.mk

# With icount sleep=off the guest clock can jump past a device deadline.
ifeq ($(CPU_CAPACITY),1)
$(BUILD_DIR)/drivers/virtio/block.o: private CPPFLAGS += -DBOAROS_VIRTIO_ICOUNT=1
endif
ifeq ($(LA_CPU_CAPACITY),1)
$(LA_BUILD)/drivers/virtio/block.o: private LA_CPPFLAGS += -DBOAROS_VIRTIO_ICOUNT=1
endif
include vdso/build.mk

# ===== BEGIN QEMU BOOT TARGETS =====
# Override QEMU_RISCV64 or QEMU_LOONGARCH64 to select a simulator, and
# QEMU_MEMORY to set guest RAM. QEMU_RISCV_FIRMWARE selects the RISC-V
# firmware image. ROOTFS_DIR holds the writable disks for interactive boots.
ROOTFS_DIR ?= build/rootfs
QEMU_RISCV_FIRMWARE ?= default
.PHONY: rootfs-riscv rootfs-loongarch shell-riscv shell-loongarch
.PHONY: run-riscv debug-riscv run-loongarch run-smp-riscv run-user-smp-riscv

# Build each root disk on demand and keep guest files across boots.
rootfs-riscv: $(ROOTFS_DIR)/riscv64.img
rootfs-loongarch: $(ROOTFS_DIR)/loongarch64.img

$(ROOTFS_DIR)/riscv64.img $(ROOTFS_DIR)/loongarch64.img: $(ROOTFS_DIR)/%.img:
	python3 -B tools/mkrootfs.py $* "$@"

# Interactive boots attach the ext4 disk through each platform's VirtIO
# transport and connect the guest serial console to the terminal.
shell-riscv: $(KERNEL_RV) $(ROOTFS_DIR)/riscv64.img
	$(QEMU_RISCV64) -machine virt -bios "$(QEMU_RISCV_FIRMWARE)" -kernel $< \
		-m $(QEMU_MEMORY) -smp 1 -nographic -no-reboot -nic none \
		-drive "file=$(ROOTFS_DIR)/riscv64.img,format=raw,if=none,id=root" \
		-device virtio-blk-device,drive=root

shell-loongarch: $(KERNEL_LA) $(ROOTFS_DIR)/loongarch64.img
	$(QEMU_LOONGARCH64) -machine virt -cpu la464 -kernel $< \
		-m $(QEMU_MEMORY) -smp 1 -nographic -no-reboot -nic none \
		-drive "file=$(ROOTFS_DIR)/loongarch64.img,format=raw,if=none,id=root" \
		-device virtio-blk-pci,drive=root,disable-legacy=on

# Assessment boots prepare the competition disks and run the local supervisor.
# The debug target pauses the guest and starts the debugger stub on port 1234.
run-riscv: $(KERNEL_RV)
	python3 -B tests/oscomp/local_disks.py --arch riscv $(OSCOMP_LOCAL_ARGS) \
		--qemu '$(QEMU_RISCV64)' --kernel $(KERNEL_RV) --memory $(QEMU_MEMORY)

debug-riscv: $(KERNEL_RV)
	python3 -B tests/oscomp/local_disks.py --arch riscv $(OSCOMP_LOCAL_ARGS) \
		--qemu '$(QEMU_RISCV64)' --kernel $(KERNEL_RV) --memory $(QEMU_MEMORY) --gdb

run-loongarch: $(KERNEL_LA)
	python3 -B tests/oscomp/local_disks.py --arch loongarch $(OSCOMP_LOCAL_ARGS) \
		--qemu '$(QEMU_LOONGARCH64)' --kernel $(KERNEL_LA) --memory 1G

ifeq ($(QEMU_LOONGARCH64),build/qemu-la-rtc/qemu-system-loongarch64)
shell-loongarch run-loongarch: prepare-la-tools
endif

# The RISC-V multicore targets boot the matching build profile without a disk.
run-smp-riscv: kernel-rv-smp
	$(QEMU_RISCV64) -machine virt -accel tcg,thread=multi -smp $(SMP_CPUS) \
		-m $(QEMU_MEMORY) -nographic -bios $(QEMU_RISCV_FIRMWARE) \
		-kernel build/riscv-smp$(SMP_BUILD_SUFFIX)/kernel-rv

run-user-smp-riscv: kernel-rv-user-smp
	$(QEMU_RISCV64) -machine virt -accel tcg,thread=multi -smp $(SMP_CPUS) \
		-m $(QEMU_MEMORY) -nographic -bios $(QEMU_RISCV_FIRMWARE) \
		-kernel build/riscv-user-smp$(SMP_BUILD_SUFFIX)/kernel-rv
# ===== END QEMU BOOT TARGETS =====

include tests/build.mk
