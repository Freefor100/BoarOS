/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 *
 * HelenOS:
 * Copyright (c) 2012 Martin Sucha
 * Copyright (c) 2012 Frantisek Princ
 * All rights reserved.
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
 * @file  ext4_balloc.c
 * @brief Physical block allocator.
 */

/* BoarOS modification, 2026-08-27: use metadata checksum seeds. */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_trans.h>
#include <ext4_balloc.h>
#include <ext4_super.h>
#include <ext4_crc32.h>
#include <ext4_block_group.h>
#include <ext4_fs.h>
#include <ext4_journal.h>
#include <ext4_bitmap.h>
#include <ext4_inode.h>
#include <ext4_orphan.h>

/**@brief Compute number of block group from block address.
 * @param s superblock pointer.
 * @param baddr Absolute address of block.
 * @return Block group index
 */
uint32_t ext4_balloc_get_bgid_of_block(struct ext4_sblock *s,
				       uint64_t baddr)
{
	if (ext4_get32(s, first_data_block) && baddr)
		baddr--;

	return (uint32_t)(baddr / ext4_get32(s, blocks_per_group));
}

/**@brief Compute the starting block address of a block group
 * @param s   superblock pointer.
 * @param bgid block group index
 * @return Block address
 */
uint64_t ext4_balloc_get_block_of_bgid(struct ext4_sblock *s,
				       uint32_t bgid)
{
	return ext4_fs_first_bg_block_no(s, bgid);
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_balloc_bitmap_csum(struct ext4_sblock *sb,
					void *bitmap)
{
	uint32_t checksum = 0;
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		uint32_t blocks_per_group = ext4_get32(sb, blocks_per_group);

		/* Start with the filesystem metadata checksum seed. */
		checksum = ext4_sb_get_csum_seed(sb);
		/* Then calculate crc32 checksum against block_group_desc */
		checksum = ext4_crc32c(checksum, bitmap, blocks_per_group / 8);
	}
	return checksum;
}
#else
#define ext4_balloc_bitmap_csum(...) 0
#endif

static void set_block_bitmap_checksum(struct ext4_sblock *sb,
				     struct ext4_bgroup *bg, uint32_t checksum)
{
	int desc_size = ext4_sb_get_desc_size(sb);
	uint16_t lo_checksum = to_le16(checksum & 0xFFFF),
		 hi_checksum = to_le16(checksum >> 16);

