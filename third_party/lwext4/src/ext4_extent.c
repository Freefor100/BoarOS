/*
 * Copyright (c) 2017 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 * Copyright (c) 2017 Kaho Ng (ngkaho1234@gmail.com)
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 */

/* BoarOS modification, 2026-08-27: use metadata checksum seeds. */

#include <ext4_config.h>
#include <kernel/cost.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_blockdev.h>
#include <ext4_trans.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_crc32.h>
#include <ext4_balloc.h>
#include <ext4_extent.h>
#include <ext4_journal.h>

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stddef.h>

#if CONFIG_EXTENTS_ENABLE
/*
 * used by extent splitting.
 */
#define EXT4_EXT_MARK_UNWRIT1 0x02 /* mark first half unwritten */
#define EXT4_EXT_MARK_UNWRIT2 0x04 /* mark second half unwritten */
#define EXT4_EXT_DATA_VALID1 0x08  /* first half contains valid data */
#define EXT4_EXT_DATA_VALID2 0x10  /* second half contains valid data */
#define EXT4_EXT_NO_COMBINE 0x20   /* do not combine two extents */
#define EXT4_EXT_INSERT_DATA 0x40  /* insert a newly allocated data extent */

#define EXT4_EXT_UNWRITTEN_MASK (1L << 15)

#define EXT4_EXT_MAX_LEN_WRITTEN (1L << 15)
#define EXT4_EXT_MAX_LEN_UNWRITTEN \
    (EXT4_EXT_MAX_LEN_WRITTEN - 1)

#define EXT4_EXT_GET_LEN(ex) to_le16((ex)->block_count)
#define EXT4_EXT_GET_LEN_UNWRITTEN(ex) \
    (EXT4_EXT_GET_LEN(ex) & ~(EXT4_EXT_UNWRITTEN_MASK))
#define EXT4_EXT_SET_LEN(ex, count) \
    ((ex)->block_count = to_le16(count))

#define EXT4_EXT_IS_UNWRITTEN(ex) \
    (EXT4_EXT_GET_LEN(ex) > EXT4_EXT_MAX_LEN_WRITTEN)
#define EXT4_EXT_SET_UNWRITTEN(ex) \
    ((ex)->block_count |= to_le16(EXT4_EXT_UNWRITTEN_MASK))
#define EXT4_EXT_SET_WRITTEN(ex) \
    ((ex)->block_count &= ~(to_le16(EXT4_EXT_UNWRITTEN_MASK)))

/*
 * Array of ext4_ext_path contains path to some extent.
 * Creation/lookup routines use it for traversal/splitting/etc.
 * Truncate uses it to simulate recursive walking.
 */
struct ext4_extent_path {
    ext4_fsblk_t p_block;
    struct ext4_block block;
    int32_t depth;
    int32_t maxdepth;
    struct ext4_extent_header *header;
    struct ext4_extent_index *index;
    struct ext4_extent *extent;
};


#pragma pack(push, 1)

/*
 * This is the extent tail on-disk structure.
 * All other extent structures are 12 bytes long.  It turns out that
 * block_size % 12 >= 4 for at least all powers of 2 greater than 512, which
 * covers all valid ext4 block sizes.  Therefore, this tail structure can be
 * crammed into the end of the block without having to rebalance the tree.
 */
struct ext4_extent_tail
{
    uint32_t et_checksum; /* crc32c(uuid+inum+extent_block) */
};

/*
 * This is the extent on-disk structure.
 * It's used at the bottom of the tree.
 */
struct ext4_extent {
    uint32_t first_block; /* First logical block extent covers */
    uint16_t block_count; /* Number of blocks covered by extent */
    uint16_t start_hi;    /* High 16 bits of physical block */
    uint32_t start_lo;    /* Low 32 bits of physical block */
};

/*
 * This is index on-disk structure.
 * It's used at all the levels except the bottom.
 */
struct ext4_extent_index {
    uint32_t first_block; /* Index covers logical blocks from 'block' */

    /**
     * Pointer to the physical block of the next
     * level. leaf or next index could be there
     * high 16 bits of physical block
     */
    uint32_t leaf_lo;
    uint16_t leaf_hi;
    uint16_t padding;
};

/*
 * Each block (leaves and indexes), even inode-stored has header.
 */
struct ext4_extent_header {
    uint16_t magic;
    uint16_t entries_count;     /* Number of valid entries */
    uint16_t max_entries_count; /* Capacity of store in entries */
    uint16_t depth;             /* Has tree real underlying blocks? */
    uint32_t generation;    /* generation of the tree */
};

#pragma pack(pop)


#define EXT4_EXTENT_MAGIC 0xF30A

#define EXT4_EXTENT_FIRST(header)                                              \
    ((struct ext4_extent *)(((char *)(header)) +                           \
                sizeof(struct ext4_extent_header)))

#define EXT4_EXTENT_FIRST_INDEX(header)                                        \
    ((struct ext4_extent_index *)(((char *)(header)) +                     \
                      sizeof(struct ext4_extent_header)))

/*
 * EXT_INIT_MAX_LEN is the maximum number of blocks we can have in an
 * initialized extent. This is 2^15 and not (2^16 - 1), since we use the
 * MSB of ee_len field in the extent datastructure to signify if this
 * particular extent is an initialized extent or an uninitialized (i.e.
 * preallocated).
 * EXT_UNINIT_MAX_LEN is the maximum number of blocks we can have in an
 * uninitialized extent.
 * If ee_len is <= 0x8000, it is an initialized extent. Otherwise, it is an
 * uninitialized one. In other words, if MSB of ee_len is set, it is an
 * uninitialized extent with only one special scenario when ee_len = 0x8000.
 * In this case we can not have an uninitialized extent of zero length and
 * thus we make it as a special case of initialized extent with 0x8000 length.
 * This way we get better extent-to-group alignment for initialized extents.
 * Hence, the maximum number of blocks we can have in an *initialized*
 * extent is 2^15 (32768) and in an *uninitialized* extent is 2^15-1 (32767).
 */
#define EXT_INIT_MAX_LEN (1L << 15)
#define EXT_UNWRITTEN_MAX_LEN (EXT_INIT_MAX_LEN - 1)

#define EXT_EXTENT_SIZE sizeof(struct ext4_extent)
#define EXT_INDEX_SIZE sizeof(struct ext4_extent_idx)

#define EXT_FIRST_EXTENT(__hdr__)                                              \
    ((struct ext4_extent *)(((char *)(__hdr__)) +                          \
                sizeof(struct ext4_extent_header)))
#define EXT_FIRST_INDEX(__hdr__)                                               \
    ((struct ext4_extent_index *)(((char *)(__hdr__)) +                    \
                    sizeof(struct ext4_extent_header)))
#define EXT_HAS_FREE_INDEX(__path__)                                           \
    (to_le16((__path__)->header->entries_count) <                                \
                    to_le16((__path__)->header->max_entries_count))
#define EXT_LAST_EXTENT(__hdr__)                                               \
    (EXT_FIRST_EXTENT((__hdr__)) + to_le16((__hdr__)->entries_count) - 1)
#define EXT_LAST_INDEX(__hdr__)                                                \
    (EXT_FIRST_INDEX((__hdr__)) + to_le16((__hdr__)->entries_count) - 1)
#define EXT_MAX_EXTENT(__hdr__)                                                \
    (EXT_FIRST_EXTENT((__hdr__)) + to_le16((__hdr__)->max_entries_count) - 1)
#define EXT_MAX_INDEX(__hdr__)                                                 \
    (EXT_FIRST_INDEX((__hdr__)) + to_le16((__hdr__)->max_entries_count) - 1)

#define EXT4_EXTENT_TAIL_OFFSET(hdr)                                           \
    (sizeof(struct ext4_extent_header) +                                   \
     (sizeof(struct ext4_extent) * to_le16((hdr)->max_entries_count)))


/**@brief Get logical number of the block covered by extent.
 * @param extent Extent to load number from
 * @return Logical number of the first block covered by extent */
static inline uint32_t ext4_extent_get_first_block(struct ext4_extent *extent)
{
    return to_le32(extent->first_block);
}

/**@brief Set logical number of the first block covered by extent.
 * @param extent Extent to set number to
 * @param iblock Logical number of the first block covered by extent */
static inline void ext4_extent_set_first_block(struct ext4_extent *extent,
        uint32_t iblock)
{
    extent->first_block = to_le32(iblock);
}

/**@brief Get number of blocks covered by extent.
 * @param extent Extent to load count from
 * @return Number of blocks covered by extent */
static inline uint16_t ext4_extent_get_block_count(struct ext4_extent *extent)
{
    if (EXT4_EXT_IS_UNWRITTEN(extent))
        return EXT4_EXT_GET_LEN_UNWRITTEN(extent);
    else
        return EXT4_EXT_GET_LEN(extent);
}
/**@brief Set number of blocks covered by extent.
 * @param extent Extent to load count from
 * @param count  Number of blocks covered by extent
 * @param unwritten Whether the extent is unwritten or not */
static inline void ext4_extent_set_block_count(struct ext4_extent *extent,
                           uint16_t count, bool unwritten)
{
    EXT4_EXT_SET_LEN(extent, count);
    if (unwritten)
        EXT4_EXT_SET_UNWRITTEN(extent);
}

/**@brief Get physical number of the first block covered by extent.
 * @param extent Extent to load number
 * @return Physical number of the first block covered by extent */
static inline uint64_t ext4_extent_get_start(struct ext4_extent *extent)
{
    return ((uint64_t)to_le16(extent->start_hi)) << 32 |
           ((uint64_t)to_le32(extent->start_lo));
}


/**@brief Set physical number of the first block covered by extent.
 * @param extent Extent to load number
 * @param fblock Physical number of the first block covered by extent */
static inline void ext4_extent_set_start(struct ext4_extent *extent, uint64_t fblock)
{
    extent->start_lo = to_le32((fblock << 32) >> 32);
    extent->start_hi = to_le16((uint16_t)(fblock >> 32));
}


/**@brief Get logical number of the block covered by extent index.
 * @param index Extent index to load number from
 * @return Logical number of the first block covered by extent index */
static inline uint32_t
ext4_extent_index_get_first_block(struct ext4_extent_index *index)
{
    return to_le32(index->first_block);
}

/**@brief Set logical number of the block covered by extent index.
 * @param index  Extent index to set number to
 * @param iblock Logical number of the first block covered by extent index */
static inline void
ext4_extent_index_set_first_block(struct ext4_extent_index *index,
                  uint32_t iblock)
{
    index->first_block = to_le32(iblock);
}

/**@brief Get physical number of block where the child node is located.
 * @param index Extent index to load number from
 * @return Physical number of the block with child node */
static inline uint64_t
ext4_extent_index_get_leaf(struct ext4_extent_index *index)
{
    return ((uint64_t)to_le16(index->leaf_hi)) << 32 |
           ((uint64_t)to_le32(index->leaf_lo));
}

/**@brief Set physical number of block where the child node is located.
 * @param index  Extent index to set number to
 * @param fblock Ohysical number of the block with child node */
static inline void ext4_extent_index_set_leaf(struct ext4_extent_index *index,
                          uint64_t fblock)
{
    index->leaf_lo = to_le32((fblock << 32) >> 32);
    index->leaf_hi = to_le16((uint16_t)(fblock >> 32));
}

/**@brief Get magic value from extent header.
 * @param header Extent header to load value from
 * @return Magic value of extent header */
static inline uint16_t
ext4_extent_header_get_magic(struct ext4_extent_header *header)
{
    return to_le16(header->magic);
}

/**@brief Set magic value to extent header.
 * @param header Extent header to set value to
 * @param magic  Magic value of extent header */
static inline void ext4_extent_header_set_magic(struct ext4_extent_header *header,
                        uint16_t magic)
{
    header->magic = to_le16(magic);
}

