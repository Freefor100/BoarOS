/*
 * Copyright (c) 2015 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 * Copyright (c) 2015 Kaho Ng (ngkaho1234@gmail.com)
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * - Redistributions of source code must retain the above copyright
 *   notice, this list of conditions and the following disclaimer.
 * - Redistributions in binary form must reproduce the above copyright
 *   notice, this list of conditions and the following disclaimer in the
 *   documentation and/or other materials provided with the distribution.
 * - The name of the author may not be used to endorse or promote products
 *   derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/** @addtogroup lwext4
 * @{
 */
/**
 * @file  ext4_journal.h
 * @brief Journal handle functions
 */

#ifndef EXT4_JOURNAL_H_
#define EXT4_JOURNAL_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_blockdev.h>
#include <ext4_operation.h>
#include <ext4_journal_memory.h>
#include <misc/queue.h>
#include <misc/tree.h>
#include <kernel/sync.h>

struct jbd_fs {
	struct ext4_blockdev *bdev;
	struct ext4_inode_ref inode_ref;
	struct jbd_sb sb;

	bool dirty;
};

/* 块载荷独立分配，控制记录不会把一个整块申请推到下一阶。 */
struct jbd_image {
	struct ext4_block_payload payload;
	void *data;
	struct jbd_memory *memory;
	struct jbd_image *next;
	bool active;
};

struct jbd_buf {
	uint64_t checked_tree;
	struct jbd_block_rec *reserved_rec;
	/* Materialized only when a record's baseline differs from block.payload. */
	struct jbd_image *before;
	struct jbd_image *after;
	struct ext4_block_write home_io;
	uint32_t jbd_lba;
	bool private_access;
	bool escaped;
	bool modified;
	bool fresh_copy;
	bool fresh_block;
	bool accepted_super; /* Typed publication put the accepted fs->sb here. */
    /* First modification in 32-byte units. End zero selects the bitmap
     * for multiple marks and deferred superblock writes. */
    uint16_t patch_first, patch_end;
	struct ext4_block block;
	struct jbd_trans *trans;
	/* Prepare borrows the index identity; accepted access is queued in it. */
	struct jbd_block_rec *block_rec;
	TAILQ_ENTRY(jbd_buf) buf_node;
	TAILQ_ENTRY(jbd_buf) dirty_buf_node;
	TAILQ_ENTRY(jbd_buf) checkpoint_node;
	/* Dirty words followed by initialized words, one bit per 32-byte fragment.
	 * Each map includes a whole final word, including for 1K blocks. */
	uint64_t dirty_ranges[];
};

struct jbd_source;
/* File payload belongs to the transaction but is never a log record. */
struct jbd_data {
	/* Accepted payloads are immutable. Only ordered_io publishes completion;
	 * readers observe it atomically, snapshots may outlive their list owner. */
	unsigned references;
	bool completed, superseded;
	struct ext4_block block;
	struct jbd_image *image;
	struct jbd_source *source;
	uint8_t metadata_check;
	struct ext4_block_write io;
	RB_ENTRY(jbd_data) index_node;
	TAILQ_ENTRY(jbd_data) node;
};

struct jbd_revoke_rec {
	ext4_fsblk_t lba;
	RB_ENTRY(jbd_revoke_rec) revoke_node;
};

struct jbd_block_rec {
	ext4_fsblk_t lba;
	struct jbd_trans *trans;
	uint32_t private_refs;
	struct jbd_buf *checkpoint;
	RB_ENTRY(jbd_block_rec) block_rec_node;
	LIST_ENTRY(jbd_block_rec) tbrec_node;
	TAILQ_HEAD(jbd_buf_dirty, jbd_buf) dirty_buf_queue;
};

struct jbd_quarantine {
	ext4_fsblk_t first;
	uint32_t count;
	bool inode;
	bool allocation;
	bool file_data;
	bool pending;
	RB_ENTRY(jbd_quarantine) index_node;
	LIST_ENTRY(jbd_quarantine) node;
	struct jbd_trans *owner;
};

struct ext4_orphan_undo;
struct jbd_allocation_group;

struct jbd_parent_times {
    uint64_t sequence, version, inode_schema;
    ext4_fsblk_t lba;
    uint32_t offset;
    uint32_t base[2], extra[2];
    uint16_t size, checksum_lo, checksum_hi;
    bool super_available;
};

/* A regular create edits four blocks plus a private parent table if
 * concurrent. Retirement may also modify the data bitmap and superblock. */
