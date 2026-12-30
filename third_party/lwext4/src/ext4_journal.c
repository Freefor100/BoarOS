/*
 * Copyright (c) 2015 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 * Copyright (c) 2015 Kaho Ng (ngkaho1234@gmail.com)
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
 * @file  ext4_journal.c
 * @brief Journal handle functions
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_fs.h>
#include <ext4_balloc.h>
#include <ext4_block_group.h>
#include <ext4_orphan.h>
#include <ext4_super.h>
#include <ext4_journal.h>
#include <ext4_blockdev.h>
#include <ext4_bitmap.h>
#include <ext4_crc32.h>
#include <ext4_journal.h>

#include <string.h>
#include <stdlib.h>
#include <kernel/cost.h>

struct jbd_state_guard { struct ext4_fs *fs; };
static struct jbd_state_guard jbd_state_enter(const struct jbd_journal *journal)
{
    struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
    ext4_fs_state_lock(fs);
    return (struct jbd_state_guard){fs};
}
static struct jbd_state_guard jbd_state_read_enter(const struct jbd_journal *journal)
{
    struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
    ext4_fs_state_read_lock(fs);
    return (struct jbd_state_guard){fs};
}
static void jbd_state_leave(struct jbd_state_guard *guard)
{ if (guard->fs) ext4_fs_state_unlock(guard->fs); }
#define JBD_STATE_SCOPE(journal) \
    struct jbd_state_guard state_guard __attribute__((cleanup(jbd_state_leave))) = jbd_state_enter(journal)
#define JBD_STATE_READ_SCOPE(journal) \
    struct jbd_state_guard state_guard __attribute__((cleanup(jbd_state_leave))) = jbd_state_read_enter(journal)

/* Private physical claims exclude allocators through the same interval index
 * as checkpoint quarantine. They never become part of a durable group. */
struct jbd_allocation_group {
    struct jbd_allocation_group *next;
    struct jbd_buf *descriptor, *bitmap;
    struct jbd_quarantine_list ranges;
    uint32_t group, descriptor_offset, count;
};

static void jbd_unpin_version(struct jbd_journal *journal, struct ext4_buf *buf)
{ jbd_memory_unpin_home(journal,buf); }

/**@brief  Revoke entry during journal replay.*/
struct revoke_entry {
	/**@brief  Block number not to be replayed.*/
	ext4_fsblk_t block;

	/**@brief  For any transaction id smaller
	 *         than trans_id, records of @block
	 *         in those transactions should not
	 *         be replayed.*/
	uint32_t trans_id;

	/**@brief  Revoke tree node.*/
	RB_ENTRY(revoke_entry) revoke_node;
};

/* These are optional, bounded recovery workspaces. A collision only
 * forfeits coalescing. Never use a partial key to skip a home write. */
#define JBD_REPLAY_BITS 10U
#define JBD_REPLAY_SLOTS (1U << JBD_REPLAY_BITS)
#define JBD_REPLAY_BLOCKS 16U
static unsigned jbd_home_slot(ext4_fsblk_t home)
{
	/* Block groups repeat the same low bits for bitmaps and inode tables. */
	return (home * UINT64_C(11400714819323198485)) >> (64 - JBD_REPLAY_BITS);
}

struct replay_latest {
	ext4_fsblk_t home;
	uint32_t position;
};

struct replay_window {
	ext4_fsblk_t first;
	unsigned count;
	struct {
		ext4_fsblk_t home;
		uint32_t checksum;
		bool escape, superseded;
	} tags[JBD_REPLAY_BLOCKS];
	uint8_t bytes[];
};

/**@brief  Valid journal replay information.*/
struct recover_info {
	int error;
	/**@brief  Starting transaction id.*/
	uint32_t start_trans_id;

	/**@brief  Ending transaction id.*/
	uint32_t last_trans_id;

	/**@brief  Used as internal argument.*/
	uint32_t this_trans_id;

	/**@brief  No of transactions went through.*/
	uint32_t trans_cnt;
	bool super_replayed;
	struct replay_latest *latest;
	struct replay_window *window;

	/**@brief  RB-Tree storing revoke entries.*/
	RB_HEAD(jbd_revoke, revoke_entry) revoke_root;
};

/**@brief  Journal replay internal arguments.*/
struct replay_arg {
	/**@brief  Journal replay information.*/
	struct recover_info *info;

	/**@brief  Current block we are on.*/
	uint32_t *this_block;

	/**@brief  Current trans_id we are on.*/
	uint32_t this_trans_id;
};

/* Make sure we wrap around the log correctly! */
#define wrap(sb, var)						\
do {									\
	if (var >= jbd_get32((sb), maxlen))					\
		var -= (jbd_get32((sb), maxlen) - jbd_get32((sb), first));	\
} while (0)

static inline int32_t
trans_id_diff(uint32_t x, uint32_t y)
{
	int32_t diff = x - y;
	return diff;
}

static int
jbd_revoke_entry_cmp(struct revoke_entry *a, struct revoke_entry *b)
{
	if (a->block > b->block)
		return 1;
	else if (a->block < b->block)
		return -1;
	return 0;
}

static int
jbd_block_rec_cmp(struct jbd_block_rec *a, struct jbd_block_rec *b)
{
	if (a->lba > b->lba)
		return 1;
	else if (a->lba < b->lba)
		return -1;
	return 0;
}

static int
jbd_revoke_rec_cmp(struct jbd_revoke_rec *a, struct jbd_revoke_rec *b)
{
	if (a->lba > b->lba)
		return 1;
	else if (a->lba < b->lba)
		return -1;
	return 0;
}

RB_GENERATE_INTERNAL(jbd_revoke, revoke_entry, revoke_node,
		     jbd_revoke_entry_cmp, static inline)
RB_GENERATE_INTERNAL(jbd_block, jbd_block_rec, block_rec_node,
		     jbd_block_rec_cmp, static inline)
RB_GENERATE_INTERNAL(jbd_revoke_tree, jbd_revoke_rec, revoke_node,
		     jbd_revoke_rec_cmp, static inline)

static int jbd_quarantine_cmp(struct jbd_quarantine *a, struct jbd_quarantine *b)
{ return a->first < b->first ? -1 : a->first > b->first; }
RB_GENERATE_INTERNAL(jbd_quarantine_tree, jbd_quarantine, index_node,
		     jbd_quarantine_cmp, static inline)

#define jbd_alloc_revoke_entry() ext4_calloc(1, sizeof(struct revoke_entry))
#define jbd_free_revoke_entry(addr) ext4_free(addr)

static int jbd_has_csum(struct jbd_sb *jbd_sb)
{
	if (JBD_HAS_INCOMPAT_FEATURE(jbd_sb, JBD_FEATURE_INCOMPAT_CSUM_V2))
		return 2;

	if (JBD_HAS_INCOMPAT_FEATURE(jbd_sb, JBD_FEATURE_INCOMPAT_CSUM_V3))
		return 3;

	return 0;
}

/* This implementation uses ordered synchronous commits. Async commit and
 * the legacy whole-transaction CRC32 format need their own recovery protocol. */
static int jbd_check_features(struct jbd_fs *jbd_fs)
{
	struct jbd_sb *sb = &jbd_fs->sb;
	uint32_t supported = JBD_FEATURE_INCOMPAT_REVOKE |
		JBD_FEATURE_INCOMPAT_64BIT | JBD_FEATURE_INCOMPAT_CSUM_V2 |
		JBD_FEATURE_INCOMPAT_CSUM_V3;
	uint32_t features = jbd_get32(sb, feature_incompat);
	if ((features & ~supported) || jbd_get32(sb, feature_compat) ||
	    jbd_get32(sb, feature_ro_compat))
		return ENOTSUP;
	if ((features & JBD_FEATURE_INCOMPAT_CSUM_V2) &&
	    (features & JBD_FEATURE_INCOMPAT_CSUM_V3))
		return EINVAL;
	if (jbd_has_csum(sb) && (!CONFIG_META_CSUM_ENABLE ||
	    sb->checksum_type != JBD_CRC32C_CHKSUM))
		return ENOTSUP;
	if (jbd_get32(sb, blocksize) != jbd_fs->inode_ref.fs->bdev->lg_bsize ||
	    !jbd_get32(sb, first) ||
	    jbd_get32(sb, first) >= jbd_get32(sb, maxlen) ||
	    (jbd_get32(sb, start) &&
	     (jbd_get32(sb, start) < jbd_get32(sb, first) ||
	      jbd_get32(sb, start) >= jbd_get32(sb, maxlen))))
		return EINVAL;
	return EOK;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t jbd_sb_csum(struct jbd_sb *jbd_sb)
{
	uint32_t checksum = 0;

	if (jbd_has_csum(jbd_sb)) {
		uint32_t orig_checksum = jbd_sb->checksum;
		jbd_set32(jbd_sb, checksum, 0);
		/* Calculate crc32c checksum against tho whole superblock */
		checksum = ext4_crc32c(EXT4_CRC32_INIT, jbd_sb,
				JBD_SUPERBLOCK_SIZE);
		jbd_sb->checksum = orig_checksum;
	}
	return checksum;
}
#else
#define jbd_sb_csum(...) 0
#endif

static void jbd_sb_csum_set(struct jbd_sb *jbd_sb)
{
	if (!jbd_has_csum(jbd_sb))
		return;

	jbd_set32(jbd_sb, checksum, jbd_sb_csum(jbd_sb));
}

#if CONFIG_META_CSUM_ENABLE
static bool
jbd_verify_sb_csum(struct jbd_sb *jbd_sb)
{
	if (!jbd_has_csum(jbd_sb))
		return true;

	return jbd_sb_csum(jbd_sb) == jbd_get32(jbd_sb, checksum);
}
#else
#define jbd_verify_sb_csum(...) true
#endif

#if CONFIG_META_CSUM_ENABLE
static uint32_t jbd_meta_csum(struct jbd_fs *jbd_fs,
			      struct jbd_bhdr *bhdr)
{
	uint32_t checksum = 0;

	if (jbd_has_csum(&jbd_fs->sb)) {
		uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
		struct jbd_block_tail *tail =
			(struct jbd_block_tail *)((char *)bhdr + block_size -
				sizeof(struct jbd_block_tail));
		uint32_t orig_checksum = tail->checksum;
		tail->checksum = 0;

		/* First calculate crc32c checksum against fs uuid */
		checksum = ext4_crc32c(EXT4_CRC32_INIT, jbd_fs->sb.uuid,
				       sizeof(jbd_fs->sb.uuid));
		/* Calculate crc32c checksum against tho whole block */
		checksum = ext4_crc32c(checksum, bhdr,
				block_size);
		tail->checksum = orig_checksum;
	}
	return checksum;
}
#else
#define jbd_meta_csum(...) 0
#endif

static void jbd_meta_csum_set(struct jbd_fs *jbd_fs,
			      struct jbd_bhdr *bhdr)
{
	uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
	struct jbd_block_tail *tail = (struct jbd_block_tail *)
				((char *)bhdr + block_size -
				sizeof(struct jbd_block_tail));
	if (!jbd_has_csum(&jbd_fs->sb))
		return;

	tail->checksum = to_be32(jbd_meta_csum(jbd_fs, bhdr));
}

#if CONFIG_META_CSUM_ENABLE
static bool
jbd_verify_meta_csum(struct jbd_fs *jbd_fs,
		     struct jbd_bhdr *bhdr)
{
	uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
	struct jbd_block_tail *tail = (struct jbd_block_tail *)
				((char *)bhdr + block_size -
				sizeof(struct jbd_block_tail));
	if (!jbd_has_csum(&jbd_fs->sb))
		return true;

	return jbd_meta_csum(jbd_fs, bhdr) == to_be32(tail->checksum);
}
#else
#define jbd_verify_meta_csum(...) true
#endif

#if CONFIG_META_CSUM_ENABLE
static uint32_t jbd_commit_csum(struct jbd_fs *jbd_fs,
			      struct jbd_commit_header *header)
{
	uint32_t checksum = 0;

	if (jbd_has_csum(&jbd_fs->sb)) {
		uint8_t orig_checksum_type = header->chksum_type,
			 orig_checksum_size = header->chksum_size;
		uint32_t orig_checksum = header->chksum[0];
		uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
		header->chksum_type = 0;
		header->chksum_size = 0;
		header->chksum[0] = 0;

		/* First calculate crc32c checksum against fs uuid */
		checksum = ext4_crc32c(EXT4_CRC32_INIT, jbd_fs->sb.uuid,
				       sizeof(jbd_fs->sb.uuid));
		/* Calculate crc32c checksum against tho whole block */
		checksum = ext4_crc32c(checksum, header,
				block_size);

		header->chksum_type = orig_checksum_type;
		header->chksum_size = orig_checksum_size;
		header->chksum[0] = orig_checksum;
	}
	return checksum;
}
#else
#define jbd_commit_csum(...) 0
#endif

static void jbd_commit_csum_set(struct jbd_fs *jbd_fs,
			      struct jbd_commit_header *header)
{
	if (!jbd_has_csum(&jbd_fs->sb))
		return;

	header->chksum_type = 0;
	header->chksum_size = 0;
	header->chksum[0] = to_be32(jbd_commit_csum(jbd_fs, header));
}

#if CONFIG_META_CSUM_ENABLE
static bool jbd_verify_commit_csum(struct jbd_fs *jbd_fs,
				   struct jbd_commit_header *header)
{
	if (!jbd_has_csum(&jbd_fs->sb))
		return true;
	uint32_t saved = header->chksum[0];
	header->chksum[0] = 0;
	uint32_t sum = ext4_crc32c(EXT4_CRC32_INIT, jbd_fs->sb.uuid, UUID_SIZE);
	sum = ext4_crc32c(sum, header, jbd_get32(&jbd_fs->sb, blocksize));
	header->chksum[0] = saved;
	return saved == to_be32(sum);
}
#else
#define jbd_verify_commit_csum(...) true
#endif

#if CONFIG_META_CSUM_ENABLE
/*
 * NOTE: We only make use of @csum parameter when
 *       JBD_FEATURE_COMPAT_CHECKSUM is enabled.
 */
static uint32_t jbd_block_csum(struct jbd_fs *jbd_fs, const void *buf,
			       uint32_t csum,
			       uint32_t sequence, bool escaped)
{
	uint32_t checksum = 0;

	if (jbd_has_csum(&jbd_fs->sb)) {
		uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
		/* First calculate crc32c checksum against fs uuid */
		checksum = ext4_crc32c(EXT4_CRC32_INIT, jbd_fs->sb.uuid,
				       sizeof(jbd_fs->sb.uuid));
		/* Then calculate crc32c checksum against sequence no. */
		sequence = to_be32(sequence);
		checksum = ext4_crc32c(checksum, &sequence,
				sizeof(uint32_t));
		/* Escape changes wire bytes, never the shared frozen version. */
		if (escaped) {
			uint32_t zero = 0;
			checksum = ext4_crc32c(checksum, &zero, sizeof(zero));
			buf = (const uint8_t *)buf + sizeof(zero);
			block_size -= sizeof(zero);
		}
		checksum = ext4_crc32c(checksum, buf,
				block_size);
	} else if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_COMPAT_CHECKSUM)) {
		uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
		if (escaped) {
			uint32_t zero = 0;
			csum = ext4_crc32(csum, &zero, sizeof(zero));
			buf = (const uint8_t *)buf + sizeof(zero);
			block_size -= sizeof(zero);
		}
		checksum = ext4_crc32(csum, buf,
				block_size);
	}
	return checksum;
}
#else
#define jbd_block_csum(...) 0
#endif

static void jbd_block_tag_csum_set(struct jbd_fs *jbd_fs, void *__tag,
				   uint32_t checksum)
{
	int ver = jbd_has_csum(&jbd_fs->sb);
	if (!ver)
		return;

	if (ver == 2) {
		struct jbd_block_tag *tag = __tag;
		tag->checksum = to_be16((uint16_t)checksum);
	} else {
		struct jbd_block_tag3 *tag = __tag;
		tag->checksum = to_be32(checksum);
	}
}

/**@brief  Write jbd superblock to disk.
 * @param  jbd_fs jbd filesystem
 * @param  s jbd superblock
 * @return standard error code*/
static int jbd_sb_write(struct jbd_fs *jbd_fs, struct jbd_sb *s)
{
	int rc;
	struct ext4_fs *fs = jbd_fs->inode_ref.fs;
	uint64_t offset;
	ext4_fsblk_t fblock;
	rc = jbd_inode_bmap(jbd_fs, 0, &fblock);
	if (rc != EOK)
		return rc;

	jbd_sb_csum_set(s);
	offset = fblock * ext4_sb_get_block_size(&fs->sb);
	return ext4_block_writebytes(fs->bdev, offset, s,
				     EXT4_SUPERBLOCK_SIZE);
}

/**@brief  Read jbd superblock from disk.
 * @param  jbd_fs jbd filesystem
 * @param  s jbd superblock
 * @return standard error code*/
static int jbd_sb_read(struct jbd_fs *jbd_fs, struct jbd_sb *s)
{
	int rc;
	struct ext4_fs *fs = jbd_fs->inode_ref.fs;
	uint64_t offset;
	ext4_fsblk_t fblock;
	rc = jbd_inode_bmap(jbd_fs, 0, &fblock);
	if (rc != EOK)
		return rc;

	offset = fblock * ext4_sb_get_block_size(&fs->sb);
	return ext4_block_readbytes(fs->bdev, offset, s,
				    EXT4_SUPERBLOCK_SIZE);
}

/**@brief  Verify jbd superblock.
 * @param  sb jbd superblock
 * @return true if jbd superblock is valid */
static bool jbd_verify_sb(struct jbd_sb *sb)
{
	struct jbd_bhdr *header = &sb->header;
	if (jbd_get32(header, magic) != JBD_MAGIC_NUMBER)
		return false;

	if (jbd_get32(header, blocktype) != JBD_SUPERBLOCK &&
	    jbd_get32(header, blocktype) != JBD_SUPERBLOCK_V2)
		return false;

	return jbd_verify_sb_csum(sb);
}

/**@brief  Write back dirty jbd superblock to disk.
 * @param  jbd_fs jbd filesystem
 * @return standard error code*/
static int jbd_write_sb(struct jbd_fs *jbd_fs)
{
	int rc = EOK;
	if (jbd_fs->dirty) {
		rc = jbd_sb_write(jbd_fs, &jbd_fs->sb);
		if (rc != EOK)
			return rc;

		jbd_fs->dirty = false;
	}
	return rc;
}

/**@brief  Get reference to jbd filesystem.
 * @param  fs Filesystem to load journal of
 * @param  jbd_fs jbd filesystem
 * @return standard error code*/
int jbd_get_fs(struct ext4_fs *fs,
	       struct jbd_fs *jbd_fs)
{
	int rc;
	uint32_t journal_ino;

	memset(jbd_fs, 0, sizeof(struct jbd_fs));
	/* See if there is journal inode on this filesystem.*/
	/* FIXME: detection on existance ofbkejournal bdev is
	 *        missing.*/
	journal_ino = ext4_get32(&fs->sb, journal_inode_number);
	if (!journal_ino)
		return ENOTSUP;

	rc = ext4_fs_get_inode_ref_read(fs,
				   journal_ino,
				   &jbd_fs->inode_ref);
	if (rc != EOK)
		return rc;

	rc = jbd_sb_read(jbd_fs, &jbd_fs->sb);
	if (rc != EOK)
		goto Error;

	if (!jbd_verify_sb(&jbd_fs->sb)) {
		rc = EIO;
		goto Error;
	}

	rc = jbd_check_features(jbd_fs);
	if (rc != EOK)
		goto Error;
	jbd_fs->bdev = fs->bdev;

	return rc;
Error:
	ext4_fs_put_inode_ref(&jbd_fs->inode_ref);
	memset(jbd_fs, 0, sizeof(struct jbd_fs));

	return rc;
}

/**@brief  Put reference of jbd filesystem.
 * @param  jbd_fs jbd filesystem
 * @return standard error code*/
int jbd_put_fs(struct jbd_fs *jbd_fs)
{
	int rc = EOK;
	rc = jbd_write_sb(jbd_fs);
	if (rc != EOK)
		return rc;
	return ext4_fs_put_inode_ref(&jbd_fs->inode_ref);
}

/**@brief  Data block lookup helper.
 * @param  jbd_fs jbd filesystem
 * @param  iblock block index
 * @param  fblock logical block address
 * @return standard error code*/
int jbd_inode_bmap(struct jbd_fs *jbd_fs,
		   ext4_lblk_t iblock,
		   ext4_fsblk_t *fblock)
{
	int rc = ext4_fs_get_inode_dblk_idx(
			&jbd_fs->inode_ref,
			iblock,
			fblock,
			false);
	return rc;
}

/**@brief   jbd block get function (through cache).
 * @param   jbd_fs jbd filesystem
 * @param   block block descriptor
 * @param   fblock jbd logical block address
 * @return  standard error code*/
static int jbd_block_get(struct jbd_fs *jbd_fs,
		  struct ext4_block *block,
		  ext4_fsblk_t fblock)
{
	COST_PHASE_SCOPE(read_source, 7);
	/* TODO: journal device. */
	int rc;
	struct ext4_blockdev *bdev = jbd_fs->bdev;
	ext4_lblk_t iblock = (ext4_lblk_t)fblock;

	/* Lookup the logical block address of
	 * fblock.*/
	struct jbd_journal *journal = bdev->journal;
	if (journal && journal->jbd_fs == jbd_fs && journal->log_map) {
		if (iblock >= jbd_get32(&jbd_fs->sb, maxlen)) return EUCLEAN;
		fblock = journal->log_map[iblock];
		rc = EOK;
	} else rc = jbd_inode_bmap(jbd_fs, iblock, &fblock);
	if (rc != EOK)
		return rc;

	rc = ext4_block_get(bdev, block, fblock);

	/* If succeeded, mark buffer as BC_FLUSH to indicate
	 * that data should be written to disk immediately.*/
	if (rc == EOK) {
		ext4_bcache_set_flag(block->buf, BC_FLUSH);
		/* As we don't want to occupy too much space
		 * in block cache, we set this buffer BC_TMP.*/
		ext4_bcache_set_flag(block->buf, BC_TMP);
	}

	return rc;
}

/**@brief   jbd block set procedure (through cache).
 * @param   jbd_fs jbd filesystem
 * @param   block block descriptor
 * @return  standard error code*/
static int jbd_block_set(struct jbd_fs *jbd_fs,
		  struct ext4_block *block)
{
	struct ext4_blockdev *bdev = jbd_fs->bdev;
	int r = ext4_block_flush_buf(bdev, block->buf);
	/* A failed temporary log write is not a pending home write. The
	 * transaction owner retains the source and will report the failure. */
	if (r != EOK)
		ext4_bcache_clear_dirty(block->buf);
	int release = ext4_block_set(bdev, block);
	return r != EOK ? r : release;
}

static unsigned jbd_log_used_blocks(const struct jbd_journal *journal, uint32_t end)
{
	if (end >= journal->start) return end - journal->start;
	return jbd_get32(&journal->jbd_fs->sb, maxlen) - journal->start + end - journal->first;
}

static unsigned jbd_log_free_blocks(const struct jbd_journal *journal)
{
	uint32_t capacity = jbd_get32(&journal->jbd_fs->sb, maxlen) - journal->first;
	return capacity - jbd_log_used_blocks(journal, journal->last) - 1;
}

static int jbd_tag_bytes(struct jbd_fs *jbd_fs);
static unsigned jbd_log_images_needed(const struct jbd_journal *journal,
	unsigned payloads, unsigned revokes, bool commit)
{
	unsigned tags = journal->tags_per_descriptor, entries = journal->entries_per_revoke;
	return payloads / tags + (payloads % tags != 0) +
		revokes / entries + (revokes % entries != 0) + commit;
}


static int jbd_group_requirements(struct jbd_journal *journal,
    struct jbd_trans *running, struct jbd_trans *operation,
    unsigned *credits);

/* STATE protects credits, not wire buffers. A paused preparer therefore
 * cannot lend storage or an unclaimed ring address to the commit consumer. */
static int jbd_reserve_logs(struct jbd_trans *trans, bool serial_writer)
{
    struct jbd_journal *journal = trans->journal;
    unsigned payloads = trans->data_cnt, revokes = trans->revoke_count;
    if (!journal->grouped && !payloads && !revokes) return EOK;
    unsigned images = jbd_log_images_needed(journal, payloads, revokes, true);
    unsigned capacity = jbd_get32(&journal->jbd_fs->sb, maxlen) - journal->first;
    if (payloads >= capacity || images >= capacity - payloads) return ENOSPC;
    unsigned count = payloads + images;
    if (journal->grouped && serial_writer && journal->running) {
        unsigned combined;
        int result = jbd_group_requirements(journal, journal->running, trans, &combined);
        if (result) {
            /* This operation fits alone; draining the current group can make
             * room. Preserve that distinction through abort to its caller. */
            trans->operation.log_reservation_failed = true;
            return result;
        }
        if (combined < journal->running->reserved_logs) __builtin_trap();
        count = combined - journal->running->reserved_logs;
        trans->reservation_group_sequence = journal->running->sequence;
        trans->reservation_group_revision = journal->running_revision;
    }
    unsigned available = jbd_log_free_blocks(journal);
    if (journal->log_reserved > available) __builtin_trap();
    if (count > available - journal->log_reserved) {
        trans->operation.log_reservation_failed = true;
        return ENOSPC;
    }
    journal->log_reserved += count;
    trans->reserved_logs = count;
    return EOK;
}

static void jbd_release_prepared(struct jbd_trans *trans)
{
    if (trans->journal->log_reserved < trans->reserved_logs) __builtin_trap();
    trans->journal->log_reserved -= trans->reserved_logs;
    trans->reserved_logs = 0;
}

static void jbd_trim_reserved_logs(struct jbd_trans *trans, unsigned credits)
{
    if (trans->reserved_logs < credits) __builtin_trap();
    unsigned unused = trans->reserved_logs - credits;
    if (trans->journal->log_reserved < unused) __builtin_trap();
    trans->journal->log_reserved -= unused;
    trans->reserved_logs = credits;
}

static void jbd_claim_logs(struct jbd_trans *trans)
{
    struct jbd_journal *journal = trans->journal;
    unsigned credits = trans->reserved_logs;
    if (!credits || trans->alloc_blocks || trans->frozen ||
        journal->log_reserved < credits ||
        journal->log_reserved > jbd_log_free_blocks(journal) ||
        credits != (unsigned)trans->data_cnt +
            jbd_log_images_needed(journal, trans->data_cnt, trans->revoke_count, true))
        __builtin_trap();
    trans->start_iblock = journal->last;
    trans->alloc_blocks = credits;
    trans->frozen = true;
    uint64_t end = (uint64_t)journal->last + credits;
    wrap(&journal->jbd_fs->sb, end);
    journal->last = (uint32_t)end;
    journal->log_reserved -= credits;
    trans->reserved_logs = 0;
}