/**@brief Get number of entries from extent header
 * @param header Extent header to get value from
 * @return Number of entries covered by extent header */
static inline uint16_t
ext4_extent_header_get_entries_count(struct ext4_extent_header *header)
{
    return to_le16(header->entries_count);
}

/**@brief Set number of entries to extent header
 * @param header Extent header to set value to
 * @param count  Number of entries covered by extent header */
static inline void
ext4_extent_header_set_entries_count(struct ext4_extent_header *header,
                     uint16_t count)
{
    header->entries_count = to_le16(count);
}

/**@brief Get maximum number of entries from extent header
 * @param header Extent header to get value from
 * @return Maximum number of entries covered by extent header */
static inline uint16_t
ext4_extent_header_get_max_entries_count(struct ext4_extent_header *header)
{
    return to_le16(header->max_entries_count);
}

/**@brief Set maximum number of entries to extent header
 * @param header    Extent header to set value to
 * @param max_count Maximum number of entries covered by extent header */
static inline void
ext4_extent_header_set_max_entries_count(struct ext4_extent_header *header,
                          uint16_t max_count)
{
    header->max_entries_count = to_le16(max_count);
}

/**@brief Get depth of extent subtree.
 * @param header Extent header to get value from
 * @return Depth of extent subtree */
static inline uint16_t
ext4_extent_header_get_depth(struct ext4_extent_header *header)
{
    return to_le16(header->depth);
}

/**@brief Set depth of extent subtree.
 * @param header Extent header to set value to
 * @param depth  Depth of extent subtree */
static inline void
ext4_extent_header_set_depth(struct ext4_extent_header *header, uint16_t depth)
{
    header->depth = to_le16(depth);
}

/**@brief Get generation from extent header
 * @param header Extent header to get value from
 * @return Generation */
static inline uint32_t
ext4_extent_header_get_generation(struct ext4_extent_header *header)
{
    return to_le32(header->generation);
}

/**@brief Set generation to extent header
 * @param header     Extent header to set value to
 * @param generation Generation */
static inline void
ext4_extent_header_set_generation(struct ext4_extent_header *header,
                       uint32_t generation)
{
    header->generation = to_le32(generation);
}

void ext4_extent_tree_init(struct ext4_inode_ref *inode_ref)
{
    /* Initialize extent root header */
    struct ext4_extent_header *header =
            ext4_inode_get_extent_header(inode_ref->inode);
    ext4_extent_header_set_depth(header, 0);
    ext4_extent_header_set_entries_count(header, 0);
    ext4_extent_header_set_generation(header, 0);
    ext4_extent_header_set_magic(header, EXT4_EXTENT_MAGIC);

    uint16_t max_entries = (EXT4_INODE_BLOCKS * sizeof(uint32_t) -
            sizeof(struct ext4_extent_header)) /
                    sizeof(struct ext4_extent);

    ext4_extent_header_set_max_entries_count(header, max_entries);
    inode_ref->dirty  = true;
}


static struct ext4_extent_tail *
find_ext4_extent_tail(struct ext4_extent_header *eh)
{
	return (struct ext4_extent_tail *)(((char *)eh) +
					   EXT4_EXTENT_TAIL_OFFSET(eh));
}

static struct ext4_extent_header *ext_inode_hdr(struct ext4_inode *inode)
{
	return (struct ext4_extent_header *)inode->blocks;
}

static struct ext4_extent_header *ext_block_hdr(const struct ext4_block *block)
{
	return (struct ext4_extent_header *)block->data;
}

static uint16_t ext_depth(struct ext4_inode *inode)
{
	return to_le16(ext_inode_hdr(inode)->depth);
}

static uint16_t ext4_ext_get_actual_len(struct ext4_extent *ext)
{
	return (to_le16(ext->block_count) <= EXT_INIT_MAX_LEN
		    ? to_le16(ext->block_count)
		    : (to_le16(ext->block_count) - EXT_INIT_MAX_LEN));
}

static void ext4_ext_mark_initialized(struct ext4_extent *ext)
{
	ext->block_count = to_le16(ext4_ext_get_actual_len(ext));
}

static void ext4_ext_mark_unwritten(struct ext4_extent *ext)
{
	ext->block_count |= to_le16(EXT_INIT_MAX_LEN);
}

static int ext4_ext_is_unwritten(struct ext4_extent *ext)
{
	/* Extent with ee_len of 0x8000 is treated as an initialized extent */
	return (to_le16(ext->block_count) > EXT_INIT_MAX_LEN);
}

/*
 * ext4_ext_pblock:
 * combine low and high parts of physical block number into ext4_fsblk_t
 */
static ext4_fsblk_t ext4_ext_pblock(struct ext4_extent *ex)
{
	ext4_fsblk_t block;

	block = to_le32(ex->start_lo);
	block |= ((ext4_fsblk_t)to_le16(ex->start_hi) << 31) << 1;
	return block;
}

/*
 * ext4_idx_pblock:
 * combine low and high parts of a leaf physical block number into ext4_fsblk_t
 */
static ext4_fsblk_t ext4_idx_pblock(struct ext4_extent_index *ix)
{
	ext4_fsblk_t block;

	block = to_le32(ix->leaf_lo);
	block |= ((ext4_fsblk_t)to_le16(ix->leaf_hi) << 31) << 1;
	return block;
}

/*
 * ext4_ext_store_pblock:
 * stores a large physical block number into an extent struct,
 * breaking it into parts
 */
static void ext4_ext_store_pblock(struct ext4_extent *ex, ext4_fsblk_t pb)
{
	ex->start_lo = to_le32((uint32_t)(pb & 0xffffffff));
	ex->start_hi = to_le16((uint16_t)((pb >> 32)) & 0xffff);
}

/*
 * ext4_idx_store_pblock:
 * stores a large physical block number into an index struct,
 * breaking it into parts
 */
static void ext4_idx_store_pblock(struct ext4_extent_index *ix, ext4_fsblk_t pb)
{
	ix->leaf_lo = to_le32((uint32_t)(pb & 0xffffffff));
	ix->leaf_hi = to_le16((uint16_t)((pb >> 32)) & 0xffff);
}

static ext4_fsblk_t ext4_new_meta_blocks(struct ext4_inode_ref *inode_ref,
    ext4_fsblk_t goal, uint32_t flags, int *errp)
{
    ext4_fsblk_t block = 0;
    uint32_t allocated = 0;
    struct ext4_operation *operation=ext4_current_operation(inode_ref->fs);
    if (operation)
        operation->extent_allocation=(flags&EXT4_EXT_INSERT_DATA)
            ? EXT4_ALLOC_DELAYED_EXTENT_METADATA : EXT4_ALLOC_EXTENT_METADATA;
    *errp=ext4_balloc_alloc_blocks(inode_ref,goal,1,&block,&allocated);
    if (operation) operation->extent_allocation=EXT4_ALLOC_DATA;
    return block;
}

static int ext4_ext_free_blocks(struct ext4_inode_ref *inode_ref,
				 ext4_fsblk_t block, uint32_t count,
				 bool data)
{
	bool file_data = data && ext4_inode_is_type(ext4_fs_super(inode_ref->fs),
	    inode_ref->inode, EXT4_INODE_MODE_FILE);
	return ext4_balloc_free_blocks(inode_ref, block, count, file_data);
}

static uint16_t ext4_ext_space_block(struct ext4_inode_ref *inode_ref)
{
	uint16_t size;
	uint32_t block_size = ext4_sb_get_block_size(ext4_fs_super(inode_ref->fs));

	size = (block_size - sizeof(struct ext4_extent_header)) /
	       sizeof(struct ext4_extent);
#ifdef AGGRESSIVE_TEST
	if (size > 6)
		size = 6;
#endif
	return size;
}

static uint16_t ext4_ext_space_block_idx(struct ext4_inode_ref *inode_ref)
{
	uint16_t size;
	uint32_t block_size = ext4_sb_get_block_size(ext4_fs_super(inode_ref->fs));

	size = (block_size - sizeof(struct ext4_extent_header)) /
	       sizeof(struct ext4_extent_index);
#ifdef AGGRESSIVE_TEST
	if (size > 5)
		size = 5;
#endif
	return size;
}

static uint16_t ext4_ext_space_root(struct ext4_inode_ref *inode_ref)
{
	uint16_t size;

	size = sizeof(inode_ref->inode->blocks);
	size -= sizeof(struct ext4_extent_header);
	size /= sizeof(struct ext4_extent);
#ifdef AGGRESSIVE_TEST
	if (size > 3)
		size = 3;
#endif
	return size;
}

static uint16_t ext4_ext_space_root_idx(struct ext4_inode_ref *inode_ref)
{
	uint16_t size;

	size = sizeof(inode_ref->inode->blocks);
	size -= sizeof(struct ext4_extent_header);
	size /= sizeof(struct ext4_extent_index);
#ifdef AGGRESSIVE_TEST
	if (size > 4)
		size = 4;
#endif
	return size;
}

static uint16_t ext4_ext_max_entries(struct ext4_inode_ref *inode_ref,
				     uint32_t depth)
{
	uint16_t max;

	if (depth == ext_depth(inode_ref->inode)) {
		if (depth == 0)
			max = ext4_ext_space_root(inode_ref);
		else
			max = ext4_ext_space_root_idx(inode_ref);
	} else {
		if (depth == 0)
			max = ext4_ext_space_block(inode_ref);
		else
			max = ext4_ext_space_block_idx(inode_ref);
	}

	return max;
}

static ext4_fsblk_t ext4_ext_find_goal(struct ext4_inode_ref *inode_ref,
				       struct ext4_extent_path *path,
				       ext4_lblk_t block)
{
	if (path) {
		uint32_t depth = path->depth;
		struct ext4_extent *ex;

		/*
		 * Try to predict block placement assuming that we are
		 * filling in a file which will eventually be
		 * non-sparse --- i.e., in the case of libbfd writing
		 * an ELF object sections out-of-order but in a way
		 * the eventually results in a contiguous object or
		 * executable file, or some database extending a table
		 * space file.  However, this is actually somewhat
		 * non-ideal if we are writing a sparse file such as
		 * qemu or KVM writing a raw image file that is going
		 * to stay fairly sparse, since it will end up
		 * fragmenting the file system's free space.  Maybe we
		 * should have some hueristics or some way to allow
		 * userspace to pass a hint to file system,
		 * especially if the latter case turns out to be
		 * common.
		 */
		ex = path[depth].extent;
		if (ex) {
			ext4_fsblk_t ext_pblk = ext4_ext_pblock(ex);
			ext4_lblk_t ext_block = to_le32(ex->first_block);

			if (block > ext_block)
				return ext_pblk + (block - ext_block);
			else
				return ext_pblk - (ext_block - block);
		}

		/* it looks like index is empty;
		 * try to find starting block from index itself */
		if (path[depth].block.lb_id)
			return path[depth].block.lb_id;
	}

	/* OK. use inode's group, spreading initial goals across upper-half lanes
	 * so concurrent new files clear metadata prefixes and do not interleave. */
	ext4_fsblk_t goal = ext4_fs_inode_to_goal_block(inode_ref);
	struct ext4_sblock *sb = ext4_fs_super(inode_ref->fs);
	uint32_t bgid = ext4_balloc_get_bgid_of_block(sb, goal);
	uint32_t bg_blocks = ext4_blocks_in_group_cnt(sb, bgid);
	if (bg_blocks >= 16384U && ext4_sb_get_free_blocks_cnt(sb) >= 8192U) {
		uint32_t stride = bg_blocks / 16U;
		uint32_t offset = bg_blocks / 2U + (inode_ref->index & 7U) * stride;
		goal = ext4_fs_bg_idx_to_addr(sb, offset, bgid);
	}
	return goal;
}

/*
 * Allocation for a meta data block
 */
