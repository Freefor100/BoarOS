#ifndef EXT4_JOURNAL_MEMORY_H_
#define EXT4_JOURNAL_MEMORY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct jbd_journal;
struct jbd_memory;
struct jbd_image;
struct jbd_buf;
struct jbd_source;
struct jbd_data;
struct file_data_source;
struct ext4_buf;
struct ext4_block;
struct ext4_block_payload;
/* Allocation accounting is independent of the journal's retention quota.
 * The callback is bounded/nonblocking; its retained owner can outlive stop. */
struct jbd_memory_account {
    void *context;
    void (*retain)(void *);
    void (*release)(void *);
    void (*change)(void *,size_t,bool acquiring);
};
void jbd_memory_set_account(struct jbd_memory *,const struct jbd_memory_account *);
struct jbd_memory_stats {
    size_t used, peak, limit, cached, reserved, borrowed;
    uint64_t budget_failures;
};

/* The journal owns one anchor; every allocated header keeps the same owner
 * alive until its storage, and any attached image payload, is really freed. */
int jbd_memory_start(struct jbd_journal *, uint32_t block_size);
void jbd_memory_stop(struct jbd_journal *);
void jbd_memory_get(struct jbd_memory *);
void jbd_memory_put(struct jbd_memory *);
/* Retain this owner to observe outstanding loans after the journal stops. */
void jbd_memory_snapshot(struct jbd_memory *, struct jbd_memory_stats *);
size_t jbd_memory_used(const struct jbd_journal *);
size_t jbd_memory_peak(const struct jbd_journal *);
size_t jbd_memory_limit(const struct jbd_journal *);
size_t jbd_memory_cached(const struct jbd_journal *);
uint64_t jbd_memory_budget_failures(const struct jbd_journal *);
void jbd_memory_set_limit(struct jbd_journal *, size_t);
void jbd_memory_set_grouped(struct jbd_journal *, bool);
void jbd_memory_set_cache_disabled(struct jbd_journal *, bool);
unsigned jbd_memory_cached_images(const struct jbd_journal *);

/* A retained external allocation consumes journal quota, but its original
 * owner accounts its storage. Used includes this borrowed quota and idle cache;
 * allocation callbacks report only locally owned active storage. */
/* Index and charge live external owners together; the last reader may put
 * after the journal itself has stopped. */
#define JBD_SOURCE_CONTROL_BATCH 16U
struct jbd_source_controls {
    const struct file_data_source *estimated_absent;
    void *entries[JBD_SOURCE_CONTROL_BATCH];
    unsigned count, remaining;
};
int jbd_source_borrow_control(struct jbd_journal *, const struct file_data_source *,
    struct jbd_source **, bool estimated_absent, struct jbd_source_controls *);
static inline int jbd_source_borrow(struct jbd_journal *journal,
    const struct file_data_source *owner, struct jbd_source **source)
{
    return jbd_source_borrow_control(journal, owner, source, false, NULL);
}
void jbd_source_return_controls(struct jbd_source_controls *);
void jbd_source_get(struct jbd_source *);
void jbd_source_put(struct jbd_source *);
bool jbd_source_estimate(struct jbd_journal *,const struct file_data_source *const *,
    unsigned,size_t *,uint64_t *);
void jbd_memory_owner_uncharge(struct jbd_memory *, size_t);
bool jbd_memory_pin_home(struct jbd_journal *, struct ext4_buf *);
bool jbd_memory_bind_private(struct jbd_journal *, struct ext4_block *client,
    struct ext4_block *accepted, struct ext4_block_payload *private_payload);
void jbd_memory_unpin_home(struct jbd_journal *, struct ext4_buf *);
size_t jbd_allocation_charge(size_t);
void *jbd_alloc(struct jbd_journal *, size_t);
void jbd_free(void *);
/* Four retirements can change four directory leaves and four inode table
 * blocks in addition to a shared group descriptor and its two bitmaps. */
enum { JBD_BUFFER_RETURN_BATCH = 11 };
/* Once a joining operation has published, these objects no longer own
 * journal records. Their allocation references keep the budget alive. */
struct jbd_retired {
    struct jbd_buf *buffers[JBD_BUFFER_RETURN_BATCH];
    struct jbd_buf *extra;
    void *controls[JBD_BUFFER_RETURN_BATCH];
    unsigned buffer_count, control_count;
};
void jbd_return_retired(struct jbd_retired *);
/* Consume detached merge controls and their retired image owner references. */
void jbd_return_merged_buffers(struct jbd_buf *const *, unsigned count);
/* Consume a detached ordered-data list and return its controls in bounded batches. */
void jbd_data_free_list(struct jbd_data *,unsigned);
bool jbd_budget_room(struct jbd_journal *, size_t);
void jbd_trim_cache(struct jbd_journal *, size_t target);
size_t jbd_image_charge(const struct jbd_journal *);
struct jbd_image *jbd_image_alloc(struct jbd_journal *);
struct jbd_image *jbd_image_alloc_control(struct jbd_journal *, size_t, void **);
void jbd_image_free(struct jbd_image *);

#endif