/* Nodes belong to the already charged stable version/control owners. The
 * phase adds neither an array allocation nor another payload version. */
struct jbd_io_phase { struct ext4_block_write *first, *last; };
static void jbd_phase_add(struct jbd_journal *journal, struct jbd_io_phase *phase,
    struct ext4_block_write *io, const void *data, ext4_fsblk_t block,
    uint32_t within, size_t size)
{
    struct ext4_blockdev *bdev = journal->jbd_fs->bdev;
    *io = (struct ext4_block_write){block * journal->block_size + within + bdev->part_offset,
        data, size, NULL};
    struct ext4_block_write *last = phase->last;
    if (last && last->offset <= UINT64_MAX - last->size &&
        last->offset + last->size == io->offset &&
        last->size <= UINTPTR_MAX - (uintptr_t)last->data &&
        (uintptr_t)last->data + last->size == (uintptr_t)io->data &&
        io->size <= SIZE_MAX - last->size) {
        last->size += io->size;
        return;
    }
    if (last) last->next = io;
    else phase->first = io;
    phase->last = io;
}
static void jbd_ordered_phase(struct jbd_trans *trans, struct jbd_io_phase *phase)
{
    struct jbd_data *data;
    TAILQ_FOREACH(data, &trans->data_queue, node)
        if (!__atomic_load_n(&data->completed,__ATOMIC_ACQUIRE)) jbd_phase_add(trans->journal, phase, &data->io, data->block.data,
            data->block.lb_id, 0, trans->journal->block_size);
}
/**@brief  helper functions to calculate
 *         block tag size, not including UUID part.
 * @param  jbd_fs jbd filesystem
 * @return tag size in bytes*/
static int jbd_tag_bytes(struct jbd_fs *jbd_fs)
{
	int size;

	/* It is very easy to deal with the case which
	 * JBD_FEATURE_INCOMPAT_CSUM_V3 is enabled.*/
	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V3))
		return sizeof(struct jbd_block_tag3);

	size = sizeof(struct jbd_block_tag);

	/* If JBD_FEATURE_INCOMPAT_CSUM_V2 is enabled,
	 * add 2 bytes to size.*/
	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V2))
		size += sizeof(uint16_t);

	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_64BIT))
		return size;

	/* If block number is 4 bytes in size,
	 * minus 4 bytes from size */
	return size - sizeof(uint32_t);
}

/**@brief  Tag information. */
struct tag_info {
	/**@brief  Tag size in bytes, including UUID part.*/
	int tag_bytes;

	/**@brief  block number stored in this tag.*/
	ext4_fsblk_t block;

	/**@brief  Is the first 4 bytes of block equals to
	 *	   JBD_MAGIC_NUMBER? */
	bool is_escape;

	/**@brief  whether UUID part exists or not.*/
	bool uuid_exist;

	/**@brief  UUID content if UUID part exists.*/
	uint8_t uuid[UUID_SIZE];

	/**@brief  Is this the last tag? */
	bool last_tag;

	/**@brief  crc32c checksum. */
	uint32_t checksum;
};

/**@brief  Extract information from a block tag.
 * @param  __tag pointer to the block tag
 * @param  tag_bytes block tag size of this jbd filesystem
 * @param  remain_buf_size size in buffer containing the block tag
 * @param  tag_info information of this tag.
 * @return  EOK when succeed, otherwise return EINVAL.*/
static int
jbd_extract_block_tag(struct jbd_fs *jbd_fs,
		      void *__tag,
		      int tag_bytes,
		      int32_t remain_buf_size,
		      struct tag_info *tag_info)
{
	char *uuid_start;
	tag_info->tag_bytes = tag_bytes;
	tag_info->uuid_exist = false;
	tag_info->last_tag = false;
	tag_info->is_escape = false;

	/* See whether it is possible to hold a valid block tag.*/
	if (remain_buf_size - tag_bytes < 0)
		return EINVAL;

	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V3)) {
		struct jbd_block_tag3 *tag = __tag;
		tag_info->block = jbd_get32(tag, blocknr);
		tag_info->checksum = jbd_get32(tag, checksum);
		if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
					     JBD_FEATURE_INCOMPAT_64BIT))
			 tag_info->block |=
				 (uint64_t)jbd_get32(tag, blocknr_high) << 32;

		if (jbd_get32(tag, flags) & JBD_FLAG_ESCAPE)
			tag_info->is_escape = true;

		if (!(jbd_get32(tag, flags) & JBD_FLAG_SAME_UUID)) {
			/* See whether it is possible to hold UUID part.*/
			if (remain_buf_size - tag_bytes < UUID_SIZE)
				return EINVAL;

			uuid_start = (char *)tag + tag_bytes;
			tag_info->uuid_exist = true;
			tag_info->tag_bytes += UUID_SIZE;
			memcpy(tag_info->uuid, uuid_start, UUID_SIZE);
		}

		if (jbd_get32(tag, flags) & JBD_FLAG_LAST_TAG)
			tag_info->last_tag = true;

	} else {
		struct jbd_block_tag *tag = __tag;
		tag_info->block = jbd_get32(tag, blocknr);
		tag_info->checksum = jbd_get16(tag, checksum);
		if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
					     JBD_FEATURE_INCOMPAT_64BIT))
			 tag_info->block |=
				 (uint64_t)jbd_get32(tag, blocknr_high) << 32;

		if (jbd_get16(tag, flags) & JBD_FLAG_ESCAPE)
			tag_info->is_escape = true;

		if (!(jbd_get16(tag, flags) & JBD_FLAG_SAME_UUID)) {
			/* See whether it is possible to hold UUID part.*/
			if (remain_buf_size - tag_bytes < UUID_SIZE)
				return EINVAL;

			uuid_start = (char *)tag + tag_bytes;
			tag_info->uuid_exist = true;
			tag_info->tag_bytes += UUID_SIZE;
			memcpy(tag_info->uuid, uuid_start, UUID_SIZE);
		}

		if (jbd_get16(tag, flags) & JBD_FLAG_LAST_TAG)
			tag_info->last_tag = true;

	}
	uint32_t flags = jbd_has_csum(&jbd_fs->sb) == 3 ?
		jbd_get32((struct jbd_block_tag3 *)__tag, flags) :
		jbd_get16((struct jbd_block_tag *)__tag, flags);
	if (flags & ~(JBD_FLAG_ESCAPE | JBD_FLAG_SAME_UUID |
		      JBD_FLAG_DELETED | JBD_FLAG_LAST_TAG))
		return EUCLEAN;
	/* The optional descriptor UUID is opaque to Linux recovery. In
	 * particular, Linux can write an all-zero j_uuid while the journal
	 * superblock UUID supplies the checksum seed. They need not match. */
	if (tag_info->block >= jbd_fs->bdev->lg_bcnt)
		return EUCLEAN;
	return EOK;
}

/**@brief  Write information to a block tag.
 * @param  __tag pointer to the block tag
 * @param  remain_buf_size size in buffer containing the block tag
 * @param  tag_info information of this tag.
 * @return  EOK when succeed, otherwise return EINVAL.*/
static int
jbd_write_block_tag(struct jbd_fs *jbd_fs,
		    void *__tag,
		    int32_t remain_buf_size,
		    struct tag_info *tag_info)
{
	char *uuid_start;
	int tag_bytes = jbd_tag_bytes(jbd_fs);

	tag_info->tag_bytes = tag_bytes;

	/* See whether it is possible to hold a valid block tag.*/
	if (remain_buf_size - tag_bytes < 0)
		return EINVAL;

	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V3)) {
		struct jbd_block_tag3 *tag = __tag;
		memset(tag, 0, sizeof(struct jbd_block_tag3));
		jbd_set32(tag, blocknr, (uint32_t)tag_info->block);
		if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
					     JBD_FEATURE_INCOMPAT_64BIT))
			jbd_set32(tag, blocknr_high, tag_info->block >> 32);

		if (tag_info->uuid_exist) {
			/* See whether it is possible to hold UUID part.*/
			if (remain_buf_size - tag_bytes < UUID_SIZE)
				return EINVAL;

			uuid_start = (char *)tag + tag_bytes;
			tag_info->tag_bytes += UUID_SIZE;
			memcpy(uuid_start, tag_info->uuid, UUID_SIZE);
		} else
			jbd_set32(tag, flags,
				  jbd_get32(tag, flags) | JBD_FLAG_SAME_UUID);

		jbd_block_tag_csum_set(jbd_fs, __tag, tag_info->checksum);

		if (tag_info->last_tag)
			jbd_set32(tag, flags,
				  jbd_get32(tag, flags) | JBD_FLAG_LAST_TAG);

		if (tag_info->is_escape)
			jbd_set32(tag, flags,
				  jbd_get32(tag, flags) | JBD_FLAG_ESCAPE);

	} else {
		struct jbd_block_tag *tag = __tag;
		memset(tag, 0, tag_bytes);
		jbd_set32(tag, blocknr, (uint32_t)tag_info->block);
		if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
					     JBD_FEATURE_INCOMPAT_64BIT))
			jbd_set32(tag, blocknr_high, tag_info->block >> 32);

		if (tag_info->uuid_exist) {
			/* See whether it is possible to hold UUID part.*/
			if (remain_buf_size - tag_bytes < UUID_SIZE)
				return EINVAL;

			uuid_start = (char *)tag + tag_bytes;
			tag_info->tag_bytes += UUID_SIZE;
			memcpy(uuid_start, tag_info->uuid, UUID_SIZE);
		} else
			jbd_set16(tag, flags,
				  jbd_get16(tag, flags) | JBD_FLAG_SAME_UUID);

		jbd_block_tag_csum_set(jbd_fs, __tag, tag_info->checksum);

		if (tag_info->last_tag)
			jbd_set16(tag, flags,
				  jbd_get16(tag, flags) | JBD_FLAG_LAST_TAG);


		if (tag_info->is_escape)
			jbd_set16(tag, flags,
				  jbd_get16(tag, flags) | JBD_FLAG_ESCAPE);

	}
	return EOK;
}

/**@brief  Iterate all block tags in a block.
 * @param  jbd_fs jbd filesystem
 * @param  __tag_start pointer to the block
 * @param  tag_tbl_size size of the block
 * @param  func callback routine to indicate that
 *         a block tag is found
 * @param  arg additional argument to be passed to func */
static int
jbd_iterate_block_table(struct jbd_fs *jbd_fs,
			void *__tag_start,
			int32_t tag_tbl_size,
			void (*func)(struct jbd_fs * jbd_fs,
				     struct tag_info *tag_info,
				     void *arg),
			void *arg)
{
	char *tag_start, *tag_ptr;
	uint32_t tags = 0;
	int tag_bytes = jbd_tag_bytes(jbd_fs);
	tag_start = __tag_start;
	tag_ptr = tag_start;

	/* Cut off the size of block tail storing checksum. */
	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V2) ||
	    JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_CSUM_V3))
		tag_tbl_size -= sizeof(struct jbd_block_tail);

	while (tag_tbl_size > 0) {
		struct tag_info tag_info;
		int rc = jbd_extract_block_tag(jbd_fs,
				      tag_ptr,
				      tag_bytes,
				      tag_tbl_size,
				      &tag_info);
		if (rc != EOK)
			return EUCLEAN;

		if (++tags >= jbd_get32(&jbd_fs->sb, maxlen) - jbd_get32(&jbd_fs->sb, first))
			return EUCLEAN;

		if (func)
			func(jbd_fs, &tag_info, arg);

		/* Stop the iteration when we reach the last tag. */
		if (tag_info.last_tag)
			return EOK;

		tag_ptr += tag_info.tag_bytes;
		tag_tbl_size -= tag_info.tag_bytes;
	}
	return EUCLEAN; /* No complete LAST_TAG within the descriptor payload. */
}

static void jbd_index_block_tag(struct jbd_fs *jbd_fs, struct tag_info *tag, void *context)
{
	struct replay_arg *arg = context;
	uint32_t *position = arg->this_block;
	(*position)++;
	wrap(&jbd_fs->sb, *position);
	/* Only the second pass walks the exact committed prefix found by
	 * SCAN. A later revoke covers every preceding version of this block. */
	if (arg->info && arg->info->latest)
		arg->info->latest[jbd_home_slot(tag->block)] =
			(struct replay_latest){tag->block, *position};
}

static struct revoke_entry *
jbd_revoke_entry_lookup(struct recover_info *info, ext4_fsblk_t block)
{
	struct revoke_entry tmp = {
		.block = block
	};

	return RB_FIND(jbd_revoke, &info->revoke_root, &tmp);
}

static int jbd_replay_image(struct jbd_fs *jbd_fs, struct replay_arg *arg,
			    uint8_t *image, ext4_fsblk_t home, uint32_t expected,
			    bool escape, bool superseded)
{
	struct ext4_fs *fs = jbd_fs->inode_ref.fs;
	struct recover_info *info = arg->info;
	if (jbd_has_csum(&jbd_fs->sb)) {
		uint32_t csum = jbd_block_csum(jbd_fs, image, 0, arg->this_trans_id, false);
		if (jbd_has_csum(&jbd_fs->sb) == 2)
			csum = (uint16_t)csum;
		if (csum != expected) return EIO;
	}
	uint32_t block_size = jbd_get32(&jbd_fs->sb, blocksize);
	bool is_super = home == EXT4_SUPERBLOCK_OFFSET / block_size;
	/* Validate even replaced images. Superblock versions also update
	 * the in-memory geometry checks used by the remainder of replay. */
	if (superseded && !is_super) return EOK;
	if (escape)
		((struct jbd_bhdr *)image)->magic = to_be32(JBD_MAGIC_NUMBER);
	if (is_super) {
		struct ext4_sblock *super = (void *)(image +
			EXT4_SUPERBLOCK_OFFSET % block_size);
		/* Never manufacture a good checksum for a corrupt logged image.
		 * Bootstrap geometry and journal identity cannot change in replay. */
		if (!ext4_sb_check(super) || ext4_sb_get_block_size(super) != block_size ||
		    memcmp(super->uuid, fs->sb.uuid, UUID_SIZE)) {
			return EUCLEAN;
		}
	}
	int r = ext4_blocks_set_direct(fs->bdev, image, home, 1);
	if (r == EOK && is_super) {
		memcpy(&fs->sb, image + EXT4_SUPERBLOCK_OFFSET % block_size,
		       EXT4_SUPERBLOCK_SIZE);
		info->super_replayed = true;
	}
	if (r == EOK) {
		/* Recovery precedes normal operations, but inode 8 and mount
		 * metadata can already be cached. Refresh those live buffers too. */
		struct ext4_block cached = EXT4_BLOCK_ZERO();
		struct ext4_buf *buf = ext4_bcache_find_get(fs->bdev->bc, &cached,
							  home, NULL);
		if (buf) {
			ext4_block_payload_write(cached.payload);
			memcpy(buf->data, image, block_size);
			ext4_bcache_clear_dirty(buf);
			ext4_bcache_set_flag(buf, BC_UPTODATE);
			r = ext4_block_set(fs->bdev, &cached);
		}
	}
	return r;
}

static int jbd_replay_run(struct jbd_fs *fs, struct replay_arg *arg)
{
	struct replay_window *w = arg->info->window;
	if (!w || !w->count) return EOK;
	unsigned size = jbd_get32(&fs->sb, blocksize);
	int r = ext4_blocks_get_direct(fs->bdev, w->bytes, w->first, w->count);
	for (unsigned i = 0; !r && i < w->count; ++i)
		r = jbd_replay_image(fs, arg, w->bytes + i * size, w->tags[i].home,
			w->tags[i].checksum, w->tags[i].escape, w->tags[i].superseded);
	w->count = 0;
	return r;
}

static void jbd_replay_block_tags(struct jbd_fs *fs, struct tag_info *tag, void *context)
{
	struct replay_arg *arg = context;
	struct recover_info *info = arg->info;
	(*arg->this_block)++;
	wrap(&fs->sb, *arg->this_block);
	if (info->error) return;
	struct revoke_entry *revoke = jbd_revoke_entry_lookup(info, tag->block);
	if (revoke && trans_id_diff(arg->this_trans_id, revoke->trans_id) <= 0)
		return;

	struct replay_latest *last = info->latest ?
		&info->latest[jbd_home_slot(tag->block)] : NULL;
	bool superseded = last && last->position && last->home == tag->block &&
		last->position != *arg->this_block;
	struct replay_window *w = info->window;
	if (!w) {
		struct ext4_block log = EXT4_BLOCK_ZERO();
		info->error = jbd_block_get(fs, &log, *arg->this_block);
		if (info->error) return;
		int r = jbd_replay_image(fs, arg, log.data, tag->block, tag->checksum,
			tag->is_escape, superseded);
		int release = jbd_block_set(fs, &log);
		info->error = r ? r : release;
		return;
	}

	/* The journal inode can be fragmented. Map each tag and stop at
	 * physical gaps, descriptor boundaries and the bounded workspace. */
	ext4_fsblk_t block;
	info->error = jbd_inode_bmap(fs, *arg->this_block, &block);
	if (info->error) return;
	if (!block || block >= fs->bdev->lg_bcnt) {
		info->error = EUCLEAN;
		return;
	}
	if (w->count && (w->count == JBD_REPLAY_BLOCKS || block != w->first + w->count)) {
		info->error = jbd_replay_run(fs, arg);
		if (info->error) return;
	}
	if (!w->count) w->first = block;
	w->tags[w->count].home = tag->block;
	w->tags[w->count].checksum = tag->checksum;
	w->tags[w->count].escape = tag->is_escape;
	w->tags[w->count].superseded = superseded;
	w->count++;
}

/**@brief  Add block address to revoke tree, along with
 *         its transaction id.
 * @param  info  journal replay info
 * @param  block  block address to be replayed.*/
static void jbd_add_revoke_block_tags(struct recover_info *info,
				      ext4_fsblk_t block)
{
	struct revoke_entry *revoke_entry;

	ext4_dbg(DEBUG_JBD, "Add block %" PRIu64 " to revoke tree\n", block);
	/* If the revoke entry with respect to the block address
	 * exists already, update its transaction id.*/
	revoke_entry = jbd_revoke_entry_lookup(info, block);
	if (revoke_entry) {
		revoke_entry->trans_id = info->this_trans_id;
		return;
	}

	revoke_entry = jbd_alloc_revoke_entry();
	if (!revoke_entry) {
		info->error = ENOMEM;
		return;
	}
	revoke_entry->block = block;
	revoke_entry->trans_id = info->this_trans_id;
	RB_INSERT(jbd_revoke, &info->revoke_root, revoke_entry);

	return;
}

static void jbd_destroy_revoke_tree(struct recover_info *info)
{
	while (!RB_EMPTY(&info->revoke_root)) {
		struct revoke_entry *revoke_entry =
			RB_MIN(jbd_revoke, &info->revoke_root);
		ext4_assert(revoke_entry);
		RB_REMOVE(jbd_revoke, &info->revoke_root, revoke_entry);
		jbd_free_revoke_entry(revoke_entry);
	}
}


#define ACTION_SCAN 0
#define ACTION_REVOKE 1
#define ACTION_RECOVER 2

/**@brief  Add entries in a revoke block to revoke tree.
 * @param  jbd_fs jbd filesystem
 * @param  header revoke block header
 * @param  info  journal replay info*/
static int jbd_build_revoke_tree(struct jbd_fs *jbd_fs,
				  struct jbd_bhdr *header,
				  struct recover_info *info)
{
	char *blocks_entry;
	struct jbd_revoke_header *revoke_hdr =
		(struct jbd_revoke_header *)header;
	uint32_t i, nr_entries, record_len = 4;

	/* If we are working on a 64bit jbd filesystem, */
	if (JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb,
				     JBD_FEATURE_INCOMPAT_64BIT))
		record_len = 8;

	uint32_t count = jbd_get32(revoke_hdr, count);
	uint32_t payload = jbd_get32(&jbd_fs->sb, blocksize);
	if (jbd_has_csum(&jbd_fs->sb))
		payload -= sizeof(struct jbd_revoke_tail);
	if (count < sizeof(*revoke_hdr) || count > payload ||
	    (count - sizeof(*revoke_hdr)) % record_len)
		return EUCLEAN;
	nr_entries = (count - sizeof(*revoke_hdr)) / record_len;
	if (!info)
		return EOK; /* SCAN validates geometry without building the tree. */

	blocks_entry = (char *)(revoke_hdr + 1);

	for (i = 0;i < nr_entries;i++) {
		if (record_len == 8) {
			uint64_t *blocks =
				(uint64_t *)blocks_entry;
			jbd_add_revoke_block_tags(info, to_be64(*blocks));
		} else {
			uint32_t *blocks =
				(uint32_t *)blocks_entry;
			jbd_add_revoke_block_tags(info, to_be32(*blocks));
		}
		blocks_entry += record_len;
	}
	return info->error;
}

/**@brief  The core routine of journal replay.
 * @param  jbd_fs jbd filesystem
 * @param  info  journal replay info
 * @param  action action needed to be taken
 * @return standard error code*/
/* Linux fs/jbd2/recovery.c at f4cdf7ca9a1f defers a metadata
 * checksum mismatch during SCAN until a matching commit distinguishes a
 * committed corruption from interrupted or stale log contents. */
static int jbd_iterate_log(struct jbd_fs *jbd_fs,
			   struct recover_info *info, int action)
{
	struct jbd_sb *sb = &jbd_fs->sb;
	uint32_t id = jbd_get32(sb, sequence);
	uint32_t first_id = id;
	uint32_t position = jbd_get32(sb, start);
	uint32_t capacity = jbd_get32(sb, maxlen) - jbd_get32(sb, first);
	uint32_t remaining = capacity;
	uint64_t last_commit_time = 0;
	bool suspect_metadata = false;
	bool ended = false;
	if (action == ACTION_SCAN)
		info->trans_cnt = 0;
	else if (!info->trans_cnt)
		return EOK;
	while (remaining && !ended) {
		if (action != ACTION_SCAN && trans_id_diff(id, info->last_trans_id) > 0)
			break;
		struct ext4_block block = EXT4_BLOCK_ZERO();
		uint32_t at = position;
		int r = jbd_block_get(jbd_fs, &block, position);
		if (r != EOK)
			return r;
		struct jbd_bhdr *header = (void *)block.data;
		if (jbd_get32(header, magic) != JBD_MAGIC_NUMBER ||
		    jbd_get32(header, sequence) != id) {
			ended = true;
		} else switch (jbd_get32(header, blocktype)) {
		case JBD_DESCRIPTOR_BLOCK:
			if (!jbd_verify_meta_csum(jbd_fs, header)) {
				if (action != ACTION_SCAN) { r = EIO; break; }
				suspect_metadata = true;
			}
			struct replay_arg arg = {action == ACTION_SCAN ? NULL : info, &position, id};
			r = jbd_iterate_block_table(jbd_fs, header + 1,
				jbd_get32(sb, blocksize) - sizeof(*header),
				action == ACTION_RECOVER ? jbd_replay_block_tags : jbd_index_block_tag,
				&arg);
			if (action == ACTION_RECOVER && !r && !info->error)
				r = jbd_replay_run(jbd_fs, &arg);
			break;
		case JBD_REVOKE_BLOCK:
			/* Check lengths before accessing entries, including in SCAN. */
			r = jbd_build_revoke_tree(jbd_fs, header, NULL);
			if (r != EOK)
				break;
			if (!jbd_verify_meta_csum(jbd_fs, header)) {
				if (action != ACTION_SCAN) { r = EIO; break; }
				suspect_metadata = true;
			}
			if (action == ACTION_REVOKE) {
				info->this_trans_id = id;
				r = jbd_build_revoke_tree(jbd_fs, header, info);
			}
			break;
		case JBD_COMMIT_BLOCK: {
			struct jbd_commit_header *commit = (void *)header;
			uint64_t time = to_be64(commit->commit_sec);
			if (suspect_metadata) {
				if (time >= last_commit_time)
					r = EIO;
				else
					ended = true;
				break;
			}
			bool valid = jbd_verify_commit_csum(jbd_fs, commit);
			if (!valid) {
				/* Linux accepts an intact commit header when the unused
				 * padding sectors did not reach disk. */
				void *partial = ext4_calloc(1, jbd_get32(sb, blocksize));
				if (!partial) { r = ENOMEM; break; }
				memcpy(partial, commit, sizeof(*commit));
				valid = jbd_verify_commit_csum(jbd_fs, partial);
				ext4_free(partial);
			}
			if (!valid) {
				if (time < last_commit_time)
					ended = true;
				else
					r = EIO;
				break;
			}
			last_commit_time = time;
			id++;
			if (action == ACTION_SCAN)
				info->trans_cnt++;
			break;
		}
		default:
			ended = true;
			break;
		}
		int release = jbd_block_set(jbd_fs, &block);
		if (r != EOK || info->error || release != EOK)
			return r != EOK ? r : info->error ? info->error : release;
		uint32_t skipped = position >= at ? position - at : capacity - (at - position);
		if (skipped >= remaining) {
			ended = true;
			break;
		}
		remaining -= skipped + 1;
		position++;
		wrap(sb, position);
	}
	if (action == ACTION_SCAN) {
		info->start_trans_id = first_id;
		info->last_trans_id = info->trans_cnt ? id - 1 : first_id;
	} else if (id != info->last_trans_id + 1) {
		/* A later pass must reach exactly the end proven by SCAN. */
		return EIO;
	}
	return EOK;
}

/**@brief  Replay journal.
 * @param  jbd_fs jbd filesystem
 * @return standard error code*/