static ext4_fsblk_t ext4_ext_new_meta_block(struct ext4_inode_ref *inode_ref,
					    struct ext4_extent_path *path,
					    struct ext4_extent *ex, int *err,
					    uint32_t flags)
{
	ext4_fsblk_t goal, newblock;

	goal = ext4_ext_find_goal(inode_ref, path, to_le32(ex->first_block));
	newblock = ext4_new_meta_blocks(inode_ref, goal, flags, err);
	return newblock;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_ext_block_csum(struct ext4_inode_ref *inode_ref,
				    struct ext4_extent_header *eh)
{
	uint32_t checksum = 0;
	struct ext4_sblock *sb = ext4_fs_super(inode_ref->fs);

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		uint32_t ino_index = to_le32(inode_ref->index);
		uint32_t ino_gen =
		    to_le32(ext4_inode_get_generation(inode_ref->inode));
		/* Start with the filesystem metadata checksum seed. */
		checksum = ext4_sb_get_csum_seed(sb);
		/* Then calculate crc32 checksum against inode number
		 * and inode generation */
		checksum = ext4_crc32c(checksum, &ino_index, sizeof(ino_index));
		checksum = ext4_crc32c(checksum, &ino_gen, sizeof(ino_gen));
		/* Finally calculate crc32 checksum against
		 * the entire extent block up to the checksum field */
		checksum =
		    ext4_crc32c(checksum, eh, EXT4_EXTENT_TAIL_OFFSET(eh));
	}
	return checksum;
}
#else
#define ext4_ext_block_csum(...) 0
#endif

static void
ext4_extent_block_csum_set(struct ext4_inode_ref *inode_ref __unused,
			   struct ext4_extent_header *eh)
{
	struct ext4_extent_tail *tail;

	tail = find_ext4_extent_tail(eh);
	tail->et_checksum = to_le32(ext4_ext_block_csum(inode_ref, eh));
}

static int ext4_ext_dirty(struct ext4_inode_ref *inode_ref,
			  struct ext4_extent_path *path)
{
	if (path->block.lb_id) {
		/* 校验和由本次修改更新；BC_DIRTY 还包含旧日志版本，
		 * 只读路径归还引用时据此重算会重复改写未变的数据。 */
		ext4_extent_block_csum_set(inode_ref, path->header);
		return ext4_trans_set_block_dirty(path->block.buf);
	} else
		inode_ref->dirty = true;

	return EOK;
}

static void ext4_ext_drop_refs(struct ext4_inode_ref *inode_ref,
			       struct ext4_extent_path *path, bool keep_other)
{
	int32_t depth, i;

	if (!path)
		return;
	if (keep_other)
		depth = 0;
	else
		depth = path->depth;

	for (i = 0; i <= depth; i++, path++) {
		if (path->block.lb_id) {
			ext4_block_set(inode_ref->fs->bdev, &path->block);
		}
	}
}

/*
 * Check that whether the basic information inside the extent header
 * is correct or not.
 */
static int ext4_ext_check(struct ext4_inode_ref *inode_ref,
                          const struct ext4_block *block,uint16_t depth,
                          ext4_fsblk_t pblk __unused)
{
    struct ext4_extent_header *eh=ext_block_hdr(block);
	struct ext4_extent_tail *tail;
	struct ext4_sblock *sb = ext4_fs_super(inode_ref->fs);
	const char *error_msg;
	(void)error_msg;

	if (to_le16(eh->magic) != EXT4_EXTENT_MAGIC) {
		error_msg = "invalid magic";
		goto corrupted;
	}
	if (to_le16(eh->depth) != depth || depth > EXT4_EXTENT_MAX_DEPTH) {
		error_msg = "unexpected eh_depth";
		goto corrupted;
	}
	if (eh->max_entries_count == 0) {
		error_msg = "invalid eh_max";
		goto corrupted;
	}
	if (to_le16(eh->max_entries_count) >
	    (ext4_sb_get_block_size(sb) - sizeof(*eh)) /
		 sizeof(struct ext4_extent)) {
		error_msg = "eh_max exceeds block";
		goto corrupted;
	}
	if (to_le16(eh->entries_count) > to_le16(eh->max_entries_count) ||
	    (depth && !eh->entries_count)) {
		error_msg = "invalid eh_entries";
		goto corrupted;
	}

	tail = find_ext4_extent_tail(eh);
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
        uint64_t key=ext4_fs_tree_check_key(inode_ref,EXT4_TREE_EXTENT);
        uint64_t observed=__atomic_load_n(&block->payload->tree_verified,__ATOMIC_ACQUIRE);
        if (key && observed==key) return EOK;
		if (tail->et_checksum !=
		    to_le32(ext4_ext_block_csum(inode_ref, eh))) {
			ext4_dbg(DEBUG_EXTENT,
				 DBG_WARN "Extent block checksum failed."
					  "Blocknr: %" PRIu64 "\n",
				 pblk);
			return EUCLEAN;
		}
        if (key && observed!=UINT64_MAX)
            (void)__atomic_compare_exchange_n(&block->payload->tree_verified,
                &observed,key,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
	}

	return EOK;

corrupted:
	ext4_dbg(DEBUG_EXTENT, "Bad extents B+ tree block: %s. "
			       "Blocknr: %" PRId64 "\n",
		 error_msg, pblk);
	return EIO;
}

static int read_extent_tree_block(struct ext4_inode_ref *inode_ref,
				  ext4_fsblk_t pblk, int32_t depth,
				  struct ext4_block *bh,
				  uint32_t flags __unused)
{
	COST_PHASE_SCOPE(read_source, 6);
	int err;

	err = ext4_trans_block_get(inode_ref->fs->bdev, bh, pblk);
	if (err != EOK)
		return err;

	err = ext4_ext_check(inode_ref, bh, depth, pblk);
	if (err != EOK)
		goto errout;

	return EOK;
errout:
	/* 块号在分配前写入；只有 get 成功才持有可归还的缓存引用。 */
	ext4_block_set(inode_ref->fs->bdev, bh);

	return err;
}

/*
 * ext4_ext_binsearch_idx:
 * binary search for the closest index of the given block
 * the header must be checked before calling this
 */
static void ext4_ext_binsearch_idx(struct ext4_extent_path *path,
				   ext4_lblk_t block)
{
	struct ext4_extent_header *eh = path->header;
	struct ext4_extent_index *r, *l, *m;

	l = EXT_FIRST_INDEX(eh) + 1;
	r = EXT_LAST_INDEX(eh);
	while (l <= r) {
		m = l + (r - l) / 2;
		if (block < to_le32(m->first_block))
			r = m - 1;
		else
			l = m + 1;
	}

	path->index = l - 1;
}

/*
 * ext4_ext_binsearch:
 * binary search for closest extent of the given block
 * the header must be checked before calling this
 */
static void ext4_ext_binsearch(struct ext4_extent_path *path, ext4_lblk_t block)
{
	struct ext4_extent_header *eh = path->header;
	struct ext4_extent *r, *l, *m;

	if (eh->entries_count == 0) {
		/*
		 * this leaf is empty:
		 * we get such a leaf in split/add case
		 */
		return;
	}

	l = EXT_FIRST_EXTENT(eh) + 1;
	r = EXT_LAST_EXTENT(eh);

	while (l <= r) {
		m = l + (r - l) / 2;
		if (block < to_le32(m->first_block))
			r = m - 1;
		else
			l = m + 1;
	}

	path->extent = l - 1;
}

/* The inode owns the root bytes; no block or mutable path is needed to query it. */
static int ext4_ext_check_root(struct ext4_inode_ref *inode_ref)
{
    struct ext4_extent_header *eh=ext_inode_hdr(inode_ref->inode);
    unsigned depth=ext_depth(inode_ref->inode);
	if (to_le16(eh->magic) != EXT4_EXTENT_MAGIC || depth > EXT4_EXTENT_MAX_DEPTH ||
	    to_le16(eh->max_entries_count) >
	      (sizeof(inode_ref->inode->blocks) - sizeof(*eh)) /
		 sizeof(struct ext4_extent) ||
	    !to_le16(eh->max_entries_count) ||
	    to_le16(eh->entries_count) > to_le16(eh->max_entries_count) ||
	    (depth && !to_le16(eh->entries_count)))
		return EUCLEAN;
    return EOK;
}

bool ext4_extent_small_root(struct ext4_inode_ref *ref, uint32_t limit, uint32_t *group,
                            struct ext4_extent_free_run *run)
{
    struct ext4_extent_header *header = ext_inode_hdr(ref->inode);
    unsigned count = to_le16(header->entries_count);
    if (ext_depth(ref->inode) || count > 1 || ext4_ext_check_root(ref)) return false;

    struct ext4_sblock *sb = ext4_fs_super(ref->fs);
    uint64_t blocks = ext4_inode_get_blocks_count(sb, ref->inode);
    if (!count) {
        if (run) run->count = 0;
        return !blocks;
    }
    struct ext4_extent *extent = EXT_FIRST_EXTENT(header);
    uint32_t length = ext4_ext_get_actual_len(extent);
    ext4_fsblk_t first = ext4_ext_pblock(extent);
    if (extent->first_block || !length || length > limit || !first ||
        first + length > ref->fs->bdev->lg_bcnt ||
        blocks != (uint64_t)length * (ref->fs->bdev->lg_bsize / EXT4_INODE_BLOCK_SIZE))
        return false;
    uint32_t first_group = ext4_balloc_get_bgid_of_block(sb, first);
    if (first_group != ext4_balloc_get_bgid_of_block(sb, first + length - 1)) return false;
    *group = first_group;
    if (run) *run = (struct ext4_extent_free_run){first,length};
    return true;
}

/* The sole extent was checked under the same inode writer when choosing
 * the allocation groups. Its removal cannot shrink a separate tree node. */
int ext4_extent_free_root(struct ext4_inode_ref *ref,const struct ext4_extent_free_run *run)
{
    if (!run->count) return EOK;
    struct ext4_block_group_ref *group=ext4_current_operation(ref->fs)->retiring_group;
    int result = group ? ext4_balloc_retire_extent(ref,group,run->first,run->count) :
        ext4_balloc_free_blocks(ref,run->first,run->count,true);
    if (result) return result;
    struct ext4_extent_header *root = ext_inode_hdr(ref->inode);
    root->entries_count = 0;
    root->max_entries_count = to_le16(ext4_ext_space_root(ref));
    ref->dirty = true;
    return EOK;
}

/* Query borrows only the current tree block. Keep the next sibling's logical
 * boundary as a value before returning its parent; holes need no ancestor path.
 * The caller's inode qualification stabilizes topology across these borrows. */
static int extent_lookup_range(struct ext4_inode_ref *ref,ext4_lblk_t logical,
    uint32_t maximum,struct ext4_inode_block_range *range)
{
    struct ext4_extent_path at={.header=ext_inode_hdr(ref->inode)};
    struct ext4_block held=EXT4_BLOCK_ZERO();
    unsigned depth=ext_depth(ref->inode);
    ext4_lblk_t next=EXT_MAX_BLOCKS;
    int result=ext4_ext_check_root(ref);
    if (result) return result;
    while (depth) {
        if (!at.header->entries_count) {result=EIO;goto Out;}
        ext4_ext_binsearch_idx(&at,logical);
        if (at.index!=EXT_LAST_INDEX(at.header)) next=to_le32(at.index[1].first_block);
        ext4_fsblk_t block=ext4_idx_pblock(at.index);
        if (!block) {result=EUCLEAN;goto Out;}
        if (held.lb_id) {
            result=ext4_block_set(ref->fs->bdev,&held);
            if (result) return result;
        }
        held=(struct ext4_block)EXT4_BLOCK_ZERO();
        result=ext4_block_get(ref->fs->bdev,&held,block);
        if (result) return result;
        at.header=ext_block_hdr(&held);
        result=ext4_ext_check(ref,&held,--depth,block);
        if (result) goto Out;
    }
    ext4_ext_binsearch(&at,logical);
    if (at.extent) {
        uint32_t first=to_le32(at.extent->first_block);
        uint32_t length=ext4_ext_get_actual_len(at.extent);
        if (IN_RANGE(logical,first,length)) {
            range->block=ext4_ext_pblock(at.extent)+logical-first;
            range->count=length-(logical-first);
            range->extent_prefix=logical-first;
            range->unwritten=ext4_ext_is_unwritten(at.extent);
            if (range->count>maximum) range->count=maximum;
            goto Out;
        }
        if (logical<first) next=first;
        else if (at.extent!=EXT_LAST_EXTENT(at.header)) next=to_le32(at.extent[1].first_block);
    }
    range->count=next>logical && next-logical<maximum ? next-logical : maximum;
Out:
    if (held.lb_id) {
        int cleanup=ext4_block_set(ref->fs->bdev,&held);
        if (!result) result=cleanup;
    }
    return result;
}

