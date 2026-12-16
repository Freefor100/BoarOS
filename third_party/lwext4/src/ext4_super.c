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
 * @file  ext4_super.h
 * @brief Superblock operations.
 */

/*
 * BoarOS modification, 2026-08-27:
 * Honor metadata_csum_seed when initializing metadata checksums.
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_super.h>
#include <ext4_crc32.h>

uint32_t ext4_sb_get_csum_seed(const struct ext4_sblock *s)
{
	ext4_assert(s);

	if (ext4_sb_feature_incom(s, EXT4_FINCOM_CSUM_SEED))
		return ext4_get32(s, checksum_seed);

	return ext4_crc32c(EXT4_CRC32_INIT, s->uuid, sizeof(s->uuid));
}

uint32_t ext4_block_group_cnt(struct ext4_sblock *s)
{
	uint64_t blocks_count = ext4_sb_get_blocks_cnt(s) - ext4_get32(s, first_data_block);
	uint32_t blocks_per_group = ext4_get32(s, blocks_per_group);

	uint32_t block_groups_count = (uint32_t)(blocks_count / blocks_per_group);

	if (blocks_count % blocks_per_group)
		block_groups_count++;

	return block_groups_count;
}

uint32_t ext4_blocks_in_group_cnt(struct ext4_sblock *s, uint32_t bgid)
{
	uint32_t block_group_count = ext4_block_group_cnt(s);
	uint32_t blocks_per_group = ext4_get32(s, blocks_per_group);
	uint64_t total_blocks = ext4_sb_get_blocks_cnt(s) - ext4_get32(s, first_data_block);

	if (bgid < block_group_count - 1)
		return blocks_per_group;

	return (uint32_t)(total_blocks - ((uint64_t)(block_group_count - 1) * blocks_per_group));
}

uint32_t ext4_inodes_in_group_cnt(struct ext4_sblock *s, uint32_t bgid)
{
	uint32_t block_group_count = ext4_block_group_cnt(s);
	uint32_t inodes_per_group = ext4_get32(s, inodes_per_group);
	uint32_t total_inodes = ext4_get32(s, inodes_count);

	if (bgid < block_group_count - 1)
		return inodes_per_group;

	return (total_inodes - ((block_group_count - 1) * inodes_per_group));
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_sb_csum(struct ext4_sblock *s)
{

	return ext4_crc32c(EXT4_CRC32_INIT, s,
			offsetof(struct ext4_sblock, checksum));
}
#else
#define ext4_sb_csum(...) 0
#endif

static bool ext4_sb_verify_csum(struct ext4_sblock *s)
{
	if (!ext4_sb_feature_ro_com(s, EXT4_FRO_COM_METADATA_CSUM))
		return true;

	if (s->checksum_type != EXT4_CHECKSUM_CRC32C)
		return false;

	return s->checksum == to_le32(ext4_sb_csum(s));
}

void ext4_sb_set_csum(struct ext4_sblock *s)
{
	if (!ext4_sb_feature_ro_com(s, EXT4_FRO_COM_METADATA_CSUM))
		return;

	s->checksum = to_le32(ext4_sb_csum(s));
}

/* Derive the on-disk checksum after replacing only free_inodes_count.
 * The accepted superblock already carries a valid checksum. CRC linearity
 * cancels every unchanged byte, including the prefix and the initial seed. */
uint32_t ext4_sb_inode_count_csum(struct ext4_sblock *s, uint32_t inodes)
{
	if (!ext4_sb_feature_ro_com(s, EXT4_FRO_COM_METADATA_CSUM))
		return s->checksum;
#if CONFIG_META_CSUM_ENABLE
	_Static_assert(offsetof(struct ext4_sblock, checksum) -
		(offsetof(struct ext4_sblock, free_inodes_count) + sizeof(uint32_t))
		== 1000, "CRC32C zero suffix");
	uint32_t changed = s->free_inodes_count ^ to_le32(inodes);
	uint32_t residue = ext4_crc32c(0, &changed, sizeof(changed));
	/* crc32c(0x80000000, 1000 zero bytes) represents the suffix shift
	 * in the reflected Castagnoli polynomial. */
	uint32_t suffix = UINT32_C(0x443d3eb3);
	uint32_t delta = 0;
	while (suffix) {
		if (suffix & UINT32_C(0x80000000)) delta ^= residue;
		residue = (residue >> 1) ^ ((0U - (residue & 1U)) & UINT32_C(0x82f63b78));
		suffix <<= 1;
	}
	return s->checksum ^ to_le32(delta);
#else
	(void)inodes;
	return 0;
#endif
}

int ext4_sb_write(struct ext4_blockdev *bdev, struct ext4_sblock *s)
{
	ext4_sb_set_csum(s);
	return ext4_block_writebytes(bdev, EXT4_SUPERBLOCK_OFFSET, s,
				     EXT4_SUPERBLOCK_SIZE);
}

int ext4_sb_read(struct ext4_blockdev *bdev, struct ext4_sblock *s)
{
	return ext4_block_readbytes(bdev, EXT4_SUPERBLOCK_OFFSET, s,
				    EXT4_SUPERBLOCK_SIZE);
}

