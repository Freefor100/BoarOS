#ifndef BOAROS_KERNEL_BLOCK_H
#define BOAROS_KERNEL_BLOCK_H

#include <stddef.h>
#include <stdint.h>
#include <common/block_io.h>
#include <kernel/page.h>
#include <kernel/sync.h>

enum kernel_block_status {
    KERNEL_BLOCK_STATUS_OK = 0,
    KERNEL_BLOCK_STATUS_INVALID,
    KERNEL_BLOCK_STATUS_OUT_OF_RANGE,
    KERNEL_BLOCK_STATUS_IO,
    KERNEL_BLOCK_STATUS_TIMEOUT,
    KERNEL_BLOCK_STATUS_UNSUPPORTED,
    KERNEL_BLOCK_STATUS_NO_MEMORY,
    KERNEL_BLOCK_STATUS_STATE,
    KERNEL_BLOCK_STATUS_NOT_SUBMITTED,
    KERNEL_BLOCK_STATUS_READ_ONLY,
};

struct kernel_block_device;
struct kernel_files;
struct kernel_open_file_description;
struct kernel_mm;
struct kernel_block_write_window;

enum kernel_block_cache_mode {
    KERNEL_BLOCK_CACHE_UNKNOWN = 0,
    KERNEL_BLOCK_CACHE_WRITETHROUGH,
    KERNEL_BLOCK_CACHE_WRITEBACK,
};

typedef enum kernel_block_status (*kernel_block_flush_fn)(void *context);
typedef enum kernel_block_status (*kernel_block_zero_fn)(void *context,
    uint64_t offset, uint64_t size);

typedef enum kernel_block_status (*kernel_block_read_fn)(
    void *context,
    uint64_t offset,
    void *buffer,
    size_t size);

typedef enum kernel_block_status (*kernel_block_write_fn)(
    void *context,
    uint64_t offset,
    const void *buffer,
    size_t size);

#define KERNEL_BLOCK_BATCH_MAX 32U

typedef enum kernel_block_status (*kernel_block_read_batch_fn)(
    void *context, struct block_read_span *spans, size_t count,
    const struct block_read_completion *completion);

typedef enum kernel_block_status (*kernel_block_write_batch_fn)(
    void *context, const struct kernel_block_span *spans, size_t count);

/* The driver adds base_bytes to each device-relative offset while preparing its requests. */
typedef enum kernel_block_status (*kernel_block_write_batch_prio_fn)(
    void *context, uint64_t base_bytes, const struct kernel_block_span *spans, size_t count,
    enum kernel_block_priority priority);

/* Restartable immutable producer for one journal I/O phase. context is stable
 * across independent cursor traversals. The owner has
 * already established disjoint disk ranges. Each yielded span is nonempty and sector aligned.
 * The driver may advance it under its request lock: each step only reads
 * stable descriptor memory, without allocation, waiting or side effects. */
typedef int (*kernel_block_phase_next_fn)(const void *context, const void **cursor,
    struct kernel_block_span *span);
/* unordered identifies a phase whose ranges do not arrive in disk order. */
typedef enum kernel_block_status (*kernel_block_write_phase_fn)(void *context,
    kernel_block_phase_next_fn next, const void *next_context, const void *first,
    int unordered);

struct kernel_block_stat_operation {
    uint64_t completed, sectors, elapsed_ns;
};

struct kernel_block_usage {
    struct kernel_block_stat_operation read, write, flush;
    uint64_t in_flight, busy_milliseconds, event_milliseconds;
};