	if (!ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		return;

	/* See if we need to assign a 32bit checksum */
	bg->block_bitmap_csum_lo = lo_checksum;
	if (desc_size == EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
		bg->block_bitmap_csum_hi = hi_checksum;

}

void ext4_balloc_set_bitmap_csum(struct ext4_sblock *sb,
				 struct ext4_bgroup *bg,
				 void *bitmap __unused)
{
	set_block_bitmap_checksum(sb,bg,ext4_balloc_bitmap_csum(sb,bitmap));
}

static bool verify_bitmap_bytes(struct ext4_sblock *sb, struct ext4_bgroup *bg,
                                void *bitmap)
{
#if CONFIG_META_CSUM_ENABLE
	int desc_size = ext4_sb_get_desc_size(sb);
	uint32_t checksum = ext4_balloc_bitmap_csum(sb, bitmap);
	uint16_t lo_checksum = to_le16(checksum & 0xFFFF),
		 hi_checksum = to_le16(checksum >> 16);

	if (!ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		return true;

	if (bg->block_bitmap_csum_lo != lo_checksum)
		return false;

	if (desc_size == EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
		if (bg->block_bitmap_csum_hi != hi_checksum)
			return false;

#else
    (void)sb; (void)bg; (void)bitmap;
#endif
	return true;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t block_bitmap_stored_checksum(struct ext4_sblock *sb,const struct ext4_bgroup *bg)
{
    uint32_t checksum=to_le16(bg->block_bitmap_csum_lo);
    if (ext4_sb_get_desc_size(sb)==EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
        checksum|=(uint32_t)to_le16(bg->block_bitmap_csum_hi)<<16;
    return checksum;
}
#endif

static uint64_t block_bitmap_key(const struct ext4_block_group_ref *group __unused)
{
#if CONFIG_META_CSUM_ENABLE
    struct ext4_sblock *sb=ext4_fs_super(group->fs);
    if (!ext4_sb_feature_ro_com(sb,EXT4_FRO_COM_METADATA_CSUM)) return 0;
    return ext4_block_check_key(group->index,
        block_bitmap_stored_checksum(sb,group->block_group),EXT4_TREE_BLOCK_BITMAP);
#else
    return 0;
#endif
}

static bool bitmap_matches(const struct ext4_block_group_ref *group,
                           const struct ext4_block_payload *payload)
{
    uint64_t key=block_bitmap_key(group);
    return key && __atomic_load_n(&payload->tree_verified,__ATOMIC_ACQUIRE)==key;
}

bool ext4_balloc_verify_bitmap_csum(struct ext4_block_group_ref *group,
                                   const struct ext4_block_payload *payload)
{
    return bitmap_matches(group,payload) ||
        verify_bitmap_bytes(ext4_fs_super(group->fs),group->block_group,payload->data);
}

enum { BITMAP_DELTA_LIMIT=32 };
void ext4_balloc_track_range(struct ext4_sblock *sb __unused,
                             struct ext4_bitmap_delta *changes __unused,
                             uint32_t first __unused, uint32_t count __unused)
{
#if CONFIG_META_CSUM_ENABLE
    /* Each bit changes once. Independent runs can touch the same byte. */
    uint32_t bytes=ext4_get32(sb,blocks_per_group)/8U;
    if (changes->bits>=BITMAP_DELTA_LIMIT || count>BITMAP_DELTA_LIMIT-changes->bits ||
        bytes>UINT16_MAX+1U || first>=bytes*8U || count>bytes*8U-first ||
        !ext4_sb_feature_ro_com(sb,EXT4_FRO_COM_METADATA_CSUM)) {
        changes->bits=BITMAP_DELTA_LIMIT+1;
        return;
    }
    changes->bits+=count;
    while (count) {
        uint32_t shift=first%8U,n=8U-shift;
        if (n>count) n=count;
        uint8_t mask=((1U<<n)-1U)<<shift;
        changes->checksum=ext4_crc32c_change_byte(changes->checksum,mask,bytes-first/8U-1U);
        first+=n;
        count-=n;
    }
#endif
}

/* Shared claims can be rebased onto a different bitmap. Require the proof
 * for that exact version, even if the original claim was already checked. */
uint64_t ext4_balloc_allocated_csum(struct ext4_block_group_ref *group, void *bitmap,
                                   const struct ext4_block_payload *baseline __unused,
                                   const struct ext4_bitmap_delta *changes __unused)
{
    struct ext4_sblock *sb=ext4_fs_super(group->fs);
#if CONFIG_META_CSUM_ENABLE
    if (changes->bits && changes->bits<=BITMAP_DELTA_LIMIT &&
        (!baseline || bitmap_matches(group,baseline))) {
        uint32_t checksum=block_bitmap_stored_checksum(sb,group->block_group);
        set_block_bitmap_checksum(sb,group->block_group,checksum^changes->checksum);
    } else
#endif
        ext4_balloc_set_bitmap_csum(sb,group->block_group,bitmap);
    return block_bitmap_key(group);
}

static bool block_bitmap_checked(struct ext4_block_group_ref *group, struct ext4_block *block)
{
#if CONFIG_JOURNALING_ENABLE
    uint64_t key=block_bitmap_key(group);
    if (key) {
        uint64_t observed=__atomic_load_n(&block->payload->tree_verified,__ATOMIC_ACQUIRE);
        if (observed==key) return true;
        if (observed==UINT64_MAX) {
            struct jbd_trans *trans=ext4_current_trans(group->fs);
            if (trans && jbd_trans_first_tree_copy_checked(trans,block,key,
                group->fs->bdev->lg_bsize)) return true;
        }
    }
#endif
    return verify_bitmap_bytes(ext4_fs_super(group->fs),group->block_group,block->data);
}

/* Releasing a small inline extent changes at most five bytes, including
 * when the range straddles a journal unit. Keep the checked bitmap pinned
 * until the private record has taken over that exact version. */
static int release_bitmap_range(struct ext4_block_group_ref *group,
    uint32_t first, uint32_t count)
{
    struct ext4_fs *fs=group->fs;
    struct ext4_sblock *sb=ext4_fs_super(fs);
    struct ext4_bgroup *bg=group->block_group;
    ext4_fsblk_t lba=ext4_bg_get_block_bitmap(bg,sb);
    struct jbd_trans *trans=NULL;
    struct ext4_block block;
    uint32_t size=fs->bdev->lg_bsize;
    bool reuse=false;
#if CONFIG_JOURNALING_ENABLE && CONFIG_META_CSUM_ENABLE
    uint32_t bytes=ext4_get32(sb,blocks_per_group)/8U;
    if (count && count<=32 && first+count<=bytes*8U &&
        fs->jbd_journal && fs->jbd_journal->grouped &&
        (ext4_fs_serial_writer(fs) || (fs->os_locks && fs->os_locks->resource_acquire)) &&
        ext4_sb_feature_ro_com(sb,EXT4_FRO_COM_METADATA_CSUM))
        trans=ext4_current_trans(fs);
    uint32_t offset=(first/8U)&~31U;
    uint32_t end=((first+count+255U)/256U)*32U;
    if (trans) reuse=jbd_trans_checked_bitmap_view(trans,&block,lba,
        block_bitmap_key(group),offset,end-offset);
#endif
    int rc=reuse ? EOK : trans ? ext4_block_get_range(fs->bdev,&block,lba,0,size,EXT4_BLOCK_READ) :
        ext4_trans_block_get(fs->bdev,&block,lba);
    if (rc) return rc;
    if (!reuse && !block_bitmap_checked(group,&block)) {
        rc=EUCLEAN;
        goto out;
    }
#if CONFIG_JOURNALING_ENABLE && CONFIG_META_CSUM_ENABLE
    if (trans) {
        if (!reuse) rc=jbd_trans_prepare_checked_patch(trans,&block,offset,end-offset,UINT32_MAX);
        if (!rc) {
            uint32_t checksum=block_bitmap_stored_checksum(sb,bg);
            for (uint32_t bit=first;bit<first+count;) {
                uint32_t shift=bit%8U,n=first+count-bit;
                if (n>8U-shift) n=8U-shift;
                uint8_t mask=((1U<<n)-1U)<<shift;
                uint32_t byte=bit/8U;
                if ((block.data[byte]&mask)!=mask) {
                    rc=EUCLEAN;
                    goto out;
                }
                block.data[byte]&=~mask;
                checksum=ext4_crc32c_change_byte(checksum,mask,bytes-byte-1);
                bit+=n;
            }
            set_block_bitmap_checksum(sb,bg,checksum);
            rc=ext4_trans_set_tree_dirty_range(&block,offset,end-offset,block_bitmap_key(group));
            goto out;
        }
        /* Earlier edits in this transaction may already own this bitmap. */
        if (rc==ENOTSUP) rc=jbd_trans_get_write_access_range(trans,&block,0,size);
        if (rc) goto out;
    }
#endif
    ext4_bmap_bits_free(block.data,first,count);
    ext4_balloc_set_bitmap_csum(sb,bg,block.data);
    rc=ext4_trans_set_tree_dirty(&block,block_bitmap_key(group));
out:;
    int release=reuse ? EOK : ext4_block_set(fs->bdev,&block);
    return rc ? rc : release;
}

static int ext4_balloc_prepare_free_groups(struct ext4_inode_ref *inode,
    uint32_t first, uint32_t last)
{
    struct ext4_fs *fs = inode->fs;
    struct ext4_operation *operation = ext4_current_operation(fs);
    if (!operation || !operation->orphan_metadata) return EOK;
    bool present;
    int result = ext4_orphan_contains(fs, inode->index, &present);
    if (result || !present) return result;
    uint32_t inode_group = (inode->index - 1) /
        ext4_get32(ext4_fs_super(fs), inodes_per_group);
    /* orphan 移除还要校验 inode 位图；此处已经知道实际释放的物理范围，
     * 将两者按组号合并取得，避免先拿任何一个高组后才请求已知的低组。
     * 后续范围若发现新的低组，仍由操作的完整撤销、排序重放处理。 */
    if (inode_group < first) {
        result = ext4_operation_require_resource(fs, EXT4_RESOURCE_BLOCK_GROUP, inode_group);
        if (result) return result;
    }
    for (uint32_t group = first; group <= last; group++) {
        result = ext4_operation_require_resource(fs, EXT4_RESOURCE_BLOCK_GROUP, group);
        if (result) return result;
    }
    return inode_group > last ?
        ext4_operation_require_resource(fs, EXT4_RESOURCE_BLOCK_GROUP, inode_group) : EOK;
}

int ext4_balloc_free_block(struct ext4_inode_ref *inode_ref, ext4_fsblk_t baddr)
{
	struct ext4_fs *fs = inode_ref->fs;
	struct ext4_sblock *sb = ext4_fs_super(fs);

	uint32_t bg_id = ext4_balloc_get_bgid_of_block(sb, baddr);
	uint32_t index_in_group = ext4_fs_addr_to_idx_bg(sb, baddr);
	int rc = ext4_balloc_prepare_free_groups(inode_ref, bg_id, bg_id);
	if (rc != EOK)
		return rc;

	/* Load block group reference */
	struct ext4_block_group_ref bg_ref;
	rc = ext4_fs_get_block_group_ref_accounting(fs, bg_id, &bg_ref);
	if (rc != EOK)
		return rc;
	rc = jbd_trans_quarantine(fs, baddr, 1, false);
	if (rc != EOK) { ext4_fs_put_block_group_ref(&bg_ref); return rc; }

	struct ext4_bgroup *bg = bg_ref.block_group;

	rc = release_bitmap_range(&bg_ref, index_in_group, 1);
	if (rc != EOK) {
		/* Error in saving bitmap */
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}

	uint32_t block_size = ext4_sb_get_block_size(sb);

	/* Update superblock free blocks count */
    ext4_fs_account_blocks(fs, 1);

	/* Update inode blocks count */
	uint64_t ino_blocks = ext4_inode_get_blocks_count(sb, inode_ref->inode);
	ino_blocks -= block_size / EXT4_INODE_BLOCK_SIZE;
	ext4_inode_set_blocks_count(sb, inode_ref->inode, ino_blocks);
	inode_ref->dirty = true;

	/* Update block group free blocks count */
	uint32_t free_blocks = ext4_bg_get_free_blocks_count(bg, sb);
	free_blocks++;
	ext4_bg_set_free_blocks_count(bg, sb, free_blocks);

	bg_ref.dirty = true;

	rc = ext4_trans_try_revoke_block(fs->bdev, baddr);
	if (rc != EOK) {
		bg_ref.dirty = false;
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}
	/* A journaled free stays private until acceptance and quarantined until
     * checkpoint. Abort must leave the accepted cache version untouched. */
    if (!fs->jbd_journal) ext4_bcache_invalidate_lba(fs->bdev->bc, baddr, 1);
	/* Release block group reference */
	rc = ext4_fs_put_block_group_ref(&bg_ref);

	return rc;
}

/* A regular file retiring with its last name has no orphan chain to
 * update. Its checked root already identifies the whole allocation and
 * the group writer is retained across the data and inode bitmap edits. */
int ext4_balloc_retire_extent(struct ext4_inode_ref *inode, struct ext4_block_group_ref *group,
                              ext4_fsblk_t first, uint32_t count)
{
    struct ext4_fs *fs=inode->fs;
    struct ext4_sblock *sb=ext4_fs_super(fs);
    int rc=jbd_trans_quarantine_range(fs,first,count,JBD_QUARANTINE_FILE_DATA);
    if (rc) return rc;
    if (!group->fs) {
        rc=ext4_fs_get_block_group_ref_claim(fs,group->index,group);
        if (rc) { group->fs=NULL; return rc; }
    }
    uint32_t bit=first-ext4_fs_first_bg_block_no(sb,group->index);
    rc=release_bitmap_range(group,bit,count);
    if (rc) return rc;
    struct ext4_bgroup *bg=group->block_group;
    ext4_bg_set_free_blocks_count(bg,sb,ext4_bg_get_free_blocks_count(bg,sb)+count);
    group->dirty=true;
    ext4_fs_account_blocks(fs,count);
    ext4_inode_set_blocks_count(sb,inode->inode,0);
    /* The group writer and the private quarantine cover this data block
     * until acceptance. Check the old log record alongside the reservation
     * instead of waiting for the state lock twice while holding the group. */
    struct jbd_trans *trans=ext4_current_trans(fs);
    if (count==1 && first && trans && trans->operation.retiring_inode &&
        !trans->retiring_data_block) {
        trans->retiring_data_block=first;
        return EOK;
    }
    return ext4_trans_try_revoke_range(fs->bdev,first,count);
}

int ext4_balloc_free_blocks(struct ext4_inode_ref *inode_ref,
			    ext4_fsblk_t first, uint32_t count, bool file_data)
{
	int rc = EOK;
	uint32_t blk_cnt = count;
	ext4_fsblk_t start_block = first;
	struct ext4_fs *fs = inode_ref->fs;
	struct ext4_sblock *sb = ext4_fs_super(fs);

	uint32_t bg_first = ext4_balloc_get_bgid_of_block(sb, first);
	uint32_t bg_last = ext4_balloc_get_bgid_of_block(sb, first + count - 1);
	rc = ext4_balloc_prepare_free_groups(inode_ref, bg_first, bg_last);
	if (rc != EOK) return rc;
	int quarantine = jbd_trans_quarantine_range(fs, first, count,
	    file_data ? JBD_QUARANTINE_FILE_DATA : JBD_QUARANTINE_BLOCK);
    if (quarantine != EOK) return quarantine;

	if (!ext4_sb_feature_incom(sb, EXT4_FINCOM_FLEX_BG)) {
		/*It is not possible without flex_bg that blocks are continuous
		 * and and last block belongs to other bg.*/
		if (bg_last != bg_first) {
			ext4_dbg(DEBUG_BALLOC, DBG_WARN "FLEX_BG: disabled & "
				"bg_last: %"PRIu32" bg_first: %"PRIu32"\n",
				bg_last, bg_first);
		}
	}

	/* Load block group reference */
	struct ext4_block_group_ref bg_ref;
	while (bg_first <= bg_last) {
		struct ext4_operation *op = ext4_current_operation(fs);
		struct ext4_block_group_ref *next = op ? op->retiring_group : NULL;
		/* The inline extent and inode share the already qualified group. */
		if (next && next->fs == fs && next->index == bg_first) {
			bg_ref = *next;
			next->fs = NULL;
		} else rc = next && next->index == bg_first ?
			ext4_fs_get_block_group_ref_claim(fs, bg_first, &bg_ref) :
			ext4_fs_get_block_group_ref_accounting(fs, bg_first, &bg_ref);
		if (rc != EOK)
			return rc;

		struct ext4_bgroup *bg = bg_ref.block_group;

		uint32_t idx_in_bg_first;
		idx_in_bg_first = ext4_fs_addr_to_idx_bg(sb, first);

		uint32_t free_cnt;
		free_cnt = ext4_get32(sb, blocks_per_group) - idx_in_bg_first;

		/*If last block, free only count blocks*/
		free_cnt = count > free_cnt ? free_cnt : count;

		rc = release_bitmap_range(&bg_ref, idx_in_bg_first, free_cnt);
		if (rc != EOK) {
			ext4_fs_put_block_group_ref(&bg_ref);
			return rc;
		}
		count -= free_cnt;
		first += free_cnt;

		uint32_t block_size = ext4_sb_get_block_size(sb);

		/* Update superblock free blocks count */
        ext4_fs_account_blocks(fs, free_cnt);

		/* Update inode blocks count */
		uint64_t ino_blocks;
		ino_blocks = ext4_inode_get_blocks_count(sb, inode_ref->inode);
		ino_blocks -= free_cnt * (block_size / EXT4_INODE_BLOCK_SIZE);
		ext4_inode_set_blocks_count(sb, inode_ref->inode, ino_blocks);
		inode_ref->dirty = true;

		/* Update block group free blocks count */
		uint32_t free_blocks;
		free_blocks = ext4_bg_get_free_blocks_count(bg, sb);
		free_blocks += free_cnt;
		ext4_bg_set_free_blocks_count(bg, sb, free_blocks);
		bg_ref.dirty = true;

		/* A final unlink updates both bitmaps under one group writer.
		 * Transfer the private descriptor loan for a single checksum. */
		if (next && next->index == bg_first && !next->fs && !count)
			*next = bg_ref;
		else {
			rc = ext4_fs_put_block_group_ref(&bg_ref);
			if (rc != EOK)
				break;
		}

		bg_first++;
	}

	if (rc != EOK) return rc;
	rc = ext4_trans_try_revoke_range(fs->bdev, start_block, blk_cnt);
	if (rc != EOK) return rc;

	if (!fs->jbd_journal) ext4_bcache_invalidate_lba(fs->bdev->bc, start_block, blk_cnt);
	/*All blocks should be released*/
	ext4_assert(count == 0);

	return rc;
}

int ext4_balloc_finish_allocation(struct ext4_block_allocation *allocation, int error)
{
    if (!allocation || !allocation->allocated) return error;
    struct ext4_block_group_ref *group=&allocation->group;
    struct ext4_fs *fs=group->fs;
    struct ext4_sblock *sb=ext4_fs_super(fs);
    if (!error) {
        uint64_t key=ext4_balloc_allocated_csum(group,allocation->bitmap.data,NULL,
            &allocation->changes);
        error=ext4_trans_set_tree_dirty(&allocation->bitmap,key);
        if (!error) {
            ext4_bg_set_free_blocks_count(group->block_group,sb,
                ext4_bg_get_free_blocks_count(group->block_group,sb)-allocation->allocated);
            group->dirty=true;
        }
    }
    allocation->allocated=0;
    int bitmap_release=ext4_block_set(fs->bdev,&allocation->bitmap);
    int group_release=ext4_fs_put_block_group_ref(group);
    if (error) return error;
    return bitmap_release?bitmap_release:group_release;
}

int ext4_balloc_alloc_blocks(struct ext4_inode_ref *inode_ref,
    ext4_fsblk_t goal, uint32_t max_blocks, ext4_fsblk_t *fblock, uint32_t *count)
{
    if (!max_blocks || !fblock || !count) return EINVAL;
    *fblock = 0; *count = 0;
    struct ext4_fs *fs = inode_ref->fs;
    struct ext4_sblock *sb = ext4_fs_super(fs);
    struct ext4_operation *operation=ext4_current_operation(fs);
    struct ext4_block_allocation *batch=operation && operation->small_writeback ?
        ext4_small_writeback_allocation(operation->small_writeback):NULL;
    if (goal < ext4_get32(sb, first_data_block) || goal >= ext4_sb_get_blocks_cnt(sb))
        goal = ext4_fs_inode_to_goal_block(inode_ref);
    uint32_t first_group = ext4_balloc_get_bgid_of_block(sb, goal);
    uint32_t groups = ext4_block_group_cnt(sb);
    for (uint32_t step = 0; step < groups; step++) {
        uint32_t group = (first_group + step) % groups;
        bool held=batch && batch->allocated && batch->group.index==group;
        struct ext4_block_group_ref local_bg;
        struct ext4_block local_bitmap;
        struct ext4_block_group_ref *bg=held?&batch->group:&local_bg;
        struct ext4_block *bitmap=held?&batch->bitmap:&local_bitmap;
        bool shared=false,contended=false;
        int r=EOK;
        if (!held) {
            if (batch) r=ext4_balloc_finish_allocation(batch,EOK);
            if (r) return r;
            r=fs->jbd_journal && fs->jbd_journal->grouped ?
                ext4_operation_require_shared_block_group(fs,group,&shared):EOK;
            if (r) return r;
            r=shared?ext4_fs_get_block_group_ref_claim(fs,group,bg):
                ext4_fs_get_block_group_ref_alloc(fs,group,bg,false);
            if (r) return r;
            if (shared && ext4_bg_has_flag(bg->block_group,EXT4_BLOCK_GROUP_BLOCK_UNINIT)) {
                r=ext4_fs_put_block_group_ref(bg);
                if (r) return r;
                /* Initialization changes the entire bitmap and descriptor. The
                 * operation replays with the normal exclusive group owner. */
                return ext4_operation_require_resource(fs,EXT4_RESOURCE_BLOCK_GROUP,group);
            }
            if (!ext4_bg_get_free_blocks_count(bg->block_group,sb)) {
                r=ext4_fs_put_block_group_ref(bg);
                if (r) return r;
                continue;
            }
            r=ext4_trans_block_get(fs->bdev,bitmap,ext4_bg_get_block_bitmap(bg->block_group,sb));
            if (r) { ext4_fs_put_block_group_ref(bg); return r; }
            if (!shared && !block_bitmap_checked(bg,bitmap)) {
                ext4_block_set(fs->bdev,bitmap);
                ext4_fs_put_block_group_ref(bg);
                return EUCLEAN;
            }
        } else if (ext4_bg_get_free_blocks_count(bg->block_group,sb)==batch->allocated) {
            r=ext4_balloc_finish_allocation(batch,EOK);
            if (r) return r;
            continue;
        }
        uint32_t end = ext4_blocks_in_group_cnt(sb, group);
        uint32_t start = step ? 0 : ext4_fs_addr_to_idx_bg(sb, goal);
        uint32_t found = end, length=0;
        bool append=!step && operation && operation->append_allocation;
        if (shared)
            r=jbd_trans_claim_blocks(bg,bitmap,start,end,max_blocks,append,&found,&length,&contended);
        else if (append && jbd_journal_find_recycled_range(fs,bitmap->data,
            ext4_fs_bg_idx_to_addr(sb,0,group),start,max_blocks,&found))
            length=max_blocks;
        else {
            for (unsigned pass=0;pass<(start?2U:1U);pass++) {
                uint32_t limit=pass?start:end;
                int scan=jbd_journal_find_reusable(fs,bitmap->data,
                    ext4_fs_bg_idx_to_addr(sb,0,group),pass?0:start,limit,
                    max_blocks,false,&found,&length);
                if (scan==EOK) break;
                if (scan!=ENOSPC) __builtin_trap();
            }
        }
        if (!r && length && !shared) {
            length = ext4_fs_reserve_block_range(fs, length);
            if (!length) {
                if (!held) {
                    ext4_block_set(fs->bdev,bitmap);
                    ext4_fs_put_block_group_ref(bg);
                }
                return ENOSPC;
            }
            for (uint32_t i = 0; i < length; i++) ext4_bmap_bit_set(bitmap->data, found + i);
        }
        /* Lazy initialization already changed the descriptor. Publish that
         * private record now so subsequent inode lookups see a valid one. */
        bool keep=batch && !shared && !r && length && !bg->dirty;
        if (keep) {
            if (!held) {
                batch->group=*bg;
                batch->bitmap=*bitmap;
                batch->changes=(struct ext4_bitmap_delta){0};
            }
            ext4_balloc_track_range(sb,&batch->changes,found,length);
            batch->allocated+=length;
        } else if (held) {
            r=ext4_balloc_finish_allocation(batch,r);
            if (r) return r;
            continue;
        } else {
            /* The new descriptor checksum certifies this private bitmap.
             * Publication transfers the proof with its actual payload. */
            if (!r && length) {
                uint64_t key=0;
                if (!shared) {
                    struct ext4_bitmap_delta changes={0};
                    ext4_balloc_track_range(sb,&changes,found,length);
                    key=ext4_balloc_allocated_csum(bg,bitmap->data,NULL,&changes);
                }
                r=ext4_trans_set_tree_dirty(bitmap,key);
            }
            int cleanup=ext4_block_set(fs->bdev,bitmap);
            if (!r) r=cleanup;
            if (r) { ext4_fs_put_block_group_ref(bg); return r; }
        }
        if (length) {
            ext4_fs_account_blocks(fs, -(int64_t)length);
            ext4_inode_set_blocks_count(sb, inode_ref->inode,
                ext4_inode_get_blocks_count(sb, inode_ref->inode) +
                (uint64_t)length * (ext4_sb_get_block_size(sb) / EXT4_INODE_BLOCK_SIZE));
            inode_ref->dirty = true;
            if (!keep) {
                if (!shared) ext4_bg_set_free_blocks_count(bg->block_group,sb,
                    ext4_bg_get_free_blocks_count(bg->block_group,sb)-length);
                bg->dirty=true;
            }
        }
        if (!keep) {
            r=ext4_fs_put_block_group_ref(bg);
            if (r) return r;
        }
        if (length) {
            *fblock = ext4_fs_bg_idx_to_addr(sb, found, group);
            *count = length;
            return EOK;
        }
        if (contended) {
            /* In-flight claims aren't a real ENOSPC. Drop this attempt and
             * recheck while exclusive, after those claim owners finish. */
            return ext4_operation_require_resource(fs,EXT4_RESOURCE_BLOCK_GROUP,group);
        }
    }
    return ENOSPC;
}

int ext4_balloc_alloc_block(struct ext4_inode_ref *inode_ref,
    ext4_fsblk_t goal, ext4_fsblk_t *fblock)
{
    uint32_t count;
    return ext4_balloc_alloc_blocks(inode_ref, goal, 1, fblock, &count);
}

int ext4_balloc_try_alloc_block(struct ext4_inode_ref *inode_ref,
				ext4_fsblk_t baddr, bool *free)
{
	int rc;

	struct ext4_fs *fs = inode_ref->fs;
	struct ext4_sblock *sb = ext4_fs_super(fs);

	/* Compute indexes */
	uint32_t block_group = ext4_balloc_get_bgid_of_block(sb, baddr);
	uint32_t index_in_group = ext4_fs_addr_to_idx_bg(sb, baddr);

	/* Load block group reference */
	struct ext4_block_group_ref bg_ref;
	rc = ext4_fs_get_block_group_ref_alloc(fs, block_group, &bg_ref, false);
	if (rc != EOK)
		return rc;

	/* Load block with bitmap */
	ext4_fsblk_t bmp_blk_addr;
	bmp_blk_addr = ext4_bg_get_block_bitmap(bg_ref.block_group, sb);

	struct ext4_block b;
	rc = ext4_trans_block_get(fs->bdev, &b, bmp_blk_addr);
	if (rc != EOK) {
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}

	if (!block_bitmap_checked(&bg_ref, &b)) {
		ext4_dbg(DEBUG_BALLOC,
			DBG_WARN "Bitmap checksum failed."
			"Group: %" PRIu32"\n",
			bg_ref.index);
		ext4_block_set(bg_ref.fs->bdev, &b);
		ext4_fs_put_block_group_ref(&bg_ref);
		return EUCLEAN;
	}

	/* Check if block is free */
    uint32_t found,length;
    rc=jbd_journal_find_reusable(fs,b.data,baddr-index_in_group,
        index_in_group,index_in_group+1,1,false,&found,&length);
    if (rc!=EOK && rc!=ENOSPC) __builtin_trap();
    *free=rc==EOK;

	/* Allocate block if possible */
	if (*free) {
        rc = ext4_fs_reserve_blocks(fs, 1);
        if (rc) {
            ext4_block_set(fs->bdev, &b);
            ext4_fs_put_block_group_ref(&bg_ref);
            return rc;
        }
		ext4_bmap_bit_set(b.data, index_in_group);
		ext4_balloc_set_bitmap_csum(sb, bg_ref.block_group, b.data);
		ext4_trans_set_block_dirty(b.buf);
	}

	/* Release block with bitmap */
	rc = ext4_block_set(fs->bdev, &b);
	if (rc != EOK) {
		/* Error in saving bitmap */
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}

	/* If block is not free, return */
	if (!(*free))
		goto terminate;

	uint32_t block_size = ext4_sb_get_block_size(sb);

	/* Update superblock free blocks count */
    ext4_fs_account_blocks(fs, -1);

	/* Update inode blocks count */
	uint64_t ino_blocks = ext4_inode_get_blocks_count(sb, inode_ref->inode);
	ino_blocks += block_size / EXT4_INODE_BLOCK_SIZE;
	ext4_inode_set_blocks_count(sb, inode_ref->inode, ino_blocks);
	inode_ref->dirty = true;

	/* Update block group free blocks count */
	uint32_t fb_cnt = ext4_bg_get_free_blocks_count(bg_ref.block_group, sb);
	fb_cnt--;
	ext4_bg_set_free_blocks_count(bg_ref.block_group, sb, fb_cnt);

	bg_ref.dirty = true;

terminate:
	return ext4_fs_put_block_group_ref(&bg_ref);
}

/**
 * @}
 */