int jbd_recover(struct jbd_fs *jbd_fs)
{
	int r;
	struct recover_info info = {0};
	struct ext4_fs *fs = jbd_fs->inode_ref.fs;
	r = jbd_check_features(jbd_fs);
	if (r != EOK)
		return r;
	if (!jbd_fs->sb.start)
		return fs->super_replay_required ? EUCLEAN : EOK;
	if (fs->read_only)
		return EROFS;
	if (!jbd_fs->bdev->bdif->flush)
		return ENOTSUP;
	RB_INIT(&info.revoke_root);
	r = jbd_iterate_log(jbd_fs, &info, ACTION_SCAN);
	if (r == EOK) {
		if (info.trans_cnt > 1)
			info.latest = ext4_calloc(JBD_REPLAY_SLOTS, sizeof(*info.latest));
		r = jbd_iterate_log(jbd_fs, &info, ACTION_REVOKE);
	}
	if (r == EOK) {
		unsigned size = jbd_get32(&jbd_fs->sb, blocksize);
		if (info.trans_cnt && size <= 4096) {
			info.window = ext4_malloc(sizeof(*info.window) + JBD_REPLAY_BLOCKS * size);
			if (info.window) info.window->count = 0;
		}
		r = jbd_iterate_log(jbd_fs, &info, ACTION_RECOVER);
	}
	if (info.window) ext4_free(info.window);
	if (info.latest) ext4_free(info.latest);
	if (r == EOK && fs->super_replay_required && !info.super_replayed)
		r = EUCLEAN;
	/* Never discard recovery information before all home writes persist. */
	if (r == EOK)
		r = ext4_blockdev_flush(jbd_fs->bdev);
	if (r == EOK) {
		fs->super_replay_required = false;
		jbd_set32(&jbd_fs->sb, start, 0);
		jbd_set32(&jbd_fs->sb, sequence, info.last_trans_id + 1);
		jbd_fs->dirty = true;
		r = jbd_write_sb(jbd_fs);
		if (r == EOK)
			r = ext4_blockdev_flush(jbd_fs->bdev);
	}
	/* RECOVER is changed only by the journalled start/stop superblock
	 * transactions. A direct write here, after discarding the log, could
	 * tear the 1024-byte primary across physical 512-byte sectors. */
	jbd_destroy_revoke_tree(&info);
	return r;
}

static void jbd_journal_write_sb(struct jbd_journal *journal)
{
	struct jbd_fs *jbd_fs = journal->jbd_fs;
	jbd_set32(&jbd_fs->sb, start, journal->start);
	jbd_set32(&jbd_fs->sb, sequence, journal->trans_id);
	jbd_fs->dirty = true;
}

/* Publish mount state through the same durable log/checkpoint protocol as
 * ordinary metadata. A torn primary always retains a complete replay image. */
static int jbd_journal_update_super(struct jbd_journal *journal, bool active)
{
	COST_PHASE_SCOPE(read_source, 6);
	struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
	struct ext4_sblock before = fs->sb;
	struct ext4_block block = EXT4_BLOCK_ZERO();
	struct jbd_trans *trans;
	int r = jbd_journal_new_trans(journal, &trans);
	if (r) return r;
	r = ext4_block_get(fs->bdev, &block,
		EXT4_SUPERBLOCK_OFFSET / journal->block_size);
	if (r == EOK)
		r = jbd_trans_get_write_access(trans, &block);
	if (r == EOK) {
		uint32_t features = ext4_get32(&fs->sb, features_incompatible);
		ext4_set32(&fs->sb, features_incompatible, active ?
			features | EXT4_FINCOM_RECOVER : features & ~EXT4_FINCOM_RECOVER);
		if (active)
			ext4_set16(&fs->sb, mount_count,
				ext4_get16(&fs->sb, mount_count) + 1);
		ext4_sb_set_csum(&fs->sb);
		memcpy(block.data + EXT4_SUPERBLOCK_OFFSET % journal->block_size,
		       &fs->sb, sizeof(fs->sb));
		r = jbd_trans_set_block_dirty(trans, &block);
	}
	if (block.data) {
		fs->bdev->cache_write_back++;
		int release = ext4_block_set(fs->bdev, &block);
		fs->bdev->cache_write_back--;
		if (r == EOK)
			r = release;
	}
	if (r == EOK) r = jbd_trans_prepare_operation(trans);
	if (r != EOK) {
		jbd_journal_free_trans(journal, trans, true);
		fs->sb = before;
		return r;
	}
	r = jbd_journal_commit_trans(journal, trans);
	if (r != EOK && !jbd_journal_error(journal))
		fs->sb = before;
	return r;
}

/**@brief  Start accessing the journal.
 * @param  jbd_fs jbd filesystem
 * @param  journal current journal session
 * @return standard error code*/
static void jbd_release_session_storage(struct jbd_journal *journal)
{
    jbd_image_free(journal->commit_image);
    jbd_image_free(journal->checkpoint_image);
    journal->commit_image = journal->checkpoint_image = NULL;
    jbd_free(journal->log_map);
    journal->log_map = NULL;
}

static int jbd_prepare_session_storage(struct jbd_journal *journal)
{
    uint32_t blocks = jbd_get32(&journal->jbd_fs->sb, maxlen);
    size_t bytes = (size_t)blocks * sizeof(*journal->log_map);
    if (bytes / sizeof(*journal->log_map) != blocks) return ENOMEM;
    journal->log_map = jbd_alloc(journal, bytes);
    if (!journal->log_map) return ENOMEM;
    for (uint32_t i = 0; i < blocks;) {
        struct ext4_inode_block_range range;
        int result=ext4_fs_get_inode_dblk_range(&journal->jbd_fs->inode_ref,
            i,blocks-i,false,&range);
        if (result) return result;
        if (!range.count || range.count>blocks-i || !range.block || range.unwritten)
            return EUCLEAN;
        for (uint32_t n=0;n<range.count;n++)
            journal->log_map[i+n]=range.block+n;
        i+=range.count;
    }
    journal->commit_image = jbd_image_alloc(journal);
    journal->checkpoint_image = jbd_image_alloc(journal);
    if (!journal->commit_image || !journal->checkpoint_image) return ENOMEM;
    /* Only start/sequence/checksum change during this session. Keep the
     * immutable parameters here so checkpoint need not copy a live sb. */
    memcpy(journal->checkpoint_image->data, &journal->jbd_fs->sb, sizeof(struct jbd_sb));
    memset((uint8_t *)journal->checkpoint_image->data + sizeof(struct jbd_sb), 0,
        journal->block_size - sizeof(struct jbd_sb));
    return EOK;
}

static int jbd_open_log(struct jbd_journal *journal)
{
	struct jbd_fs *jbd_fs = journal->jbd_fs;
	journal->start = journal->first;
	jbd_journal_write_sb(journal);
	int result = jbd_write_sb(jbd_fs);
	if (result != EOK) {
		__atomic_store_n(&journal->error, result, __ATOMIC_RELEASE);
		return result;
	}
	/* The journal header and first transaction share the precommit barrier. */
	result = jbd_journal_update_super(journal, true);
	if (result == EOK)
		return jbd_journal_purge_cp_trans(journal, true, false);
	if (!jbd_journal_error(journal)) {
		/* No commit was submitted. Restore the empty log before retry. */
		journal->start = 0;
		jbd_journal_write_sb(journal);
		int cleanup = jbd_write_sb(jbd_fs);
		if (cleanup == EOK) cleanup = ext4_blockdev_flush(jbd_fs->bdev);
		if (cleanup != EOK) {
			result = cleanup;
			__atomic_store_n(&journal->error, result, __ATOMIC_RELEASE);
		}
	}
	return result;
}

int jbd_journal_activate(struct jbd_journal *journal)
{
	/* Until the first transaction, the serial backend writer excludes both
	 * a second activation and the mount workers' stage selection. */
	int result = jbd_open_log(journal);
	if (result == EOK) {
		if (journal->group_armed) {
			jbd_memory_set_grouped(journal, true);
			journal->grouped = true;
		}
		journal->activation_pending = false;
	}
	return result;
}

static int jbd_journal_start_mode(struct jbd_fs *jbd_fs,
		      struct jbd_journal *journal, bool defer_activation)
{
	int r;
	struct ext4_fs *fs = jbd_fs->inode_ref.fs;
	memset(journal, 0, sizeof(*journal));
    kernel_mutex_init(&journal->ordered_io,39,(uintptr_t)journal);
    kernel_raw_lock_init(&journal->data_plan_lock, KERNEL_RAW_RANK_OBJECT);
	if (fs->read_only)
		return EROFS;
	r = jbd_check_features(jbd_fs);
	if (r != EOK)
		return r;
	if (jbd_fs->sb.start || fs->super_replay_required)
		return EUCLEAN;
	if (!jbd_fs->bdev->bdif->flush)
		return ENOTSUP;
	journal->first = jbd_get32(&jbd_fs->sb, first);
	journal->start = journal->first;
	journal->last = journal->first;
	/*
	 * To invalidate any stale records we need to start from
	 * the checkpoint transaction ID of the previous journalling session
	 * plus 1.
	 */
	journal->trans_id = jbd_get32(&jbd_fs->sb, sequence) + 1;
	journal->alloc_trans_id = journal->trans_id;
	journal->committed_id = journal->trans_id - 1;

	journal->block_size = jbd_get32(&jbd_fs->sb, blocksize);
	unsigned tail = jbd_has_csum(&jbd_fs->sb) ? sizeof(struct jbd_block_tail) : 0;
	unsigned record = JBD_HAS_INCOMPAT_FEATURE(&jbd_fs->sb, JBD_FEATURE_INCOMPAT_64BIT) ? 8 : 4;
	journal->tags_per_descriptor =
		(journal->block_size - sizeof(struct jbd_bhdr) - tail - UUID_SIZE) / jbd_tag_bytes(jbd_fs);
	journal->entries_per_revoke =
		(journal->block_size - sizeof(struct jbd_revoke_header) - tail) / record;
	if (!journal->tags_per_descriptor || !journal->entries_per_revoke) return EUCLEAN;
    r = jbd_memory_start(journal, journal->block_size);
    if (r) return r;

	TAILQ_INIT(&journal->cp_queue);
	RB_INIT(&journal->block_rec_root);
	journal->jbd_fs = jbd_fs;
    TAILQ_INIT(&journal->sealed_queue);
    r = jbd_prepare_session_storage(journal);
    if (r) {
        jbd_release_session_storage(journal);
        jbd_memory_stop(journal);
        return r;
    }
	/* From this point the mount owns a live journal, including on failure. */
	jbd_fs->bdev->journal = journal;
	fs->journaled_session = true;
	uint16_t state = ext4_get16(&fs->sb, state);
	if (defer_activation && (state & EXT4_SUPERBLOCK_STATE_VALID_FS) &&
	    !(state & EXT4_SUPERBLOCK_STATE_ERROR_FS) &&
	    !ext4_sb_feature_incom(&fs->sb, EXT4_FINCOM_RECOVER) &&
	    !ext4_get32(&fs->sb, last_orphan) &&
	    !ext4_sb_feature_ro_com(&fs->sb, EXT4_FRO_COM_ORPHAN_PRESENT)) {
		journal->activation_pending = true;
		return EOK;
	}
	r = jbd_open_log(journal);
	if (r != EOK && !jbd_journal_error(journal)) {
		jbd_fs->bdev->journal = NULL;
		jbd_release_session_storage(journal);
		jbd_memory_stop(journal);
	}
	return r;
}

int jbd_journal_start(struct jbd_fs *jbd_fs, struct jbd_journal *journal)
{ return jbd_journal_start_mode(jbd_fs, journal, false); }

int jbd_journal_start_clean(struct jbd_fs *jbd_fs, struct jbd_journal *journal)
{ return jbd_journal_start_mode(jbd_fs, journal, true); }

static void jbd_trans_end_write(struct ext4_bcache *bc __unused,
			  struct ext4_buf *buf __unused,
			  int res,
			  void *arg);

/*
 * This routine is only suitable to committed transactions. */
static int jbd_journal_flush_trans(struct jbd_trans *trans)
{
	struct jbd_journal *journal = trans->journal;
	struct ext4_blockdev *bdev = journal->jbd_fs->bdev;
	while (!TAILQ_EMPTY(&trans->buf_queue)) {
		struct jbd_buf *jb = TAILQ_FIRST(&trans->buf_queue);
		struct ext4_block block = EXT4_BLOCK_ZERO();
		struct ext4_buf *buf = ext4_bcache_find_get(bdev->bc, &block,
							jb->block_rec->lba, NULL);
		int r;
		if (buf && ext4_bcache_test_flag(buf, BC_UPTODATE) &&
		    jb->block_rec->trans == trans) {
			r = ext4_block_flush_buf(bdev, buf);
		} else {
			struct ext4_block log = EXT4_BLOCK_ZERO();
			r = jbd_block_get(journal->jbd_fs, &log, jb->jbd_lba);
			if (r == EOK) {
				/* Restore the escaped magic before writing the home block. */
				if (jb->escaped)
					((struct jbd_bhdr *)log.data)->magic = to_be32(JBD_MAGIC_NUMBER);
				r = ext4_blocks_set_direct(bdev, log.data, jb->block_rec->lba, 1);
				int release = jbd_block_set(journal->jbd_fs, &log);
				if (r == EOK)
					r = release;
			}
			jbd_trans_end_write(bdev->bc, buf, r, jb);
		}
		if (buf) {
			/* Avoid a second, implicit home write on the error path. */
			bdev->cache_write_back++;
			int release = ext4_block_set(bdev, &block);
			bdev->cache_write_back--;
			if (r == EOK)
				r = release;
		}
		if (r != EOK)
			return r;
	}
	return EOK;
}

static int jbd_checkpoint_transactions(struct jbd_journal *journal,
			      bool flush, bool once, bool closing)
{
	struct jbd_trans *trans;
	int r;
	if (jbd_journal_error(journal))
		return jbd_journal_error(journal);
	while ((trans = TAILQ_FIRST(&journal->cp_queue))) {
		if (trans->written_cnt != trans->data_cnt) {
			if (!flush)
				break;
			r = jbd_journal_flush_trans(trans);
			if (r != EOK)
				goto Error;
		}
		/* Completed writes are still volatile until this barrier. */
		r = ext4_blockdev_flush(journal->jbd_fs->bdev);
		if (r != EOK)
			goto Error;
		uint32_t old_start = journal->start, old_id = journal->trans_id;
		if (closing && !TAILQ_NEXT(trans,trans_node))
			journal->start = 0;
		else {
			journal->start = trans->start_iblock + trans->alloc_blocks;
			wrap(&journal->jbd_fs->sb, journal->start);
		}
		journal->trans_id = trans->trans_id + 1;
		jbd_journal_write_sb(journal);
		r = jbd_write_sb(journal->jbd_fs);
		if (r == EOK)
			r = ext4_blockdev_flush(journal->jbd_fs->bdev);
		if (r != EOK) {
			journal->start = old_start;
			journal->trans_id = old_id;
			jbd_journal_write_sb(journal);
			goto Error;
		}
		TAILQ_REMOVE(&journal->cp_queue, trans, trans_node);
		jbd_journal_free_trans(journal, trans, false);
		if (once)
			break;
	}
	return EOK;
Error:
	__atomic_store_n(&journal->error,r,__ATOMIC_RELEASE);
	return r;
}

int jbd_journal_purge_cp_trans(struct jbd_journal *journal,bool flush,bool once)
{ return jbd_checkpoint_transactions(journal,flush,once,false); }

int jbd_journal_sync(struct jbd_journal *journal, uint32_t trans_id)
{
	if (jbd_journal_error(journal))
		return jbd_journal_error(journal);
	return trans_id_diff(trans_id, journal->committed_id) > 0 ? EAGAIN : EOK;
}

/**@brief  Stop accessing the journal.
 * @param  journal current journal session
 * @return standard error code*/
int jbd_journal_stop(struct jbd_journal *journal)
{
	int r;
	struct jbd_fs *jbd_fs = journal->jbd_fs;
	if (jbd_fs->inode_ref.fs->read_only)
		return EROFS;
	if (jbd_journal_error(journal))
		return jbd_journal_error(journal);
	if (journal->activation_pending) {
		jbd_fs->bdev->journal = NULL;
		jbd_release_session_storage(journal);
		jbd_memory_stop(journal);
		return EOK;
	}
	r = jbd_journal_update_super(journal, false);
	if (r != EOK)
		return r;
	/* The clean primary is stable before its recovery image is reclaimed. */
	r = jbd_checkpoint_transactions(journal,true,false,true);
	if (r != EOK)
		return r;

	if (journal->start) {
		journal->start = 0;
		jbd_journal_write_sb(journal);
		r = jbd_write_sb(jbd_fs);
		if (r == EOK)
			r = ext4_blockdev_flush(jbd_fs->bdev);
	}
	if (r != EOK)
		__atomic_store_n(&journal->error,r,__ATOMIC_RELEASE);
    else {
        jbd_release_session_storage(journal);
        jbd_memory_stop(journal);
    }
	return r;
}

static struct jbd_block_rec *
jbd_trans_block_rec_lookup(struct jbd_journal *journal,
			   ext4_fsblk_t lba)
{
	struct jbd_block_rec tmp = {
		.lba = lba
	};

	return RB_FIND(jbd_block,
		       &journal->block_rec_root,
		       &tmp);
}

/* Caller holds journal state. The running group already owns a wire record
 * for each of its LBAs and revokes; duplicate private changes add no record. */
static int jbd_group_requirements(struct jbd_journal *journal,
    struct jbd_trans *running, struct jbd_trans *operation,
    unsigned *credits)
{
    unsigned payloads = running->data_cnt, revokes = running->revoke_count;
    uint32_t capacity = jbd_get32(&journal->jbd_fs->sb, maxlen) - journal->first;
    struct jbd_buf *jb;
    TAILQ_FOREACH(jb, &operation->buf_queue, buf_node) {
        /* Preparation pins existing index identities across acceptance. */
        struct jbd_block_rec *record = jb->block_rec;
        if (!record) record = jbd_trans_block_rec_lookup(journal, jb->block.lb_id);
        if (record && record->trans == running) continue;
        if (payloads >= capacity) return ENOSPC;
        payloads++;
    }
    struct jbd_revoke_rec *revoke;
    RB_FOREACH(revoke, jbd_revoke_tree, &operation->revoke_root) {
        if (RB_FIND(jbd_revoke_tree, &running->revoke_root, revoke)) continue;
        if (revokes == UINT32_MAX) return ENOSPC;
        revokes++;
    }
    unsigned images = jbd_log_images_needed(journal, payloads, revokes, true);
    if (payloads >= capacity || images >= capacity - payloads) return ENOSPC;
    *credits = payloads + images;
    return EOK;
}

static void
jbd_trans_change_ownership(struct jbd_block_rec *block_rec,
			   struct jbd_trans *new_trans)
{
	if (block_rec->trans) LIST_REMOVE(block_rec, tbrec_node);
	if (new_trans) {
		/* Now this block record belongs to this transaction. */
		LIST_INSERT_HEAD(&new_trans->tbrec_list, block_rec, tbrec_node);
	}
	block_rec->trans = new_trans;
}

/*
 * This routine will do the dirty works.
 */
static void
jbd_trans_finish_callback(struct jbd_journal *journal,
			  const struct jbd_trans *trans,
			  struct jbd_block_rec *block_rec)
{
    if (block_rec->trans != trans) return;
    struct jbd_buf *jb, *next;
    TAILQ_FOREACH_SAFE(jb, &block_rec->dirty_buf_queue, dirty_buf_node, next)
        jbd_trans_end_write(journal->jbd_fs->bdev->bc, NULL, EOK, jb);
}

/* Private preparations retain only the index identity, not the retired
 * transaction or its payload. Their last release can retire an empty entry. */
static void jbd_retire_block_rec(struct jbd_journal *journal,
    struct jbd_block_rec *record)
{
    if (record->trans || record->private_refs) return;
    if (record->checkpoint || !TAILQ_EMPTY(&record->dirty_buf_queue)) __builtin_trap();
    RB_REMOVE(jbd_block, &journal->block_rec_root, record);
    jbd_free(record);
}

static struct jbd_block_rec *jbd_borrow_block_rec(struct jbd_journal *journal,
    ext4_fsblk_t lba)
{
    struct jbd_block_rec *record = jbd_trans_block_rec_lookup(journal, lba);
    if (record) {
        if (record->private_refs == UINT32_MAX) __builtin_trap();
        record->private_refs++;
    }
    return record;
}

static void jbd_put_private_record_state_held(struct jbd_journal *journal,
    struct jbd_block_rec *record)
{
    if (!record) return;
    if (!record->private_refs) __builtin_trap();
    record->private_refs--;
    jbd_retire_block_rec(journal, record);
}

static inline void
jbd_trans_remove_block_rec(struct jbd_journal *journal,
			   struct jbd_block_rec *block_rec,
			   struct jbd_trans *trans)
{
	/* If this block record doesn't belong to this transaction,
	 * give up.*/
	if (block_rec->trans == trans) {
		LIST_REMOVE(block_rec, tbrec_node);
		block_rec->trans = NULL;
		jbd_retire_block_rec(journal, block_rec);
	}
}

static int jbd_data_cmp(struct jbd_data *a, struct jbd_data *b)
{
	return a->block.lb_id < b->block.lb_id ? -1 : a->block.lb_id > b->block.lb_id;
}
RB_GENERATE_INTERNAL(jbd_data_tree, jbd_data, index_node, jbd_data_cmp, static inline)

static struct jbd_data *jbd_trans_find_data(struct jbd_trans *trans, ext4_fsblk_t lba)
{
	if (!trans) return NULL;
	struct jbd_data key = { .block.lb_id = lba };
	return RB_FIND(jbd_data_tree, &trans->data_root, &key);
}

static ext4_fsblk_t jbd_trans_next_data(struct jbd_trans *trans, ext4_fsblk_t first)
{
    if (!trans || !trans->ordered_count) return UINT64_MAX;
    struct jbd_data key = {.block.lb_id = first};
    struct jbd_data *data = RB_NFIND(jbd_data_tree, &trans->data_root, &key);
    return data ? data->block.lb_id : UINT64_MAX;
}

static bool jbd_trans_overlaps_data(struct jbd_trans *trans, ext4_fsblk_t first, uint64_t count)
{
    ext4_fsblk_t next = jbd_trans_next_data(trans, first);
    return next != UINT64_MAX && next - first < count;
}

ext4_fsblk_t jbd_journal_next_data(struct ext4_fs *fs, ext4_fsblk_t first)
{
    struct jbd_journal *journal = fs->jbd_journal;
    if (!journal || !__atomic_load_n(&journal->ordered_trees, __ATOMIC_ACQUIRE))
        return UINT64_MAX;
    JBD_STATE_READ_SCOPE(journal);
    ext4_fsblk_t next = jbd_trans_next_data(ext4_current_trans(fs), first);
    ext4_fsblk_t bound = jbd_trans_next_data(journal->running, first);
    if (bound < next) next = bound;
    bound = jbd_trans_next_data(journal->committing, first);
    if (bound < next) next = bound;
    bound = jbd_trans_next_data(journal->failed_trans, first);
    if (bound < next) next = bound;
    struct jbd_trans *trans;
    TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node) {
        if (next == first) break;
        bound = jbd_trans_next_data(trans, first);
        if (bound < next) next = bound;
    }
    return next;
}

bool jbd_journal_overlaps_data(struct jbd_journal *journal, const struct ext4_block_write *writes)
{
    if (!__atomic_load_n(&journal->ordered_trees, __ATOMIC_ACQUIRE)) return false;
    struct ext4_blockdev *bdev = journal->jbd_fs->bdev;
    JBD_STATE_READ_SCOPE(journal);
    for (; writes; writes = writes->next) {
        ext4_fsblk_t first = (writes->offset - bdev->part_offset) / journal->block_size;
        uint64_t count = writes->size / journal->block_size;
        if (jbd_trans_overlaps_data(journal->running, first, count) ||
            jbd_trans_overlaps_data(journal->committing, first, count))
            return true;
        struct jbd_trans *trans;
        TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node)
            if (jbd_trans_overlaps_data(trans, first, count)) return true;
    }
    return false;
}

bool jbd_journal_borrow_data(struct ext4_fs *fs, ext4_fsblk_t lba,
    struct jbd_data_borrow *borrow)
{
    *borrow = (struct jbd_data_borrow){0};
    struct jbd_journal *journal = fs->jbd_journal;
    if (!journal || !__atomic_load_n(&journal->ordered_trees, __ATOMIC_ACQUIRE))
        return false;
    JBD_STATE_READ_SCOPE(journal);
    struct jbd_data *data = jbd_trans_find_data(ext4_current_trans(fs), lba);
    if (!data) data = jbd_trans_find_data(journal->running, lba);
    if (!data) {
        struct jbd_trans *trans;
        TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node) {
            struct jbd_data *candidate = jbd_trans_find_data(trans, lba);
            if (candidate) data = candidate;
        }
    }
    if (!data) data = jbd_trans_find_data(journal->committing, lba);
    if (!data) data = jbd_trans_find_data(journal->failed_trans, lba);
    if (!data || (__atomic_load_n(&data->completed,__ATOMIC_ACQUIRE) && !jbd_journal_error(journal))) return false;
    borrow->data = data->block.data;
    if (data->image) {
        borrow->payload = &data->image->payload;
        ext4_block_payload_get(borrow->payload);
    } else {
        borrow->source = data->source;
        if (!borrow->source) __builtin_trap();
        jbd_source_get(borrow->source);
    }
    return true;
}
void jbd_journal_release_borrow(struct jbd_data_borrow *borrow)
{
    if (borrow->payload) ext4_block_payload_put(borrow->payload);
    if (borrow->source) jbd_source_put(borrow->source);
    *borrow = (struct jbd_data_borrow){0};
}

static void jbd_data_release_source(struct jbd_data *data)
{
    struct jbd_source *source=data->source;
    data->source=NULL;
    if (source) jbd_source_put(source);
}

static void jbd_data_free(struct jbd_data *data)
{
    jbd_data_put(data);
}

/* Ordered versions are submitted oldest first. A snapshot reference keeps
 * replaced running records alive without holding STATE across device I/O. */
static void jbd_collect_range_data(struct jbd_trans *trans,
    const struct jbd_data_range *ranges, unsigned count, struct jbd_data **data,
    unsigned capacity, unsigned *used, bool *more)
{
    if (!trans) return;
    unsigned position = 0;
    for (unsigned i = 0; i < count && *used < capacity; i++) {
        struct jbd_data key = {.block.lb_id=ranges[i].first};
        struct jbd_data *entry = RB_NFIND(jbd_data_tree, &trans->data_root, &key);
        for (; entry && entry->block.lb_id-ranges[i].first < ranges[i].count;
             entry = RB_NEXT(jbd_data_tree, &trans->data_root, entry)) {
            if (__atomic_load_n(&entry->completed, __ATOMIC_ACQUIRE)) continue;
            /* The device may complete the whole phase out of order. Select
             * at most the oldest pending version of each physical block. */
            while (position < *used && data[position]->block.lb_id < entry->block.lb_id)
                position++;
            if (position < *used && data[position]->block.lb_id == entry->block.lb_id) {
                *more = true;
                continue;
            }
            unsigned old = __atomic_fetch_add(&entry->references, 1, __ATOMIC_RELAXED);
            if (!old || old == UINT32_MAX) __builtin_trap();
            for (unsigned n = *used; n > position; n--) data[n] = data[n - 1];
            data[position++] = entry;
            if (++*used == capacity) {
                *more = true;
                return;
            }
        }
    }
}