struct kernel_block_device {
    /* Immutable while registered; each child registration retains its parent. */
    struct kernel_block_device *parent;
    uint64_t start_bytes;
    void *context;
    kernel_block_read_fn read;
    kernel_block_write_fn write;
    kernel_block_write_batch_fn write_batch;
    kernel_block_write_batch_prio_fn write_batch_prio;
    kernel_block_read_batch_fn read_batch;
    kernel_block_write_phase_fn write_phase;
    kernel_block_zero_fn zero;
    uint32_t write_phase_bytes; /* Preferred write window, zero for the default. */
    uint32_t raw_window_bytes; /* Maximum buffer supported by one backend write. */
    uint64_t capacity_bytes;
    uint32_t logical_block_size;
    kernel_block_flush_fn flush;
    enum kernel_block_cache_mode cache_mode;
    unsigned flush_allows_reads; /* Backend fences its own aligned writes. */
    /* Registration owns the object lifetime; references cover OFDs, mounts and
     * in-flight requests. Callbacks never run with registry protection held. */
    int (*open)(struct kernel_block_device *, uint32_t flags);
    void (*close)(struct kernel_block_device *, uint32_t flags);
    void (*owners_changed)(struct kernel_block_device *);
    int64_t (*ioctl)(struct kernel_block_device *, struct kernel_files *,
        struct kernel_open_file_description **, struct kernel_mm *, uint64_t, uint64_t);
    struct kernel_rwlock phase_barrier;
    uint32_t io_initialized, references, open_count, notifications;
    uint32_t read_only, soft_block_size;

    struct kernel_block_device *registry_next;
    const void *claim_owner;
    /* A final filesystem teardown can outlive the last mount view. */
    uint32_t final_drains;
    struct kernel_wait_queue drain_done;
    uint64_t device_number;
    uint32_t registered, registering;
    uint64_t devtmpfs_inode; /* Owned by the device-node publisher. */
    struct kernel_rwlock transfer_lock;
    struct kernel_block_write_window *raw_window; /* Physical-offset data, protected by transfer_lock. */
    enum kernel_block_status raw_write_error; /* Dirty data lost during implicit close. */
    uint32_t raw_needs_flush;
    struct kernel_block_device *pressure_parent;
    uint8_t virtual_backing;
    uint8_t raw_io_local; /* Raw data I/O may stay on the calling CPU. */
    uint64_t registration_generation;
    uint64_t writeback_epoch, flushed_writeback_epoch;
    struct kernel_block_usage usage;
};

/* Linux new_encode_dev(252, disk_index * 16); primary partitions add 1..4. */
#define KERNEL_BLOCK_DEVICE_NUMBER(index) \
    (UINT64_C(0xfc00) | (((uint64_t)(index) * 16U) & 0xffU) | \
     ((((uint64_t)(index) * 16U) & ~UINT64_C(0xff)) << 12))

/* Known block-device names are shared by devtmpfs and sysfs. */
int kernel_block_device_name(uint64_t number, char name[32]);
uint32_t kernel_block_write_phase_bytes(const struct kernel_block_device *);

static inline uint32_t kernel_block_logical_size(const struct kernel_block_device *device)
{ return __atomic_load_n(&device->logical_block_size, __ATOMIC_ACQUIRE); }

/* Direct user I/O stages data in a kernel page and accepts only sector
 * aligned offsets, lengths and user buffer addresses. */
static inline uint32_t kernel_block_user_dio_alignment(uint32_t sector)
{ return sector <= BOAROS_PAGE_SIZE ? sector : 0; }

/* Return zero or negative errno. get pins registry membership; put consumes
 * that owner. A raw device pointer requires an existing lifetime owner.
 * Unregister is refused while any open, mount or request retains a reference. */
/* The publisher may sleep. A number stays reserved across either callback.
 * snapshot() pins every returned device for initial directory population. */
/* During creation, activate the whole batch after the last fallible step,
 * before waking directory observers or exposing a new pathname. The callback
 * must return success after activation. Removal receives no activate callback. */
typedef void (*kernel_block_activate_fn)(struct kernel_block_device *const *, size_t);
typedef int (*kernel_block_devnode_fn)(struct kernel_block_device *const *, size_t,
    int create, kernel_block_activate_fn activate);