enum { JBD_CREATE_BLOCKS = 4, JBD_RECLAIM_BLOCKS = 5, JBD_RECLAIM_PRIVATE_BLOCKS = 7 };
struct jbd_create_buffers {
    struct jbd_buf *records[JBD_BUFFER_RETURN_BATCH];
    unsigned count;
};

struct jbd_trans {
	struct ext4_operation operation;
	uint32_t trans_id;

	uint32_t start_iblock;
	int alloc_blocks;
	int data_cnt;
	uint32_t data_csum;
	int written_cnt;
	int error;
	uint64_t sequence;
	uint64_t first_dirty_ns;
	unsigned reserved_logs;
	/* Nonzero sequence binds a delta reservation to the actual running group. */
	uint64_t reservation_group_sequence;
    /* The private span's preflight result and staged controls. */
    struct jbd_source_controls *source_controls;
	uint64_t reservation_group_revision;
	unsigned ordered_count, revoke_count;
	bool frozen;
	bool background_times_only;

	struct jbd_journal *journal;
	struct ext4_orphan_undo *orphan_undo;

	TAILQ_HEAD(jbd_trans_buf, jbd_buf) buf_queue;
	TAILQ_HEAD(jbd_trans_data, jbd_data) data_queue;
	RB_HEAD(jbd_data_tree, jbd_data) data_root;
	LIST_HEAD(jbd_quarantine_list, jbd_quarantine) quarantine;
	struct jbd_allocation_group *allocation_groups;
	RB_HEAD(jbd_revoke_tree, jbd_revoke_rec) revoke_root;
	LIST_HEAD(jbd_trans_block_rec, jbd_block_rec) tbrec_list;
	uint64_t last_dirty_ns;
	TAILQ_ENTRY(jbd_trans) trans_node;
	uint64_t reused_super_sequence;
	struct jbd_parent_times parent_times;
	ext4_fsblk_t file_allocation_end;
	ext4_fsblk_t recycled_first;
	ext4_fsblk_t retiring_data_block;
    struct jbd_create_buffers *create_buffers;
    struct jbd_retired *retired;
};

struct jbd_journal {
	/* Device data ordering, independent of log durability and STATE. */
	struct kernel_mutex ordered_io;
    struct kernel_raw_lock data_plan_lock;
    struct jbd_data_plan *pending_data_plan;
	/* Last durable commit, and sticky session error owned by this journal. */
	uint32_t committed_id;
	int error;
	struct jbd_trans *failed_trans;
	struct jbd_trans *running, *committing;
	struct jbd_trans *checkpointing, *checkpoint_last;
	TAILQ_HEAD(jbd_checkpoint_bufs, jbd_buf) checkpoint_bufs;
	struct ext4_block_write *checkpoint_io;
	TAILQ_HEAD(jbd_sealed_queue, jbd_trans) sealed_queue;
	unsigned sealed_count, checkpoint_count, log_reserved;
	/* Nonempty ordered-data trees, including private and failed transactions.
	 * Zero lets a reader rule out an overlay without entering journal STATE. */
	unsigned ordered_trees;
	uint64_t checkpoint_target;
	bool grouped;
	bool activation_pending, group_armed;
	/* Transaction lists own each range until abort or safe reuse. The
	 * block/inode indexes borrow the same nodes across accept and sealing. */
	RB_HEAD(jbd_quarantine_tree, jbd_quarantine) quarantine_index[2];
	uint64_t quarantined_blocks, quarantined_inodes;
	struct jbd_memory *memory;
	uint64_t accepted_sequence, sealed_sequence, durable_sequence, checkpoint_sequence;
	uint64_t running_revision;
	uint64_t seal_target;
	uint64_t sync_join_deadline_ns;
	uint64_t ordered_release_sequence;
	uint64_t ordered_release_target;
	void (*ordered_released)(void *context);
	void *ordered_release_context;
	unsigned sync_drains;
	ext4_fsblk_t *log_map;
	/* Each actual consumer owns one block until its synchronous I/O ends. */
	struct jbd_image *commit_image, *checkpoint_image;

	uint32_t first;
	uint32_t start;
	uint32_t last;
	uint32_t trans_id;
	uint32_t alloc_trans_id;

	uint32_t block_size;
	uint32_t metadata_group_bytes;
	uint32_t tags_per_descriptor, entries_per_revoke;

	TAILQ_HEAD(jbd_cp_queue, jbd_trans) cp_queue;
	RB_HEAD(jbd_block, jbd_block_rec) block_rec_root;

