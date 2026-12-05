#ifndef BOAROS_KERNEL_PERF_METADATA_H
#define BOAROS_KERNEL_PERF_METADATA_H

#include <kernel/bpf.h>

#define KERNEL_PERF_COMM (1U << 24)
#define KERNEL_PERF_TASK (1U << 25)
#define KERNEL_PERF_MMAP_EXEC (1U << 26)
#define KERNEL_PERF_MMAP_DATA (1U << 27)
#define KERNEL_PERF_TRACKED_TASK (1U << 28)
#define KERNEL_PERF_MMAP (KERNEL_PERF_MMAP_EXEC | KERNEL_PERF_MMAP_DATA)

struct kernel_mm;
struct kernel_open_file_description;
struct kernel_pid;
struct kernel_task;

struct kernel_perf_identity {
    const struct kernel_task *task;
    struct kernel_pid *pid, *tid;
};

#if defined(__riscv) || defined(__loongarch__)
/* A capture retains the identities across task exit and PID reuse. */
void kernel_perf_identity_capture_locked(struct kernel_perf_identity *, const struct kernel_task *);
void kernel_perf_identity_release(struct kernel_perf_identity *);
void kernel_perf_task_event(int fork, const struct kernel_task *, const struct kernel_task *parent);
void kernel_perf_comm_event(const struct kernel_perf_identity *, const char name[16], int exec);
void kernel_perf_mmap_event(struct kernel_task *, uint64_t address, uint64_t length,
    uint64_t offset, unsigned permissions, unsigned mapping_flags,
    struct kernel_open_file_description *);
void kernel_perf_exec_maps(struct kernel_task *, const struct kernel_mm *);
void kernel_perf_retire_task(const struct kernel_task *);
#else
static inline void kernel_perf_identity_capture_locked(struct kernel_perf_identity *id, const struct kernel_task *task)
{ (void)id; (void)task; }
static inline void kernel_perf_identity_release(struct kernel_perf_identity *id) { (void)id; }
static inline void kernel_perf_task_event(int fork, const struct kernel_task *task,
    const struct kernel_task *parent) { (void)fork; (void)task; (void)parent; }
static inline void kernel_perf_comm_event(const struct kernel_perf_identity *id, const char name[16], int exec)
{ (void)id; (void)name; (void)exec; }
static inline void kernel_perf_mmap_event(struct kernel_task *task, uint64_t addr,
    uint64_t length, uint64_t offset, unsigned permissions, unsigned flags,
    struct kernel_open_file_description *file)
{ (void)task; (void)addr; (void)length; (void)offset; (void)permissions; (void)flags; (void)file; }
static inline void kernel_perf_exec_maps(struct kernel_task *task, const struct kernel_mm *mm)
{ (void)task; (void)mm; }
#if defined(BOAROS_ARCH_AARCH64)
void kernel_perf_retire_task(const struct kernel_task *task);
#else
static inline void kernel_perf_retire_task(const struct kernel_task *task) { (void)task; }
#endif
#endif
#endif