void kernel_block_set_devnode_publisher(kernel_block_devnode_fn);
int kernel_block_snapshot(struct kernel_block_device **, size_t capacity, size_t *count);
int kernel_block_stat(uint64_t number, uint64_t generation, struct kernel_block_usage *);
struct kernel_block_identity_snapshot {
    uint64_t number, generation, parent_number, parent_generation;
    uint64_t capacity, start;
    uint32_t sector, read_only;
};
int kernel_block_identity_find(const char *, size_t, struct kernel_block_identity_snapshot *);
int kernel_block_identity_by_number(uint64_t number, struct kernel_block_identity_snapshot *);
int kernel_block_identity_get(uint64_t generation, struct kernel_block_identity_snapshot *);
int kernel_block_identity_next(uint64_t after, struct kernel_block_identity_snapshot *);
/* The caller pins this registration while sampling its counters. */
void kernel_block_usage_snapshot(const struct kernel_block_device *, struct kernel_block_usage *);
enum { KERNEL_BLOCK_STAT_FIELDS = 17 };
void kernel_block_stat_values(const struct kernel_block_usage *, uint64_t values[KERNEL_BLOCK_STAT_FIELDS]);
int kernel_block_register(struct kernel_block_device *device, uint64_t number);
int kernel_block_unregister(struct kernel_block_device *device);
/* Explicit GPT discovery on 512-byte-sector disks. Stable zeroed children
 * are indexed by GPT entry number minus one. Device minors reserve 15 slots;
 * an occupied later entry returns ENOSPC, never silently truncates the table.
 * The parent must be owned and children inaccessible until this call returns.
 * Pure protective MBR and GPT v1, up to 128 entries of 128/256/512 bytes.
 * One valid copy may recover the other; two valid conflicting copies fail.
 * Publication is atomic. This does not rescan live children or repair disk. */
#define KERNEL_BLOCK_GPT_PARTITIONS 15U
int kernel_block_scan_gpt(struct kernel_block_device *device,
    struct kernel_block_device *children, size_t slots);

/* Boot discovery: MBR or protective-MBR GPT; preserves unpartitioned disks.
 * Own all fifteen child slots until they have been unregistered. */
int kernel_block_scan_partitions(struct kernel_block_device *device,
    struct kernel_block_device children[KERNEL_BLOCK_GPT_PARTITIONS]);

/* Boot discovery. Caller owns four zeroed, stable child objects until teardown.
 * No signature means a whole-disk filesystem; invalid tables publish nothing. */
int kernel_block_scan_mbr(struct kernel_block_device *device,
    struct kernel_block_device children[4]);
/* Boot/test inspection only; callers that may sleep must use get. */
struct kernel_block_device *kernel_block_lookup(uint64_t number);
struct kernel_block_device *kernel_block_get(uint64_t number);
void kernel_block_get_device(struct kernel_block_device *device);
void kernel_block_put(struct kernel_block_device *device);
/* Virtual bindings retain their actual parent independently of I/O locking.
 * Configuration ownership excludes rebinding; publication uses the registry
 * protection. A NULL parent on a virtual device denotes memory backing. */
void kernel_block_set_pressure_parent(struct kernel_block_device *,struct kernel_block_device *);
/* Return a retained physical pressure target, or NULL for memory backing. */
struct kernel_block_device *kernel_block_pressure_device(struct kernel_block_device *);

int kernel_block_open(struct kernel_block_device *, const void *owner, uint32_t flags);
void kernel_block_close(struct kernel_block_device *, const void *owner, uint32_t flags);
int kernel_block_claimed(struct kernel_block_device *);
void kernel_block_usage(struct kernel_block_device *, uint32_t *references, uint32_t *opens);
/* Whole-device capacity only; published partition extents are immutable. */
enum kernel_block_status kernel_block_set_capacity(struct kernel_block_device *, uint64_t bytes);
/* Register completed buffered writes and snapshot their device-wide frontier. */
uint64_t kernel_block_note_writeback(struct kernel_block_device *);
uint64_t kernel_block_writeback_epoch(struct kernel_block_device *);
enum kernel_block_status kernel_block_flush_through(struct kernel_block_device *, uint64_t epoch);
int kernel_block_set_read_only(struct kernel_block_device *, int read_only);
int kernel_block_read_only(const struct kernel_block_device *);
/* Task I/O and flush may execute on any CPU. Device references and the physical
 * parent transfer lock cover completion. Flush/configuration take the phase
 * barrier first, then exclusive transfer ownership to include both long phases
 * and ordinary operations.
 * Reads and aligned writes share the transfer lock; exclusive transfer ownership
 * is reserved for unaligned byte RMW, flush barriers and capacity/read-only changes.
 * Byte I/O retains it across each sector read/modify/write. scratch must
 * hold one logical sector and remains borrowed until the request returns.
 * completed always reports the prefix confirmed by successful callbacks,
 * including before a later error. A failing callback supplies no finer progress;
 * its unreported disk or buffer effects remain unspecified. */