static void jbd_release_data_plan(struct jbd_data_plan *plan)
{
    for (unsigned i = 0; i < plan->used; i++)
        if (plan->data[i]) jbd_data_put(plan->data[i]);
    plan->used = 0;
}

/* The device owner retires completed plan references before it publishes
 * journal progress. Registration also checks completion after borrowing. */
static void jbd_prune_data_plan(struct jbd_journal *journal)
{
    unsigned cursor = 0;
    bool more;
    do {
        struct jbd_data *drop[16];
        unsigned used = 0;
        {
            KERNEL_RAW_SCOPE(guard, &journal->data_plan_lock);
            struct jbd_data_plan *plan = journal->pending_data_plan;
            if (!plan) return;
            unsigned end = cursor + 16;
            if (end > plan->used) end = plan->used;
            for (; cursor < end; cursor++) {
                struct jbd_data *data = plan->data[cursor];
                if (data && __atomic_load_n(&data->completed, __ATOMIC_ACQUIRE)) {
                    drop[used++] = data;
                    plan->data[cursor] = NULL;
                }
            }
            more = cursor < plan->used;
        }
        for (unsigned i = 0; i < used; i++) jbd_data_put(drop[i]);
    } while (more);
}

static void jbd_supersede_plan_data(struct jbd_journal *journal, struct jbd_data *old)
{
    __atomic_store_n(&old->superseded, true, __ATOMIC_RELEASE);
    {
        KERNEL_RAW_SCOPE(guard, &journal->data_plan_lock);
        struct jbd_data_plan *plan = journal->pending_data_plan;
        if (!plan) return;
        unsigned i = 0;
        while (i < plan->used && plan->data[i] != old) i++;
        if (i == plan->used) return;
        plan->data[i] = NULL;
    }
    jbd_data_put(old);
}

int jbd_journal_plan_data(struct jbd_journal *journal, const struct jbd_data_range *ranges,
    unsigned count, struct jbd_data_plan *plan)
{
    bool more = false;
    {
        JBD_STATE_READ_SCOPE(journal);
        if (jbd_journal_error(journal)) return jbd_journal_error(journal);
        unsigned capacity = JBD_DATA_PLAN_CAPACITY;
        jbd_collect_range_data(journal->committing, ranges, count, plan->data, capacity, &plan->used, &more);
        struct jbd_trans *trans;
        TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node) {
            if (plan->used == capacity) break;
            jbd_collect_range_data(trans, ranges, count, plan->data, capacity, &plan->used, &more);
        }
        jbd_collect_range_data(journal->running, ranges, count, plan->data, capacity, &plan->used, &more);
        if (!more && plan->used) {
            {
                KERNEL_RAW_SCOPE(guard, &journal->data_plan_lock);
                if (journal->pending_data_plan) more = true;
                else journal->pending_data_plan = plan;
            }
            if (!more) jbd_prune_data_plan(journal);
        }
    }
    if (more) {
        jbd_release_data_plan(plan);
        return ENOTSUP;
    }
    return EOK;
}

int jbd_journal_submit_data_plan(struct jbd_journal *journal, struct jbd_data_plan *plan)
{
    KERNEL_LOCK_SCOPE(io);
    if (!plan->used) return EOK;
    kernel_mutex_lock(&journal->ordered_io, &io);
    {
        KERNEL_RAW_SCOPE(guard, &journal->data_plan_lock);
        if (journal->pending_data_plan != plan) __builtin_trap();
        journal->pending_data_plan = NULL;
    }
    int result = jbd_journal_error(journal);
    if (!result) {
        bool submitted[JBD_DATA_PLAN_CAPACITY];
        struct jbd_io_phase phase = {0};
        for (unsigned i = 0; i < plan->used; i++) {
            struct jbd_data *data = plan->data[i];
            submitted[i] = data && !__atomic_load_n(&data->completed, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&data->superseded, __ATOMIC_ACQUIRE);
            if (submitted[i])
                jbd_phase_add(journal, &phase, &data->io, data->block.data,
                    data->block.lb_id, 0, journal->block_size);
        }
        if (phase.first) {
            result = ext4_blocks_set_phase(journal->jbd_fs->bdev, phase.first);
            if (result) __atomic_store_n(&journal->error, result, __ATOMIC_RELEASE);
            else for (unsigned i = 0; i < plan->used; i++)
                if (submitted[i])
                    __atomic_store_n(&plan->data[i]->completed, true, __ATOMIC_RELEASE);
        }
    }
    jbd_release_data_plan(plan);
    return result;
}

static int jbd_complete_ranges(struct jbd_journal *journal,
    const struct jbd_data_range *ranges, unsigned count, struct jbd_data **data,
    unsigned capacity)
{
    KERNEL_LOCK_SCOPE(io); kernel_mutex_lock(&journal->ordered_io,&io);
    bool serial = ext4_fs_serial_writer(journal->jbd_fs->inode_ref.fs);
    for (;;) {
        unsigned used=0;
        bool more=false;
        {
            JBD_STATE_READ_SCOPE(journal);
            if (jbd_journal_error(journal)) return jbd_journal_error(journal);
            jbd_collect_range_data(journal->committing,ranges,count,data,capacity,&used,&more);
            struct jbd_trans *trans;
            TAILQ_FOREACH(trans,&journal->sealed_queue,trans_node) {
                if (used == capacity) break;
                jbd_collect_range_data(trans,ranges,count,data,capacity,&used,&more);
            }
            jbd_collect_range_data(journal->running,ranges,count,data,capacity,&used,&more);
        }
        if (!used) return EOK;
        struct jbd_io_phase phase={0};
        for (unsigned i=0;i<used;i++) jbd_phase_add(journal,&phase,&data[i]->io,
            data[i]->block.data,data[i]->block.lb_id,0,journal->block_size);
        int error=ext4_blocks_set_phase(journal->jbd_fs->bdev,phase.first);
        if (error) __atomic_store_n(&journal->error,error,__ATOMIC_RELEASE);
        else for (unsigned i=0;i<used;i++)
            __atomic_store_n(&data[i]->completed,true,__ATOMIC_RELEASE);
        for (unsigned i=0;i<used;i++) jbd_data_put(data[i]);
        if (!error) jbd_prune_data_plan(journal);
        /* Concurrent writers can replace an accepted running version while
         * this phase owns its snapshot. A serial mount has excluded them. */
        if (error || (serial && !more)) return error;
    }
}

int jbd_journal_complete_data_batch(struct jbd_journal *journal,
    const struct jbd_data_range *ranges, unsigned count)
{
    if (!count) return EOK;
    if (count > JBD_COMPLETE_RANGES_MAX) return EINVAL;
    uint64_t end = 0, blocks = 0;
    for (unsigned i = 0; i < count; i++) {
        if (ranges[i].first < end || ranges[i].first > UINT64_MAX - ranges[i].count)
            return EINVAL;
        end = ranges[i].first + ranges[i].count;
        blocks += ranges[i].count;
    }
    unsigned capacity = journal->jbd_fs->bdev->bdif->write_phase_bytes / journal->block_size;
    if (capacity > EXT4_WRITE_PHASE_SPANS) capacity = EXT4_WRITE_PHASE_SPANS;
    if (capacity > blocks) capacity = (unsigned)blocks;
    if (capacity > EXT4_BLOCK_BATCH_MAX) {
        struct jbd_data **wide = ext4_malloc(capacity * sizeof(*wide));
        if (wide) {
            int error = jbd_complete_ranges(journal,ranges,count,wide,capacity);
            ext4_free(wide);
            return error;
        }
    }
    struct jbd_data *data[EXT4_BLOCK_BATCH_MAX];
    return jbd_complete_ranges(journal,ranges,count,data,EXT4_BLOCK_BATCH_MAX);
}

int jbd_journal_complete_data(struct jbd_journal *journal,ext4_fsblk_t first,uint32_t count)
{
    const struct jbd_data_range range = {first, count};
    return count ? jbd_journal_complete_data_batch(journal, &range, 1) : EOK;
}

enum { JBD_METADATA_NONE, JBD_METADATA_CHECK, JBD_METADATA_FLUSH };

int jbd_trans_write_data(struct jbd_trans *trans, ext4_fsblk_t lba,
	uint32_t offset, const void *input, uint32_t length, bool initialize,
	const struct file_data_source *source)
{
	struct jbd_journal *journal = trans->journal;
	struct ext4_blockdev *bdev = journal->jbd_fs->bdev;
    /* Accepted versions can have an independent device borrower. Updates
     * must prepare a private record and replace it at acceptance. */
    if (trans->sequence || trans->frozen) __builtin_trap();
	if (jbd_journal_error(journal) || trans->error)
		return jbd_journal_error(journal) ? jbd_journal_error(journal) : trans->error;
	if (source && (!!source->retain != !!source->release || !!source->retain != !!source->bytes))
		return EINVAL;
	if (offset > journal->block_size || length > journal->block_size - offset)
		return EINVAL;
	if (!length) return EOK;
	bool whole=!offset && length==journal->block_size;
	bool stable=whole && input && source && source->retain && source->release;
	if (stable && source->bytes<length) return EINVAL;
	struct jbd_data *data = jbd_trans_find_data(trans, lba);
	bool fresh = !data;
	if (fresh) {
		data = jbd_alloc(journal, sizeof(*data));
		if (!data) return ENOMEM;
		data->block.lb_id = lba;
        data->references = 1;
		if (journal->grouped && stable) {
			/* No home read or write is needed for this private payload.
			 * Check old metadata ownership once per operation at prepare. */
			data->metadata_check=JBD_METADATA_CHECK;
		} else {
			/* An old metadata incarnation must finish its checkpoint
			 * before this path can assemble data from the home block. */
			int r=EOK;
			bool prior_metadata;
			{
				JBD_STATE_SCOPE(journal);
				struct jbd_block_rec *rec=jbd_trans_block_rec_lookup(journal,lba);
				prior_metadata=rec && rec->trans;
				if (prior_metadata) r=rec->trans==trans?EINVAL:jbd_trans_revoke_block(trans,lba);
			}
			if (!r && prior_metadata) r=ext4_block_flush_lba(bdev,lba);
			if (r) {jbd_free(data);return r;}
		}
	}
	int r = EOK;
	if (stable) {
		struct jbd_source *borrow;
        struct jbd_source_controls *controls = trans->source_controls;
        bool estimated_absent = controls && controls->estimated_absent == source;
        if (estimated_absent) controls->estimated_absent = NULL;
		r = jbd_source_borrow_control(journal, source, &borrow, estimated_absent, controls);
		if (r != EOK) goto Failed;
		/* A fresh zeroed record owns no old source or image. Do not
		 * re-enter journal STATE for each newly ordered data block. */
		if (!fresh) {
			jbd_data_release_source(data);
			jbd_image_free(data->image); data->image = NULL;
		}
		data->source = borrow;
		data->block.data = (void *)input;
	} else {
		struct jbd_image *image = data->image;
		if (!image) image = jbd_image_alloc(journal);
		if (!image) { r = ENOMEM; goto Failed; }
		if (!whole && !data->image) {
            struct jbd_data_borrow borrow = {0};
            bool pending = !initialize && jbd_journal_borrow_data(bdev->fs, lba, &borrow);
            if (initialize) memset(image->data, 0, journal->block_size);
            else if (pending) memcpy(image->data, borrow.data, journal->block_size);
            else r = ext4_blocks_get_direct(bdev, image->data, lba, 1);
            jbd_journal_release_borrow(&borrow);
			if (r) { jbd_image_free(image); goto Failed; }
		}
		if (input) memcpy((uint8_t *)image->data + offset, input, length);
		else memset((uint8_t *)image->data + offset, 0, length);
		if (!fresh) jbd_data_release_source(data);
		data->image = image;
		data->block.data = image->data;
	}
	data->completed = false;
	if (fresh) {
		if (!trans->ordered_count &&
		    __atomic_fetch_add(&journal->ordered_trees, 1, __ATOMIC_ACQ_REL) == UINT32_MAX)
			__builtin_trap();
		RB_INSERT(jbd_data_tree, &trans->data_root, data);
		TAILQ_INSERT_TAIL(&trans->data_queue, data, node);
		trans->ordered_count++;
	}
	return EOK;
Failed:
	if (fresh) jbd_free(data);
	return r;
}

static struct jbd_data *jbd_trans_detach_data(struct jbd_trans *trans)
{
    struct jbd_data *first=TAILQ_FIRST(&trans->data_queue);
    if (!!first!=!!trans->ordered_count || !!first!=!RB_EMPTY(&trans->data_root)) __builtin_trap();
    TAILQ_INIT(&trans->data_queue);
    RB_INIT(&trans->data_root);
    if (first && !__atomic_fetch_sub(&trans->journal->ordered_trees, 1, __ATOMIC_ACQ_REL))
        __builtin_trap();
    return first;
}


static void jbd_trans_release_data(struct jbd_trans *trans)
{
    struct jbd_data *data=jbd_trans_detach_data(trans);
    unsigned count=trans->ordered_count;
    trans->ordered_count=0;
    jbd_data_free_list(data,count);
}

static int jbd_trans_write_ordered(struct jbd_trans *trans)
{
    COST_PHASE_SCOPE(data_only, 1);
    struct jbd_journal *journal=trans->journal;
    KERNEL_LOCK_SCOPE(io); kernel_mutex_lock(&journal->ordered_io,&io);
    if (jbd_journal_error(journal)) return jbd_journal_error(journal);
    struct jbd_io_phase phase = {0};
    jbd_ordered_phase(trans, &phase);
    int error=phase.first?ext4_blocks_set_phase(journal->jbd_fs->bdev,phase.first):EOK;
    if (error) __atomic_store_n(&journal->error,error,__ATOMIC_RELEASE);
    else {
        struct jbd_data *data;
        TAILQ_FOREACH(data,&trans->data_queue,node)
            __atomic_store_n(&data->completed,true,__ATOMIC_RELEASE);
    }
    return error;
}

/**@brief  Add block to a transaction and mark it dirty.
 * @param  trans transaction
 * @param  block block descriptor
 * @return standard error code*/
static uint64_t *jbd_initialized_ranges(struct jbd_buf *jb)
{ return jb->dirty_ranges + jbd_range_map_words(jb->trans->journal); }
static bool jbd_range_bit(const uint64_t *ranges, uint32_t unit)
{ return ranges[unit / 64] & (UINT64_C(1) << (unit % 64)); }
static void jbd_range_set(uint64_t *ranges, uint32_t unit)
{ ranges[unit / 64] |= UINT64_C(1) << (unit % 64); }

enum { JBD_RANGE_ANY = 1, JBD_RANGE_ALL = 2 };
static unsigned jbd_range_test(const uint64_t *ranges, uint32_t first, uint32_t end)
{
    unsigned result = JBD_RANGE_ALL;
    while (first < end) {
        unsigned count = 64 - first % 64;
        if (count > end - first) count = end - first;
        uint64_t mask = (UINT64_MAX >> (64 - count)) << (first % 64);
        uint64_t bits = ranges[first / 64] & mask;
        if (bits) result |= JBD_RANGE_ANY;
        if (bits != mask) result &= ~JBD_RANGE_ALL;
        if (result == JBD_RANGE_ANY) break;
        first += count;
    }
    return result;
}

/* A 4K block has only two map words. Skip a full clean/dirty word at once;
 * the end bound excludes the padding in a 1K block's final word. */
static uint32_t jbd_range_next(const uint64_t *ranges, uint32_t first,
    uint32_t end, bool value)
{
    while (first < end) {
        uint64_t word = value ? ranges[first / 64] : ~ranges[first / 64];
        word >>= first % 64;
        if (word) {
            /* RV's baseline ISA has no ctz instruction or libgcc dependency. */
            unsigned bit = 0;
            if (!(word & UINT32_MAX)) { bit += 32; word >>= 32; }
            if (!(word & 65535U)) { bit += 16; word >>= 16; }
            if (!(word & 255U)) { bit += 8; word >>= 8; }
            if (!(word & 15U)) { bit += 4; word >>= 4; }
            if (!(word & 3U)) { bit += 2; word >>= 2; }
            if (!(word & 1U)) bit++;
            uint32_t next = first + bit;
            return next < end ? next : end;
        }
        first = (first & ~63U) + 64;
    }
    return end;
}
static void jbd_range_fill(uint64_t *ranges, uint32_t first, uint32_t end)
{
    while (first < end) {
        unsigned count = 64 - first % 64;
        if (count > end - first) count = end - first;
        ranges[first / 64] |= (UINT64_MAX >> (64 - count)) << (first % 64);
        first += count;
    }
}

static int jbd_mark_dirty(struct jbd_trans *trans, struct ext4_block *block,
    uint32_t offset, uint32_t length, uint64_t tree_key)
{
    uint32_t size = trans->journal->block_size;
    if (offset > size || length > size - offset || (offset & 31) || (length & 31)) return EINVAL;
    struct jbd_buf *private;
    TAILQ_FOREACH(private, &trans->buf_queue, buf_node) {
        if (!private->private_access || private->block.lb_id != block->lb_id) continue;
        if (tree_key && block->payload != &private->after->payload) return EINVAL;
        if (private->fresh_block && !private->modified && (offset || length != size)) return EINVAL;
        if (!private->modified && length && length <= 1024) {
            private->patch_first = offset / 32;
            private->patch_end = (offset + length) / 32;
        } else if (offset < private->patch_first * 32U ||
                   offset + length > private->patch_end * 32U) private->patch_end = 0;
        private->modified = true;
        private->checked_tree = tree_key;
        private->fresh_copy = false;
        uint64_t *initialized = jbd_initialized_ranges(private);
        uint32_t first = offset / 32, end = (offset + length) / 32;
        if (!(jbd_range_test(initialized, first, end) & JBD_RANGE_ALL)) __builtin_trap();
        jbd_range_fill(private->dirty_ranges, first, end);
        block->data = private->after->data;
        return EOK;
    }
    return EINVAL; /* Writable metadata must first belong to this operation. */
}

int jbd_trans_set_block_dirty_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length)
{ return jbd_mark_dirty(trans, block, offset, length, 0); }

int jbd_trans_set_block_dirty(struct jbd_trans *trans, struct ext4_block *block)
{ return jbd_trans_set_block_dirty_range(trans, block, 0, trans->journal->block_size); }

int jbd_trans_set_tree_dirty_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length, uint64_t tree_key)
{ return jbd_mark_dirty(trans, block, offset, length, tree_key); }

static struct jbd_buf *jbd_trans_find_buf(struct jbd_trans *trans, ext4_fsblk_t lba)
{
    struct jbd_buf *buf;
    TAILQ_FOREACH(buf, &trans->buf_queue, buf_node)
        if (buf->block.lb_id == lba) return buf;
    return NULL;
}

bool jbd_trans_first_tree_copy_checked(struct jbd_trans *trans,
    const struct ext4_block *block, uint64_t key, uint32_t length)
{
    struct jbd_buf *jb = jbd_trans_find_buf(trans, block->lb_id);
    /* The immediate caller can reuse the accepted checksum for the bytes
     * initialized by the first grant. Later borrows can include edits. */
    return jb && jb->fresh_copy && block->payload == &jb->after->payload &&
        __atomic_load_n(&jb->block.payload->tree_verified, __ATOMIC_ACQUIRE) == key &&
        (jbd_range_test(jbd_initialized_ranges(jb), 0, (length + 31U) / 32U) & JBD_RANGE_ALL);
}

static const uint8_t *jbd_before_data(const struct jbd_buf *jb)
{ return jb->before ? jb->before->data : jb->block.payload->data; }

static void jbd_copy_initialized(struct jbd_buf *jb, uint8_t *destination,
    const uint8_t *source)
{
    const uint64_t *initialized = jbd_initialized_ranges(jb);
    uint32_t unit = 0, end = jb->trans->journal->block_size / 32;
    while ((unit = jbd_range_next(initialized, unit, end, true)) < end) {
        uint32_t first = unit;
        unit = jbd_range_next(initialized, first, end, false);
        memcpy(destination + first * 32U, source + first * 32U, (unit - first) * 32U);
    }
}

static int jbd_materialize_before(struct jbd_buf *jb)
{
    if (jb->before) return EOK;
    struct jbd_image *image = jbd_image_alloc(jb->trans->journal);
    if (!image) return ENOMEM;
    jbd_copy_initialized(jb, image->data, jb->block.payload->data);
    jb->before = image;
    return EOK;
}

static int jbd_initialize_range(struct jbd_buf *jb,
    const struct ext4_block_payload *accepted, uint32_t offset, uint32_t length,
    bool unchanged)
{
    uint64_t *initialized = jbd_initialized_ranges(jb);
    uint32_t unit = offset / 32, end = (offset + length + 31U) / 32;
    /* The first accepted payload already owns the baseline. Only a clean
     * record which actually starts from newer bytes needs writable storage. */
    if (!jb->before && !unchanged) {
        for (uint32_t next = unit;
             (next = jbd_range_next(jb->dirty_ranges, next, end, false)) < end;) {
            uint32_t first = next;
            next = jbd_range_next(jb->dirty_ranges, first, end, true);
            if (!memcmp(jb->block.payload->data + first * 32U,
                        accepted->data + first * 32U, (next - first) * 32U)) continue;
            int result = jbd_materialize_before(jb);
            if (result) return result;
            break;
        }
    }
    const uint8_t *base = jbd_before_data(jb);
    unsigned present = jbd_range_test(initialized, unit, end);
    if ((present & JBD_RANGE_ALL) &&
        (unchanged || !memcmp(base + unit * 32U,
            accepted->data + unit * 32U, (end - unit) * 32U))) return EOK;
    if (!(present & JBD_RANGE_ANY)) {
        size_t bytes = (end - unit) * 32U;
        if (jb->before)
            memcpy((uint8_t *)jb->before->data + unit * 32U, accepted->data + unit * 32U, bytes);
        memcpy((uint8_t *)jb->after->data + unit * 32U, accepted->data + unit * 32U, bytes);
        jbd_range_fill(initialized, unit, end);
        return EOK;
    }
    while (unit < end) {
        if (jbd_range_bit(initialized, unit) && (jbd_range_bit(jb->dirty_ranges, unit) ||
            !memcmp(base + unit * 32U, accepted->data + unit * 32U, 32))) {
            unit++; continue;
        }
        uint32_t first = unit;
        do { jbd_range_set(initialized, unit++); }
        while (unit < end && (!jbd_range_bit(initialized, unit) ||
            (!jbd_range_bit(jb->dirty_ranges, unit) &&
             memcmp(base + unit * 32U, accepted->data + unit * 32U, 32))));
        size_t bytes = (unit - first) * 32U;
        if (jb->before)
            memcpy((uint8_t *)jb->before->data + first * 32U,
                accepted->data + first * 32U, bytes);
        memcpy((uint8_t *)jb->after->data + first * 32U,
            accepted->data + first * 32U, bytes);
    }
    return EOK;
}

static int jbd_rebind_private_range(struct jbd_buf *jb,
    struct ext4_block *block, uint32_t offset, uint32_t length)
{
    if (!jb->private_access) return EOK;
    uint32_t first = offset / 32, end = (offset + length + 31U) / 32;
    int result = EOK;
    /* Dirty units are already initialized and owned by this private view.
     * New accepted bytes matter only for a clean or uninitialized unit;
     * publication still checks every dirty unit against its baseline. */
    if (!(jbd_range_test(jb->dirty_ranges, first, end) & JBD_RANGE_ALL)) {
        struct ext4_block_payload *accepted;
        {
            KERNEL_TASK_LOCK_SCOPE(guard, &block->buf->bc->metadata);
            accepted = block->buf->current_payload;
            ext4_block_payload_get(accepted);
        }
        /* Compare only the requested record's baseline. Another record can
         * be accepted while this task holds an unmarked modified ref. Keep
         * the first accepted baseline identity across clean-range refresh. */
        bool unchanged = jb->block.payload == accepted;
        result = jbd_initialize_range(jb, accepted, offset, length, unchanged);
        ext4_block_payload_put(accepted);
    }
    if (!result) ext4_block_rebind(block, &jb->after->payload);
    return result;
}

int jbd_trans_borrow_private(struct jbd_trans *trans, struct ext4_block *block,
    ext4_fsblk_t lba, uint32_t offset, uint32_t length,
    enum ext4_block_access access, bool *found)
{
    struct jbd_buf *jb = jbd_trans_find_buf(trans, lba);
    *found = jb && jb->private_access;
    if (!*found) return EOK;
    if (access == EXT4_BLOCK_WRITE && (jbd_journal_error(trans->journal) || trans->error))
        return jbd_journal_error(trans->journal) ? jbd_journal_error(trans->journal) : trans->error;
    uint32_t first = offset / 32, end = (offset + length + 31U) / 32;
    bool clean = !(jbd_range_test(jb->dirty_ranges, first, end) & JBD_RANGE_ALL);
    struct ext4_block_payload *newer = ext4_bcache_borrow_owned(&jb->block,
        &jb->after->payload, clean, block);
    int result = clean ? jbd_initialize_range(jb, newer ? newer : jb->block.payload,
        offset, length, !newer) : EOK;
    if (newer) ext4_block_payload_put(newer);
    if (result) ext4_bcache_free_read(block->buf->bc, block);
    else {
        jb->fresh_copy = false;
        if (access == EXT4_BLOCK_WRITE) {
            if (jb->checked_tree)
                __atomic_store_n(&jb->after->payload.directory_layout, UINT32_MAX, __ATOMIC_RELAXED);
            jb->checked_tree = 0;
        }
    }
    return result;
}

enum jbd_private_init { JBD_COPY, JBD_FRESH, JBD_DEFER_SUPER, JBD_REPLACE_INODE };