bool ext4_sb_check_geometry(struct ext4_sblock *s)
{
	if (ext4_get16(s, magic) != EXT4_SUPERBLOCK_MAGIC)
		return false;
	if (ext4_get32(s, log_block_size) > 6)
		return false;
	uint32_t block_size = ext4_sb_get_block_size(s);
	uint16_t inode_size = ext4_get16(s, inode_size);
	if (inode_size < 128 || inode_size > block_size ||
	    (inode_size & (inode_size - 1)))
		return false;
	uint32_t bpg = ext4_get32(s, blocks_per_group);
	uint32_t ipg = ext4_get32(s, inodes_per_group);
	if (!bpg || bpg > block_size * 8 || !ipg || ipg > block_size * 8 ||
	    ipg % (block_size / inode_size))
		return false;
	if (!ext4_sb_feature_ro_com(s, EXT4_FRO_COM_BIGALLOC) &&
	    ext4_get32(s, log_cluster_size) != ext4_get32(s, log_block_size))
		return false;
	uint32_t first = ext4_get32(s, first_data_block);
	uint64_t total = ext4_sb_get_blocks_cnt(s);
	if (first != (block_size == 1024 ? 1U : 0U) || first >= total)
		return false;
	if (ext4_get32(s, first_inode) < 11)
		return false;

	uint32_t desc = ext4_sb_get_desc_size(s);
	if (desc > EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE || block_size % desc)
		return false;

	/* Exclude the boot block before rounding up. Each group, including
	 * a partial last group, contributes a complete inode table. */
	uint64_t groups = (total - first - 1) / bpg + 1;
	if (groups > UINT32_MAX || groups * ipg != ext4_get32(s, inodes_count))
		return false;
	if (ext4_get16(s, s_reserved_gdt_blocks) > block_size / 4)
		return false;
	uint32_t per_block = block_size / desc;
	if (ext4_sb_feature_incom(s, EXT4_FINCOM_META_BG) &&
	    ext4_sb_first_meta_bg(s) > (groups + per_block - 1) / per_block)
		return false;

	return true;
}

bool ext4_sb_check(struct ext4_sblock *s)
{
	return ext4_sb_check_geometry(s) && ext4_sb_verify_csum(s);
}

static inline int is_power_of(uint32_t a, uint32_t b)
{
	while (1) {
		if (a < b)
			return 0;
		if (a == b)
			return 1;
		if ((a % b) != 0)
			return 0;
		a = a / b;
	}
}

bool ext4_sb_sparse(uint32_t group)
{
	if (group <= 1)
		return 1;

	if (!(group & 1))
		return 0;

	return (is_power_of(group, 7) || is_power_of(group, 5) ||
		is_power_of(group, 3));
}

bool ext4_sb_is_super_in_bg(struct ext4_sblock *s, uint32_t group)
{
	/* COMPAT_SPARSE_SUPER2 stores the two backup groups explicitly. */
	if (!group) return true;
	if (ext4_sb_feature_com(s, 0x0200U))
		return group == to_le32(s->backup_bgs[0]) ||
		       group == to_le32(s->backup_bgs[1]);
	if (ext4_sb_feature_ro_com(s, EXT4_FRO_COM_SPARSE_SUPER) &&
	    !ext4_sb_sparse(group))
		return false;
	return true;
}

static uint32_t ext4_bg_num_gdb_meta(struct ext4_sblock *s, uint32_t group)
{
	uint32_t dsc_per_block =
	    ext4_sb_get_block_size(s) / ext4_sb_get_desc_size(s);

	uint32_t metagroup = group / dsc_per_block;
	uint32_t first = metagroup * dsc_per_block;
	uint32_t last = first + dsc_per_block - 1;

	if (group == first || group == first + 1 || group == last)
		return 1;
	return 0;
}

static uint32_t ext4_bg_num_gdb_nometa(struct ext4_sblock *s, uint32_t group)
{
	if (!ext4_sb_is_super_in_bg(s, group))
		return 0;
	uint32_t dsc_per_block =
	    ext4_sb_get_block_size(s) / ext4_sb_get_desc_size(s);

	uint32_t db_count =
	    (ext4_block_group_cnt(s) + dsc_per_block - 1) / dsc_per_block;

	if (ext4_sb_feature_incom(s, EXT4_FINCOM_META_BG))
		return ext4_sb_first_meta_bg(s);

	return db_count;
}

uint32_t ext4_bg_num_gdb(struct ext4_sblock *s, uint32_t group)
{
	uint32_t dsc_per_block =
	    ext4_sb_get_block_size(s) / ext4_sb_get_desc_size(s);
	uint32_t first_meta_bg = ext4_sb_first_meta_bg(s);
	uint32_t metagroup = group / dsc_per_block;

	if (!ext4_sb_feature_incom(s,EXT4_FINCOM_META_BG) ||
	    metagroup < first_meta_bg)
		return ext4_bg_num_gdb_nometa(s, group);

	return ext4_bg_num_gdb_meta(s, group);
}

uint32_t ext4_num_base_meta_clusters(struct ext4_sblock *s,
				     uint32_t block_group)
{
	uint32_t num;
	uint32_t dsc_per_block =
	    ext4_sb_get_block_size(s) / ext4_sb_get_desc_size(s);

	num = ext4_sb_is_super_in_bg(s, block_group);

	if (!ext4_sb_feature_incom(s, EXT4_FINCOM_META_BG) ||
	    block_group < ext4_sb_first_meta_bg(s) * dsc_per_block) {
		if (num) {
			num += ext4_bg_num_gdb(s, block_group);
			num += ext4_get16(s, s_reserved_gdt_blocks);
		}
	} else {
		num += ext4_bg_num_gdb(s, block_group);
	}

	uint32_t clustersize = 1024 << ext4_get32(s, log_cluster_size);
	uint32_t cluster_ratio = clustersize / ext4_sb_get_block_size(s);
	uint32_t v =
	    (num + cluster_ratio - 1) >> ext4_get32(s, log_cluster_size);

	return v;
}

/**
 * @}
 */