enum kernel_block_status kernel_block_read_bytes(struct kernel_block_device *,
    uint64_t, void *, size_t, void *scratch, size_t scratch_size, size_t *completed);
enum kernel_block_status kernel_block_write_bytes(struct kernel_block_device *,
    uint64_t, const void *, size_t, void *scratch, size_t scratch_size, size_t *completed);
int kernel_block_claim(struct kernel_block_device *device, const void *owner);
int kernel_block_claim_filesystem(struct kernel_block_device *device, const void *owner);
void kernel_block_release_claim(struct kernel_block_device *device,
                                const void *owner);

/* Complete all prior writes at the device's persistence boundary. A missing
 * callback is sufficient only for a declared write-through device. */
enum kernel_block_status kernel_block_flush(struct kernel_block_device *device);
enum kernel_block_status kernel_block_flush_raw(struct kernel_block_device *device);
enum kernel_block_status kernel_block_zero_range(struct kernel_block_device *device,
    uint64_t offset, uint64_t size, int keep_size);

struct kernel_block_write_window {
    struct kernel_block_device *device; /* Borrowed from the open file description. */
    uint64_t offset;
    uint32_t size, capacity;
    uint8_t exclusive;
    unsigned char data[];
};
size_t kernel_block_raw_window_bytes(struct kernel_block_device *device);
enum kernel_block_status kernel_block_buffer_write(struct kernel_block_write_window *,
    uint64_t offset, const void *data, size_t size);
enum kernel_block_status kernel_block_drain_window(struct kernel_block_write_window *, int closing);
void kernel_block_sync_buffered(void);

enum kernel_block_status kernel_block_read_at(
    struct kernel_block_device *device,
    uint64_t offset,
    void *buffer,
    size_t size);

enum kernel_block_status kernel_block_write_at(
    struct kernel_block_device *device,
    uint64_t offset,
    const void *buffer,
    size_t size);

/* Synchronous, non-transactional batch of at most 32 disjoint byte ranges.
 * Preflight every span before I/O. Empty spans permit a null buffer but their
 * offset must be in capacity; count zero needs no spans. A missing callback
 * falls back in input order and stops on the first failed write. All buffers
 * remain borrowed until every published DMA completes or reset stops it. */
enum kernel_block_status kernel_block_write_batch(
    struct kernel_block_device *device,
    const struct kernel_block_span *spans,
    size_t count);

enum kernel_block_status kernel_block_write_batch_prio(
    struct kernel_block_device *device,
    const struct kernel_block_span *spans,
    size_t count,
    enum kernel_block_priority priority);

/* Internal journal phase: preflight the entire restartable producer before
 * publishing I/O. Payloads and producer nodes remain stable until return,
 * including on errors. Streaming drivers consume the full producer under shared
 * transfer ownership; synchronous backends receive drained windows of at most
 * 32 spans/128 KiB. Flush/configuration wait for the entire call.
 * Unlike write_batch, disjointness is established by the
 * journal's block ownership/indexes; this interface validates alignment,
 * capacity and RAM bounds. A missing callback writes in producer order. */
enum kernel_block_status kernel_block_write_phase(struct kernel_block_device *device,
    kernel_block_phase_next_fn next, const void *next_context, const void *first);
/* NOT_SUBMITTED means that the device already has an exclusive phase or
 * transfer owner. A successful admission still drains published I/O. */
enum kernel_block_status kernel_block_try_write_phase(struct kernel_block_device *device,
    kernel_block_phase_next_fn next, const void *next_context, const void *first);
enum kernel_block_status kernel_block_wait_write_phase(struct kernel_block_device *device);

/* Preflight all spans before I/O. Disk ranges may overlap, but mutable outputs
 * must be disjoint from each other and these descriptors. Every span reports
 * its completed prefix; only OK guarantees its complete size. No read_batch
 * callback falls back to all scalar reads in input order, preserving each
 * result. The return is the first failed span status. Published DMA remains
 * owned until every request finishes or device reset has been acknowledged. */
enum kernel_block_status kernel_block_read_batch(struct kernel_block_device *device,
    struct block_read_span *spans, size_t count, const struct block_read_completion *completion);

#endif