static int jbd_prepare_private(struct jbd_trans *trans, struct ext4_block *block,
    uint32_t offset, uint32_t length, enum jbd_private_init init)
{
    struct jbd_journal *journal = trans->journal;
    struct jbd_buf *jb;
    /* The home cache stays at its accepted version. All writable references
     * within this operation share one private replacement. */
    struct jbd_image *image;
    struct jbd_create_buffers *batch = trans->create_buffers;
    if (batch && batch->count) {
        jb = batch->records[--batch->count];
        image = jb->after;
    } else {
        void *control;
        image = jbd_image_alloc_control(journal, jbd_private_record_size(journal), &control);
        if (!image) return ENOMEM;
        jb = control;
    }
    /* Charge the home loan and give the private image to the client under
     * one cache guard. A quota denial leaves the original descriptor intact. */
    if (!jbd_memory_bind_private(journal, block, &jb->block, &image->payload)) {
        jbd_image_free(image);
        jbd_free(jb);
        return ENOMEM;
    }
    jb->after = image;
    /* A reference can survive earlier transactions. Its read view remains
     * stable, but a new write must start from the latest accepted version. */
    jb->trans = trans;
    jb->private_access = true;
    jb->fresh_block = init == JBD_FRESH;
    jb->fresh_copy = init == JBD_COPY;
    if (init == JBD_FRESH) jbd_range_fill(jbd_initialized_ranges(jb), 0, length / 32);
    else if (init == JBD_COPY) {
        /* No previous private view exists, so every requested unit is clean. */
        uint32_t first = offset / 32, end = (offset + length + 31U) / 32;
        memcpy((uint8_t *)image->data + first * 32U, jb->block.data + first * 32U,
               (end - first) * 32U);
        jbd_range_fill(jbd_initialized_ranges(jb), first, end);
    }
    TAILQ_INSERT_HEAD(&trans->buf_queue, jb, buf_node);
    trans->data_cnt++;
    return EOK;
}

static inline int write_range_status(struct jbd_trans *trans, uint32_t offset, uint32_t length)
{
    struct jbd_journal *journal = trans->journal;
    if (offset > journal->block_size || !length || length > journal->block_size - offset)
        return EINVAL;
    int error = jbd_journal_error(journal);
    return error ? error : trans->error;
}

int jbd_trans_prepare_unowned_range(struct jbd_trans *trans, struct ext4_block *block,
    uint32_t offset, uint32_t length)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    int error = write_range_status(trans, offset, length);
    return error ? error : jbd_prepare_private(trans, block, offset, length, JBD_COPY);
}

int jbd_trans_prepare_inode_replacement(struct jbd_trans *trans, struct ext4_block *block,
    uint32_t offset, uint32_t length)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    if (((offset | length) & 31U) ||
        length < offsetof(struct ext4_inode, generation) + sizeof(uint32_t)) return EINVAL;
    int result = write_range_status(trans, offset, length);
    if (!result)
        result = jbd_prepare_private(trans, block, offset, length, JBD_REPLACE_INODE);
    if (result) return result;

    /* Binding acquired the exact accepted baseline for conflict detection.
     * Only its generation survives allocation of this slot. */
    struct jbd_buf *record = TAILQ_FIRST(&trans->buf_queue);
    const struct ext4_inode *previous = (const void *)(record->block.data + offset);
    struct ext4_inode *inode = (void *)(block->data + offset);
    memset(inode, 0, length);
    inode->generation = previous->generation;
    jbd_range_fill(jbd_initialized_ranges(record), offset / 32, (offset + length) / 32);
    return EOK;
}

int jbd_trans_prepare_checked_patch(struct jbd_trans *trans, struct ext4_block *block,
    uint32_t offset, uint32_t length, uint32_t checksum_offset)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    bool separate_checksum=checksum_offset!=UINT32_MAX &&
        (checksum_offset<offset || checksum_offset-offset>=length);
    if (((offset | length) & 31U) || (checksum_offset!=UINT32_MAX && (checksum_offset&31U)))
        return EINVAL;
    int result = write_range_status(trans, offset, length);
    if (!result && separate_checksum) {
        result = write_range_status(trans, checksum_offset, 32);
    }
    if (result) return result;
    if (jbd_trans_find_buf(trans, block->lb_id)) return ENOTSUP;
    /* Binding transfers the current payload loan to the accepted block.
     * Its new owner holds the original bytes if the identities match. */
    uintptr_t baseline = (uintptr_t)block->payload;
    result = jbd_prepare_private(trans, block, offset, length, JBD_COPY);
    if (!result) {
        struct jbd_buf *record = TAILQ_FIRST(&trans->buf_queue);
        if ((uintptr_t)record->block.payload != baseline) result = EAGAIN;
        else if (separate_checksum)
            result = jbd_initialize_range(record, record->block.payload, checksum_offset, 32, true);
    }
    return result;
}

/* A set of disjoint ranges in the same validated leaf shares the first
 * loan and its pinned baseline. No second cache acquisition is needed. */
int jbd_trans_prepare_checked_ranges(struct jbd_trans *trans, struct ext4_block *block,
    const struct jbd_patch_range *ranges, unsigned count, uint32_t checksum_offset)
{
    if (!count) return EINVAL;
    int result = jbd_trans_prepare_checked_patch(trans, block, ranges[0].offset,
        ranges[0].length, checksum_offset);
    if (result) return result;
    struct jbd_buf *record = TAILQ_FIRST(&trans->buf_queue);
    for (unsigned i = 1; i < count; i++) {
        uint32_t offset = ranges[i].offset, length = ranges[i].length;
        if (((offset | length) & 31U) || !length ||
            offset + length > trans->journal->block_size) return EINVAL;
        result = jbd_initialize_range(record,record->block.payload,offset,length,true);
        if (result) return result;
    }
    return EOK;
}

/* The block-group writer covers every bitmap edit up to publication.
 * A matching private checksum describes all previous changes in this
 * transaction. Fill only previously untouched units from the pinned
 * baseline. No cache loan or complete bitmap checksum is needed. */
bool jbd_trans_checked_bitmap_view(struct jbd_trans *trans, struct ext4_block *view,
    ext4_fsblk_t lba, uint64_t key, uint32_t offset, uint32_t length)
{
    if (!key || !trans->operation.retiring_inode || write_range_status(trans, offset, length))
        return false;
    struct jbd_buf *jb = jbd_trans_find_buf(trans, lba);
    if (!jb || !jb->private_access || jb->before || jb->checked_tree != key) return false;
    if (jbd_initialize_range(jb, jb->block.payload, offset, length, true)) return false;
    *view = (struct ext4_block){.lb_id=lba, .buf=jb->block.buf, .data=jb->after->data,
        .payload=&jb->after->payload};
    return true;
}

int jbd_trans_get_write_access_range(struct jbd_trans *trans,
    struct ext4_block *block, uint32_t offset, uint32_t length)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    int error = write_range_status(trans, offset, length);
    if (error) return error;
    struct jbd_buf *jb = jbd_trans_find_buf(trans, block->lb_id);
    if (!jb) return jbd_prepare_private(trans, block, offset, length, JBD_COPY);
    int result = jbd_rebind_private_range(jb, block, offset, length);
    if (!result) {
        if (jb->checked_tree)
            __atomic_store_n(&jb->after->payload.directory_layout, UINT32_MAX, __ATOMIC_RELAXED);
        jb->checked_tree = 0;
        jb->fresh_copy = false;
    }
    return result;
}

int jbd_trans_reserve_superblock(struct jbd_trans *trans, struct ext4_block *block)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    uint32_t offset = EXT4_SUPERBLOCK_OFFSET % trans->journal->block_size;
    uint32_t length = sizeof(struct ext4_sblock);
    int result = write_range_status(trans, offset, length);
    if (result) return result;
    if (jbd_trans_find_buf(trans, block->lb_id)) {
        result = jbd_trans_get_write_access_range(trans, block, offset, length);
        return result ? result : jbd_mark_dirty(trans, block, offset, length, 0);
    }
    result = jbd_prepare_private(trans, block, offset, length, JBD_DEFER_SUPER);
    /* Reserve a wire record now. An earlier read still borrows the old bytes
     * because the range is clean until the typed update is materialized. */
    if (!result) TAILQ_FIRST(&trans->buf_queue)->modified = true;
    return result;
}

static struct jbd_buf *running_metadata_block(struct jbd_journal *journal,
    struct jbd_trans *running, ext4_fsblk_t lba)
{
    if (!running) return NULL;
    struct jbd_block_rec *record = jbd_trans_block_rec_lookup(journal, lba);
    struct jbd_buf *buffer = record ? TAILQ_LAST(&record->dirty_buf_queue, jbd_buf_dirty) : NULL;
    if (!buffer || buffer->trans != running || buffer->block.payload != &buffer->after->payload)
        return NULL;
    return buffer;
}

bool jbd_prepare_inode_edit(struct jbd_trans *trans,const struct ext4_inode_ref *ref,
    struct jbd_inode_edit *edit)
{
    struct jbd_journal *journal=trans->journal;
    unsigned size=ext4_get16(ext4_fs_super(ref->fs),inode_size);
    unsigned offset=(const uint8_t *)ref->inode-ref->block.data;
    if (size>sizeof(edit->bytes) || size<EXT4_GOOD_OLD_INODE_SIZE ||
        offset>journal->block_size || size>journal->block_size-offset ||
        ref->block.lb_id==EXT4_SUPERBLOCK_OFFSET/journal->block_size) return false;
    {
        JBD_STATE_READ_SCOPE(journal);
        struct jbd_trans *running=journal->running;
        struct jbd_buf *buf=running_metadata_block(journal,running,ref->block.lb_id);
        /* The three running owners plus our temporary read reference. */
        if (!buf || buf->block.payload!=ref->block.payload ||
            __atomic_load_n(&ref->block.payload->references,__ATOMIC_ACQUIRE)!=4) return false;
        edit->sequence=running->sequence;
        edit->version=buf->block.buf->version;
    }
    edit->lba=ref->block.lb_id;
    edit->schema=ext4_fs_inode_record_schema(ref);
    edit->offset=offset;
    edit->size=size;
    memcpy(edit->bytes,ref->inode,size);
    return true;
}

static int publish_inode_edit(struct jbd_trans *running,const struct jbd_inode_edit *edit)
{
    struct jbd_buf *buf=running_metadata_block(running->journal,running,edit->lba);
    if (!buf) return EAGAIN;
    struct ext4_block_patch change={edit->offset,edit->size,edit->bytes};
    struct ext4_running_patch target={
        .block=&buf->block,.version=edit->version,.patches=&change,.count=1,
        .inode_schema=edit->schema,.inode_record=edit->offset/edit->size};
    return ext4_bcache_patch_running(&target,1) ? EOK : EAGAIN;
}

static struct jbd_buf *running_superblock(struct jbd_journal *journal, struct jbd_trans *running)
{
    return running_metadata_block(journal, running, EXT4_SUPERBLOCK_OFFSET / journal->block_size);
}

static bool running_super_available(struct jbd_journal *journal)
{
    struct jbd_buf *buffer = running_superblock(journal, journal->running);
    return buffer && buffer->accepted_super &&
        __atomic_load_n(&buffer->block.payload->references, __ATOMIC_ACQUIRE) == 3;
}

/* The serial mount writer or the journal state reader protects both lookups.
 * Only the caller's inode loan and numeric version survive this snapshot. */
static bool snapshot_create_metadata(struct jbd_trans *trans, const struct ext4_block *parent)
{
    struct jbd_journal *journal = trans->journal;
    struct jbd_buf *buffer = running_metadata_block(journal, journal->running, parent->lb_id);
    if (!buffer || buffer->block.payload != parent->payload ||
        __atomic_load_n(&parent->payload->references, __ATOMIC_ACQUIRE) != 4)
        return false;
    trans->parent_times.sequence = journal->running->sequence;
    trans->parent_times.version = buffer->block.buf->version;
    trans->parent_times.super_available = running_super_available(journal);
    return true;
}

bool jbd_trans_stage_parent_times(struct jbd_trans *trans, const struct ext4_inode_ref *parent,
    struct ext4_inode *updated)
{
    struct jbd_journal *journal = trans->journal;
    ext4_fsblk_t lba = parent->block.lb_id;
    if (!journal->grouped || trans->parent_times.sequence ||
        lba == EXT4_SUPERBLOCK_OFFSET / journal->block_size ||
        jbd_trans_find_buf(trans, lba)) return false;
    uint32_t offset = (const uint8_t *)parent->inode - parent->block.data;
    uint16_t size = ext4_get16(&parent->fs->sb, inode_size);
    if ((size != EXT4_GOOD_OLD_INODE_SIZE && size != 256) ||
        offset > journal->block_size || size > journal->block_size - offset)
        return false;
    if (ext4_fs_serial_writer(parent->fs)) {
        if (!snapshot_create_metadata(trans, &parent->block)) return false;
    } else {
        JBD_STATE_READ_SCOPE(journal);
        if (!snapshot_create_metadata(trans, &parent->block)) return false;
    }
    ext4_fs_update_inode_times_checksum(parent, updated);
    struct jbd_parent_times *times = &trans->parent_times;
    times->inode_schema = ext4_fs_inode_record_schema(parent);
    times->lba = lba;
    times->offset = offset;
    times->size = size;
    times->base[0] = updated->change_inode_time;
    times->base[1] = updated->modification_time;
    times->checksum_lo = updated->osd2.linux2.checksum_lo;
    if (size > EXT4_GOOD_OLD_INODE_SIZE) {
        times->extra[0] = updated->ctime_extra;
        times->extra[1] = updated->mtime_extra;
        times->checksum_hi = updated->checksum_hi;
    }
    return true;
}

bool jbd_trans_try_reuse_superblock(struct jbd_trans *trans)
{
    struct jbd_journal *journal = trans->journal;
    struct ext4_operation *operation = &trans->operation;
    if (!journal->grouped || !operation->inode_delta ||
        (operation->block_delta && !(trans->parent_times.sequence &&
          operation->inode_delta>0 && operation->block_delta>0)) ||
        operation->ro_flags_add || operation->orphan_chain || operation->orphan_metadata ||
        (!trans->parent_times.sequence && !ext4_fs_serial_writer(operation->fs)) ||
        jbd_trans_find_buf(trans, EXT4_SUPERBLOCK_OFFSET / journal->block_size))
        return false;

    /* A qualified directory operation already sampled the same running group. Its
     * acceptance will revalidate both records together or retry privately.
     * Other callers here hold the serial mount writer. */
    if (trans->parent_times.sequence) {
        if (!trans->parent_times.super_available) return false;
        trans->reused_super_sequence = trans->parent_times.sequence;
    } else {
        if (!running_super_available(journal)) return false;
        trans->reused_super_sequence = journal->running->sequence;
    }
    return true;
}

int jbd_trans_get_new_access(struct jbd_trans *trans, struct ext4_block *block)
{
    COST_SCOPE(prepare_cost, JOURNAL_RECORD_PREPARE_TICKS);
    int error = jbd_journal_error(trans->journal);
    if (error || trans->error) return error ? error : trans->error;
    return jbd_prepare_private(trans, block, 0, trans->journal->block_size, JBD_FRESH);
}

int jbd_trans_get_write_access(struct jbd_trans *trans, struct ext4_block *block)
{ return jbd_trans_get_write_access_range(trans, block, 0, trans->journal->block_size); }

static void jbd_discard_allocation_claims(struct jbd_trans *trans)
{
    struct jbd_allocation_group *group;
    while ((group=trans->allocation_groups)) {
        struct jbd_quarantine *range;
        while ((range=LIST_FIRST(&group->ranges))) {
            if (!range->allocation || range->owner!=trans) __builtin_trap();
            LIST_REMOVE(range,node);
            RB_REMOVE(jbd_quarantine_tree,&trans->journal->quarantine_index[0],range);
            jbd_free(range);
        }
        trans->allocation_groups=group->next;
        jbd_free(group);
    }
}

static int jbd_claim_versions(struct jbd_trans *trans,bool apply)
{
    struct ext4_fs *fs=trans->operation.fs;
    struct ext4_sblock *sb=ext4_fs_super(fs);
    uint32_t size=ext4_sb_get_desc_size(sb);
    for (struct jbd_allocation_group *group=trans->allocation_groups;group;group=group->next) {
        struct jbd_buf *descriptor=group->descriptor,*bitmap=group->bitmap;
        uint8_t *slice=(uint8_t *)descriptor->after->data+group->descriptor_offset;
        struct ext4_bgroup *bg=(void *)slice;
        if (!descriptor->modified || !bitmap->modified) __builtin_trap();
        if (!apply) {
            /* Rebase exactly the typed records; generic edits to a different
             * descriptor in the same GDT block still get conflict checking. */
            memcpy(slice,descriptor->block.buf->data+group->descriptor_offset,size);
            memcpy(bitmap->after->data,bitmap->block.buf->data,trans->journal->block_size);
            continue;
        }
        uint32_t free=ext4_bg_get_free_blocks_count(bg,sb);
        if (free<group->count || ext4_bg_has_flag(bg,EXT4_BLOCK_GROUP_BLOCK_UNINIT))
            return EUCLEAN;
        void *bytes=bitmap->after->data;
        struct jbd_quarantine *range;
        struct ext4_bitmap_delta changes={0};
        LIST_FOREACH(range,&group->ranges,node) {
            uint32_t bit=ext4_fs_addr_to_idx_bg(sb,range->first);
            for (uint32_t i=0;i<range->count;i++) {
                if (!ext4_bmap_is_bit_clr(bytes,bit+i)) return EUCLEAN;
                ext4_bmap_bit_set(bytes,bit+i);
            }
            ext4_balloc_track_range(sb,&changes,bit,range->count);
        }
        ext4_bg_set_free_blocks_count(bg,sb,free-group->count);
        struct ext4_block_group_ref view={.fs=fs,.block_group=bg,.index=group->group};
        bitmap->checked_tree=ext4_balloc_allocated_csum(&view,bytes,
            bitmap->block.buf->current_payload,&changes);
        ext4_fs_update_bg_csum(sb,group->group,bg);
    }
    return EOK;
}

/* The running group owns both its image and its descriptor. Together with
 * the cache and the edit's baseline these account for all four references
 * when neither version has an outstanding observer. */
static bool jbd_patch_running(struct jbd_buf *jb, const struct jbd_buf *running, unsigned *budget)
{
    struct ext4_block_payload *current = jb->block.payload;
    if (current != &running->after->payload || current != running->block.payload ||
        (!budget && __atomic_load_n(&current->references, __ATOMIC_ACQUIRE) != 4) ||
        __atomic_load_n(&jb->after->payload.references, __ATOMIC_ACQUIRE) != 1)
        return false;
    uint32_t size = jb->trans->journal->block_size, end = size / 32;
    /* Each unlink can touch two disjoint headers. Keep the total byte
     * budget below unchanged even when a batch has several such holes. */
    struct ext4_block_patch patches[9];
    uint32_t bytes = 0;
    unsigned count = 0;
    if (jb->patch_end) {
        bytes = (jb->patch_end - jb->patch_first) * 32U;
        if (bytes > size / 4) return false;
        unsigned offset = jb->patch_first * 32U;
        patches[count++] = (struct ext4_block_patch){offset, bytes,
            (const uint8_t *)jb->after->data + offset};
    } else for (uint32_t first = jbd_range_next(jb->dirty_ranges, 0, end, true);
         first < end;) {
        if (count == sizeof(patches) / sizeof(patches[0])) return false;
        uint32_t last = jbd_range_next(jb->dirty_ranges, first, end, false);
        uint32_t length = (last - first) * 32U;
        bytes += length;
        if (bytes > 1024 || bytes > size / 4) return false;
        unsigned offset = first * 32U;
        patches[count++] = (struct ext4_block_patch){offset, length,
            (const uint8_t *)jb->after->data + offset};
        first = jbd_range_next(jb->dirty_ranges, last, end, true);
    }
    uint32_t directory = jb->checked_tree ?
        __atomic_load_n(&jb->after->payload.directory_layout, __ATOMIC_RELAXED) : 0;
    if (budget) {
        if (!count || bytes > *budget ||
            !ext4_bcache_patch_joined_locked(&jb->block,patches,count,jb->checked_tree,directory))
            return false;
        *budget -= bytes;
        return true;
    }
    return count && ext4_bcache_patch_current(&jb->block, 4, patches, count,
        jb->checked_tree, directory, true);
}

/* The journal state writer has validated every private version. Only
 * already-owned records can join here. A sparse edit or an unseen table
 * block must not prevent subsequent leaf edits from sharing the guard. */
static unsigned join_small_edits(struct jbd_trans *trans, struct jbd_trans *running,
                                 struct jbd_buf *super, struct jbd_buf **retired)
{
    struct ext4_bcache *cache=trans->operation.fs->bdev->bc;
    unsigned n=0, budget=1024;
    /* Concurrent directories have a separate superblock image in front of
     * the bitmap edits. Its counter merge belongs to the ordinary pass. */
    struct jbd_buf *jb=TAILQ_FIRST(&trans->buf_queue);
    if (super && jb==super) jb=TAILQ_NEXT(jb,buf_node);
    if (!jb) return 0;
    KERNEL_TASK_LOCK_SCOPE(guard,&cache->metadata);
    struct jbd_buf *next;
    for (unsigned left=JBD_BUFFER_RETURN_BATCH-1U; left && jb && budget; --left,jb=next) {
        next=TAILQ_NEXT(jb,buf_node);
        if (!jb->private_access || !jb->modified ||
            jb->before || jb->reserved_rec || jb->block.buf->bc!=cache) continue;
        struct jbd_block_rec *rec=jb->block_rec;
        if (!rec || rec->trans!=running) continue;
        struct jbd_buf *old=TAILQ_LAST(&rec->dirty_buf_queue,jbd_buf_dirty);
        if (!old || old->trans!=running || old->accepted_super ||
            jb->block.buf->end_write_arg!=old || jb->block.buf->end_write!=jbd_trans_end_write)
            continue;
        if ((jb->patch_end && (jb->patch_end-jb->patch_first)*32U>budget) ||
            !jbd_patch_running(jb,old,&budget)) continue;
        jbd_put_private_record_state_held(trans->journal,rec);
        TAILQ_REMOVE(&trans->buf_queue,jb,buf_node);
        trans->data_cnt--;
        retired[n++]=jb;
    }
    return n;
}

static int jbd_publish_reused_metadata(struct jbd_trans *trans, struct jbd_trans *running)
{
    _Static_assert(offsetof(struct ext4_inode, modification_time) ==
        offsetof(struct ext4_inode, change_inode_time) + sizeof(uint32_t), "inode time pair layout");
    _Static_assert(offsetof(struct ext4_inode, mtime_extra) ==
        offsetof(struct ext4_inode, ctime_extra) + sizeof(uint32_t), "inode extra time pair layout");
    _Static_assert(offsetof(struct ext4_inode, osd2.linux2.checksum_lo) + sizeof(uint16_t) <=
        EXT4_GOOD_OLD_INODE_SIZE, "low checksum fits an old inode");
    _Static_assert(offsetof(struct ext4_inode, mtime_extra) + sizeof(uint32_t) <= 256 &&
        offsetof(struct ext4_inode, checksum_hi) + sizeof(uint16_t) <= 256,
        "extra times and high checksum fit a 256-byte inode");
    struct jbd_journal *journal = trans->journal;
    struct ext4_operation *operation = &trans->operation;
    if (!running || (!trans->parent_times.sequence && !ext4_fs_serial_writer(operation->fs)))
        return EAGAIN;
    struct ext4_running_patch targets[2];
    unsigned count = 0;
    uint32_t counts[2];
    struct ext4_block_patch super_patches[2], parent_patches[4];
    if (trans->reused_super_sequence) {
        if (running->sequence != trans->reused_super_sequence) return EAGAIN;
        struct jbd_buf *buffer = running_superblock(journal, running);
        if (!buffer || !buffer->accepted_super) return EAGAIN;
        unsigned offset = EXT4_SUPERBLOCK_OFFSET % journal->block_size;
        int result = ext4_operation_prepare_super(operation, NULL);
        if (result) return result;
        counts[0] = to_le32((uint32_t)operation->super_publish.blocks);
        counts[1] = to_le32(operation->super_publish.inodes);
        super_patches[0] = (struct ext4_block_patch){
            offset + offsetof(struct ext4_sblock, free_blocks_count_lo), sizeof(counts), counts};
        super_patches[1] = (struct ext4_block_patch){
            offset + offsetof(struct ext4_sblock, checksum), sizeof(operation->super_publish.checksum),
            &operation->super_publish.checksum};
        targets[count++] = (struct ext4_running_patch){
            .block = &buffer->block, .version = buffer->block.buf->version,
            .patches = super_patches, .count = 2};
    }
    const struct jbd_parent_times *parent = &trans->parent_times;
    if (parent->sequence) {
        if (running->sequence != parent->sequence || jbd_trans_find_buf(trans, parent->lba))
            return EAGAIN;
        struct jbd_buf *buffer = running_metadata_block(journal, running, parent->lba);
        if (!buffer) return EAGAIN;
        uint32_t offset = parent->offset;
        parent_patches[0] = (struct ext4_block_patch){
            offset + offsetof(struct ext4_inode, change_inode_time), sizeof(parent->base), parent->base};
        parent_patches[1] = (struct ext4_block_patch){
            offset + offsetof(struct ext4_inode, osd2.linux2.checksum_lo),
            sizeof(parent->checksum_lo), &parent->checksum_lo};
        unsigned fields = 2;
        if (parent->size > EXT4_GOOD_OLD_INODE_SIZE) {
            parent_patches[2] = (struct ext4_block_patch){
                offset + offsetof(struct ext4_inode, ctime_extra), sizeof(parent->extra), parent->extra};
            parent_patches[3] = (struct ext4_block_patch){
                offset + offsetof(struct ext4_inode, checksum_hi),
                sizeof(parent->checksum_hi), &parent->checksum_hi};
            fields = 4;
        }
        targets[count++] = (struct ext4_running_patch){
            .block = &buffer->block, .version = parent->version,
            .patches = parent_patches, .count = fields, .inode_schema = parent->inode_schema,
            .inode_record = offset / parent->size};
    }
    return ext4_bcache_patch_running(targets, count) ? EOK : EAGAIN;
}

/* All records and credits were reserved before publication. Validate the full
 * operation before publishing any home block; unrelated accepted bytes are
 * retained when separate records share one physical block. */