static int ext4_find_extent(struct ext4_inode_ref *inode_ref, ext4_lblk_t block,
			    struct ext4_extent_path **orig_path, uint32_t flags)
{
	struct ext4_extent_header *eh;
	struct ext4_block bh = EXT4_BLOCK_ZERO();
	ext4_fsblk_t buf_block = 0;
	struct ext4_extent_path *path = *orig_path;
	int32_t depth, ppos = 0;
	int32_t i;
	int ret;

	eh = ext_inode_hdr(inode_ref->inode);
	depth = ext_depth(inode_ref->inode);
	ret = ext4_ext_check_root(inode_ref);
	if (ret) return ret;

	if (path) {
		ext4_ext_drop_refs(inode_ref, path, 0);
		if (depth > path[0].maxdepth) {
			ext4_free(path);
			*orig_path = path = NULL;
		}
	}
	if (!path) {
		int32_t path_depth = depth + 1;
		/* account possible depth increase */
		path = ext4_calloc(1, sizeof(struct ext4_extent_path) *
				     (path_depth + 1));
		if (!path)
			return ENOMEM;
		path[0].maxdepth = path_depth;
	}
	path[0].header = eh;
	path[0].block = bh;

	i = depth;
	/* walk through the tree */
	while (i) {
		ext4_ext_binsearch_idx(path + ppos, block);
		path[ppos].p_block = ext4_idx_pblock(path[ppos].index);
		path[ppos].depth = i;
		path[ppos].extent = NULL;
		buf_block = path[ppos].p_block;

		i--;
		ppos++;
		if (!path[ppos].block.lb_id ||
		    path[ppos].block.lb_id != buf_block) {
			ret = read_extent_tree_block(inode_ref, buf_block, i,
						     &bh, flags);
			if (ret != EOK) {
				goto err;
			}
			if (ppos > depth) {
				ext4_block_set(inode_ref->fs->bdev, &bh);
				ret = EIO;
				goto err;
			}

			eh = ext_block_hdr(&bh);
			path[ppos].block = bh;
			path[ppos].header = eh;
		}
	}

	path[ppos].depth = i;
	path[ppos].extent = NULL;
	path[ppos].index = NULL;

	/* find extent */
	ext4_ext_binsearch(path + ppos, block);
	/* if not an empty leaf */
	if (path[ppos].extent)
		path[ppos].p_block = ext4_ext_pblock(path[ppos].extent);

	*orig_path = path;

	ret = EOK;
	return ret;

err:
	ext4_ext_drop_refs(inode_ref, path, 0);
	ext4_free(path);
	if (orig_path)
		*orig_path = NULL;
	return ret;
}

static void ext4_ext_init_header(struct ext4_inode_ref *inode_ref,
				 struct ext4_extent_header *eh, int32_t depth)
{
	eh->entries_count = 0;
	eh->max_entries_count = to_le16(ext4_ext_max_entries(inode_ref, depth));
	eh->magic = to_le16(EXT4_EXTENT_MAGIC);
	eh->depth = depth;
}

static int ext4_ext_insert_index(struct ext4_inode_ref *inode_ref,
				 struct ext4_extent_path *path, int at,
				 ext4_lblk_t insert_index,
				 ext4_fsblk_t insert_block, bool set_to_ix)
{
	struct ext4_extent_index *ix;
	struct ext4_extent_path *curp = path + at;
	int len, err;
	struct ext4_extent_header *eh;

	if (curp->index && insert_index == to_le32(curp->index->first_block))
		return EIO;

	if (to_le16(curp->header->entries_count) ==
	    to_le16(curp->header->max_entries_count))
		return EIO;

	eh = curp->header;
	if (curp->index == NULL) {
		ix = EXT_FIRST_INDEX(eh);
		curp->index = ix;
	} else if (insert_index > to_le32(curp->index->first_block)) {
		/* insert after */
		ix = curp->index + 1;
	} else {
		/* insert before */
		ix = curp->index;
	}

	if (ix > EXT_MAX_INDEX(eh))
		return EIO;

	len = EXT_LAST_INDEX(eh) - ix + 1;
	ext4_assert(len >= 0);
	if (len > 0)
		memmove(ix + 1, ix, len * sizeof(struct ext4_extent_index));

	ix->first_block = to_le32(insert_index);
	ext4_idx_store_pblock(ix, insert_block);
	eh->entries_count = to_le16(to_le16(eh->entries_count) + 1);

	if (ix > EXT_LAST_INDEX(eh)) {
		err = EIO;
		goto out;
	}

	err = ext4_ext_dirty(inode_ref, curp);

out:
	if (err == EOK && set_to_ix) {
		curp->index = ix;
		curp->p_block = ext4_idx_pblock(ix);
	}
	return err;
}

static int ext4_ext_split_node(struct ext4_inode_ref *inode_ref,
			       struct ext4_extent_path *path, int at,
			       struct ext4_extent *newext,
			       struct ext4_extent_path *npath,
			       bool *ins_right_leaf, int flags)
{
	int i, npath_at, ret;
	ext4_lblk_t insert_index;
	ext4_fsblk_t newblock = 0;
	int depth = ext_depth(inode_ref->inode);
	npath_at = depth - at;

	ext4_assert(at > 0);

	if (path[depth].extent != EXT_MAX_EXTENT(path[depth].header))
		insert_index = path[depth].extent[1].first_block;
	else
		insert_index = newext->first_block;

	for (i = depth; i >= at; i--, npath_at--) {
		struct ext4_block bh = EXT4_BLOCK_ZERO();

		/* FIXME: currently we split at the point after the current
		 * extent. */
		newblock =
		    ext4_ext_new_meta_block(inode_ref, path, newext, &ret, flags);
		if (ret != EOK)
			goto cleanup;

		/*  For write access.*/
		ret = ext4_trans_block_get_noread(inode_ref->fs->bdev, &bh,
						  newblock);
		if (ret != EOK)
			goto cleanup;
		/* cleanup 从此由 npath 归还引用和分配，局部变量不再重复释放。 */
		npath[npath_at].block = bh;
		newblock = 0;

		if (i == depth) {
			/* start copy from next extent */
			int m = EXT_MAX_EXTENT(path[i].header) - path[i].extent;
			struct ext4_extent_header *neh;
			struct ext4_extent *ex;
			neh = ext_block_hdr(&bh);
			ex = EXT_FIRST_EXTENT(neh);
			ext4_ext_init_header(inode_ref, neh, 0);
			if (m) {
				memmove(ex, path[i].extent + 1,
					sizeof(struct ext4_extent) * m);
				neh->entries_count =
				    to_le16(to_le16(neh->entries_count) + m);
				path[i].header->entries_count = to_le16(
				    to_le16(path[i].header->entries_count) - m);
				ret = ext4_ext_dirty(inode_ref, path + i);
				if (ret != EOK)
					goto cleanup;

				npath[npath_at].p_block = ext4_ext_pblock(ex);
				npath[npath_at].extent = ex;
			} else {
				npath[npath_at].p_block = 0;
				npath[npath_at].extent = NULL;
			}

			npath[npath_at].depth = to_le16(neh->depth);
			npath[npath_at].maxdepth = 0;
			npath[npath_at].index = NULL;
			npath[npath_at].header = neh;
		} else {
			int m = EXT_MAX_INDEX(path[i].header) - path[i].index;
			struct ext4_extent_header *neh;
			struct ext4_extent_index *ix;
			neh = ext_block_hdr(&bh);
			ix = EXT_FIRST_INDEX(neh);
			ext4_ext_init_header(inode_ref, neh, depth - i);
			ix->first_block = to_le32(insert_index);
			ext4_idx_store_pblock(ix,
					      npath[npath_at + 1].block.lb_id);
			neh->entries_count = to_le16(1);
			if (m) {
				memmove(ix + 1, path[i].index + 1,
					sizeof(struct ext4_extent) * m);
				neh->entries_count =
				    to_le16(to_le16(neh->entries_count) + m);
				path[i].header->entries_count = to_le16(
				    to_le16(path[i].header->entries_count) - m);
				ret = ext4_ext_dirty(inode_ref, path + i);
				if (ret != EOK)
					goto cleanup;
			}

			npath[npath_at].p_block = ext4_idx_pblock(ix);
			npath[npath_at].depth = to_le16(neh->depth);
			npath[npath_at].maxdepth = 0;
			npath[npath_at].extent = NULL;
			npath[npath_at].index = ix;
			npath[npath_at].header = neh;
		}
		ret = ext4_ext_dirty(inode_ref, npath + npath_at);
		if (ret != EOK) goto cleanup;
	}

	/*
	 * If newext->first_block can be included into the
	 * right sub-tree.
	 */
	if (to_le32(newext->first_block) < insert_index)
		*ins_right_leaf = false;
	else
		*ins_right_leaf = true;

	ret = ext4_ext_insert_index(inode_ref, path, at - 1, insert_index,
				    npath[0].block.lb_id, *ins_right_leaf);

cleanup:
	if (ret != EOK) {
		if (newblock)
			ext4_ext_free_blocks(inode_ref, newblock, 1, 0);

		npath_at = depth - at;
		while (npath_at >= 0) {
			if (npath[npath_at].block.lb_id) {
				newblock = npath[npath_at].block.lb_id;
				ext4_block_set(inode_ref->fs->bdev,
					       &npath[npath_at].block);
				ext4_ext_free_blocks(inode_ref, newblock, 1, 0);
				memset(&npath[npath_at].block, 0,
				       sizeof(struct ext4_block));
			}
			npath_at--;
		}
	}
	return ret;
}

/*
 * ext4_ext_correct_indexes:
 * if leaf gets modified and modified extent is first in the leaf,
 * then we have to correct all indexes above.
 */
static int ext4_ext_correct_indexes(struct ext4_inode_ref *inode_ref,
				    struct ext4_extent_path *path)
{
	struct ext4_extent_header *eh;
	int32_t depth = ext_depth(inode_ref->inode);
	struct ext4_extent *ex;
	uint32_t border;
	int32_t k;
	int err = EOK;

	eh = path[depth].header;
	ex = path[depth].extent;

	if (ex == NULL || eh == NULL)
		return EIO;

	if (depth == 0) {
		/* there is no tree at all */
		return EOK;
	}

	if (ex != EXT_FIRST_EXTENT(eh)) {
		/* we correct tree if first leaf got modified only */
		return EOK;
	}

	k = depth - 1;
	border = path[depth].extent->first_block;
	path[k].index->first_block = border;
	err = ext4_ext_dirty(inode_ref, path + k);
	if (err != EOK)
		return err;

	while (k--) {
		/* change all left-side indexes */
		if (path[k + 1].index != EXT_FIRST_INDEX(path[k + 1].header))
			break;
		path[k].index->first_block = border;
		err = ext4_ext_dirty(inode_ref, path + k);
		if (err != EOK)
			break;
	}

	return err;
}