	struct jbd_fs *jbd_fs;
	/* One recently recycled file extent and the accepted file allocation frontier. */
	ext4_fsblk_t reuse_first, file_allocation_end;
	uint32_t reuse_count;
	uint64_t sync_data_join_deadline_ns;
};

static inline int jbd_journal_error(const struct jbd_journal *journal)
{ return __atomic_load_n(&journal->error, __ATOMIC_ACQUIRE); }

int jbd_get_fs(struct ext4_fs *fs,
	       struct jbd_fs *jbd_fs);
int jbd_put_fs(struct jbd_fs *jbd_fs);
int jbd_inode_bmap(struct jbd_fs *jbd_fs,
		   ext4_lblk_t iblock,
		   ext4_fsblk_t *fblock);
int jbd_recover(struct jbd_fs *jbd_fs);
/* Start/stop journal the primary superblock before checkpointing it. A start
 * failure with journal.error != 0 retains the initialized journal/fs owner;
 * the caller must not release jbd_fs or its mount storage on that path. */
int jbd_journal_start(struct jbd_fs *jbd_fs,
		      struct jbd_journal *journal);
int jbd_journal_start_clean(struct jbd_fs *jbd_fs, struct jbd_journal *journal);
int jbd_journal_activate(struct jbd_journal *journal);
int jbd_journal_stop(struct jbd_journal *journal);
int jbd_journal_new_trans(struct jbd_journal *journal, struct jbd_trans **out);
int jbd_trans_set_block_dirty(struct jbd_trans *trans,
			      struct ext4_block *block);
/* The key certifies the edited bytes combined with the accepted baseline. */
int jbd_trans_set_tree_dirty_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length, uint64_t tree_key);
bool jbd_trans_first_tree_copy_checked(struct jbd_trans *,
    const struct ext4_block *, uint64_t tree_key, uint32_t length);
static inline uint32_t jbd_range_map_words(const struct jbd_journal *journal)
{ return (journal->block_size + 2047U) / 2048U; }
static inline size_t jbd_private_record_size(const struct jbd_journal *journal)
{
    size_t words = jbd_range_map_words(journal);
    return sizeof(struct jbd_buf) + 2 * words * sizeof(uint64_t);
}
void jbd_take_create_buffers(struct jbd_trans *, struct jbd_create_buffers *, unsigned limit);
/* Obtain a private replacement before changing a buffer. */
int jbd_trans_get_write_access(struct jbd_trans *trans,
			       struct ext4_block *block);
int jbd_trans_get_write_access_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length);
/* No intervening work in this operation since checking that LBA has no private owner. */
int jbd_trans_prepare_unowned_range(struct jbd_trans *, struct ext4_block *,
    uint32_t offset, uint32_t length);
/* The caller has reserved this inode and ruled out an existing record for
 * the same block in the operation. Preserve the generation in a zero slot. */
int jbd_trans_prepare_inode_replacement(struct jbd_trans *, struct ext4_block *,
    uint32_t offset, uint32_t length);
/* On success the operation still pins the caller's original checked bytes
 * and the rebound block contains only the requested ranges. A checksum
 * stored in another block uses UINT32_MAX for the second range. */
int jbd_trans_prepare_checked_patch(struct jbd_trans *, struct ext4_block *,
    uint32_t offset, uint32_t length, uint32_t checksum_offset);
struct jbd_patch_range { uint16_t offset, length; };
int jbd_trans_prepare_checked_ranges(struct jbd_trans *, struct ext4_block *,
    const struct jbd_patch_range *, unsigned count, uint32_t checksum_offset);
/* The operation owns this view; do not pass it to ext4_block_set. */
bool jbd_trans_checked_bitmap_view(struct jbd_trans *, struct ext4_block *,
    ext4_fsblk_t, uint64_t key, uint32_t offset, uint32_t length);
int jbd_trans_reserve_superblock(struct jbd_trans *, struct ext4_block *);
bool jbd_trans_try_reuse_superblock(struct jbd_trans *);
/* The final create has no subsequent parent read inside this operation. */
bool jbd_trans_stage_parent_times(struct jbd_trans *, const struct ext4_inode_ref *,
    struct ext4_inode *updated);
int jbd_trans_get_new_access(struct jbd_trans *, struct ext4_block *);
int jbd_trans_write_data(struct jbd_trans *trans, ext4_fsblk_t block,
	uint32_t offset, const void *data, uint32_t length, bool initialize,
	const struct file_data_source *source);
/* State protection selects a version and retains its payload/source. The
 * caller copies outside that protection and releases the actual borrow. */
