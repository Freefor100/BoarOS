/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 *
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
 * @file  ext4_ialloc.c
 * @brief Inode allocation procedures.
 */

/* BoarOS modification, 2026-08-27: use metadata checksum seeds. */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_trans.h>
#include <ext4_ialloc.h>
#include <ext4_super.h>
#include <ext4_crc32.h>
#include <ext4_fs.h>
#include <ext4_journal.h>
#include <ext4_blockdev.h>
#include <ext4_block_group.h>
#include <ext4_bitmap.h>

/**@brief  Convert i-node number to relative index in block group.
 * @param sb    Superblock
 * @param inode I-node number to be converted
 * @return Index of the i-node in the block group
 */
static uint32_t ext4_ialloc_inode_to_bgidx(struct ext4_sblock *sb,
					   uint32_t inode)
{
	uint32_t inodes_per_group = ext4_get32(sb, inodes_per_group);
	return (inode - 1) % inodes_per_group;
}

/**@brief Convert relative index of i-node to absolute i-node number.
 * @param sb    Superblock
 * @param index Index to be converted
 * @return Absolute number of the i-node
 *
 */
static uint32_t ext4_ialloc_bgidx_to_inode(struct ext4_sblock *sb,
					   uint32_t index, uint32_t bgid)
{
	uint32_t inodes_per_group = ext4_get32(sb, inodes_per_group);
	return bgid * inodes_per_group + (index + 1);
}

/**@brief Compute block group number from the i-node number.
 * @param sb    Superblock
 * @param inode I-node number to be found the block group for
 * @return Block group number computed from i-node number
 */
static uint32_t ext4_ialloc_get_bgid_of_inode(struct ext4_sblock *sb,
					      uint32_t inode)
{
	uint32_t inodes_per_group = ext4_get32(sb, inodes_per_group);
	return (inode - 1) / inodes_per_group;
}

static uint32_t inode_bitmap_bytes(struct ext4_sblock *sb)
{ return (ext4_get32(sb, inodes_per_group) + 7U) / 8U; }

/* Allocation and release both hold the group exclusively through acceptance.
 * A private bitmap from an earlier edit still needs its normal write loan. */
static struct jbd_trans *inode_bitmap_transaction(struct ext4_fs *fs __unused,
    uint32_t bytes __unused)
{
#if CONFIG_JOURNALING_ENABLE && CONFIG_META_CSUM_ENABLE
    if (bytes>32 && fs->jbd_journal && fs->jbd_journal->grouped &&
        (ext4_fs_serial_writer(fs) || (fs->os_locks && fs->os_locks->resource_acquire)) &&
        ext4_sb_feature_ro_com(ext4_fs_super(fs), EXT4_FRO_COM_METADATA_CSUM))
        return ext4_current_trans(fs);
#endif
    return NULL;
}

static int inode_bitmap_prepare(struct jbd_trans *trans __unused, struct ext4_block *b __unused,
    uint32_t bit __unused, uint32_t bytes __unused, bool *single_bit)
{
    *single_bit=false;
#if CONFIG_JOURNALING_ENABLE
    if (trans) {
        int rc=jbd_trans_prepare_checked_patch(trans,b,(bit/8)&~31U,32,UINT32_MAX);
        if (rc==ENOTSUP) return jbd_trans_get_write_access_range(trans,b,0,bytes);
        *single_bit=!rc;
        return rc;
    }
#endif
    return EOK;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_ialloc_bitmap_csum(struct ext4_sblock *sb,	void *bitmap)
{
	uint32_t csum = 0;
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		/* Start with the filesystem metadata checksum seed. */
		csum = ext4_sb_get_csum_seed(sb);
		/* Then calculate crc32 checksum against inode bitmap */
		csum = ext4_crc32c(csum, bitmap, inode_bitmap_bytes(sb));
	}
	return csum;
}
#else
#define ext4_ialloc_bitmap_csum(...) 0
#endif

static void set_inode_bitmap_checksum(struct ext4_sblock *sb,
    struct ext4_bgroup *bg, uint32_t csum)
{
	int desc_size = ext4_sb_get_desc_size(sb);
	uint16_t lo_csum = to_le16(csum & 0xFFFF),
		 hi_csum = to_le16(csum >> 16);