static inline bool ext4_ext_can_prepend(struct ext4_extent *ex1,
					struct ext4_extent *ex2)
{
    if (ext4_ext_is_unwritten(ex1) != ext4_ext_is_unwritten(ex2)) return false;
	if (ext4_ext_pblock(ex2) + ext4_ext_get_actual_len(ex2) !=
	    ext4_ext_pblock(ex1))
		return 0;

#ifdef AGGRESSIVE_TEST
	if (ext4_ext_get_actual_len(ex1) + ext4_ext_get_actual_len(ex2) > 4)
		return 0;
#else
	if (ext4_ext_is_unwritten(ex1)) {
		if (ext4_ext_get_actual_len(ex1) +
			ext4_ext_get_actual_len(ex2) >
		    EXT_UNWRITTEN_MAX_LEN)
			return 0;
	} else if (ext4_ext_get_actual_len(ex1) + ext4_ext_get_actual_len(ex2) >
		   EXT_INIT_MAX_LEN)
		return 0;
#endif

	if (to_le32(ex2->first_block) + ext4_ext_get_actual_len(ex2) !=
	    to_le32(ex1->first_block))
		return 0;

	return 1;
}

static inline bool ext4_ext_can_append(struct ext4_extent *ex1,
				       struct ext4_extent *ex2)
{
    if (ext4_ext_is_unwritten(ex1) != ext4_ext_is_unwritten(ex2)) return false;
	if (ext4_ext_pblock(ex1) + ext4_ext_get_actual_len(ex1) !=
	    ext4_ext_pblock(ex2))
		return 0;

#ifdef AGGRESSIVE_TEST
	if (ext4_ext_get_actual_len(ex1) + ext4_ext_get_actual_len(ex2) > 4)
		return 0;
#else
	if (ext4_ext_is_unwritten(ex1)) {
		if (ext4_ext_get_actual_len(ex1) +
			ext4_ext_get_actual_len(ex2) >
		    EXT_UNWRITTEN_MAX_LEN)
			return 0;
	} else if (ext4_ext_get_actual_len(ex1) + ext4_ext_get_actual_len(ex2) >
		   EXT_INIT_MAX_LEN)
		return 0;
#endif

	if (to_le32(ex1->first_block) + ext4_ext_get_actual_len(ex1) !=
	    to_le32(ex2->first_block))
		return 0;

	return 1;
}

static int ext4_ext_insert_leaf(struct ext4_inode_ref *inode_ref,
				struct ext4_extent_path *path, int at,
				struct ext4_extent *newext, int flags,
				bool *need_split)
{
	struct ext4_extent_path *curp = path + at;
	struct ext4_extent *ex = curp->extent;
	int len, err, unwritten;
	struct ext4_extent_header *eh;

	*need_split = false;

	if (curp->extent &&
	    to_le32(newext->first_block) == to_le32(curp->extent->first_block))
		return EIO;

	if (!(flags & EXT4_EXT_NO_COMBINE)) {
		if (curp->extent && ext4_ext_can_append(curp->extent, newext)) {
			unwritten = ext4_ext_is_unwritten(curp->extent);
			curp->extent->block_count =
			    to_le16(ext4_ext_get_actual_len(curp->extent) +
				    ext4_ext_get_actual_len(newext));
			if (unwritten)
				ext4_ext_mark_unwritten(curp->extent);

			err = ext4_ext_dirty(inode_ref, curp);
			goto out;
		}

		if (curp->extent &&
		    ext4_ext_can_prepend(curp->extent, newext)) {
			unwritten = ext4_ext_is_unwritten(curp->extent);
			curp->extent->first_block = newext->first_block;
			/* 左并同时移动逻辑、物理起点，保留原右侧块的映射。 */
			ext4_ext_store_pblock(curp->extent, ext4_ext_pblock(newext));
			curp->extent->block_count =
			    to_le16(ext4_ext_get_actual_len(curp->extent) +
				    ext4_ext_get_actual_len(newext));
			if (unwritten)
				ext4_ext_mark_unwritten(curp->extent);

			/* 首叶的边界改变也必须发布到祖先索引。 */
			err = ext4_ext_correct_indexes(inode_ref, path);
			if (err == EOK)
				err = ext4_ext_dirty(inode_ref, curp);
			goto out;
		}
	}

	if (to_le16(curp->header->entries_count) ==
	    to_le16(curp->header->max_entries_count)) {
		err = EIO;
		*need_split = true;
		goto out;
	} else {
		eh = curp->header;
		if (curp->extent == NULL) {
			ex = EXT_FIRST_EXTENT(eh);
			curp->extent = ex;
		} else if (to_le32(newext->first_block) >
			   to_le32(curp->extent->first_block)) {
			/* insert after */
			ex = curp->extent + 1;
		} else {
			/* insert before */
			ex = curp->extent;
		}
	}

	len = EXT_LAST_EXTENT(eh) - ex + 1;
	ext4_assert(len >= 0);
	if (len > 0)
		memmove(ex + 1, ex, len * sizeof(struct ext4_extent));

	if (ex > EXT_MAX_EXTENT(eh)) {
		err = EIO;
		goto out;
	}

	ex->first_block = newext->first_block;
	ex->block_count = newext->block_count;
	ext4_ext_store_pblock(ex, ext4_ext_pblock(newext));
	eh->entries_count = to_le16(to_le16(eh->entries_count) + 1);

	if (ex > EXT_LAST_EXTENT(eh)) {
		err = EIO;
		goto out;
	}

	err = ext4_ext_correct_indexes(inode_ref, path);
	if (err != EOK)
		goto out;
	err = ext4_ext_dirty(inode_ref, curp);

out:
	if (err == EOK) {
		curp->extent = ex;
		curp->p_block = ext4_ext_pblock(ex);
	}

	return err;
}

/*
 * ext4_ext_grow_indepth:
 * implements tree growing procedure:
 * - allocates new block
 * - moves top-level data (index block or leaf) into the new block
 * - initializes new top-level, creating index that points to the
 *   just created block
 */
static int ext4_ext_grow_indepth(struct ext4_inode_ref *inode_ref,
				 uint32_t flags)
{
	struct ext4_extent_header *neh;
	struct ext4_block bh = EXT4_BLOCK_ZERO();
	ext4_fsblk_t newblock, goal = 0;
	int err = EOK;

	/* Try to prepend new index to old one */
	if (ext_depth(inode_ref->inode))
		goal = ext4_idx_pblock(
		    EXT_FIRST_INDEX(ext_inode_hdr(inode_ref->inode)));
	else
		goal = ext4_fs_inode_to_goal_block(inode_ref);

	newblock = ext4_new_meta_blocks(inode_ref, goal, flags, &err);
	if (newblock == 0)
		return err;

	/* # */
	err = ext4_trans_block_get_noread(inode_ref->fs->bdev, &bh, newblock);
	if (err != EOK) {
		ext4_ext_free_blocks(inode_ref, newblock, 1, 0);
		return err;
	}

	/* move top-level index/leaf into new block */
	memmove(bh.data, inode_ref->inode->blocks,
		sizeof(inode_ref->inode->blocks));

	/* set size of new block */
	neh = ext_block_hdr(&bh);
	/* old root could have indexes or leaves
	 * so calculate e_max right way */
	if (ext_depth(inode_ref->inode))
		neh->max_entries_count =
		    to_le16(ext4_ext_space_block_idx(inode_ref));
	else
		neh->max_entries_count =
		    to_le16(ext4_ext_space_block(inode_ref));

	neh->magic = to_le16(EXT4_EXTENT_MAGIC);
	ext4_extent_block_csum_set(inode_ref, neh);

	/* Update top-level index: num,max,pointer */
	neh = ext_inode_hdr(inode_ref->inode);
	neh->entries_count = to_le16(1);
	ext4_idx_store_pblock(EXT_FIRST_INDEX(neh), newblock);
	if (neh->depth == 0) {
		/* Root extent block becomes index block */
		neh->max_entries_count =
		    to_le16(ext4_ext_space_root_idx(inode_ref));
		EXT_FIRST_INDEX(neh)
		    ->first_block = EXT_FIRST_EXTENT(neh)->first_block;
	}
	neh->depth = to_le16(to_le16(neh->depth) + 1);

	ext4_trans_set_block_dirty(bh.buf);
	inode_ref->dirty = true;
	ext4_block_set(inode_ref->fs->bdev, &bh);

	return err;
}

static inline void ext4_ext_replace_path(struct ext4_inode_ref *inode_ref,
					 struct ext4_extent_path *path,
					 struct ext4_extent_path *newpath,
					 int at)
{
	ext4_ext_drop_refs(inode_ref, path + at, 1);
	path[at] = *newpath;
	memset(newpath, 0, sizeof(struct ext4_extent_path));
}

int ext4_ext_insert_extent(struct ext4_inode_ref *inode_ref,
			   struct ext4_extent_path **ppath,
			   struct ext4_extent *newext, int flags)
{
	int depth, level = 0, ret = 0;
	struct ext4_extent_path *path = *ppath;
	struct ext4_extent_path *npath = NULL;
	bool ins_right_leaf = false;
	bool need_split;

again:
	depth = ext_depth(inode_ref->inode);
	ret = ext4_ext_insert_leaf(inode_ref, path, depth, newext, flags,
				   &need_split);
	if (ret == EIO && need_split == true) {
		int i;
		for (i = depth, level = 0; i >= 0; i--, level++)
			if (EXT_HAS_FREE_INDEX(path + i))
				break;

		/* Do we need to grow the tree? */
		if (i < 0) {
			if (depth == EXT4_EXTENT_MAX_DEPTH) {
				ret = EFBIG;
				goto out;
			}
			ret = ext4_ext_grow_indepth(inode_ref, flags);
			if (ret != EOK)
				goto out;

			ret = ext4_find_extent(
			    inode_ref, to_le32(newext->first_block), ppath, 0);
			if (ret != EOK)
				goto out;

			path = *ppath;
			/*
			 * After growing the tree, there should be free space in
			 * the only child node of the root.
			 */
			level--;
			depth++;
		}

		i = depth - (level - 1);
		/* We split from leaf to the i-th node */
		if (level > 0) {
			npath = ext4_calloc(1, sizeof(struct ext4_extent_path) *
					      (level));
			if (!npath) {
				ret = ENOMEM;
				goto out;
			}
			ret = ext4_ext_split_node(inode_ref, path, i, newext,
						  npath, &ins_right_leaf, flags);
			if (ret != EOK)
				goto out;

			while (--level >= 0) {
				if (ins_right_leaf)
					ext4_ext_replace_path(inode_ref, path,
							      &npath[level],
							      i + level);
				else if (npath[level].block.lb_id)
					ext4_ext_drop_refs(inode_ref,
							   npath + level, 1);
			}
		}
		goto again;
	}

out:
	if (ret != EOK) {
		if (path)
			ext4_ext_drop_refs(inode_ref, path, 0);

		while (--level >= 0 && npath) {
			if (npath[level].block.lb_id) {
				ext4_fsblk_t block = npath[level].block.lb_id;
				ext4_ext_free_blocks(inode_ref, block, 1, 0);
				ext4_ext_drop_refs(inode_ref, npath + level, 1);
			}
		}
	}
	if (npath)
		ext4_free(npath);

	return ret;
}

static int ext4_ext_remove_blocks(struct ext4_inode_ref *inode_ref,
				   struct ext4_extent *ex, ext4_lblk_t from,
				   ext4_lblk_t to)
{
	ext4_lblk_t len = to - from + 1;
	ext4_lblk_t num;
	ext4_fsblk_t start;
	num = from - to_le32(ex->first_block);
	start = ext4_ext_pblock(ex) + num;
	ext4_dbg(DEBUG_EXTENT,
		 "Freeing %" PRIu32 " at %" PRIu64 ", %" PRIu32 "\n", from,
		 start, len);

	return ext4_ext_free_blocks(inode_ref, start, len, true);
}