static int jbd_publish_private(struct jbd_trans *trans, struct jbd_trans *running)
{
    COST_SCOPE(publish_cost, JOURNAL_PUBLISH_TICKS);
    struct jbd_journal *journal = trans->journal;
    struct jbd_buf *jb, *super = NULL;
    if (!trans->reused_super_sequence && ext4_operation_super_changed(&trans->operation)) {
        struct ext4_operation *op = &trans->operation;
        uint64_t lba = EXT4_SUPERBLOCK_OFFSET / journal->block_size;
        super = jbd_trans_find_buf(trans, lba);
        if (!super || !super->private_access || !super->modified) __builtin_trap();
        size_t offset = EXT4_SUPERBLOCK_OFFSET % journal->block_size;
        /* Merge into the prepared private image. Acceptance below is still
         * the only point at which the new superblock can become visible. */
        struct ext4_sblock *merged = (void *)((uint8_t *)super->after->data + offset);
        int result = ext4_operation_prepare_super(op, merged);
        if (result) return result;
        uint32_t first = offset / 32, end = (offset + sizeof(*merged)) / 32;
        jbd_range_fill(jbd_initialized_ranges(super), first, end);
        jbd_range_fill(super->dirty_ranges, first, end);
        super->patch_end = 0;
    }
    if (trans->allocation_groups) (void)jbd_claim_versions(trans,false);
    TAILQ_FOREACH(jb, &trans->buf_queue, buf_node) {
        if (!jb->private_access || !jb->modified) continue;
        const uint8_t *base = jbd_before_data(jb), *next = jb->after->data;
        const uint8_t *current = jb->block.buf->data;
        /* Accepted versions are immutable. The original version still being
         * current proves that no competing publication changed these bytes. */
        if (jb->block.buf->current_payload == jb->block.payload) continue;
        uint32_t end = journal->block_size / 32;
        /* A partial edit's checksum includes bytes outside its dirty units.
         * Replacing any part of that accepted baseline requires rebuilding it. */
        if (jb->checked_tree && !(jbd_range_test(jb->dirty_ranges, 0, end) & JBD_RANGE_ALL))
            return EAGAIN;
        for (uint32_t unit = 0;
             (unit = jbd_range_next(jb->dirty_ranges, unit, end, true)) < end;) {
            uint32_t first = unit;
            unit = jbd_range_next(jb->dirty_ranges, first, end, false);
            if (jb == super) {
                uint32_t start = (EXT4_SUPERBLOCK_OFFSET % journal->block_size) / 32;
                uint32_t finish = start + sizeof(struct ext4_sblock) / 32;
                /* Typed superblock changes were checked and merged against
                 * the latest accepted counters above. Other bytes sharing
                 * this block still require ordinary conflict validation. */
                if (first < start && unit > start) unit = start;
                else if (first >= start && first < finish) {
                    if (unit > finish) unit = finish;
                    continue;
                }
            }
            size_t offset = first * 32U, bytes = (unit - first) * 32U;
            if (!memcmp(current + offset, base + offset, bytes) ||
                !memcmp(current + offset, next + offset, bytes)) continue;
            for (uint32_t i = offset; i < offset + bytes; i++)
                if (current[i] != base[i] && current[i] != next[i]) return EAGAIN;
        }
    }
    if (trans->allocation_groups) {
        int result=jbd_claim_versions(trans,true);
        if (result) return result;
    }
    /* The private edits have passed validation. The existing running record
     * already carries the superblock's log credit and checkpoint ownership. */
    if (trans->reused_super_sequence || trans->parent_times.sequence) {
        int result = jbd_publish_reused_metadata(trans, running);
        if (result) return result;
    }
    struct jbd_trans *owner = running ? running : trans;
    struct jbd_buf *local[JBD_BUFFER_RETURN_BATCH];
    struct jbd_buf **retired = trans->retired ? trans->retired->buffers : local;
    unsigned retired_count = running && trans->operation.retiring_inode ?
        join_small_edits(trans,running,super,retired) : 0;
    struct jbd_buf *next_jb;
    TAILQ_FOREACH_SAFE(jb, &trans->buf_queue, buf_node, next_jb) {
        if (!jb->private_access || !jb->modified) continue;
        jbd_image_free(jb->before); jb->before = NULL;
        /* The prepare borrow prevents removal. Only an unindexed candidate
         * needs to check whether another operation published first. */
        struct jbd_block_rec *rec=jb->block_rec;
        if (!rec) rec=jbd_trans_block_rec_lookup(journal,jb->block.lb_id);
        if (rec) {
            jbd_free(jb->reserved_rec);
            if (rec->trans != owner) jbd_trans_change_ownership(rec, owner);
        }
        else {
            rec = jb->reserved_rec;
            if (!rec) __builtin_trap();
            rec->lba = jb->block.lb_id; rec->trans = owner;
            TAILQ_INIT(&rec->dirty_buf_queue);
            LIST_INSERT_HEAD(&owner->tbrec_list, rec, tbrec_node);
            if (RB_INSERT(jbd_block, &journal->block_rec_root, rec)) __builtin_trap();
        }
        /* The accepted transaction now owns the entry before its preparer
         * drops the borrow; no index gap or replacement allocation is needed. */
        jbd_put_private_record_state_held(journal, jb->block_rec);
        jb->reserved_rec = NULL;
        jb->block_rec = rec;
        struct ext4_buf *buf = jb->block.buf;
        struct jbd_buf *old = running ? TAILQ_LAST(&rec->dirty_buf_queue, jbd_buf_dirty) : NULL;
        bool joining = old && old->trans == running;
        bool patched = joining && jbd_patch_running(jb, old, NULL);
        if (!patched) {
            /* A checked partial edit was validated against its original
             * baseline. Its initialized clean bytes are still current. */
            const uint64_t *keep = jb->checked_tree ? jbd_initialized_ranges(jb) : jb->dirty_ranges;
            uint32_t end = journal->block_size / 32;
            for (uint32_t unit = 0;
                 (unit = jbd_range_next(keep, unit, end, false)) < end;) {
                uint32_t first = unit;
                unit = jbd_range_next(keep, first, end, true);
                memcpy((uint8_t *)jb->after->data + first * 32U,
                    buf->data + first * 32U, (unit - first) * 32U);
            }
        }
        if (running) {
            TAILQ_REMOVE(&trans->buf_queue, jb, buf_node);
            trans->data_cnt--;
        }
        if (joining) {
            /* The running group already owns the wire record and its home
             * pin. Replace its image without publishing a second record. */
            buf->end_write = jbd_trans_end_write;
            buf->end_write_arg = old;
            old->accepted_super = jb == super;
            if (!patched) {
                struct jbd_image *previous = old->after;
                ext4_bcache_publish_journal(&jb->block, &jb->after->payload, jb->checked_tree, true);
                ext4_block_rebind(&old->block, &jb->after->payload);
                old->after = jb->after;
                jb->after = previous;
            }
            /* A multi-file unlink can retire more images than one cache
             * batch. Reuse the detached link until the state writer exits. */
            if (retired_count == JBD_BUFFER_RETURN_BATCH && trans->retired) {
                TAILQ_NEXT(jb,buf_node)=trans->retired->extra;
                trans->retired->extra=jb;
                continue;
            }
            retired[retired_count++] = jb;
            if (retired_count == JBD_BUFFER_RETURN_BATCH && !trans->retired) {
                jbd_return_merged_buffers(retired, retired_count);
                retired_count = 0;
            }
            continue;
        }
        jb->accepted_super = jb == super;
        if (running) {
            jb->trans = running;
            TAILQ_INSERT_TAIL(&running->buf_queue, jb, buf_node);
            running->data_cnt++;
        }
        TAILQ_INSERT_TAIL(&rec->dirty_buf_queue, jb, dirty_buf_node);
        buf->end_write = jbd_trans_end_write;
        buf->end_write_arg = jb;
        ext4_bcache_publish_journal(&jb->block, &jb->after->payload, jb->checked_tree, false);
        ext4_block_rebind(&jb->block, &jb->after->payload);
        jb->private_access = false;
    }
    if (trans->retired) trans->retired->buffer_count = retired_count;
    else jbd_return_merged_buffers(retired, retired_count);
    jbd_discard_allocation_claims(trans);
    if (trans->file_allocation_end>journal->file_allocation_end)
        journal->file_allocation_end=trans->file_allocation_end;
    if (trans->recycled_first && trans->recycled_first==journal->reuse_first)
        __atomic_store_n(&journal->reuse_count,0,__ATOMIC_RELAXED);
    return EOK;
}

/**@brief  Add block to be revoked to a transaction
 * @param  trans transaction
 * @param  lba logical block address
 * @return standard error code*/
int jbd_trans_revoke_block(struct jbd_trans *trans,
			   ext4_fsblk_t lba)
{
	struct jbd_revoke_rec tmp_rec = {
		.lba = lba
	}, *rec;
	rec = RB_FIND(jbd_revoke_tree,
		      &trans->revoke_root,
		      &tmp_rec);
	if (rec)
		return EOK;

	rec = jbd_alloc(trans->journal, sizeof(struct jbd_revoke_rec));
	if (!rec)
		return ENOMEM;

	rec->lba = lba;
	RB_INSERT(jbd_revoke_tree, &trans->revoke_root, rec);
	trans->revoke_count++;
	return EOK;
}

static int revoke_pending_record(struct jbd_trans *trans, struct jbd_block_rec *record)
{
    if (!record || !record->trans || (record->trans == trans &&
        TAILQ_FIRST(&record->dirty_buf_queue) == TAILQ_LAST(&record->dirty_buf_queue, jbd_buf_dirty)))
        return EOK;
    return jbd_trans_revoke_block(trans, record->lba);
}

int jbd_trans_try_revoke_range(struct jbd_trans *trans,
                             ext4_fsblk_t first, uint32_t count)
{
    if (!count) return EOK;
    struct jbd_journal *journal = trans->journal;
    const ext4_fsblk_t last = first + count - 1;
    for (;;) {
        JBD_STATE_READ_SCOPE(journal);
        struct jbd_block_rec key = {.lba = first};
        struct jbd_block_rec *record = RB_NFIND(jbd_block, &journal->block_rec_root, &key);
        /* Freeing a contiguous run only consults indexed, still-pending
         * images. Bound each state hold even for large, densely logged runs. */
        for (unsigned visited = 0; record && record->lba <= last; visited++) {
            if (visited == 16) {
                first = record->lba;
                break;
            }
            int result = revoke_pending_record(trans, record);
            if (result != EOK) return result;
            record = RB_NEXT(jbd_block, &journal->block_rec_root, record);
        }
        if (!record || record->lba > last) return EOK;
    }
}

static void count_quarantine(struct jbd_journal *journal, const struct jbd_quarantine *q)
{
    uint64_t *total = q->inode ? &journal->quarantined_inodes : &journal->quarantined_blocks;
    if (*total > UINT64_MAX - q->count) __builtin_trap();
    *total += q->count;
}

struct quarantine_join {
    struct jbd_quarantine *target, *right;
};

/* The STATE writer spans this check and publication. With a single free
 * per index, no other pending interval can overlap this one or invalidate
 * its neighbours. Do not extend an accepted range until publication succeeds. */
static int jbd_index_quarantine(struct jbd_journal *journal, struct jbd_quarantine *q,
                                struct quarantine_join *join)
{
    struct jbd_quarantine_tree *index = &journal->quarantine_index[q->inode];
    struct jbd_quarantine *after, *before;
    if (join && journal->running) {
        after = RB_NFIND(jbd_quarantine_tree, index, q);
        before = after ? RB_PREV(jbd_quarantine_tree, index, after) :
            RB_MAX(jbd_quarantine_tree, index);
    } else {
        /* With multiple frees the index must already contain the earlier
         * intervals for overlap detection. Use the insertion descent to
         * find the gap and undo it under STATE if either neighbour overlaps. */
        if (RB_INSERT(jbd_quarantine_tree, index, q)) return EUCLEAN;
        after = RB_NEXT(jbd_quarantine_tree, index, q);
        before = RB_PREV(jbd_quarantine_tree, index, q);
    }
    if ((after && after->first - q->first < q->count) ||
        (before && q->first - before->first < before->count)) {
        if (!join || !journal->running) RB_REMOVE(jbd_quarantine_tree,index,q);
        return EUCLEAN;
    }
    if (join && journal->running) {
        if (!before || before->allocation || before->owner != journal->running ||
            before->file_data != q->file_data || before->first + before->count != q->first ||
            before->count > UINT32_MAX - q->count) before = NULL;
        uint32_t room = UINT32_MAX - q->count - (before ? before->count : 0);
        if (!after || after->allocation || after->owner != journal->running ||
            after->file_data != q->file_data || q->first + q->count != after->first ||
            after->count > room) after = NULL;
        if (before || after) {
            join->target = before ? before : after;
            join->right = before ? after : NULL;
            return EOK;
        }
        if (RB_INSERT(jbd_quarantine_tree, index, q)) __builtin_trap();
    }
    count_quarantine(journal, q);
    q->pending = false;
    return EOK;
}

static void jbd_remove_quarantine(struct jbd_journal *journal, struct jbd_quarantine *q)
{
    LIST_REMOVE(q, node);
    if (q->pending) {
        jbd_free(q);
        return;
    }
    RB_REMOVE(jbd_quarantine_tree, &journal->quarantine_index[q->inode], q);
    uint64_t *count = q->inode ? &journal->quarantined_inodes : &journal->quarantined_blocks;
    if (*count < q->count) __builtin_trap();
    *count -= q->count;
    jbd_free(q);
}

enum { JBD_REUSE_MIN_BYTES = 256U * 1024U };

static void jbd_release_committed_file_blocks(struct jbd_journal *journal,
                                              struct jbd_trans *trans)
{
    struct ext4_bcache *cache = journal->jbd_fs->bdev->bc;
    uint32_t best_count=0;
    struct jbd_quarantine *q, *next;
    LIST_FOREACH_SAFE(q, &trans->quarantine, node, next) {
        if (!q->file_data) continue;
        /* Ordered data through this commit has finished. Older journal
         * versions may still write home, and cached incarnations still
         * need the existing checkpoint retirement and invalidation. */
        struct jbd_block_rec key = {.lba = q->first};
        struct jbd_block_rec *record = RB_NFIND(jbd_block, &journal->block_rec_root, &key);
        if ((record && record->lba - q->first < q->count) ||
            ext4_bcache_has_lba(cache, q->first, q->first + q->count))
            continue;
        if (q->count>best_count && (uint64_t)q->count*journal->block_size>=JBD_REUSE_MIN_BYTES) {
            best_count=q->count;
            journal->reuse_first=q->first;
            __atomic_store_n(&journal->reuse_count,q->count,__ATOMIC_RELAXED);
        }
        jbd_remove_quarantine(journal, q);
    }
}

/**@brief  Free a transaction
 * @param  journal current journal session
 * @param  trans transaction
 * @param  abort discard all the modifications on the block?*/
void jbd_journal_free_trans_state_held(struct jbd_journal *journal,
			    struct jbd_trans *trans,
			    bool abort)
{
	struct jbd_buf *jbd_buf, *tmp;
	struct jbd_revoke_rec *rec, *tmp2;
	struct jbd_block_rec *block_rec, *tmp3;
	struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
	jbd_release_prepared(trans);
	jbd_trans_release_data(trans);
	TAILQ_FOREACH_SAFE(jbd_buf, &trans->buf_queue, buf_node,
			  tmp) {
        if (jbd_buf->private_access) {
            if (jbd_buf->fresh_block) ext4_bcache_cancel_fresh(jbd_buf->block.buf);
            else if (abort) jbd_copy_initialized(jbd_buf, jbd_buf->after->data, jbd_before_data(jbd_buf));
            TAILQ_REMOVE(&trans->buf_queue, jbd_buf, buf_node);
            if (journal->grouped) jbd_unpin_version(journal, jbd_buf->block.buf);
            ext4_block_set(fs->bdev, &jbd_buf->block);
            jbd_image_free(jbd_buf->after); jbd_image_free(jbd_buf->before);
            jbd_put_private_record_state_held(journal, jbd_buf->block_rec);
            jbd_free(jbd_buf->reserved_rec); jbd_free(jbd_buf);
            continue;
        }
		block_rec = jbd_buf->block_rec;
		if (jbd_buf->after && journal->grouped) {
			if (!jbd_buf->block.buf->journal_pending) __builtin_trap();
			jbd_unpin_version(journal, jbd_buf->block.buf);
		}
        if (abort) __builtin_trap();
        TAILQ_REMOVE(&jbd_buf->block_rec->dirty_buf_queue, jbd_buf, dirty_buf_node);
        jbd_trans_finish_callback(journal, trans, block_rec);
		TAILQ_REMOVE(&trans->buf_queue, jbd_buf, buf_node);
		if (jbd_buf->after) {
			jbd_image_free(jbd_buf->after);
		}
		jbd_free(jbd_buf);
	}
	RB_FOREACH_SAFE(rec, jbd_revoke_tree, &trans->revoke_root,
			  tmp2) {
		RB_REMOVE(jbd_revoke_tree, &trans->revoke_root, rec);
		jbd_free(rec);
	}
	LIST_FOREACH_SAFE(block_rec, &trans->tbrec_list, tbrec_node,
			  tmp3) {
		jbd_trans_remove_block_rec(journal, block_rec, trans);
	}

	jbd_discard_allocation_claims(trans);
	struct jbd_quarantine *q;
	while ((q = LIST_FIRST(&trans->quarantine))) {
		if (q->owner != trans) __builtin_trap();
        /* Quarantine also owns the cache-retirement intent. Only successful
         * checkpoint retirement has ended every old home/DMA owner; abort
         * leaves accepted bytes and callbacks usable by the restored inode. */
        if (!abort && !q->inode)
            ext4_bcache_invalidate_lba(fs->bdev->bc, q->first, q->count);
		jbd_remove_quarantine(journal, q);
	}
	ext4_orphan_trans_finish_state_held(trans, abort);
	ext4_operation_discard_super_state_held(&trans->operation);
	ext4_operation_discard_inode_goals(&trans->operation);
	jbd_free(trans);
}

void jbd_journal_free_trans(struct jbd_journal *journal,
    struct jbd_trans *trans, bool abort)
{
    JBD_STATE_SCOPE(journal);
    jbd_journal_free_trans_state_held(journal, trans, abort);
}

static void jbd_trans_prune(struct jbd_journal *journal, struct jbd_trans *trans)
{
    struct jbd_buf *jb, *next;
    TAILQ_FOREACH_SAFE(jb, &trans->buf_queue, buf_node, next) {
        if (!jb->private_access || jb->block_rec || jb->reserved_rec) __builtin_trap();
        if (jb->modified) continue;
        if (jb->fresh_block) ext4_bcache_cancel_fresh(jb->block.buf);
        TAILQ_REMOVE(&trans->buf_queue, jb, buf_node);
        trans->data_cnt--;
        if (journal->grouped) jbd_unpin_version(journal, jb->block.buf);
        ext4_block_set(journal->jbd_fs->bdev, &jb->block);
        jbd_image_free(jb->after);
        jbd_image_free(jb->before);
        jbd_free(jb);
    }
}


/* A frozen group owns its complete ring interval. The cursor is local to its
 * real consumer; all addresses and storage were prepared before publication. */
static uint32_t jbd_wire_next(struct jbd_trans *trans, unsigned *used)
{
    if (*used >= (unsigned)trans->alloc_blocks) __builtin_trap();
    uint64_t block = (uint64_t)trans->start_iblock + (*used)++;
    wrap(&trans->journal->jbd_fs->sb, block);
    return (uint32_t)block;
}

static int jbd_submit_phase(struct jbd_trans *trans, struct jbd_io_phase *phase,
    struct kernel_lock_guard *ordered)
{
    int result = ext4_blocks_set_phase(trans->journal->jbd_fs->bdev, phase->first);
    *phase = (struct jbd_io_phase){0};
    if (ordered->lock) {
        if (result) __atomic_store_n(&trans->journal->error,result,__ATOMIC_RELEASE);
        else {
            struct jbd_data *data;
            TAILQ_FOREACH(data,&trans->data_queue,node)
                __atomic_store_n(&data->completed,true,__ATOMIC_RELEASE);
            jbd_prune_data_plan(trans->journal);
        }
        kernel_lock_release(ordered);
    }
    return result;
}

static int jbd_release_ordered_after_flush(struct jbd_trans *trans)
{
    struct jbd_journal *journal=trans->journal;
    struct jbd_data *data;
    unsigned count;
    {
        JBD_STATE_SCOPE(journal);
        int error=jbd_journal_error(journal);
        if (error) return error;
        count=trans->ordered_count;
        data=jbd_trans_detach_data(trans);
    }
    jbd_data_free_list(data,count);
    {
        JBD_STATE_SCOPE(journal);
        trans->ordered_count=0;
        __atomic_store_n(&journal->ordered_release_sequence, trans->sequence, __ATOMIC_RELEASE);
    }
    journal->ordered_released(journal->ordered_release_context);
    return jbd_journal_error(journal);
}

static int jbd_encode_submit(struct jbd_trans *trans)
{
    struct jbd_journal *journal = trans->journal;
    struct jbd_fs *fs = journal->jbd_fs;
    struct ext4_blockdev *bdev = fs->bdev;
    if (!trans->frozen || !journal->commit_image || !journal->log_map) __builtin_trap();
    uint8_t *wire = journal->commit_image->data;
    unsigned used = 0;
    struct ext4_block_write control_io;
    KERNEL_LOCK_SCOPE(ordered);
    kernel_mutex_lock(&journal->ordered_io,&ordered);
    if (jbd_journal_error(journal)) return jbd_journal_error(journal);
    struct jbd_io_phase phase = {0};
    jbd_ordered_phase(trans,&phase);
    if (!phase.first) kernel_lock_release(&ordered);
    struct jbd_buf *first = TAILQ_FIRST(&trans->buf_queue);
    uint32_t checksum = EXT4_CRC32_INIT;
    unsigned tail = jbd_has_csum(&fs->sb) ? sizeof(struct jbd_block_tail) : 0;
    int result;
    while (first) {
        uint32_t descriptor = jbd_wire_next(trans, &used);
        memset(wire, 0, journal->block_size);
        struct jbd_bhdr *header = (void *)wire;
        jbd_set32(header, magic, JBD_MAGIC_NUMBER);
        jbd_set32(header, blocktype, JBD_DESCRIPTOR_BLOCK);
        jbd_set32(header, sequence, trans->trans_id);
        char *tag = (char *)(header + 1);
        int remaining = journal->block_size - sizeof(*header) - tail;
        struct jbd_buf *next = first;
        bool uuid = true;
        do {
            struct jbd_buf *jb = next;
            next = TAILQ_NEXT(jb, buf_node);
            bool escape = ((const struct jbd_bhdr *)jb->block.data)->magic ==
                to_be32(JBD_MAGIC_NUMBER);
            int bytes = jbd_tag_bytes(fs) + (uuid ? UUID_SIZE : 0);
            struct tag_info info = {
                .block = jb->block.lb_id, .uuid_exist = uuid, .is_escape = escape,
                .last_tag = !next || remaining - bytes < jbd_tag_bytes(fs),
            };
            checksum = jbd_block_csum(fs, jb->block.data, checksum, trans->trans_id, escape);
            info.checksum = checksum;
            if (uuid) memcpy(info.uuid, fs->sb.uuid, UUID_SIZE);
            if (jbd_write_block_tag(fs, tag, remaining, &info)) __builtin_trap();
            jb->jbd_lba = jbd_wire_next(trans, &used);
            jb->escaped = escape;
            tag += info.tag_bytes;
            remaining -= info.tag_bytes;
            uuid = false;
            if (info.last_tag) break;
        } while (next);
        jbd_meta_csum_set(fs, header);
        jbd_phase_add(journal, &phase, &control_io, wire,
            journal->log_map[descriptor], 0, journal->block_size);
        for (struct jbd_buf *jb = first; jb != next; jb = TAILQ_NEXT(jb, buf_node)) {
            const void *payload = jb->block.data;
            if (jb->escaped) {
                /* End the descriptor's actual DMA borrow before overwriting
                 * its image. The accepted payload remains immutable. */
                result = jbd_submit_phase(trans, &phase, &ordered);
                if (result) return result;
                memcpy(wire, payload, journal->block_size);
                ((struct jbd_bhdr *)wire)->magic = 0;
                payload = wire;
            }
            jbd_phase_add(journal, &phase, &jb->home_io, payload,
                journal->log_map[jb->jbd_lba], 0, journal->block_size);
            if (jb->escaped) {
                result = jbd_submit_phase(trans, &phase, &ordered);
                if (result) return result;
            }
        }
        result = jbd_submit_phase(trans, &phase, &ordered);
        if (result) return result;
        first = next;
    }
    /* Ordered-only groups also need to finish borrowing the work sources. */
    if (phase.first) {
        result = jbd_submit_phase(trans, &phase, &ordered);
        if (result) return result;
    }
    struct jbd_revoke_rec *revoke = RB_MIN(jbd_revoke_tree, &trans->revoke_root);
    unsigned entry = JBD_HAS_INCOMPAT_FEATURE(&fs->sb, JBD_FEATURE_INCOMPAT_64BIT) ? 8 : 4;
    while (revoke) {
        uint32_t address = jbd_wire_next(trans, &used);
        memset(wire, 0, journal->block_size);
        struct jbd_revoke_header *header = (void *)wire;
        jbd_set32(&header->header, magic, JBD_MAGIC_NUMBER);
        jbd_set32(&header->header, blocktype, JBD_REVOKE_BLOCK);
        jbd_set32(&header->header, sequence, trans->trans_id);
        unsigned offset = sizeof(*header);
        do {
            if (entry == 8) { uint64_t value = to_be64(revoke->lba); memcpy(wire + offset, &value, 8); }
            else { uint32_t value = to_be32((uint32_t)revoke->lba); memcpy(wire + offset, &value, 4); }
            offset += entry;
            revoke = RB_NEXT(jbd_revoke_tree, &trans->revoke_root, revoke);
        } while (revoke && journal->block_size - tail - offset >= entry);
        jbd_set32(header, count, offset);
        jbd_meta_csum_set(fs, (struct jbd_bhdr *)wire);
        jbd_phase_add(journal, &phase, &control_io, wire,
            journal->log_map[address], 0, journal->block_size);
        result = jbd_submit_phase(trans, &phase, &ordered);
        if (result) return result;
    }
    {
        COST_PHASE_SCOPE(precommit_body, 2);
        result = ext4_blockdev_flush(bdev);
    }
    if (result) return result;
    /* The home bytes are now durable. Readers with active borrows still own
     * them, and the commit record keeps its own later durability barrier. */
    if (journal->grouped && trans->ordered_count &&
        __atomic_load_n(&journal->ordered_release_target,__ATOMIC_ACQUIRE)>=trans->sequence &&
        journal->ordered_released) {
        result=jbd_release_ordered_after_flush(trans);
        if (result) return result;
    }
    uint32_t commit = jbd_wire_next(trans, &used);
    if (used != (unsigned)trans->alloc_blocks) __builtin_trap();
    trans->data_csum = checksum;
    memset(wire, 0, journal->block_size);
    struct jbd_commit_header *header = (void *)wire;
    jbd_set32(&header->header, magic, JBD_MAGIC_NUMBER);
    jbd_set32(&header->header, blocktype, JBD_COMMIT_BLOCK);
    jbd_set32(&header->header, sequence, trans->trans_id);
    if (JBD_HAS_INCOMPAT_FEATURE(&fs->sb, JBD_FEATURE_COMPAT_CHECKSUM)) {
        header->chksum_type = JBD_CRC32_CHKSUM;
        header->chksum_size = JBD_CRC32_CHKSUM_SIZE;
        jbd_set32(header, chksum[0], checksum);
    }
    jbd_commit_csum_set(fs, header);
    result = ext4_blocks_set_direct(bdev, wire, journal->log_map[commit], 1);
    return result ? result : ext4_blockdev_flush(bdev);
}