struct jbd_data_borrow {
    const void *data;
    struct ext4_block_payload *payload;
    struct jbd_source *source;
};
bool jbd_journal_borrow_data(struct ext4_fs *, ext4_fsblk_t, struct jbd_data_borrow *);
void jbd_journal_release_borrow(struct jbd_data_borrow *);
void jbd_data_put(struct jbd_data *);
/* Caller stabilizes the mapped inode; this completes data, not a barrier. */
int jbd_journal_complete_data(struct jbd_journal *, ext4_fsblk_t, uint32_t);
struct jbd_data_range { ext4_fsblk_t first; uint32_t count; };
#define JBD_COMPLETE_RANGES_MAX 16U
/* The physical ranges must be sorted and disjoint. */
#define JBD_DATA_PLAN_CAPACITY (EXT4_WRITE_PHASE_SPANS + 1)
struct jbd_data_plan {
    unsigned used;
    struct jbd_data *data[JBD_DATA_PLAN_CAPACITY];
};
int jbd_journal_plan_data(struct jbd_journal *, const struct jbd_data_range *,
    unsigned count, struct jbd_data_plan *);
int jbd_journal_submit_data_plan(struct jbd_journal *, struct jbd_data_plan *);
int jbd_journal_complete_data_batch(struct jbd_journal *, const struct jbd_data_range *, unsigned);
bool jbd_journal_overlaps_data(struct jbd_journal *, const struct ext4_block_write *);
ext4_fsblk_t jbd_journal_next_data(struct ext4_fs *, ext4_fsblk_t);
int jbd_trans_revoke_block(struct jbd_trans *trans,
			   ext4_fsblk_t lba);
int jbd_trans_try_revoke_range(struct jbd_trans *trans,
                             ext4_fsblk_t first, uint32_t count);
void jbd_journal_free_trans(struct jbd_journal *journal,
			    struct jbd_trans *trans,
			    bool abort);
/* The caller owns this journal's STATE through admission or complete abort.
 * Independent callers use the public entrypoints which acquire it once. */
void jbd_journal_free_trans_state_held(struct jbd_journal *journal,
    struct jbd_trans *trans, bool abort);
/* Requires one successful prepare_operation after the final private mutation.
 * Consumes trans on success or a retryable precommit failure (journal.error
 * stays zero). On critical journal I/O failure, failed_trans retains ownership.
 * A failed operation discards its own superblock deltas and reservations. */
int jbd_journal_commit_trans(struct jbd_journal *journal,
			     struct jbd_trans *trans);
int
jbd_journal_purge_cp_trans(struct jbd_journal *journal,
			   bool flush,
			   bool once);

/** Verify that a transaction dependency has reached stable journal storage.
 * IDs use modulo-32-bit ordering within one mounted journal session.
 * This does not write unrelated home buffers. Returns EAGAIN for future IDs.
 */
int jbd_journal_sync(struct jbd_journal *journal, uint32_t trans_id);
/* Operation-owned auxiliary records use the same mount budget as versions. */
void *jbd_journal_alloc(struct jbd_journal *journal, size_t bytes);
void jbd_journal_free(void *pointer);

/* An existing private access owns its loaded home buffer and replacement.
 * On a hit lend those owners directly; errors return no descriptor loan. */
int jbd_trans_borrow_private(struct jbd_trans *trans, struct ext4_block *block,
    ext4_fsblk_t lba, uint32_t offset, uint32_t length,
    enum ext4_block_access access, bool *found);
int jbd_trans_set_block_dirty_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length);

/* Bind final private mutations and reserve ring space. Parallel grouping
 * reserves standalone credits; a serial writer reserves its bound group's
 * delta. Failure or a lost group requires abort before preparing again. */
int jbd_trans_prepare_operation(struct jbd_trans *trans);
/* The grouped caller consumes *held with ext4_fs_state_unlock after
 * acceptance. No state guard crosses an allocation or an ordered flush. */
int jbd_trans_prepare_accept(struct jbd_trans *trans, struct ext4_fs **held);
int jbd_journal_accept(struct jbd_journal *journal, struct jbd_trans *operation,
	uint64_t now_ns);
/* Caller-owned until the outer transaction finishes. No buffer pointer
 * survives the read borrow. Publication revalidates the group and version. */
struct jbd_inode_edit {
    uint64_t sequence, version, schema;
    ext4_fsblk_t lba;
    unsigned offset, size;
    _Alignas(8) unsigned char bytes[256];
};
bool jbd_prepare_inode_edit(struct jbd_trans *,const struct ext4_inode_ref *,struct jbd_inode_edit *);
int jbd_accept_edit_state_held(struct jbd_journal *,struct jbd_trans *,uint64_t,
    const struct jbd_inode_edit *);