static int ext4_ext_remove_idx(struct ext4_inode_ref *inode_ref,
			       struct ext4_extent_path *path, int32_t depth)
{
	int err = EOK;
	int32_t i = depth;
	ext4_fsblk_t leaf;

	/* free index block */
	leaf = ext4_idx_pblock(path[i].index);

	if (path[i].index != EXT_LAST_INDEX(path[i].header)) {
		ptrdiff_t len = EXT_LAST_INDEX(path[i].header) - path[i].index;
		memmove(path[i].index, path[i].index + 1,
			len * sizeof(struct ext4_extent_index));
	}

	path[i].header->entries_count =
	    to_le16(to_le16(path[i].header->entries_count) - 1);
	err = ext4_ext_dirty(inode_ref, path + i);
	if (err != EOK)
		return err;

	ext4_dbg(DEBUG_EXTENT, "IDX: Freeing %" PRIu32 " at %" PRIu64 ", %d\n",
		 to_le32(path[i].index->first_block), leaf, 1);
	err = ext4_ext_free_blocks(inode_ref, leaf, 1, 0);
	if (err != EOK) return err;

	/*
	 * We may need to correct the paths after the first extents/indexes in
	 * a node being modified.
	 *
	 * We do not need to consider whether there's any extents presenting or
	 * not, as garbage will be cleared soon.
	 */
	while (i > 0) {
		if (path[i].index != EXT_FIRST_INDEX(path[i].header))
			break;

		path[i - 1].index->first_block = path[i].index->first_block;
		err = ext4_ext_dirty(inode_ref, path + i - 1);
		if (err != EOK)
			break;

		i--;
	}
	return err;
}

static int ext4_ext_remove_leaf(struct ext4_inode_ref *inode_ref,
				struct ext4_extent_path *path, ext4_lblk_t from,
				ext4_lblk_t to, const struct ext4_extent_free_run *run)
{

	int32_t depth = ext_depth(inode_ref->inode);
	struct ext4_extent *ex = path[depth].extent;
	struct ext4_extent *start_ex, *ex2 = NULL;
	struct ext4_extent_header *eh = path[depth].header;
	int32_t len;
	int err = EOK;
	uint16_t new_entries;

	start_ex = ex;
	new_entries = to_le16(eh->entries_count);
	if (run) {
		err = ext4_ext_free_blocks(inode_ref, run->first, run->count, true);
		if (err != EOK) return err;
	}
	while (ex <= EXT_LAST_EXTENT(path[depth].header) &&
	       to_le32(ex->first_block) <= to) {
		int32_t new_len = 0;
		int unwritten;
		ext4_lblk_t start, new_start;
		ext4_fsblk_t newblock;
		new_start = start = to_le32(ex->first_block);
		len = ext4_ext_get_actual_len(ex);
		newblock = ext4_ext_pblock(ex);
		/*
		 * The 1st case:
		 *   The position that we start truncation is inside the range of an
		 *   extent. Here we should calculate the new length of that extent and
		 *   may start the removal from the next extent.
		 */
		if (start < from) {
			len -= from - start;
			new_len = from - start;
			start = from;
			start_ex++;
		} else {
			/*
			 * The second case:
			 *   The last block to be truncated is inside the range of an
			 *   extent. We need to calculate the new length and the new
			 *   start of the extent.
			 */
			if (start + len - 1 > to) {
				new_len = start + len - 1 - to;
				len -= new_len;
				new_start = to + 1;
				newblock += to + 1 - start;
				ex2 = ex;
			}
		}

		if (!run) {
			err = ext4_ext_remove_blocks(inode_ref, ex, start, start + len - 1);
			if (err != EOK) return err;
		}
		/*
		 * Set the first block of the extent if it is presented.
		 */
		ex->first_block = to_le32(new_start);

		/*
		 * If the new length of the current extent we are working on is
		 * zero, remove it.
		 */
		if (!new_len)
			new_entries--;
		else {
			unwritten = ext4_ext_is_unwritten(ex);
			ex->block_count = to_le16(new_len);
			ext4_ext_store_pblock(ex, newblock);
			if (unwritten)
				ext4_ext_mark_unwritten(ex);
		}

		ex += 1;
	}

	if (ex2 == NULL)
		ex2 = ex;

	/*
	 * Move any remaining extents to the starting position of the node.
	 */
	if (ex2 <= EXT_LAST_EXTENT(eh))
		memmove(start_ex, ex2, (EXT_LAST_EXTENT(eh) - ex2 + 1) *
					   sizeof(struct ext4_extent));

	eh->entries_count = to_le16(new_entries);
	err = ext4_ext_dirty(inode_ref, path + depth);
	if (err != EOK) return err;

	/*
	 * If the extent pointer is pointed to the first extent of the node, and
	 * there's still extents presenting, we may need to correct the indexes
	 * of the paths.
	 */
	if (path[depth].extent == EXT_FIRST_EXTENT(eh) && eh->entries_count) {
		err = ext4_ext_correct_indexes(inode_ref, path);
		if (err != EOK)
			return err;
	}

	/* if this leaf is free, then we should
	 * remove it from index block above */
	if (eh->entries_count == 0 && path[depth].block.lb_id)
		err = ext4_ext_remove_idx(inode_ref, path, depth - 1);
	else if (depth > 0)
		path[depth - 1].index++;

	return err;
}

/*
 * Check if there's more to remove at a specific level.
 */
static bool ext4_ext_more_to_rm(struct ext4_extent_path *path, ext4_lblk_t to)
{
	if (!to_le16(path->header->entries_count))
		return false;

	if (path->index > EXT_LAST_INDEX(path->header))
		return false;

	if (to_le32(path->index->first_block) > to)
		return false;

	return true;
}

static ext4_lblk_t
ext4_ext_next_allocated_block(struct ext4_extent_path *path);

/* Takes ownership of any prepared path, which may already cover from. */
static int ext4_extent_remove_space_path(struct ext4_inode_ref *inode_ref,
    ext4_lblk_t from, ext4_lblk_t to, struct ext4_extent_path *path,
    bool at_start, const struct ext4_extent_free_run *run)
{
	int ret = EOK;
	int32_t depth = ext_depth(inode_ref->inode);
	int32_t i;

	if (!at_start) {
		ret = ext4_find_extent(inode_ref, from, &path, 0);
		if (ret != EOK)
			goto out;
	}

	if (!path[depth].extent) {
		ret = EOK;
		goto out;
	}

	bool in_range = IN_RANGE(from, to_le32(path[depth].extent->first_block),
				 ext4_ext_get_actual_len(path[depth].extent));

	if (!in_range) {
		ext4_lblk_t next;
		ext4_lblk_t extent_start =
		    to_le32(path[depth].extent->first_block);

		if (from < extent_start)
			next = extent_start;
		else
			next = ext4_ext_next_allocated_block(path);

		if (next == EXT_MAX_BLOCKS || next > to) {
			ret = EOK;
			goto out;
		}

		/* Restart at the first extent after the hole. This is needed when
		 * the next extent lives in another leaf as well as when it is in
		 * the current leaf. */
		from = next;
		ret = ext4_find_extent(inode_ref, from, &path, 0);
		if (ret != EOK)
			goto out;

		if (!path[depth].extent ||
		    !IN_RANGE(from,
			      to_le32(path[depth].extent->first_block),
			      ext4_ext_get_actual_len(path[depth].extent))) {
			ret = EIO;
			goto out;
		}
	}

	/* If we do remove_space inside the range of an extent */
	if ((to_le32(path[depth].extent->first_block) < from) &&
	    (to < to_le32(path[depth].extent->first_block) +
		      ext4_ext_get_actual_len(path[depth].extent) - 1)) {

		struct ext4_extent *ex = path[depth].extent, newex;
        uint16_t original_count = ex->block_count;
		int unwritten = ext4_ext_is_unwritten(ex);
		ext4_lblk_t ee_block = to_le32(ex->first_block);
		int32_t len = ext4_ext_get_actual_len(ex);
		ext4_fsblk_t newblock = to + 1 - ee_block + ext4_ext_pblock(ex);
        ext4_fsblk_t removed = from - ee_block + ext4_ext_pblock(ex);

		ex->block_count = to_le16(from - ee_block);
		if (unwritten)
			ext4_ext_mark_unwritten(ex);

        ret = ext4_ext_dirty(inode_ref, path + depth);
        if (ret != EOK) {
            ex->block_count = original_count;
            goto out;
        }

		newex.first_block = to_le32(to + 1);
		newex.block_count = to_le16(ee_block + len - 1 - to);
		ext4_ext_store_pblock(&newex, newblock);
		if (unwritten)
			ext4_ext_mark_unwritten(&newex);

		ret = ext4_ext_insert_extent(inode_ref, &path, &newex, 0);
        if (ret != EOK) {
            /* Tree growth can move the shortened left extent to another leaf.
             * Restore its encoded length, including unwritten state, before
             * returning the insertion error; bitmap ownership is unchanged. */
            int restore = ext4_find_extent(inode_ref, ee_block, &path, 0);
            if (restore == EOK) {
                depth = ext_depth(inode_ref->inode);
                ex = path[depth].extent;
                if (!ex || to_le32(ex->first_block) != ee_block) restore = EIO;
                else {
                    ex->block_count = original_count;
                    restore = ext4_ext_dirty(inode_ref, path + depth);
                }
            }
            if (restore) ret = restore;
            goto out;
        }
        /* Splitting preserves both neighbors; the removed middle still owns
         * bitmap bits until it is explicitly freed after successful insertion. */
        if (ret == EOK)
            ret = ext4_ext_free_blocks(inode_ref, removed, to - from + 1, true);
		goto out;
	}

	i = depth;
	while (i >= 0) {
		if (i == depth) {
			struct ext4_extent_header *eh;
			struct ext4_extent *first_ex, *last_ex;
			ext4_lblk_t leaf_from, leaf_to;
			eh = path[i].header;
			ext4_assert(to_le16(eh->entries_count) > 0);
			first_ex = EXT_FIRST_EXTENT(eh);
			last_ex = EXT_LAST_EXTENT(eh);
			leaf_from = to_le32(first_ex->first_block);
			leaf_to = to_le32(last_ex->first_block) +
				  ext4_ext_get_actual_len(last_ex) - 1;
			if (leaf_from < from)
				leaf_from = from;

			if (leaf_to > to)
				leaf_to = to;

			ret = ext4_ext_remove_leaf(inode_ref, path, leaf_from, leaf_to, run);
			run = NULL;
			if (ret != EOK) goto out;
			ext4_ext_drop_refs(inode_ref, path + i, 0);
			i--;
			continue;
		}

		struct ext4_extent_header *eh;
		eh = path[i].header;
		if (ext4_ext_more_to_rm(path + i, to)) {
			struct ext4_block bh = EXT4_BLOCK_ZERO();
			if (path[i + 1].block.lb_id)
				ext4_ext_drop_refs(inode_ref, path + i + 1, 0);

			ret = read_extent_tree_block(
			    inode_ref, ext4_idx_pblock(path[i].index),
			    depth - i - 1, &bh, 0);
			if (ret != EOK)
				goto out;

			path[i].p_block = ext4_idx_pblock(path[i].index);
			path[i + 1].block = bh;
			path[i + 1].header = ext_block_hdr(&bh);
			path[i + 1].depth = depth - i - 1;
			if (i + 1 == depth)
				path[i + 1].extent =
				    EXT_FIRST_EXTENT(path[i + 1].header);
			else
				path[i + 1].index =
				    EXT_FIRST_INDEX(path[i + 1].header);

			i++;
		} else {
			if (i > 0) {
				/*
				 * Garbage entries will finally be cleared here.
				 */
				if (!eh->entries_count)
					ret = ext4_ext_remove_idx(inode_ref,
								  path, i - 1);
				else
					path[i - 1].index++;
			}

			/* 索引修改已更新校验和，降层前按旧路径归还引用。 */
			if (i)
				ext4_ext_drop_refs(inode_ref, path + i, true);

			i--;
		}
	}

	/* TODO: flexible tree reduction should be here */
	if (path->header->entries_count == 0) {
		/*
		 * truncate to zero freed all the tree,
		 * so we need to correct eh_depth
		 */
		ext_inode_hdr(inode_ref->inode)->depth = 0;
		ext_inode_hdr(inode_ref->inode)->max_entries_count =
		    to_le16(ext4_ext_space_root(inode_ref));
		ret = ext4_ext_dirty(inode_ref, path);
	}

out:
	ext4_ext_drop_refs(inode_ref, path, 0);
	ext4_free(path);
	return ret;
}