/**@brief  Put references of block descriptors in a transaction.
 * @param  journal current journal session
 * @param  trans transaction*/
static void jbd_journal_cp_trans(struct jbd_journal *journal, struct jbd_trans *trans)
{
	struct jbd_buf *jbd_buf, *tmp;
	struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
	fs->bdev->cache_write_back++;
	TAILQ_FOREACH_SAFE(jbd_buf, &trans->buf_queue, buf_node,
			tmp) {
		struct ext4_block block = jbd_buf->block;
		ext4_block_set(fs->bdev, &block);
	}
	fs->bdev->cache_write_back--;
}

/**@brief  Update the start block of the journal when
 *         all the contents in a transaction reach the disk.*/
static void jbd_trans_end_write(struct ext4_bcache *bc __unused,
			  struct ext4_buf *buf,
			  int res,
			  void *arg)
{
	struct jbd_buf *jbd_buf = arg;
	struct jbd_trans *trans = jbd_buf->trans;
	struct jbd_block_rec *block_rec = jbd_buf->block_rec;
	struct jbd_journal *journal = trans->journal;
	if (res != EOK) {
		trans->error = res;
		__atomic_store_n(&journal->error,res,__ATOMIC_RELEASE);
		return;
	}

	TAILQ_REMOVE(&trans->buf_queue, jbd_buf, buf_node);
	TAILQ_REMOVE(&block_rec->dirty_buf_queue,
			jbd_buf,
			dirty_buf_node);

	jbd_trans_finish_callback(journal,
			trans,
			jbd_buf->block_rec);
	if (block_rec->trans == trans && buf) {
		/* Clear the end_write and end_write_arg fields. */
		buf->end_write = NULL;
		buf->end_write_arg = NULL;
	}

    if (jbd_buf->after) {
        if (journal->grouped) jbd_unpin_version(journal, buf);
        jbd_image_free(jbd_buf->after);
    }
	jbd_free(jbd_buf);

	trans->written_cnt++;

}

/**@brief  Commit a transaction to the journal immediately.
 * @param  journal current journal session
 * @param  trans transaction
 * @return standard error code*/
static int __jbd_journal_commit_trans(struct jbd_journal *journal,
				      struct jbd_trans *trans)
{
	int rc = EOK;
	struct jbd_revoke_rec *rec, *tmp;
	if (jbd_journal_error(journal)) {
		/* A failed commit remains journal-owned even if a caller repeats
		 * the request; never free the pinned recovery owner here. */
		rc = jbd_journal_error(journal);
		if (journal->failed_trans != trans)
			jbd_journal_free_trans(journal, trans, true);
		return rc;
	}
	rc = trans->error;
	if (rc != EOK) {
		jbd_journal_free_trans(journal, trans, true);
		return rc;
	}

	if (TAILQ_EMPTY(&trans->buf_queue) &&
	    RB_EMPTY(&trans->revoke_root)) {
		/* Since there are no entries in both buffer list
		 * and revoke entry list, we do not consider trans as
		 * complete transaction and just return EOK.*/
		rc = jbd_trans_write_ordered(trans);
		if (!rc && trans->ordered_count)
			rc = ext4_blockdev_flush(journal->jbd_fs->bdev);
		if (rc != EOK) goto Finish;
        {
        JBD_STATE_SCOPE(journal);
        ext4_operation_completed(&trans->operation, journal->accepted_sequence);
        jbd_journal_free_trans_state_held(journal, trans, false);
        }
		return rc;
	}

	rc = jbd_encode_submit(trans);
	if (rc != EOK) goto Finish;
    {
    JBD_STATE_SCOPE(journal);
    ext4_orphan_trans_finish_state_held(trans, false);
    ext4_operation_publish_super(&trans->operation);
    journal->committed_id = trans->trans_id;
    ext4_operation_completed(&trans->operation, journal->accepted_sequence);
    journal->alloc_trans_id++;
    }

	/* Complete the checkpoint of buffers which are revoked. */
	RB_FOREACH_SAFE(rec, jbd_revoke_tree, &trans->revoke_root,
			tmp) {
		struct jbd_block_rec *block_rec =
			jbd_trans_block_rec_lookup(journal, rec->lba);
		struct jbd_buf *jbd_buf = NULL;
		if (block_rec)
			jbd_buf = TAILQ_LAST(&block_rec->dirty_buf_queue,
					jbd_buf_dirty);
		if (jbd_buf) {
			struct ext4_buf *buf;
			struct ext4_block block = EXT4_BLOCK_ZERO();
            bool owns_home = jbd_buf->trans == trans;
            struct ext4_block owned_home = jbd_buf->block;
			/*
			 * We do this to reset the ext4_buf::end_write and
			 * ext4_buf::end_write_arg fields so that the checkpoint
			 * callback won't be triggered again.
			 */
			buf = ext4_bcache_find_get(journal->jbd_fs->bdev->bc,
					&block,
					jbd_buf->block_rec->lba, NULL);
            if (buf) ext4_bcache_clear_dirty(buf);
			jbd_trans_end_write(journal->jbd_fs->bdev->bc,
					buf,
					EOK,
					jbd_buf);
            /* Earlier checkpoint records already returned their home borrow.
             * This operation has not reached cp_trans yet: the callback
             * removes its record, so return that borrow here exactly once. */
            if (owns_home) ext4_block_set(journal->jbd_fs->bdev, &owned_home);
			if (buf)
				ext4_block_set(journal->jbd_fs->bdev, &block);
		}
	}

	TAILQ_INSERT_TAIL(&journal->cp_queue, trans, trans_node);
	jbd_trans_release_data(trans);
	jbd_journal_cp_trans(journal, trans);
	return jbd_journal_error(journal);
Finish:
	if (rc != EOK) {
		/* Never recycle possibly committed log blocks after uncertain I/O.
		 * The journal owns this pinned transaction until recovery/remount. */
        JBD_STATE_SCOPE(journal);
		journal->failed_trans = trans;
		/* Its published cache images also remain visible in this failed
		 * session. Keep the in-memory allocation/orphan state with them. */
		ext4_operation_publish_super(&trans->operation);
		ext4_orphan_trans_finish_state_held(trans, false);
		__atomic_store_n(&journal->error,rc,__ATOMIC_RELEASE);
	}
	return rc;
}

/**@brief  Allocate a new transaction
 * @param  journal current journal session
 * @return transaction allocated*/
int jbd_journal_new_trans(struct jbd_journal *journal, struct jbd_trans **out)
{
	*out = NULL;
	struct jbd_trans *trans = NULL;
	if (jbd_journal_error(journal))
		return jbd_journal_error(journal);
	trans = jbd_alloc(journal, sizeof(struct jbd_trans));
	if (!trans)
		return ENOMEM;

	/* We will assign a trans_id to this transaction,
	 * once it has been committed.*/
	trans->journal = journal;
	trans->data_csum = EXT4_CRC32_INIT;
	trans->error = EOK;
	TAILQ_INIT(&trans->buf_queue);
	TAILQ_INIT(&trans->data_queue);
	*out = trans;
	return EOK;
}

int jbd_trans_prepare_operation(struct jbd_trans *trans)
{
    return jbd_trans_prepare_accept(trans, NULL);
}

int jbd_trans_prepare_accept(struct jbd_trans *trans, struct ext4_fs **held)
{
    if (held) *held = NULL;
    struct jbd_journal *journal = trans->journal;
    if (jbd_journal_error(journal) || trans->error)
        return jbd_journal_error(journal) ? jbd_journal_error(journal) : trans->error;
    if (trans->reserved_logs || trans->reservation_group_sequence || trans->frozen) __builtin_trap();
    jbd_trans_prune(journal, trans);
    if (!trans->reused_super_sequence && !trans->parent_times.sequence && !trans->retiring_data_block &&
        TAILQ_EMPTY(&trans->buf_queue) && TAILQ_EMPTY(&trans->data_queue) &&
        RB_EMPTY(&trans->revoke_root)) return EOK;
    bool serial_writer = ext4_fs_serial_writer(journal->jbd_fs->inode_ref.fs);
    struct jbd_buf *jb;
    struct jbd_data *data;
    int result=EOK;
    bool checked_ordered=false;
    for (;;) {
        uint32_t start=0;
        bool flush=false;
        result=EOK;
        {
            JBD_STATE_SCOPE(journal);
            if (trans->retiring_data_block) {
                struct jbd_block_rec *record = jbd_trans_block_rec_lookup(journal, trans->retiring_data_block);
                result = revoke_pending_record(trans, record);
                if (result) break;
                trans->retiring_data_block = 0;
            }
            if (!checked_ordered) {
                TAILQ_FOREACH(data,&trans->data_queue,node) {
                    if (data->metadata_check!=JBD_METADATA_CHECK) continue;
                    struct jbd_block_rec *rec=jbd_trans_block_rec_lookup(journal,data->block.lb_id);
                    if (rec && rec->trans) {
                        if (rec->trans==trans) {result=EINVAL;break;}
                        data->metadata_check=JBD_METADATA_FLUSH;
                        flush=true;
                    } else data->metadata_check=JBD_METADATA_NONE;
                }
                checked_ordered=true;
            }
            if (!result && !flush) {
                bool missing = false;
                TAILQ_FOREACH(jb,&trans->buf_queue,buf_node) {
                    if (!jb->block_rec) jb->block_rec=jbd_borrow_block_rec(journal,jb->block.lb_id);
                    if (!jb->block_rec) missing = true;
                }
                result=jbd_reserve_logs(trans,serial_writer);
                /* When all home records are already pinned, acceptance is
                 * the next state operation. Reuse the reservation guard. */
                if (!result && held && journal->grouped && !missing) {
                    *held = state_guard.fs;
                    state_guard.fs = NULL;
                    return EOK;
                }
                start=journal->start;
            }
        }
        if (result && result!=ENOSPC) break;
        if (flush) {
            TAILQ_FOREACH(data,&trans->data_queue,node) {
                if (data->metadata_check!=JBD_METADATA_FLUSH) continue;
                /* Only LBA survives unlock. Reserve log space after adding
                 * the revoke, and finish the old home write before accept. */
                result=jbd_trans_revoke_block(trans,data->block.lb_id);
                if (!result) result=ext4_block_flush_lba(journal->jbd_fs->bdev,data->block.lb_id);
                if (result) break;
                data->metadata_check=JBD_METADATA_NONE;
            }
            if (result) break;
            continue;
        }
        if (result != ENOSPC || journal->grouped || TAILQ_EMPTY(&journal->cp_queue)) break;
        /* Immediate writers previously reclaimed a full ring while encoding.
         * Reclaim before publication, without STATE or private log mappings. */
        result = jbd_journal_purge_cp_trans(journal, true, true);
        if (result || journal->start == start) { if (!result) result = ENOSPC; break; }
    }
    if (!result) TAILQ_FOREACH(jb, &trans->buf_queue, buf_node) {
        if (jb->block_rec) continue;
        jb->reserved_rec = jbd_alloc(journal, sizeof(*jb->reserved_rec));
        if (!jb->reserved_rec) { result = ENOMEM; break; }
    }
    if (result) trans->error = result;
    return result;
}

/**@brief  Commit a transaction to the journal immediately.
 * @param  journal current journal session
 * @param  trans transaction
 * @return standard error code*/
int jbd_journal_commit_trans(struct jbd_journal *journal,
			     struct jbd_trans *trans)
{
    if (jbd_journal_error(journal) || trans->error)
        return __jbd_journal_commit_trans(journal, trans);
    int result;
    {
        JBD_STATE_SCOPE(journal);
        result = jbd_publish_private(trans, NULL);
        if (!result && (!TAILQ_EMPTY(&trans->buf_queue) || !RB_EMPTY(&trans->revoke_root))) {
            trans->trans_id = journal->alloc_trans_id;
            jbd_claim_logs(trans);
        }
    }
    if (result) { jbd_journal_free_trans(journal, trans, true); return result; }
    return __jbd_journal_commit_trans(journal, trans);
}

static inline void retire_control(struct jbd_trans *operation, void *control)
{
    struct jbd_retired *retired = operation->retired;
    if (retired && retired->control_count < JBD_BUFFER_RETURN_BATCH)
        retired->controls[retired->control_count++] = control;
    else jbd_free(control);
}

/* The operation has passed publication: its ranges can now share the same
 * checkpoint owner. Private operations and older groups retain their own
 * nodes. Index readers borrow only under STATE and never keep node pointers. */
static void jbd_quarantine_accept(struct jbd_journal *journal,
    struct jbd_trans *operation, struct jbd_trans *group, struct quarantine_join *joins)
{
    struct jbd_quarantine_list pending;
    LIST_INIT(&pending);
    /* A first operation becomes the group itself; keep its unprocessed nodes
     * separate from the output list even when operation == group. */
    LIST_SWAP(&operation->quarantine, &pending, jbd_quarantine, node);
    struct jbd_quarantine *q;
    while ((q = LIST_FIRST(&pending))) {
        if (q->owner != operation) __builtin_trap();
        LIST_REMOVE(q, node);
        struct jbd_quarantine_tree *index = &journal->quarantine_index[q->inode];
        if (joins) {
            if (!q->pending) {
                q->owner = group;
                LIST_INSERT_HEAD(&group->quarantine, q, node);
                continue;
            }
            struct quarantine_join join = joins[q->inode];
            count_quarantine(journal, q);
            /* The checked gap contains no other key, so extending the right
             * neighbour to the left preserves its position in the tree. */
            if (q->first < join.target->first) join.target->first = q->first;
            join.target->count += q->count;
            if (join.right) {
                RB_REMOVE(jbd_quarantine_tree, index, join.right);
                LIST_REMOVE(join.right, node);
                join.target->count += join.right->count;
                retire_control(operation, join.right);
            }
            retire_control(operation, q);
            continue;
        }
        struct jbd_quarantine *before = RB_PREV(jbd_quarantine_tree, index, q);
        struct jbd_quarantine *after = RB_NEXT(jbd_quarantine_tree, index, q);
        /* Disjoint intervals are ordered by first block. Absorbing an
         * immediate neighbour preserves q's position among survivors. */
        q->owner = group;
        while (before && !before->allocation && before->owner == group &&
            before->file_data == q->file_data &&
            before->first + before->count == q->first &&
            before->count <= UINT32_MAX - q->count) {
            struct jbd_quarantine *old = before;
            before = RB_PREV(jbd_quarantine_tree, index, old);
            RB_REMOVE(jbd_quarantine_tree, index, old);
            q->first = old->first; q->count += old->count;
            LIST_REMOVE(old, node); retire_control(operation, old);
        }
        while (after && !after->allocation && after->owner == group &&
            after->file_data == q->file_data &&
            q->first + q->count == after->first &&
            after->count <= UINT32_MAX - q->count) {
            struct jbd_quarantine *old = after;
            after = RB_NEXT(jbd_quarantine_tree, index, old);
            q->count += old->count;
            RB_REMOVE(jbd_quarantine_tree, index, old);
            LIST_REMOVE(old, node); retire_control(operation, old);
        }
        LIST_INSERT_HEAD(&group->quarantine, q, node);
    }
}

/* Acceptance validates and publishes already prepared private versions. */
int jbd_accept_edit_state_held(struct jbd_journal *journal, struct jbd_trans *operation,
	uint64_t now_ns,const struct jbd_inode_edit *edit)
{
	if (!journal->grouped || jbd_journal_error(journal)) return jbd_journal_error(journal) ? jbd_journal_error(journal) : EINVAL;
	if (operation->error) return operation->error;
	struct jbd_data *data, *next_data;
	if (!edit && !operation->reused_super_sequence && !operation->parent_times.sequence &&
        TAILQ_EMPTY(&operation->buf_queue) &&
	    TAILQ_EMPTY(&operation->data_queue) && RB_EMPTY(&operation->revoke_root)) {
		/* An empty operation owns no accepted version. Its candidates must
		 * not inherit an unrelated inode's current running group. */
		ext4_operation_completed(&operation->operation, 0);
		jbd_journal_free_trans_state_held(journal, operation, false);
		return EOK;
	}
	struct jbd_trans *running = journal->running;
	if (!running && journal->accepted_sequence == UINT64_MAX) return EOVERFLOW;
	if (running && journal->running_revision == UINT64_MAX) return EOVERFLOW;
	if (edit) {
        /* The running group already owns the log image. A replacement for
         * one record cannot add blocks, revokes or data dependencies. */
        if (!running || running->sequence!=edit->sequence) return EAGAIN;
        if (operation->reserved_logs || operation->reused_super_sequence ||
            operation->parent_times.sequence || !TAILQ_EMPTY(&operation->buf_queue) ||
            !TAILQ_EMPTY(&operation->data_queue) || !RB_EMPTY(&operation->revoke_root))
            __builtin_trap();
    } else if (operation->reservation_group_sequence) {
		/* The sequence is a reservation token, not a reference. A public
		 * preparer can release its qualification before accepting: reject a
		 * changed target before touching any accepted metadata or its owner. */
		if (!ext4_fs_serial_writer(journal->jbd_fs->inode_ref.fs) || !running ||
		    running->sequence != operation->reservation_group_sequence) return EAGAIN;
		/* The same running group may accept another operation between
		 * prepare and accept. Only that case needs a fresh union. */
		if (operation->reservation_group_revision != journal->running_revision) {
			unsigned required;
			if (jbd_group_requirements(journal, running, operation, &required) ||
			    running->reserved_logs + operation->reserved_logs < required)
				return EAGAIN;
		}
	} else {
		unsigned required_images=jbd_log_images_needed(journal,operation->data_cnt,operation->revoke_count,true);
		if (operation->reserved_logs != operation->data_cnt+required_images)
			__builtin_trap();
	}
	/* Private reservations cover the actual serialized payload/control count.
	 * No accepted group can exhaust the circular log at sealing. */
	unsigned credits = operation->reserved_logs + (running ? running->reserved_logs : 0);
	uint32_t maxlen = jbd_get32(&journal->jbd_fs->sb, maxlen);
	if (credits >= maxlen - journal->first) __builtin_trap();
    struct quarantine_join adjacent[2], *joins = NULL;
    if (operation->operation.retiring_inode) {
        struct jbd_quarantine *q;
        struct jbd_quarantine *first = LIST_FIRST(&operation->quarantine);
        struct jbd_quarantine *second = first ? LIST_NEXT(first, node) : NULL;
        if (!second || (first->inode != second->inode && !LIST_NEXT(second, node)))
            joins = adjacent;
        LIST_FOREACH(q, &operation->quarantine, node) {
            if (!q->pending) continue;
            int result = jbd_index_quarantine(journal, q, joins ? &joins[q->inode] : NULL);
            if (result) return result;
        }
    }
    int publication = edit ? publish_inode_edit(running,edit) : jbd_publish_private(operation, running);
    if (publication) return publication;
    ext4_operation_publish_super(&operation->operation);
	ext4_orphan_trans_finish_state_held(operation, false);
	ext4_operation_completed(&operation->operation,
		running ? running->sequence : journal->accepted_sequence + 1);
	jbd_quarantine_accept(journal, operation, running ? running : operation, joins);
	if (!running) {
		running = operation;
		running->sequence = ++journal->accepted_sequence;
		running->first_dirty_ns = now_ns;
		running->last_dirty_ns = now_ns;
		journal->running = running;
		journal->running_revision = 0;
	} else {
		journal->running_revision++;
		COST_ADD(JOURNAL_MERGED, 1);
		running->background_times_only &= operation->background_times_only;
		/* Moving into an empty running tree transfers the existing count.
		 * Two populated trees become one only after all records have moved. */
		bool merge_data_trees = running->ordered_count && operation->ordered_count;
		TAILQ_FOREACH_SAFE(data, &operation->data_queue, node, next_data) {
			TAILQ_REMOVE(&operation->data_queue, data, node);
			RB_REMOVE(jbd_data_tree, &operation->data_root, data);
			struct jbd_data *old = jbd_trans_find_data(running, data->block.lb_id);
			if (old) {
				TAILQ_REMOVE(&running->data_queue, old, node);
				RB_REMOVE(jbd_data_tree, &running->data_root, old);
				jbd_supersede_plan_data(journal, old);
				jbd_data_free(old);
			} else running->ordered_count++;
			RB_INSERT(jbd_data_tree, &running->data_root, data);
			TAILQ_INSERT_TAIL(&running->data_queue, data, node);
		}
		if (merge_data_trees &&
		    __atomic_fetch_sub(&journal->ordered_trees, 1, __ATOMIC_ACQ_REL) < 2)
			__builtin_trap();
		struct jbd_revoke_rec *rec, *next_rec;
		RB_FOREACH_SAFE(rec, jbd_revoke_tree, &operation->revoke_root, next_rec) {
			RB_REMOVE(jbd_revoke_tree, &operation->revoke_root, rec);
			if (RB_FIND(jbd_revoke_tree, &running->revoke_root, rec)) jbd_free(rec);
			else { RB_INSERT(jbd_revoke_tree, &running->revoke_root, rec); running->revoke_count++; }
		}
        running->reserved_logs += operation->reserved_logs;
        operation->reserved_logs = 0;
        retire_control(operation, operation);
		if (running->last_dirty_ns < now_ns)
			running->last_dirty_ns = now_ns;
	}
	unsigned images = jbd_log_images_needed(journal, running->data_cnt, running->revoke_count, true);
	jbd_trim_reserved_logs(running, running->data_cnt + images);
	COST_ADD(JOURNAL_ACCEPTED, 1);
	return EOK;
}

int jbd_journal_accept_state_held(struct jbd_journal *journal,struct jbd_trans *operation,
    uint64_t now_ns)
{ return jbd_accept_edit_state_held(journal,operation,now_ns,NULL); }

int jbd_journal_accept(struct jbd_journal *journal, struct jbd_trans *operation,
    uint64_t now_ns)
{
    JBD_STATE_SCOPE(journal);
    return jbd_journal_accept_state_held(journal, operation, now_ns);
}

int jbd_journal_freeze(struct jbd_journal *journal)
{
    JBD_STATE_SCOPE(journal);
	if (jbd_journal_error(journal)) return jbd_journal_error(journal);
	if (journal->sealed_count >= 2) return EAGAIN;
	struct jbd_trans *trans = journal->running;
	if (!trans) return EOK;
	struct jbd_buf *jb;
	TAILQ_FOREACH(jb, &trans->buf_queue, buf_node) {
        if (!jb->after || jb->private_access) __builtin_trap();
        ext4_block_rebind(&jb->block, &jb->after->payload);
	}

    jbd_claim_logs(trans);
    COST_ADD(JOURNAL_GROUPS, 1);
    COST_ADD(JOURNAL_MEMORY_PEAK, jbd_memory_peak(journal));
    trans->trans_id = journal->alloc_trans_id;
	journal->running = NULL;
	TAILQ_INSERT_TAIL(&journal->sealed_queue, trans, trans_node);
	journal->sealed_count++;
	__atomic_store_n(&journal->sealed_sequence, trans->sequence, __ATOMIC_RELEASE);
	journal->alloc_trans_id++;
	return EOK;
}

/* Selection lends one immutable group to this consumer. Checksums, wire
 * records and device I/O use its reserved storage without holding state. */
int jbd_journal_submit(struct jbd_journal *journal)
{
    COST_SCOPE(submit_cost, JOURNAL_SUBMIT_TICKS);
    struct jbd_trans *trans = journal->committing;
    if (!trans) return EOK;
    if (jbd_journal_error(journal)) return jbd_journal_error(journal);
    return jbd_encode_submit(trans);
}

#define JBD_CHECKPOINT_BATCH_GROUPS 8U
#define JBD_CHECKPOINT_BATCH_BYTES (256U * 1024U)

bool jbd_journal_checkpoint_ready(const struct jbd_journal *journal)
{
    JBD_STATE_READ_SCOPE(journal);
	if (jbd_journal_error(journal) || journal->checkpointing || TAILQ_EMPTY(&journal->cp_queue))
		return false;
	if (journal->checkpoint_target > journal->checkpoint_sequence)
		return true;
	if (journal->sync_drains) return false;
	if (journal->checkpoint_count >= JBD_CHECKPOINT_BATCH_GROUPS) return true;
	/* Only committed records can be reclaimed by this checkpoint. Small
	 * groups can share the home-write and journal-tail barriers. */
	const struct jbd_trans *last = TAILQ_LAST(&journal->cp_queue, jbd_cp_queue);
	uint32_t end = last->start_iblock + last->alloc_blocks;
	wrap(&journal->jbd_fs->sb, end);
	uint32_t batch_bytes = journal->metadata_group_bytes ? journal->metadata_group_bytes :
	    JBD_CHECKPOINT_BATCH_BYTES;
	if ((uint64_t)jbd_log_used_blocks(journal, end) * journal->block_size >=
	    batch_bytes) return true;
	struct jbd_memory_stats memory;
	jbd_memory_snapshot(journal->memory, &memory);
    if (memory.used - memory.cached <= memory.limit / 2) return false;
    /* Borrowed ordered data is released by commit, not by writing an older
     * metadata prefix home. Use the same real owner as admission reclaim. */
    struct jbd_journal_reclaim goal;
    return jbd_journal_reclaim_goal(journal,JBD_JOURNAL_MEMORY,&goal) &&
        goal.stage==JBD_JOURNAL_CHECKPOINT;
}