int jbd_journal_accept_state_held(struct jbd_journal *journal,
    struct jbd_trans *operation, uint64_t now_ns);
int jbd_journal_group_init(struct jbd_journal *journal, size_t limit);
void jbd_journal_group_fini(struct jbd_journal *journal);
/* Freeze transfers accepted versions and a complete ring interval to the
 * sealed FIFO. The selected commit owner encodes and submits it outside state. */
int jbd_journal_freeze(struct jbd_journal *journal);
int jbd_journal_submit(struct jbd_journal *journal);
enum jbd_journal_stage {
	JBD_JOURNAL_IDLE,
	JBD_JOURNAL_COMMIT,
	JBD_JOURNAL_CHECKPOINT,
};
int jbd_journal_retire_stage(struct jbd_journal *journal,
	enum jbd_journal_stage stage, int error);
/* The two consumers select and retire their own immutable owners under the
 * modification lock. Their device I/O may overlap outside that lock. IDLE
 * selects either stage for a caller that drives both synchronously. */
enum jbd_journal_stage jbd_journal_select_stage(struct jbd_journal *journal,
	enum jbd_journal_stage stage);
bool jbd_journal_checkpoint_ready(const struct jbd_journal *journal);
bool jbd_journal_select(struct jbd_journal *journal);
int jbd_journal_retire(struct jbd_journal *journal, int error);
int jbd_journal_checkpoint(struct jbd_journal *journal);
enum jbd_journal_resource {
    JBD_JOURNAL_MEMORY = 1,
    JBD_JOURNAL_LOG = 2,
    JBD_JOURNAL_REUSE = 4,
};
struct jbd_journal_reclaim {
    uint64_t sequence;
    enum jbd_journal_stage stage;
};
/* Caller holds STATE. Report actual missing resources independently; an
 * allocated transaction already charges its control storage to the budget. */
unsigned jbd_journal_write_resources(struct jbd_journal *journal, const struct jbd_trans *allocated,
    size_t payloads, size_t data_images, const struct file_data_source *const *sources,
    unsigned count, uint64_t *absent);
static inline unsigned jbd_journal_operation_resources(struct jbd_journal *journal,
    const struct jbd_trans *allocated, size_t payloads, size_t data_images,
    const struct file_data_source *const *sources, unsigned count)
{
    return jbd_journal_write_resources(journal, allocated, payloads, data_images, sources, count, NULL);
}
/* Choose a still-owned resource release after its unreached retirement stage.
 * Pure memory pressure may retire ordered data at commit; log and quarantine
 * ownership always require checkpoint. Recheck resources after the wait. */
bool jbd_journal_reclaim_goal(const struct jbd_journal *, unsigned resources,
    struct jbd_journal_reclaim *);
enum jbd_quarantine_kind {
    JBD_QUARANTINE_BLOCK, JBD_QUARANTINE_INODE, JBD_QUARANTINE_FILE_DATA,
};
int jbd_trans_quarantine_range(struct ext4_fs *fs, ext4_fsblk_t first,
                              uint32_t count, enum jbd_quarantine_kind kind);
static inline int jbd_trans_quarantine(struct ext4_fs *fs, ext4_fsblk_t first,
                                      uint32_t count, bool inode)
{
    return jbd_trans_quarantine_range(fs, first, count,
        inode ? JBD_QUARANTINE_INODE : JBD_QUARANTINE_BLOCK);
}
/* The caller pins the bitmap and owns its block-group modification right.
 * Find one clear run while walking the protected quarantine index once. */
int jbd_journal_find_reusable(struct ext4_fs *fs, const void *bitmap,
    ext4_fsblk_t base, uint32_t start, uint32_t end, uint32_t maximum,
    bool inode, uint32_t *found, uint32_t *length);
/* ENOENT advances to the next group. ENOSPC exhausts the mount quota. */
int jbd_reserve_inode_in_group(struct ext4_fs *, const void *bitmap,
    ext4_fsblk_t base, uint32_t end, uint32_t *found);
bool jbd_journal_find_recycled_range(struct ext4_fs *fs, const void *bitmap,
    ext4_fsblk_t base, uint32_t start, uint32_t maximum, uint32_t *found);
int jbd_trans_claim_blocks(struct ext4_block_group_ref *, struct ext4_block *,
    uint32_t start, uint32_t end, uint32_t maximum, bool append, uint32_t *found,
    uint32_t *length, bool *contended);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_JOURNAL_H_ */

/**
 * @}
 */