int ext4_extent_remove_space(struct ext4_inode_ref *inode_ref, ext4_lblk_t from,
                            ext4_lblk_t to)
{
    return ext4_extent_remove_space_path(inode_ref, from, to, NULL, false, NULL);
}

#define EXT4_RECLAIM_EXTENT_RUN 256U

int ext4_extent_remove_tail(struct ext4_inode_ref *inode_ref, uint64_t keep,
    uint32_t window, bool *expanded, bool *done)
{
    struct ext4_extent_path root = {.header = ext_inode_hdr(inode_ref->inode)};
    struct ext4_extent_path *path = NULL;
    bool single_root = !root.header->depth && to_le16(root.header->entries_count) <= 1;
    int result;
    if (single_root) {
        /* Removing the end of the sole inode-resident extent cannot split
         * the tree. The writable inode already owns the whole path. */
        result = ext4_ext_check_root(inode_ref);
        path = &root;
        if (root.header->entries_count) root.extent = EXT_FIRST_EXTENT(root.header);
    } else {
        result = ext4_find_extent(inode_ref, EXT_MAX_BLOCKS, &path, 0);
    }
    if (result != EOK) return result;

    struct ext4_extent_path *leaf = path + ext_depth(inode_ref->inode);
    struct ext4_extent *extent = leaf->extent;
    if (!extent) { *done = true; goto Release; }
    uint32_t length = ext4_ext_get_actual_len(extent);
    uint64_t start = to_le32(extent->first_block);
    uint64_t end = start + length;
    if (!length || end - 1 > EXT_MAX_BLOCKS) { result = EUCLEAN; goto Release; }
    if (end <= keep) { *done = true; goto Release; }

    uint64_t first = end > window ? end - window : 0;
    if (first < keep) first = keep;
    bool at_start = first >= start;
    struct ext4_extent_free_run released;
    const struct ext4_extent_free_run *run = NULL;
    if (expanded && first > keep) {
        struct ext4_fs *fs = inode_ref->fs;
        ext4_fsblk_t physical_end = ext4_ext_pblock(extent) + length;
        if (physical_end > fs->bdev->lg_bcnt) { result = EUCLEAN; goto Release; }
        uint32_t width = ext4_fs_addr_to_idx_bg(ext4_fs_super(fs), physical_end - 1) + 1;
        if (width > EXT4_RECLAIM_EXTENT_RUN) width = EXT4_RECLAIM_EXTENT_RUN;
        uint64_t lower = end > width ? end - width : 0;
        if (lower < keep) lower = keep;
        /* The accepted file size excludes this suffix. Coalesce adjacent
         * physical ranges in the same leaf and block group before the
         * transaction updates their common allocation bitmap. */
        uint64_t candidate = start;
        while (candidate > lower && extent > EXT_FIRST_EXTENT(leaf->header)) {
            struct ext4_extent *previous = extent - 1;
            uint64_t previous_start = to_le32(previous->first_block);
            uint32_t previous_length = ext4_ext_get_actual_len(previous);
            if (!previous_length || previous_start + previous_length != candidate ||
                ext4_ext_pblock(previous) + previous_length != physical_end - (end - candidate))
                break;
            candidate = previous_start;
            extent = previous;
        }
        if (candidate < lower) candidate = lower;
        if (candidate < first) {
            first = candidate;
            leaf->extent = extent;
            at_start = true;
            released = (struct ext4_extent_free_run){
                .first = physical_end - (end - first), .count = end - first};
            run = &released;
            *expanded = true;
        }
    }

    if (single_root) {
        uint64_t from = first < start ? start : first;
        result = ext4_ext_remove_leaf(inode_ref, &root, (ext4_lblk_t)from,
            (ext4_lblk_t)(end - 1), run);
        if (result == EOK && !root.header->entries_count)
            root.header->max_entries_count = to_le16(ext4_ext_space_root(inode_ref));
    } else {
        /* The highest extent already owns the writable path. A wider
         * logical window can reuse the allocation for its rewalk. */
        result = ext4_extent_remove_space_path(inode_ref, (ext4_lblk_t)first,
            (ext4_lblk_t)(end - 1), path, at_start, run);
    }
    if (result == EOK && (first == keep || (single_root && !root.header->entries_count)))
        *done = true;
    return result;

Release:
    if (!single_root) {
        ext4_ext_drop_refs(inode_ref, path, 0);
        ext4_free(path);
    }
    return result;
}

static int ext4_ext_split_extent_at(struct ext4_inode_ref *inode_ref,
				    struct ext4_extent_path **ppath,
				    ext4_lblk_t split, uint32_t split_flag)
{
	struct ext4_extent *ex, newex;
	ext4_fsblk_t newblock;
	ext4_lblk_t ee_block;
	int32_t ee_len;
	int32_t depth = ext_depth(inode_ref->inode);
	int err = EOK;
    uint16_t original_count;

	ex = (*ppath)[depth].extent;
    original_count = ex->block_count;
	ee_block = to_le32(ex->first_block);
	ee_len = ext4_ext_get_actual_len(ex);
	newblock = split - ee_block + ext4_ext_pblock(ex);

	if (split == ee_block) {
		/*
		 * case b: block @split is the block that the extent begins with
		 * then we just change the state of the extent, and splitting
		 * is not needed.
		 */
		if (split_flag & EXT4_EXT_MARK_UNWRIT2)
			ext4_ext_mark_unwritten(ex);
		else
			ext4_ext_mark_initialized(ex);

		err = ext4_ext_dirty(inode_ref, *ppath + depth);
		goto out;
	}

	ex->block_count = to_le16(split - ee_block);
	if (split_flag & EXT4_EXT_MARK_UNWRIT1)
		ext4_ext_mark_unwritten(ex);

	err = ext4_ext_dirty(inode_ref, *ppath + depth);
	if (err != EOK)
		goto out;

	newex.first_block = to_le32(split);
	newex.block_count = to_le16(ee_len - (split - ee_block));
	ext4_ext_store_pblock(&newex, newblock);
	if (split_flag & EXT4_EXT_MARK_UNWRIT2)
		ext4_ext_mark_unwritten(&newex);
	err = ext4_ext_insert_extent(inode_ref, ppath, &newex,
				     EXT4_EXT_NO_COMBINE);
	if (err != EOK)
		goto restore_extent_len;

out:
	return err;
restore_extent_len:;
    /* Failed insertion can grow the tree and release the old leaf. Re-select
     * its current owner before restoring the extent, including unwritten state. */
    int restore_error = ext4_find_extent(inode_ref, ee_block, ppath, 0);
    if (restore_error == EOK) {
        depth = ext_depth(inode_ref->inode);
        ex = (*ppath)[depth].extent;
        if (!ex || to_le32(ex->first_block) != ee_block) return EIO;
        ex->block_count = original_count;
        restore_error = ext4_ext_dirty(inode_ref, *ppath + depth);
    }
    /* A successful local repair still returns the insertion failure so the
     * journal caller aborts every metadata change in the enclosing operation. */
    return restore_error ? restore_error : err;
}

static int ext4_ext_convert_to_initialized(struct ext4_inode_ref *inode_ref,
					   struct ext4_extent_path **ppath,
					   ext4_lblk_t split, uint32_t blocks)
{
	int32_t depth = ext_depth(inode_ref->inode), err = EOK;
	struct ext4_extent *ex = (*ppath)[depth].extent;

	ext4_assert(to_le32(ex->first_block) <= split);

	if (split + blocks ==
	    to_le32(ex->first_block) + ext4_ext_get_actual_len(ex)) {
		/* split and initialize right part */
		err = ext4_ext_split_extent_at(inode_ref, ppath, split,
					       EXT4_EXT_MARK_UNWRIT1);
	} else if (to_le32(ex->first_block) == split) {
		/* split and initialize left part */
		err = ext4_ext_split_extent_at(inode_ref, ppath, split + blocks,
					       EXT4_EXT_MARK_UNWRIT2);
	} else {
		/* split 1 extent to 3 and initialize the 2nd */
		err = ext4_ext_split_extent_at(inode_ref, ppath, split + blocks,
					       EXT4_EXT_MARK_UNWRIT1 |
						   EXT4_EXT_MARK_UNWRIT2);
        /* Insertion leaves the path on the newly inserted right extent.
         * Re-select the left extent before splitting the initialized middle. */
        if (err == EOK)
            err = ext4_find_extent(inode_ref, split, ppath, 0);
		if (err == EOK) {
			err = ext4_ext_split_extent_at(inode_ref, ppath, split,
						       EXT4_EXT_MARK_UNWRIT1);
		}
	}

	return err;
}

static ext4_lblk_t ext4_ext_next_allocated_block(struct ext4_extent_path *path)
{
	int32_t depth;

	depth = path->depth;

	if (depth == 0 && path->extent == NULL)
		return EXT_MAX_BLOCKS;

	while (depth >= 0) {
		if (depth == path->depth) {
			/* leaf */
			if (path[depth].extent &&
			    path[depth].extent !=
				EXT_LAST_EXTENT(path[depth].header))
				return to_le32(
				    path[depth].extent[1].first_block);
		} else {
			/* index */
			if (path[depth].index !=
			    EXT_LAST_INDEX(path[depth].header))
				return to_le32(
				    path[depth].index[1].first_block);
		}
		depth--;
	}

	return EXT_MAX_BLOCKS;
}

static int ext4_ext_zero_unwritten_range(struct ext4_inode_ref *inode_ref,
					 ext4_fsblk_t block,
					 uint32_t blocks_count)
{
	int err = EOK;
	uint32_t i;
	uint32_t block_size = ext4_sb_get_block_size(ext4_fs_super(inode_ref->fs));
	for (i = 0; i < blocks_count; i++) {
        /* These are file bytes, not journal metadata. The data version may be
         * replaced by the caller's stable write in this same conversion. */
        err = ext4_trans_write_data(inode_ref->fs->bdev, block + i,
            0, NULL, block_size, true, NULL);
        if (err != EOK) break;
	}
	return err;
}

/* Allocation is already owned by this unwritten extent. If splitting needs
 * unavailable metadata space, persist zeros before publishing the whole extent
 * as initialized. Direct writes use one block of scratch instead of retaining
 * a potentially 128 MiB zero version in the journal operation. An abort still
 * exposes only the original unwritten zeros; initialized neighbors are untouched. */