enum jbd_journal_stage jbd_journal_select_stage(struct jbd_journal *journal,
	enum jbd_journal_stage stage)
{
    JBD_STATE_SCOPE(journal);
	if (jbd_journal_error(journal)) return JBD_JOURNAL_IDLE;
	struct jbd_trans *trans = TAILQ_FIRST(&journal->cp_queue);
	/* Reclaim pressure is shared with progress reporting. An empty sealed
	 * queue says nothing about a commit currently doing device I/O. */
	if (stage != JBD_JOURNAL_COMMIT && jbd_journal_checkpoint_ready(journal)) {
		journal->checkpointing = journal->checkpoint_last = trans;
		unsigned count = 1;
		while (count < JBD_CHECKPOINT_BATCH_GROUPS && TAILQ_NEXT(journal->checkpoint_last, trans_node)) {
			journal->checkpoint_last = TAILQ_NEXT(journal->checkpoint_last, trans_node);
			count++;
		}
		/* Selection holds the modification lock. Publish one immutable home
		 * version per LBA from this durable prefix, never from a later group.
		 * A revoke discards the older incarnation; later metadata may replace it. */
		TAILQ_INIT(&journal->checkpoint_bufs);
		for (;;) {
			struct jbd_buf *jb;
			TAILQ_FOREACH(jb, &trans->buf_queue, buf_node) {
				struct jbd_block_rec *rec = jb->block_rec;
				if (rec->checkpoint)
					TAILQ_REMOVE(&journal->checkpoint_bufs, rec->checkpoint, checkpoint_node);
				rec->checkpoint = jb;
				TAILQ_INSERT_TAIL(&journal->checkpoint_bufs, jb, checkpoint_node);
			}
			struct jbd_revoke_rec *revoke;
			RB_FOREACH(revoke, jbd_revoke_tree, &trans->revoke_root) {
				struct jbd_block_rec *rec = jbd_trans_block_rec_lookup(journal, revoke->lba);
				if (rec && rec->checkpoint) {
					TAILQ_REMOVE(&journal->checkpoint_bufs, rec->checkpoint, checkpoint_node);
					rec->checkpoint = NULL;
				}
			}
			if (trans == journal->checkpoint_last) break;
			trans = TAILQ_NEXT(trans, trans_node);
		}
        struct jbd_io_phase phase = {0};
        struct jbd_buf *jb;
        TAILQ_FOREACH(jb, &journal->checkpoint_bufs, checkpoint_node)
            jbd_phase_add(journal, &phase, &jb->home_io, jb->after->data,
                jb->block.lb_id, 0, journal->block_size);
        journal->checkpoint_io = phase.first;
		return JBD_JOURNAL_CHECKPOINT;
	}
	if (journal->committing || stage == JBD_JOURNAL_CHECKPOINT) return JBD_JOURNAL_IDLE;
	trans = TAILQ_FIRST(&journal->sealed_queue);
	if (!trans) return JBD_JOURNAL_IDLE;
	TAILQ_REMOVE(&journal->sealed_queue, trans, trans_node);
	journal->sealed_count--;
	journal->committing = trans;
	return JBD_JOURNAL_COMMIT;
}

bool jbd_journal_select(struct jbd_journal *journal)
{
	/* Sequential low-level callers have no completion token. Keep them from
	 * borrowing an owner already held by either runtime consumer. */
	if (journal->committing || journal->checkpointing) return false;
	if (TAILQ_EMPTY(&journal->sealed_queue) && !journal->running &&
	    journal->checkpoint_target < journal->durable_sequence)
		journal->checkpoint_target = journal->durable_sequence;
	return jbd_journal_select_stage(journal, JBD_JOURNAL_IDLE) != JBD_JOURNAL_IDLE;
}

int jbd_journal_checkpoint(struct jbd_journal *journal)
{
	COST_SCOPE(checkpoint_cost, JOURNAL_CHECKPOINT_TICKS);
	struct jbd_trans *trans = journal->checkpointing;
	if (!trans) return EOK;
	struct ext4_blockdev *bdev = journal->jbd_fs->bdev;
	int r = EOK;
	{
	COST_PHASE_SCOPE(home_phase, 3);
	r = ext4_blocks_set_phase(bdev, journal->checkpoint_io);
	if (r != EOK) return r;
	r = ext4_blockdev_flush(bdev);
	}
	trans = journal->checkpoint_last;
	COST_PHASE_SCOPE(checkpoint_phase, 4);
    if (r == EOK) {
        uint32_t end = trans->start_iblock + trans->alloc_blocks;
        wrap(&journal->jbd_fs->sb, end);
        struct jbd_sb *sb = journal->checkpoint_image->data;
        jbd_set32(sb, start, end);
        jbd_set32(sb, sequence, trans->trans_id + 1);
        memset((uint8_t *)sb + sizeof(*sb), 0, journal->block_size - sizeof(*sb));
        jbd_sb_csum_set(sb);
        r = ext4_blocks_set_direct(bdev, sb, journal->log_map[0], 1);
    }
	return r != EOK ? r : ext4_blockdev_flush(bdev);
}

static void jbd_group_release(struct jbd_journal *journal, struct jbd_trans *trans)
{
	if (trans->ordered_count) __builtin_trap();
	struct jbd_buf *jb;
	while ((jb = TAILQ_FIRST(&trans->buf_queue))) {
		struct ext4_buf *buf = jb->block.buf;
		struct ext4_block block = jb->block;
		if (jb->block_rec->checkpoint == jb) {
			TAILQ_REMOVE(&journal->checkpoint_bufs, jb, checkpoint_node);
			jb->block_rec->checkpoint = NULL;
		}
		if (!buf->journal_pending) __builtin_trap();
		jbd_unpin_version(journal, buf);
		if (!buf->journal_pending && !memcmp(buf->data, jb->after->data, journal->block_size)) ext4_bcache_clear_dirty(buf);
		jbd_image_free(jb->after); jb->after = NULL;
		jbd_trans_end_write(journal->jbd_fs->bdev->bc, buf, EOK, jb);
		journal->jbd_fs->bdev->cache_write_back++;
		ext4_block_set(journal->jbd_fs->bdev, &block);
		journal->jbd_fs->bdev->cache_write_back--;
	}
	jbd_journal_free_trans_state_held(journal, trans, false);
}

static void jbd_checkpoint_retire_state_held(struct jbd_journal *journal)
{
    struct jbd_trans *last=journal->checkpoint_last;
    __atomic_store_n(&journal->checkpoint_sequence, last->sequence, __ATOMIC_RELEASE);
    journal->start=last->start_iblock+last->alloc_blocks;
    wrap(&journal->jbd_fs->sb,journal->start);
    journal->trans_id=last->trans_id+1;
    jbd_journal_write_sb(journal);
    journal->jbd_fs->dirty=false;
    for (;;) {
        struct jbd_trans *trans=TAILQ_FIRST(&journal->cp_queue);
        bool done=trans==last;
        TAILQ_REMOVE(&journal->cp_queue,trans,trans_node);
        journal->checkpoint_count--;
        jbd_group_release(journal,trans);
        if (done) break;
    }
    journal->checkpoint_io=NULL;
    journal->checkpointing=journal->checkpoint_last=NULL;
}

int jbd_journal_retire_stage(struct jbd_journal *journal,
    enum jbd_journal_stage stage,int error)
{
    struct jbd_trans *trans;
    struct jbd_data *detached;
    unsigned count;
    {
        JBD_STATE_SCOPE(journal);
        trans=stage==JBD_JOURNAL_COMMIT?journal->committing:journal->checkpointing;
        if (!trans) return error;
        if (error) {
            /* The data phase can publish its sticky error before returning
             * its commit owner here. Preserve that owner's recovery lifetime. */
            if (!journal->failed_trans) journal->failed_trans=trans;
            if (!jbd_journal_error(journal))
                __atomic_store_n(&journal->error,error,__ATOMIC_RELEASE);
        }
        /* An uncertain device completion retains its data and recovery
         * owners. Neither stage advances on the other stage's error. */
        if (jbd_journal_error(journal)) return jbd_journal_error(journal);
        if (stage!=JBD_JOURNAL_COMMIT) {
            jbd_checkpoint_retire_state_held(journal);
            return EOK;
        }
        /* Ordered bytes already passed their home barrier. Stop publishing
         * them in the read index, but keep the commit owner and count visible
         * until its detached loans really return. Older checkpoints can run. */
        detached=jbd_trans_detach_data(trans);
        count=trans->ordered_count;
    }
    jbd_data_free_list(detached,count);
    {
        JBD_STATE_SCOPE(journal);
        if (journal->committing!=trans || trans->ordered_count!=count) __builtin_trap();
        trans->ordered_count=0;
        /* An older checkpoint may have failed while sources were being
         * released. The completed commit still owns recovery metadata. */
        if (jbd_journal_error(journal)) return jbd_journal_error(journal);
        journal->committed_id=trans->trans_id;
        __atomic_store_n(&journal->durable_sequence, trans->sequence, __ATOMIC_RELEASE);
        jbd_release_committed_file_blocks(journal, trans);
        ext4_fs_retire_inode_goals(journal->jbd_fs->inode_ref.fs,journal->durable_sequence);
        journal->committing=NULL;
        jbd_release_prepared(trans);
        TAILQ_INSERT_TAIL(&journal->cp_queue,trans,trans_node);
        journal->checkpoint_count++;
    }
    return EOK;
}

int jbd_journal_retire(struct jbd_journal *journal, int error)
{
	if (journal->committing && journal->checkpointing) __builtin_trap();
	return jbd_journal_retire_stage(journal, journal->committing ?
		JBD_JOURNAL_COMMIT : JBD_JOURNAL_CHECKPOINT, error);
}

bool jbd_journal_reclaim_goal(const struct jbd_journal *journal, unsigned resources,
    struct jbd_journal_reclaim *goal)
{
    JBD_STATE_READ_SCOPE(journal);
    *goal = (struct jbd_journal_reclaim){0};
    struct jbd_trans *trans;
    if (resources == JBD_JOURNAL_MEMORY) {
        /* cp_queue has already returned ordered records and source loans.
         * Find the next actual release, even when older metadata awaits CP.
         * Shared sources stay charged until their final block/reader returns;
         * every selected commit still retires its own ordered records. */
        trans = journal->committing;
        if (trans && trans->ordered_count) goto Commit;
        TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node)
            if (trans->ordered_count) goto Commit;
        trans = journal->running;
        if (trans && trans->ordered_count) goto Commit;
    }
    if (resources & JBD_JOURNAL_REUSE) {
        TAILQ_FOREACH(trans, &journal->cp_queue, trans_node)
            if (!LIST_EMPTY(&trans->quarantine)) goto Checkpoint;
        trans = journal->committing;
        if (trans && !LIST_EMPTY(&trans->quarantine)) goto Checkpoint;
        TAILQ_FOREACH(trans, &journal->sealed_queue, trans_node)
            if (!LIST_EMPTY(&trans->quarantine)) goto Checkpoint;
        trans = journal->running;
        if (!trans || LIST_EMPTY(&trans->quarantine)) return false;
    } else {
        trans = TAILQ_FIRST(&journal->cp_queue);
        if (!trans) trans = journal->committing;
        if (!trans) trans = TAILQ_FIRST(&journal->sealed_queue);
        if (!trans) trans = journal->running;
        if (!trans) return false;
    }
Checkpoint:
    if (trans->sequence <= journal->checkpoint_sequence) __builtin_trap();
    goal->sequence = trans->sequence;
    goal->stage = JBD_JOURNAL_CHECKPOINT;
    return true;
Commit:
    if (trans->sequence <= journal->durable_sequence) __builtin_trap();
    goal->sequence = trans->sequence;
    goal->stage = JBD_JOURNAL_COMMIT;
    return true;
}

unsigned jbd_journal_write_resources(struct jbd_journal *journal, const struct jbd_trans *allocated,
    size_t payloads, size_t data_images,
	const struct file_data_source *const *sources, unsigned count, uint64_t *absent)
{
	if (allocated && allocated->journal != journal) __builtin_trap();
	/* Private metadata needs undo/version/control space; borrowed file data
	 * needs records and one charge per distinct owner, never a block image.
	 * Allocators enforce the same hard budget for additional mapping changes. */
	size_t images = 5;
	if (data_images > SIZE_MAX - images) return JBD_JOURNAL_MEMORY;
	images += data_images;
	size_t per_image = jbd_image_charge(journal) + 256;
	size_t fixed = (allocated ? 0 : jbd_allocation_charge(sizeof(struct jbd_trans))) + 4 * 256;
	if (images > (SIZE_MAX - fixed) / per_image) return JBD_JOURNAL_MEMORY;
	size_t minimum = images * per_image + fixed;
	size_t record = jbd_allocation_charge(sizeof(struct jbd_data));
	if (payloads > (SIZE_MAX - minimum) / record) return JBD_JOURNAL_MEMORY;
	minimum += payloads * record;
    if (!jbd_source_estimate(journal,sources,count,&minimum,absent)) return JBD_JOURNAL_MEMORY;
	unsigned logs = 1 + jbd_log_images_needed(journal, 1, 0, true);
    unsigned missing = jbd_budget_room(journal, minimum) ? 0 : JBD_JOURNAL_MEMORY;
    unsigned available = jbd_log_free_blocks(journal);
    if (journal->log_reserved > available) __builtin_trap();
    if (logs > available - journal->log_reserved) missing |= JBD_JOURNAL_LOG;
    return missing;
}

int jbd_trans_quarantine_range(struct ext4_fs *fs, ext4_fsblk_t first,
                              uint32_t count, enum jbd_quarantine_kind kind)
{
    struct jbd_journal *journal = fs->jbd_journal;
    if (!journal || !count) return EOK;
    struct jbd_trans *trans = ext4_current_trans(fs);
    if (!trans || count > UINT64_MAX - first) return EINVAL;
    /* A batch of final unlinks usually alternates a data range and an
     * inode number. Join adjacent private ranges before taking any pool
     * or index lock. Keep overlaps separate for accept-time rejection. */
    if (trans->operation.retiring_inode) {
        struct jbd_quarantine *prev = LIST_FIRST(&trans->quarantine);
        for (unsigned i = 0; prev && i < 2; ++i, prev = LIST_NEXT(prev, node)) {
            if (!prev->pending || prev->inode != (kind == JBD_QUARANTINE_INODE) ||
                prev->file_data != (kind == JBD_QUARANTINE_FILE_DATA) ||
                prev->count > UINT32_MAX - count) continue;
            if (first + count == prev->first) prev->first = first;
            else if (prev->first + prev->count != first) continue;
            prev->count += count;
            return EOK;
        }
    }
    struct jbd_quarantine *q = jbd_alloc(journal, sizeof(*q));
    if (!q) return ENOMEM;
    q->first = first; q->count = count; q->owner = trans;
    q->inode = kind == JBD_QUARANTINE_INODE;
    q->file_data = kind == JBD_QUARANTINE_FILE_DATA;
    q->pending = trans->operation.retiring_inode;
    if (!q->pending) {
        JBD_STATE_SCOPE(journal);
        int result = jbd_index_quarantine(journal, q, NULL);
        if (result) { jbd_free(q); return result; }
    }
    LIST_INSERT_HEAD(&trans->quarantine, q, node);
    return EOK;
}

/* The caller has already found a clear bit; walk both kinds of excluded
 * intervals using one stable STATE view, without revisiting their tree root. */
static int jbd_find_reusable_state_held(struct jbd_quarantine_tree *index,const void *bitmap,
    ext4_fsblk_t base,uint32_t bit,uint32_t end,uint32_t maximum,uint32_t *found,
    uint32_t *length,bool *contended)
{
    struct jbd_quarantine *range=NULL;
    if (index) {
        struct jbd_quarantine key={.first=base+bit};
        range=RB_NFIND(jbd_quarantine_tree,index,&key);
        struct jbd_quarantine *previous=range?
            RB_PREV(jbd_quarantine_tree,index,range):RB_MAX(jbd_quarantine_tree,index);
        if (previous && base+bit-previous->first<previous->count) range=previous;
    }
    for (;;) {
        ext4_fsblk_t address=base+bit;
        while (range && range->first+range->count<=address)
            range=RB_NEXT(jbd_quarantine_tree,index,range);
        if (range && range->first<=address) {
            ext4_fsblk_t boundary=range->first+range->count;
            if (contended && range->allocation) *contended=true;
            while ((range=RB_NEXT(jbd_quarantine_tree,index,range)) &&
                range->first==boundary) {
                if (contended && range->allocation) *contended=true;
                boundary+=range->count;
            }
            uint64_t next=boundary-base;
            if (next>=end) return ENOSPC;
            int result=ext4_bmap_bit_find_clr(bitmap,(uint32_t)next,end,&bit);
            if (result) return result;
            continue;
        }
        uint64_t available=range?range->first-address:end-bit;
        uint32_t count=1;
        while (count<maximum && count<end-bit && count<available &&
            ext4_bmap_is_bit_clr(bitmap,bit+count)) count++;
        *found=bit; *length=count;
        return EOK;
    }
}

int jbd_journal_find_reusable(struct ext4_fs *fs,const void *bitmap,
    ext4_fsblk_t base,uint32_t start,uint32_t end,uint32_t maximum,
    bool inode,uint32_t *found,uint32_t *length)
{
    if (!maximum || start>end || base>UINT64_MAX-end) __builtin_trap();
    *length=0;
    uint32_t bit;
    int result=ext4_bmap_bit_find_clr(bitmap,start,end,&bit);
    if (result) return result;
    struct jbd_journal *journal=fs->jbd_journal;
    if (!journal) return jbd_find_reusable_state_held(NULL,bitmap,base,bit,end,
        maximum,found,length,NULL);
    JBD_STATE_READ_SCOPE(journal);
    return jbd_find_reusable_state_held(&journal->quarantine_index[inode],bitmap,
        base,bit,end,maximum,found,length,NULL);
}

int jbd_reserve_inode_in_group(struct ext4_fs *fs, const void *bitmap,
    ext4_fsblk_t base, uint32_t end, uint32_t *found)
{
    /* The group writer stabilizes the bitmap. Scan the allocated prefix
     * before borrowing journal state, then check quarantine and reserve
     * against the same snapshot of the mount's free inode count. */
    int result = ext4_bmap_bit_find_clr(bitmap, 0, end, found);
    if (result) return result == ENOSPC ? ENOENT : result;
    struct jbd_journal *journal = fs->jbd_journal;
    if (!journal) return EOK;
    JBD_STATE_SCOPE(journal);
    if (journal->quarantined_inodes) {
        uint32_t length;
        result = jbd_find_reusable_state_held(&journal->quarantine_index[1],
            bitmap, base, *found, end, 1, found, &length, NULL);
        if (result) return result == ENOSPC ? ENOENT : result;
    }
    return ext4_fs_reserve_inodes(fs, 1);
}

static bool jbd_find_recycled_range(struct jbd_journal *journal, const void *bitmap,
    ext4_fsblk_t base, uint32_t start, uint32_t maximum, uint32_t *found)
{
    if (base+start!=journal->file_allocation_end || journal->reuse_first<base ||
        journal->reuse_first-base>=start) return false;
    uint32_t first=journal->reuse_first-base;
    uint32_t minimum=JBD_REUSE_MIN_BYTES/journal->block_size;
    uint32_t available=__atomic_load_n(&journal->reuse_count,__ATOMIC_RELAXED);
    /* Verify a useful contiguous window before switching away from the goal. */
    if (maximum>minimum || minimum>available || minimum>start-first ||
        !ext4_bmap_is_bit_clr(bitmap,first)) return false;
    uint32_t candidate,count;
    if (jbd_find_reusable_state_held(&journal->quarantine_index[0],bitmap,base,
            first,first+minimum,minimum,&candidate,&count,NULL) || count!=minimum)
        return false;
    *found=candidate;
    return true;
}

bool jbd_journal_find_recycled_range(struct ext4_fs *fs, const void *bitmap,
    ext4_fsblk_t base, uint32_t start, uint32_t maximum, uint32_t *found)
{
    struct jbd_journal *journal=fs->jbd_journal;
    if (!__atomic_load_n(&journal->reuse_count,__ATOMIC_RELAXED)) return false;
    JBD_STATE_READ_SCOPE(journal);
    if (!jbd_find_recycled_range(journal,bitmap,base,start,maximum,found))
        return false;
    ext4_current_trans(fs)->recycled_first=base+*found;
    return true;
}

int jbd_trans_claim_blocks(struct ext4_block_group_ref *bg,struct ext4_block *block,
    uint32_t start,uint32_t end,uint32_t maximum,bool append,
    uint32_t *found,uint32_t *length,bool *contended)
{
    struct ext4_fs *fs=bg->fs;
    struct ext4_sblock *sb=ext4_fs_super(fs);
    struct jbd_journal *journal=fs->jbd_journal;
    struct jbd_trans *trans=ext4_current_trans(fs);
    if (!trans || !journal->grouped || !maximum || start>end) __builtin_trap();
    ext4_fsblk_t base=ext4_fs_bg_idx_to_addr(sb,0,bg->index);
    uint32_t offset=(uint8_t *)bg->block_group-bg->block.data;
    struct jbd_buf *descriptor=jbd_trans_find_buf(trans,bg->block.lb_id);
    struct jbd_buf *bitmap=jbd_trans_find_buf(trans,block->lb_id);
    if (!descriptor || !bitmap || descriptor==bitmap || !descriptor->private_access ||
        !bitmap->private_access) __builtin_trap();
    struct jbd_allocation_group *group=trans->allocation_groups;
    while (group && group->group!=bg->index) group=group->next;
    bool fresh=!group;
    if (fresh) {
        group=jbd_alloc(journal,sizeof(*group));
        if (!group) return ENOMEM;
        group->group=bg->index;group->descriptor=descriptor;group->bitmap=bitmap;
        group->descriptor_offset=offset;
    } else if (group->descriptor!=descriptor || group->bitmap!=bitmap ||
        group->descriptor_offset!=offset) __builtin_trap();
    struct jbd_quarantine *range=jbd_alloc(journal,sizeof(*range));
    if (!range) { if (fresh) jbd_free(group);return ENOMEM; }
    *length=0; *contended=false;
    int result;
    /* The private edits already retain the accepted versions they started
     * from. Take another pair only if a commit has since replaced either. */
    struct ext4_block_payload *desc_snapshot=descriptor->block.payload;
    struct ext4_block_payload *bitmap_snapshot=bitmap->block.payload;
    bool borrowed=false;
    for (;;) {
        struct ext4_block_payload *next_desc=NULL,*next_bitmap=NULL;
        /* Checksum work does not hold STATE. If another operation publishes
         * before this candidate is claimed, retry against its new pair. */
        struct ext4_bgroup *accepted=(void *)((uint8_t *)desc_snapshot->data+offset);
        void *bytes=bitmap_snapshot->data;
        struct ext4_block_group_ref view={.fs=fs,.block_group=accepted,.index=bg->index};
        bool valid=ext4_fs_verify_bg_csum(sb,bg->index,accepted) &&
            ext4_bg_get_block_bitmap(accepted,sb)==block->lb_id &&
            !ext4_bg_has_flag(accepted,EXT4_BLOCK_GROUP_BLOCK_UNINIT) &&
            ext4_balloc_verify_bitmap_csum(&view,bitmap_snapshot);
        bool changed;
        {
            JBD_STATE_SCOPE(journal);
            changed=descriptor->block.buf->current_payload!=desc_snapshot ||
                bitmap->block.buf->current_payload!=bitmap_snapshot;
            if (changed) {
                next_desc=descriptor->block.buf->current_payload;
                next_bitmap=bitmap->block.buf->current_payload;
                ext4_block_payload_get(next_desc);
                ext4_block_payload_get(next_bitmap);
            } else {
                result=jbd_journal_error(journal);
                if (!result && !valid) result=EUCLEAN;
                if (!result && ext4_bg_get_free_blocks_count(accepted,sb)) {
                    if (append && jbd_find_recycled_range(journal,bytes,base,start,maximum,found)) {
                        *length=maximum;
                        trans->recycled_first=base+*found;
                    } else for (unsigned pass=0;pass<(start?2U:1U);pass++) {
                        uint32_t bit,limit=pass?start:end;
                        if (!ext4_bmap_bit_find_clr(bytes,pass?0:start,limit,&bit) &&
                            !jbd_find_reusable_state_held(&journal->quarantine_index[0],
                                bytes,base,bit,limit,maximum,found,length,contended))
                            break;
                    }
                    if (*length) {
                        *length=ext4_fs_reserve_block_range(fs,*length);
                        if (!*length) result=ENOSPC;
                        else {
                            range->allocation=true;range->owner=trans;
                            range->first=base+*found;range->count=*length;
                            if (RB_INSERT(jbd_quarantine_tree,&journal->quarantine_index[0],range))
                                __builtin_trap();
                            LIST_INSERT_HEAD(&group->ranges,range,node);
                            if (group->count>UINT32_MAX-*length) __builtin_trap();
                            group->count+=*length;
                            if (fresh) {
                                group->next=trans->allocation_groups;
                                trans->allocation_groups=group;
                            }
                            range=NULL;
                        }
                    }
                }
            }
        }
        if (borrowed) {
            ext4_block_payload_put(bitmap_snapshot);
            ext4_block_payload_put(desc_snapshot);
        }
        if (!changed) break;
        desc_snapshot=next_desc;
        bitmap_snapshot=next_bitmap;
        borrowed=true;
    }
    if (range) {
        jbd_free(range);
        if (fresh) jbd_free(group);
    }
    return result;
}

int jbd_journal_group_init(struct jbd_journal *journal, size_t limit)
{
    if (!journal->log_map || !journal->commit_image || !journal->checkpoint_image) __builtin_trap();
    if (limit && jbd_memory_used(journal) > limit) return ENOMEM;
    jbd_memory_set_limit(journal, limit);
    /* Metadata-only groups do not pin data pages. Keep their preferred
     * batch within one eighth of the device log and retention budgets. */
    uint64_t log_bytes = (uint64_t)(jbd_get32(&journal->jbd_fs->sb, maxlen) - journal->first) *
        journal->block_size;
    uint64_t batch = log_bytes / 8;
    if (limit && batch > limit / 8) batch = limit / 8;
    if (batch > 1024U * 1024U) batch = 1024U * 1024U;
    journal->metadata_group_bytes = batch < 256U * 1024U ? 256U * 1024U : (uint32_t)batch;
    journal->group_armed = true;
    if (!journal->activation_pending) {
        journal->grouped = true;
        jbd_memory_set_grouped(journal, true);
    }
    return EOK;
}

void jbd_journal_group_fini(struct jbd_journal *journal)
{
	if (journal->running || journal->committing || journal->checkpointing ||
	    !TAILQ_EMPTY(&journal->sealed_queue) || !TAILQ_EMPTY(&journal->cp_queue) ||
	    journal->log_reserved || jbd_journal_error(journal) ||
        !RB_EMPTY(&journal->quarantine_index[0]) || !RB_EMPTY(&journal->quarantine_index[1]) ||
        journal->quarantined_blocks || journal->quarantined_inodes) __builtin_trap();
	journal->grouped = false;
	journal->group_armed = false;
    jbd_memory_set_grouped(journal, false);
	jbd_trim_cache(journal, 0);
}

/**
 * @}
 */