	if (!ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		return;

	/* See if we need to assign a 32bit checksum */
	bg->inode_bitmap_csum_lo = lo_csum;
	if (desc_size == EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
		bg->inode_bitmap_csum_hi = hi_csum;

}

void ext4_ialloc_set_bitmap_csum(struct ext4_sblock *sb, struct ext4_bgroup *bg,
				 void *bitmap __unused)
{
    set_inode_bitmap_checksum(sb, bg, ext4_ialloc_bitmap_csum(sb, bitmap));
}

bool
ext4_ialloc_verify_bitmap_csum(struct ext4_sblock *sb __unused,
			       struct ext4_bgroup *bg __unused,
			       void *bitmap __unused)
{
#if CONFIG_META_CSUM_ENABLE
	int desc_size = ext4_sb_get_desc_size(sb);
	uint32_t csum = ext4_ialloc_bitmap_csum(sb, bitmap);
	uint16_t lo_csum = to_le16(csum & 0xFFFF),
		 hi_csum = to_le16(csum >> 16);

	if (!ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		return true;

	if (bg->inode_bitmap_csum_lo != lo_csum)
		return false;

	if (desc_size == EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
		if (bg->inode_bitmap_csum_hi != hi_csum)
			return false;

#endif
	return true;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t inode_bitmap_stored_checksum(struct ext4_sblock *sb,
    const struct ext4_bgroup *bg)
{
    uint32_t checksum = to_le16(bg->inode_bitmap_csum_lo);
    if (ext4_sb_get_desc_size(sb) == EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE)
        checksum |= (uint32_t)to_le16(bg->inode_bitmap_csum_hi) << 16;
    return checksum;
}
#endif

static uint64_t inode_bitmap_key(struct ext4_block_group_ref *group __unused)
{
#if CONFIG_META_CSUM_ENABLE
    struct ext4_sblock *sb = ext4_fs_super(group->fs);
    if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
        return ext4_block_check_key(group->index,
            inode_bitmap_stored_checksum(sb, group->block_group), EXT4_TREE_INODE_BITMAP);
#endif
    return 0;
}

static bool inode_bitmap_checked(struct ext4_block_group_ref *group, struct ext4_block *block)
{
    uint64_t key = inode_bitmap_key(group);
    uint64_t observed = __atomic_load_n(&block->payload->tree_verified, __ATOMIC_ACQUIRE);
    if (key && observed == key) return true;
#if CONFIG_JOURNALING_ENABLE
    if (key && observed == UINT64_MAX) {
        struct jbd_trans *trans = ext4_current_trans(group->fs);
        if (trans && jbd_trans_first_tree_copy_checked(trans, block, key,
            inode_bitmap_bytes(ext4_fs_super(group->fs)))) return true;
    }
#endif
    if (!ext4_ialloc_verify_bitmap_csum(ext4_fs_super(group->fs), group->block_group, block->data))
        return false;
    if (key && observed != UINT64_MAX)
        (void)__atomic_compare_exchange_n(&block->payload->tree_verified, &observed,
            key, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return true;
}

static int inode_bitmap_dirty(struct ext4_block_group_ref *group, struct ext4_block *block,
    uint32_t bit, bool single_bit __unused, uint32_t length __unused)
{
    struct ext4_sblock *sb = ext4_fs_super(group->fs);
    uint32_t offset = (bit / 8) & ~31U;
#if CONFIG_META_CSUM_ENABLE
    if (single_bit) {
        uint32_t old = inode_bitmap_stored_checksum(sb, group->block_group);
        uint32_t checksum = ext4_crc32c_change_byte(old, 1U << (bit % 8),
            length - bit / 8 - 1);
        set_inode_bitmap_checksum(sb, group->block_group, checksum);
    } else
#endif
        ext4_ialloc_set_bitmap_csum(sb, group->block_group, block->data);
    return ext4_trans_set_tree_dirty_range(block, offset, 32, inode_bitmap_key(group));
}

/* Called with filesystem mutation excluded. An uninitialized inode group
 * cannot be used as a source of exportable objects. */
int ext4_ialloc_inode_present(struct ext4_fs *fs, uint32_t index)
{
    struct ext4_sblock *sb = ext4_fs_super(fs);
    struct ext4_block_group_ref group;
    int result = ext4_fs_get_block_group_ref(fs, ext4_ialloc_get_bgid_of_inode(sb, index), &group);
    if (result) return result;
    ext4_fsblk_t bitmap = ext4_bg_get_inode_bitmap(group.block_group, sb);
    if (ext4_bg_has_flag(group.block_group, EXT4_BLOCK_GROUP_INODE_UNINIT))
        result = ENOENT;
    else if (!bitmap || bitmap >= fs->bdev->lg_bcnt)
        result = EUCLEAN;
    else {
        struct ext4_block block;
        unsigned size = ext4_sb_get_block_size(sb);
        result = ext4_block_get_range(fs->bdev, &block, bitmap, 0, size, EXT4_BLOCK_READ);
        if (!result) {
            if (!inode_bitmap_checked(&group, &block))
                result = EUCLEAN;
            else if (!ext4_bmap_is_bit_set(block.data, ext4_ialloc_inode_to_bgidx(sb, index)))
                result = ENOENT;
            int released = ext4_block_set(fs->bdev, &block);
            if (!result) result = released;
        }
    }
    int released = ext4_fs_put_block_group_ref(&group);
    return result ? result : released;
}

static int release_inode_unit(struct ext4_fs *fs, const uint32_t *inodes, unsigned count, bool is_dir)
{
	struct ext4_sblock *sb = ext4_fs_super(fs);
	uint32_t index = inodes[0];

	/* Compute index of block group and load it */
	uint32_t block_group = ext4_ialloc_get_bgid_of_inode(sb, index);
	int rc;

	struct ext4_block_group_ref bg_ref;
	struct ext4_operation *op = ext4_current_operation(fs);
	struct ext4_block_group_ref *held = op ? op->retiring_group : NULL;
	if (held && held->fs == fs && held->index == block_group) {
		bg_ref = *held;
		held->fs = NULL;
	} else {
		rc = ext4_fs_get_block_group_ref_accounting(fs, block_group, &bg_ref);
		if (rc != EOK)
			return rc;
	}

	struct ext4_bgroup *bg = bg_ref.block_group;

	/* Load i-node bitmap */
	ext4_fsblk_t bitmap_block_addr =
	    ext4_bg_get_inode_bitmap(bg, sb);

	if (!bitmap_block_addr || bitmap_block_addr >= fs->bdev->lg_bcnt ||
	    ext4_bg_has_flag(bg, EXT4_BLOCK_GROUP_INODE_UNINIT)) {
		ext4_fs_put_block_group_ref(&bg_ref);
		return EUCLEAN;
	}
	struct ext4_block b;
	uint32_t bytes = inode_bitmap_bytes(sb);
	struct jbd_trans *trans = inode_bitmap_transaction(fs, bytes);
	uint32_t index_in_group = ext4_ialloc_inode_to_bgidx(sb, index);
	bool reuse = false;
#if CONFIG_JOURNALING_ENABLE && CONFIG_META_CSUM_ENABLE
	if (trans) reuse = jbd_trans_checked_bitmap_view(trans, &b, bitmap_block_addr,
		inode_bitmap_key(&bg_ref), (index_in_group / 8U) & ~31U, 32);
#endif
	rc = reuse ? EOK : trans ? ext4_block_get_range(fs->bdev, &b, bitmap_block_addr, 0, bytes, EXT4_BLOCK_READ) :
	    ext4_trans_block_get_range(fs->bdev, &b, bitmap_block_addr, 0, bytes);
	if (rc != EOK) {
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}

	if ((!reuse && !inode_bitmap_checked(&bg_ref, &b)) ||
	    !ext4_bmap_is_bit_set(b.data, index_in_group)) {
		ext4_dbg(DEBUG_IALLOC,
			DBG_WARN "Invalid inode bitmap or unallocated inode."
			"Group: %" PRIu32"\n",
			bg_ref.index);
		if (!reuse) ext4_block_set(bg_ref.fs->bdev, &b);
		ext4_fs_put_block_group_ref(&bg_ref);
		return EUCLEAN;
	}

    /* A set belongs to one 32-byte journal unit. Reserve all quarantines
     * and check all old bits before modifying the private bitmap. */
    for (unsigned i = 1; i < count; i++) {
        if (inodes[i] <= inodes[i-1] ||
            !ext4_bmap_is_bit_set(b.data,index_in_group + (inodes[i]-index))) {
            rc = EUCLEAN;
            break;
        }
    }
    for (unsigned i = 0; !rc && i < count;) {
        unsigned start = i++;
        while (i<count && inodes[i]==inodes[i-1]+1U) ++i;
        rc = jbd_trans_quarantine(fs,inodes[start],i-start,true);
    }
    bool single_bit = reuse;
    if (rc == EOK && !reuse) rc = inode_bitmap_prepare(trans, &b, index_in_group, bytes, &single_bit);
    if (rc != EOK) {
        if (!reuse) ext4_block_set(fs->bdev, &b);
        ext4_fs_put_block_group_ref(&bg_ref);
        return rc;
    }
    if (count==1) {
        ext4_bmap_bit_clr(b.data,index_in_group);
        rc = inode_bitmap_dirty(&bg_ref,&b,index_in_group,single_bit,bytes);
    } else {
#if CONFIG_META_CSUM_ENABLE
        uint32_t crc = single_bit ? inode_bitmap_stored_checksum(sb,bg) : 0;
#endif
        for (unsigned i=0;i<count;) {
            uint32_t bit = index_in_group+(inodes[i]-index);
            uint32_t byte = bit/8U;
            uint8_t mask = 0;
            do {
                mask |= 1U<<(bit%8U);
                if (++i==count) break;
                bit = index_in_group+(inodes[i]-index);
            } while (bit/8U==byte);
            b.data[byte] &= (uint8_t)~mask;
#if CONFIG_META_CSUM_ENABLE
            if (single_bit) crc=ext4_crc32c_change_byte(crc,mask,bytes-byte-1);
#endif
        }
#if CONFIG_META_CSUM_ENABLE
        if (single_bit) set_inode_bitmap_checksum(sb,bg,crc);
        else
#endif
            ext4_ialloc_set_bitmap_csum(sb,bg,b.data);
        rc=ext4_trans_set_tree_dirty_range(&b,(index_in_group/8U)&~31U,32,inode_bitmap_key(&bg_ref));
    }
	int release = reuse ? EOK : ext4_block_set(fs->bdev, &b);
	if (!rc) rc = release;
	if (rc != EOK) {
		/* Error in saving bitmap */
		ext4_fs_put_block_group_ref(&bg_ref);
		return rc;
	}

	/* If released i-node is a directory, decrement used directories count
	 */
	if (is_dir) {
		uint32_t bg_used_dirs = ext4_bg_get_used_dirs_count(bg, sb);
		bg_used_dirs--;
		ext4_bg_set_used_dirs_count(bg, sb, bg_used_dirs);
	}

	/* Update block group free inodes count */
	uint32_t free_inodes = ext4_bg_get_free_inodes_count(bg, sb);
	free_inodes+=count;
	ext4_bg_set_free_inodes_count(bg, sb, free_inodes);

	bg_ref.dirty = true;

	/* A qualified final unlink can reuse the loan until batch completion. */
	if (held && held->index == block_group) *held = bg_ref;
	else {
		rc = ext4_fs_put_block_group_ref(&bg_ref);
		if (rc != EOK)
			return rc;
	}

	/* Update superblock free inodes count */
    ext4_fs_account_inodes(fs, count);

	return EOK;
}

int ext4_ialloc_free_inode(struct ext4_fs *fs, uint32_t index, bool is_dir)
{ return release_inode_unit(fs,&index,1,is_dir); }

int ext4_ialloc_free_set(struct ext4_fs *fs,const uint32_t *inodes,unsigned count)
{
    uint32_t per_group=ext4_get32(ext4_fs_super(fs),inodes_per_group);
    while (count) {
        uint32_t bit = (inodes[0]-1U)%per_group;
        uint32_t span = 256U-bit%256U;
        if (span>per_group-bit) span=per_group-bit;
        unsigned n=1;
        while (n<count && inodes[n]-inodes[0]<span) ++n;
        int rc = release_inode_unit(fs,inodes,n,false);
        if (rc) return rc;
        inodes+=n;
        count-=n;
    }
    return EOK;
}

static int ext4_ialloc_start_group(struct ext4_fs *fs, uint32_t parent_inode,
    bool is_dir, const char *name, uint32_t name_len, uint32_t *start)
{
    struct ext4_sblock *sb = ext4_fs_super(fs);
    uint32_t groups = ext4_block_group_cnt(sb);
    uint32_t parent_group = parent_inode ? ext4_ialloc_get_bgid_of_inode(sb, parent_inode) : 0;
    if (parent_group >= groups) return EINVAL;
    *start = parent_group;
    if (!is_dir || !parent_inode || groups == 1) return EOK;
    uint32_t minimum_inodes = ext4_fs_available_inodes(fs) / groups / 2;
    uint64_t minimum_blocks = ext4_fs_available_blocks(fs) / groups / 2;
    uint32_t origin = ext4_crc32c(parent_inode, name, name_len) % groups;
    uint32_t first = 0, first_dirs = 0, best = 0, best_dirs = 0;
    bool found = false, best_capacity = false;
    /* 元数据和系统目录会使健康组略低于平均；以一半平均作资源下限，
     * 再按实际名字分散起点，不让初始目录数的一点差异固定所有新目录。 */
    for (uint32_t step = 0; step < groups; step++) {
        uint32_t group = (origin + step) % groups;
        struct ext4_block_group_ref ref;
        int result = ext4_fs_get_block_group_ref(fs, group, &ref);
        if (result) return result;
        uint32_t inodes = ext4_bg_get_free_inodes_count(ref.block_group, sb);
        uint32_t blocks = ext4_bg_get_free_blocks_count(ref.block_group, sb);
        uint32_t directories = ext4_bg_get_used_dirs_count(ref.block_group, sb);
        result = ext4_fs_put_block_group_ref(&ref);
        if (result) return result;
        if (!inodes || !blocks) continue;
        bool capacity = inodes >= minimum_inodes && blocks >= minimum_blocks;
        if (!found || capacity > best_capacity) {
            first = best = group;
            first_dirs = best_dirs = directories;
            best_capacity = capacity; found = true;
        } else if (capacity == best_capacity && directories < best_dirs) {
            best = group;
            best_dirs = directories;
        }
    }
    if (!found) return ENOSPC;
    /* 仅在负载差超过一个目录时覆盖散列顺序；无充足组时仍用真实可用组。 */
    *start = first_dirs - best_dirs <= 1 ? first : best;
    return EOK;
}

int ext4_ialloc_alloc_inode(struct ext4_fs *fs, uint32_t *idx, bool is_dir,
    uint32_t parent_inode, const char *name, uint32_t name_len)
{
    struct ext4_sblock *sb = ext4_fs_super(fs);
    uint32_t first_group;
    int selected = ext4_ialloc_start_group(fs, parent_inode, is_dir, name,
        name_len, &first_group);
    if (selected) return selected;
    uint32_t bg_count = ext4_block_group_cnt(sb);
    uint32_t bitmap_bytes = inode_bitmap_bytes(sb);
    struct jbd_trans *trans = inode_bitmap_transaction(fs, bitmap_bytes);
    for (uint32_t step = 0; step < bg_count; step++) {
        uint32_t bgid = (first_group + step) % bg_count;
		/* Load block group to check */
		struct ext4_block_group_ref bg_ref;
		int rc = ext4_fs_get_block_group_ref_alloc(fs, bgid, &bg_ref, true);
		if (rc != EOK)
			return rc;

		struct ext4_bgroup *bg = bg_ref.block_group;

		/* Read necessary values for algorithm */
		uint32_t free_inodes = ext4_bg_get_free_inodes_count(bg, sb);
		uint32_t used_dirs = ext4_bg_get_used_dirs_count(bg, sb);

		/* Check if this block group is good candidate for allocation */
		if (free_inodes > 0) {
			/* Load block with bitmap */
			ext4_fsblk_t bmp_blk_add = ext4_bg_get_inode_bitmap(bg, sb);

			struct ext4_block b;
			rc = trans ? ext4_block_get_range(fs->bdev, &b, bmp_blk_add, 0,
				bitmap_bytes, EXT4_BLOCK_READ) :
				ext4_trans_block_get_range(fs->bdev, &b, bmp_blk_add, 0, bitmap_bytes);
			if (rc != EOK) {
				ext4_fs_put_block_group_ref(&bg_ref);
				return rc;
			}

			if (!inode_bitmap_checked(&bg_ref, &b)) {
				ext4_dbg(DEBUG_IALLOC,
					DBG_WARN "Bitmap checksum failed."
					"Group: %" PRIu32"\n",
					bg_ref.index);
				ext4_block_set(bg_ref.fs->bdev, &b);
				ext4_fs_put_block_group_ref(&bg_ref);
				return EUCLEAN;
			}

			/* Try to allocate i-node in the bitmap */
			uint32_t inodes_in_bg;
			uint32_t idx_in_bg;

			inodes_in_bg = ext4_inodes_in_group_cnt(sb, bgid);
            rc=jbd_reserve_inode_in_group(fs,b.data,
                (uint64_t)bgid*ext4_get32(sb,inodes_per_group)+1,inodes_in_bg,&idx_in_bg);
			/* Block group has not any free i-node */
			if (rc == ENOENT) {
				rc = ext4_block_set(fs->bdev, &b);
				if (rc != EOK) {
					ext4_fs_put_block_group_ref(&bg_ref);
					return rc;
				}

				rc = ext4_fs_put_block_group_ref(&bg_ref);
				if (rc != EOK)
					return rc;

				continue;
			}

            bool single_bit = false;
            if (!rc) rc=inode_bitmap_prepare(trans,&b,idx_in_bg,bitmap_bytes,&single_bit);
            if (rc) {
                ext4_block_set(fs->bdev, &b);
                ext4_fs_put_block_group_ref(&bg_ref);
                return rc;
            }
			ext4_bmap_bit_set(b.data, idx_in_bg);

			/* Free i-node found, save the bitmap */
			rc = inode_bitmap_dirty(&bg_ref, &b, idx_in_bg, single_bit, bitmap_bytes);
			int release = ext4_block_set(fs->bdev, &b);
			if (!rc) rc = release;
			if (rc != EOK) {
				ext4_fs_put_block_group_ref(&bg_ref);
				return rc;
			}

			/* Modify filesystem counters */
			free_inodes--;
			ext4_bg_set_free_inodes_count(bg, sb, free_inodes);

			/* Increment used directories counter */
			if (is_dir) {
				used_dirs++;
				ext4_bg_set_used_dirs_count(bg, sb, used_dirs);
			}

			/* Decrease unused inodes count */
			uint32_t unused =
			    ext4_bg_get_itable_unused(bg, sb);

			uint32_t free = inodes_in_bg - unused;

			if (idx_in_bg >= free) {
				unused = inodes_in_bg - (idx_in_bg + 1);
				ext4_bg_set_itable_unused(bg, sb, unused);
			}

			/* Save modified block group */
			bg_ref.dirty = true;

			rc = ext4_fs_put_block_group_ref(&bg_ref);
			if (rc != EOK)
				return rc;

			/* Update superblock */
            ext4_fs_account_inodes(fs, -1);

			/* Compute the absolute i-nodex number */
			*idx = ext4_ialloc_bgidx_to_inode(sb, idx_in_bg, bgid);


			return EOK;
		}

		/* Block group not modified, put it and jump to the next block
		 * group */
		ext4_fs_put_block_group_ref(&bg_ref);
		if (rc != EOK)
			return rc;

	}

	return ENOSPC;
}

/**
 * @}
 */