static int ext4_ext_initialize_unsplit(struct ext4_inode_ref *inode_ref,
    struct ext4_extent_path **path, ext4_lblk_t iblock, uint32_t blocks, bool written)
{
    struct ext4_fs *fs = inode_ref->fs;
    if (fs->jbd_journal && fs->jbd_journal->error) return fs->jbd_journal->error;
    if (ext4_current_trans(fs) && ext4_current_trans(fs)->error) return ext4_current_trans(fs)->error;
    int r = ext4_find_extent(inode_ref, iblock, path, 0);
    if (r != EOK) return r;
    unsigned depth = ext_depth(inode_ref->inode);
    struct ext4_extent *ex = (*path)[depth].extent;
    if (!ex || !ext4_ext_is_unwritten(ex)) return EIO;
    ext4_lblk_t first = to_le32(ex->first_block);
    uint32_t count = ext4_ext_get_actual_len(ex);
    if (iblock < first || iblock - first >= count || blocks > count - (iblock - first)) return EIO;
    uint32_t block_size = fs->bdev->lg_bsize;
    void *zeros = ext4_calloc(1, block_size);
    if (!zeros) return ENOMEM;
    ext4_fsblk_t physical = ext4_ext_pblock(ex);
    uint32_t first_written = written ? iblock - first : count;
    for (uint32_t i = 0; i < count; i++) {
        if (i == first_written) {
            i += blocks - 1;
            continue;
        }
        r = ext4_blocks_set_direct(fs->bdev, zeros, physical + i, 1);
        if (r != EOK) break;
    }
    if (written) {
        ext4_bcache_invalidate_lba(fs->bdev->bc, physical, first_written);
        uint32_t tail = first_written + blocks;
        ext4_bcache_invalidate_lba(fs->bdev->bc, physical + tail, count - tail);
    }
    ext4_free(zeros);
    if (r == EOK) r = ext4_blockdev_flush(fs->bdev);
    if (r != EOK) return r;
    ext4_ext_mark_initialized(ex);
    return ext4_ext_dirty(inode_ref, *path + depth);
}

__unused static void print_path(struct ext4_extent_path *path)
{
	int32_t i = path->depth;
	while (i >= 0) {

		ptrdiff_t a =
		    (path->extent)
			? (path->extent - EXT_FIRST_EXTENT(path->header))
			: 0;
		ptrdiff_t b =
		    (path->index)
			? (path->index - EXT_FIRST_INDEX(path->header))
			: 0;

		(void)a;
		(void)b;
		ext4_dbg(DEBUG_EXTENT,
			 "depth %" PRId32 ", p_block: %" PRIu64 ","
			 "p_ext offset: %td, p_idx offset: %td\n",
			 i, path->p_block, a, b);
		i--;
		path++;
	}
}

static int extent_get_range(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
    uint32_t max_blocks, bool create, bool reserve, uint32_t overwritten_blocks,
    struct ext4_inode_block_range *range)
{
	struct ext4_extent_path *path = NULL;
	struct ext4_extent newex, *ex;
	ext4_fsblk_t goal;
	int err = EOK;
	int32_t depth;
	uint32_t allocated = 0;
	ext4_lblk_t next;
	ext4_fsblk_t newblock;

	if (!range || !max_blocks) return EINVAL;
    *range = (struct ext4_inode_block_range){0};
    if (iblock >= EXT_MAX_BLOCKS) return EFBIG;
    if (max_blocks > EXT_MAX_BLOCKS - iblock) {
        max_blocks = EXT_MAX_BLOCKS - iblock;
    }

    err = extent_lookup_range(inode_ref,iblock,max_blocks,range);
    if (err || !create || (range->block && (!range->unwritten || reserve))) return err;
    if (range->unwritten && overwritten_blocks && !ext4_current_trans(inode_ref->fs)) {
        if (range->count > overwritten_blocks) range->count = overwritten_blocks;
        return EOK;
    }
    *range = (struct ext4_inode_block_range){0};

	/* Only allocation or unwritten conversion needs a mutable ancestor path. */
	err = ext4_find_extent(inode_ref, iblock, &path, 0);
	if (err != EOK) {
		path = NULL;
		goto out2;
	}

	depth = ext_depth(inode_ref->inode);

	/*
	 * consistent leaf must not be empty
	 * this situations is possible, though, _during_ tree modification
	 * this is why assert can't be put in ext4_ext_find_extent()
	 */
	ex = path[depth].extent;
	if (ex) {
		ext4_lblk_t ee_block = to_le32(ex->first_block);
		ext4_fsblk_t ee_start = ext4_ext_pblock(ex);
		uint16_t ee_len = ext4_ext_get_actual_len(ex);
		/* if found exent covers block, simple return it */
		if (IN_RANGE(iblock, ee_block, ee_len)) {
			/* number of remain blocks in the extent */
			allocated = ee_len - (iblock - ee_block);

			if (!ext4_ext_is_unwritten(ex)) {
				newblock = iblock - ee_block + ee_start;
				goto out;
			}

			if (!create || reserve) {
                range->unwritten = true;
                newblock = iblock - ee_block + ee_start;
				goto out;
			}

			uint32_t zero_range;
			zero_range = allocated;
			if (zero_range > max_blocks)
				zero_range = max_blocks;

			newblock = iblock - ee_block + ee_start;
			/* Complete payloads in this operation order the converted
			 * prefix. Partial blocks still need their original zeros. */
			uint32_t skip = overwritten_blocks < zero_range ? overwritten_blocks : zero_range;
			err = ext4_ext_zero_unwritten_range(inode_ref, newblock + skip,
							    zero_range - skip);
			if (err != EOK)
				goto out2;

			err = ext4_ext_convert_to_initialized(
			    inode_ref, &path, iblock, zero_range);
            if (err == ENOSPC)
                err = ext4_ext_initialize_unsplit(inode_ref, &path, iblock, zero_range, false);
			if (err != EOK)
				goto out2;

			goto out;
		}
	}

	/*
	 * requested block isn't allocated yet
	 * we couldn't try to create block if create flag is zero
	 */
	if (!create) {
        next = ex && iblock < to_le32(ex->first_block) ?
            to_le32(ex->first_block) : ext4_ext_next_allocated_block(path);
        allocated = next > iblock ? next - iblock : max_blocks;
        if (next == EXT_MAX_BLOCKS) allocated = max_blocks;
        newblock = 0;
        goto out;
    }

	/* find next allocated block so that we know how many
	 * blocks we can allocate without ovelapping next extent */
	next = ex && iblock < to_le32(ex->first_block) ?
        to_le32(ex->first_block) : ext4_ext_next_allocated_block(path);
	allocated = next - iblock;
	if (allocated > max_blocks)
		allocated = max_blocks;
    uint32_t maximum = reserve ? EXT_UNWRITTEN_MAX_LEN : EXT_INIT_MAX_LEN;
    if (allocated > maximum) allocated = maximum;

	/* allocate new block */
	goal = ext4_ext_find_goal(inode_ref, path, iblock);
	struct ext4_operation *operation=ext4_current_operation(inode_ref->fs);
	bool file_data=operation && operation->trans && operation->trans->journal->grouped &&
	    !reserve && ext4_inode_is_type(ext4_fs_super(inode_ref->fs),
	        inode_ref->inode, EXT4_INODE_MODE_FILE);
	if (file_data)
		operation->append_allocation=ex && next==EXT_MAX_BLOCKS &&
		    iblock==(uint64_t)to_le32(ex->first_block)+ext4_ext_get_actual_len(ex);
	err = ext4_balloc_alloc_blocks(inode_ref, goal, allocated, &newblock, &allocated);
	if (file_data) operation->append_allocation=false;
	if (!newblock)
		goto out2;

	/* try to insert new extent into found leaf and return */
	newex.first_block = to_le32(iblock);
	ext4_ext_store_pblock(&newex, newblock);
	newex.block_count = to_le16(allocated);
    if (reserve) ext4_ext_mark_unwritten(&newex);
	err = ext4_ext_insert_extent(inode_ref, &path, &newex, reserve ? 0 : EXT4_EXT_INSERT_DATA);
	if (err != EOK) {
		/* Private journal mappings and allocation claims are discarded on
		 * abort. An exclusive free here could obscure the original failure. */
		if (!ext4_current_trans(inode_ref->fs)) {
			int cleanup = ext4_ext_free_blocks(inode_ref, ext4_ext_pblock(&newex),
					 ext4_ext_get_actual_len(&newex), 0);
			if (cleanup) err = cleanup;
		}
		goto out2;
	}

	/* previous routine could use block we allocated */
	newblock = ext4_ext_pblock(&newex);
	if (file_data && newblock+allocated>operation->trans->file_allocation_end)
		operation->trans->file_allocation_end=newblock+allocated;
    range->allocated = true;
    range->unwritten = reserve;

out:
	if (allocated > max_blocks)
		allocated = max_blocks;

	range->block = newblock;
    range->count = allocated;

out2:
	if (path) {
		ext4_ext_drop_refs(inode_ref, path, 0);
		ext4_free(path);
	}

	return err;
}
int ext4_extent_get_range(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
    uint32_t max_blocks, bool create, struct ext4_inode_block_range *range)
{
    return extent_get_range(inode_ref, iblock, max_blocks, create, false, 0, range);
}

int ext4_extent_write_range(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
    uint32_t max_blocks, uint32_t overwritten_blocks, struct ext4_inode_block_range *range)
{
    return extent_get_range(inode_ref, iblock, max_blocks, true, false, overwritten_blocks, range);
}

int ext4_extent_complete_write(struct ext4_inode_ref *ref, ext4_lblk_t first,
    ext4_fsblk_t physical, uint32_t blocks)
{
    struct ext4_extent_path *path = NULL;
    int result = ext4_find_extent(ref, first, &path, 0);
    if (result) return result;
    struct ext4_extent *extent = path[ext_depth(ref->inode)].extent;
    if (!extent) result = EUCLEAN;
    else {
        ext4_lblk_t start = to_le32(extent->first_block);
        uint32_t count = ext4_ext_get_actual_len(extent);
        if (first < start || first - start >= count || blocks > count - (first - start) ||
            physical != ext4_ext_pblock(extent) + (first - start)) result = EUCLEAN;
        else if (ext4_ext_is_unwritten(extent)) {
            result = ext4_ext_convert_to_initialized(ref, &path, first, blocks);
            if (result == ENOSPC)
                result = ext4_ext_initialize_unsplit(ref, &path, first, blocks, true);
        }
    }
    if (path) {
        ext4_ext_drop_refs(ref, path, 0);
        ext4_free(path);
    }
    return result;
}

int ext4_extent_reserve_range(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
    uint32_t max_blocks, struct ext4_inode_block_range *range)
{
    return extent_get_range(inode_ref, iblock, max_blocks, true, true, 0, range);
}

int ext4_extent_zero_range(struct ext4_inode_ref *ref, ext4_lblk_t first,
    uint32_t count, struct ext4_inode_block_range *range)
{
    /* An initialized extent can encode one more block than an unwritten one. */
    if (count > EXT_UNWRITTEN_MAX_LEN) count = EXT_UNWRITTEN_MAX_LEN;
    int result = ext4_extent_reserve_range(ref, first, count, range);
    if (result || range->unwritten) return result;

    struct ext4_extent_path *path = NULL;
    result = ext4_find_extent(ref, first, &path, 0);
    if (result) return result;
    struct ext4_extent *extent = path[ext_depth(ref->inode)].extent;
    ext4_lblk_t begin = to_le32(extent->first_block);
    ext4_lblk_t end = first + range->count;
    if (end < begin + ext4_ext_get_actual_len(extent)) {
        /* Leave the right neighbor initialized. If there is also a left
         * neighbor, retain both states until the second split succeeds. */
        result = ext4_ext_split_extent_at(ref, &path, end,
            first == begin ? EXT4_EXT_MARK_UNWRIT1 : 0);
        if (result || first == begin) goto Release;
        result = ext4_find_extent(ref, first, &path, 0);
    }
    if (!result)
        result = ext4_ext_split_extent_at(ref, &path, first, EXT4_EXT_MARK_UNWRIT2);
Release:
    if (path) {
        ext4_ext_drop_refs(ref, path, 0);
        ext4_free(path);
    }
    if (!result) range->unwritten = true;
    return result;
}

int ext4_extent_get_blocks(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
    uint32_t max_blocks, ext4_fsblk_t *result, bool create, uint32_t *blocks_count)
{
    struct ext4_inode_block_range range = {0};
    int r = ext4_extent_get_range(inode_ref, iblock, max_blocks, create, &range);
    if (result) *result = range.unwritten ? 0 : range.block;
    if (blocks_count) *blocks_count = range.count;
    return r;
}
#endif
