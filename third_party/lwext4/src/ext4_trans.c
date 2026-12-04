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
 * @file  ext4_trans.c
 * @brief Ext4 transaction buffer operations.
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_fs.h>
#include <ext4_journal.h>
#include <ext4_trans.h>
#include <string.h>
#include <stdlib.h>

static int trans_error(struct ext4_blockdev *bdev, int r)
{
#if CONFIG_JOURNALING_ENABLE
	if (r && bdev->fs) {
		struct jbd_trans *trans = ext4_current_trans(bdev->fs);
		if (trans && !trans->error) trans->error = r;
	}
#else
	(void)bdev;
#endif
	return r;
}

int ext4_trans_set_tree_dirty_range(struct ext4_block *block, uint32_t offset __unused,
    uint32_t length __unused, uint64_t tree_key __unused)
{
	struct ext4_buf *buf = block->buf;
#if CONFIG_JOURNALING_ENABLE
	struct ext4_fs *fs = buf->bc->bdev->fs;
	if (fs && fs->jbd_journal && fs->jbd_journal->error)
		return trans_error(buf->bc->bdev, fs->jbd_journal->error);
	if (fs && fs->jbd_journal && ext4_current_trans(fs)) {
		struct jbd_trans *trans = ext4_current_trans(fs);
		return trans_error(buf->bc->bdev,
			jbd_trans_set_tree_dirty_range(trans, block, offset, length, tree_key));
	}
#endif
	ext4_bcache_set_dirty(buf);
	return EOK;
}

int ext4_trans_set_tree_dirty(struct ext4_block *block, uint64_t tree_key)
{
    return ext4_trans_set_tree_dirty_range(block, 0, block->buf->bc->bdev->lg_bsize, tree_key);
}

int ext4_trans_set_block_dirty(struct ext4_buf *buf)
{
	struct ext4_block block = {.lb_id = buf->lba, .buf = buf};
	return ext4_trans_set_tree_dirty(&block, 0);
}

int ext4_trans_set_block_dirty_range(struct ext4_block *block, uint32_t offset, uint32_t length)
{
    struct ext4_fs *fs = block->buf->bc->bdev->fs;
    struct jbd_trans *trans = fs ? ext4_current_trans(fs) : NULL;
    if (trans) return trans_error(fs->bdev,
        jbd_trans_set_block_dirty_range(trans, block, offset, length));
    return ext4_trans_set_block_dirty(block->buf);
}

int ext4_trans_block_get_noread(struct ext4_blockdev *bdev,
			  struct ext4_block *b,
			  uint64_t lba)
{
#if CONFIG_JOURNALING_ENABLE
	/* Rollback must also restore any existing held reference. Read the old
	 * block before handing writable storage to a transaction. */
	if (bdev->fs && ext4_current_trans(bdev->fs))
		return ext4_trans_block_get(bdev, b, lba);
#endif
	int r = ext4_block_get_noread(bdev, b, lba);
	if (r != EOK)
		return r;

	return r;
}

int ext4_trans_block_get_range(struct ext4_blockdev *bdev,
    struct ext4_block *b, uint64_t lba, uint32_t offset, uint32_t length)
{
	b->payload = NULL;
	int r = ext4_block_get_range(bdev, b, lba, offset, length, EXT4_BLOCK_WRITE);
	if (r && b->payload) ext4_bcache_free_read(bdev->bc, b);
	return trans_error(bdev, r);
}

int ext4_trans_block_get_new_inode_range(struct ext4_blockdev *bdev, struct ext4_block *block,
    uint64_t lba, uint32_t offset, uint32_t length, unsigned remaining, bool *cleared)
{
    block->payload = NULL;
    int result = ext4_block_get_new_inode_range(bdev, block, lba, offset, length, remaining, cleared);
    if (result && block->payload) ext4_bcache_free_read(bdev->bc, block);
    return trans_error(bdev, result);
}

int ext4_trans_block_get_new(struct ext4_blockdev *bdev, struct ext4_block *block, uint64_t lba)
{
    block->payload = NULL;
    int result = ext4_block_get_new(bdev, block, lba);
    if (result && block->payload) ext4_bcache_free_read(bdev->bc, block);
    return trans_error(bdev, result);
}
int ext4_trans_block_get(struct ext4_blockdev *bdev,
    struct ext4_block *b, uint64_t lba)
{ return ext4_trans_block_get_range(bdev,b,lba,0,bdev->lg_bsize); }

int ext4_trans_write_data_batch(struct ext4_blockdev *bdev,
    struct kernel_block_span *spans, unsigned count, bool try_phase)
{
    uint64_t bounds[2];
    int checked=ext4_blocks_check_batch(bdev,spans,count,try_phase ? bounds : NULL);
    if (checked || !count) return checked;
    bool query_range = try_phase && bounds[1] - bounds[0] > 1;
    /* Drain older nonjournal data before exposing a possibly partial device
     * write. On error retire cached preimages: they must neither hide a
     * completed prefix nor be written back over it later. */
    if (!query_range || ext4_bcache_has_lba(bdev->bc, bounds[0], bounds[1])) {
        for (unsigned i=0;i<count;i++) for (uint32_t j=0;j<spans[i].size/bdev->lg_bsize;j++) {
            int r=ext4_block_flush_lba(bdev,spans[i].offset/bdev->lg_bsize+j);
            if (r) return r;
        }
    }
    int r = ext4_blocks_submit_batch(bdev, spans, count, try_phase);
    if (try_phase && r == EAGAIN) return r;
    if (r) {
        for (unsigned i=0;i<count;i++) ext4_bcache_invalidate_lba(bdev->bc,
            spans[i].offset/bdev->lg_bsize,spans[i].size/bdev->lg_bsize);
        return r;
    }
    /* Recheck after the device phase. Any owned cache preimage that has
     * appeared meanwhile still needs the same in-place update below. */
    if (query_range && !ext4_bcache_has_lba(bdev->bc, bounds[0], bounds[1])) return EOK;
    for (unsigned i = 0; i < count; i++) for (uint32_t j = 0; j < spans[i].size / bdev->lg_bsize; j++) {
        struct ext4_block cached = EXT4_BLOCK_ZERO();
        struct ext4_buf *old = ext4_bcache_find_get(bdev->bc, &cached, spans[i].offset / bdev->lg_bsize + j, NULL);
        if (!old) continue;
        ext4_block_payload_write(cached.payload);
        memcpy(cached.data, (const uint8_t *)spans[i].buffer + (size_t)j * bdev->lg_bsize, bdev->lg_bsize);
        ext4_bcache_set_flag(old, BC_UPTODATE);
        ext4_bcache_clear_dirty(old);
        bdev->cache_write_back++;
        int cleanup = ext4_block_set(bdev, &cached);
        bdev->cache_write_back--;
        if (!r) r = cleanup;
    }
    return r;
}
static int write_data(struct ext4_blockdev *bdev, uint64_t lba,
	uint32_t offset, const void *data, uint32_t length, bool initialize,
	const struct file_data_source *source, bool synchronous)
{
#if CONFIG_JOURNALING_ENABLE
	if (bdev->fs && bdev->fs->jbd_journal && ext4_current_trans(bdev->fs))
		return trans_error(bdev, jbd_trans_write_data(ext4_current_trans(bdev->fs),
			lba, offset, data, length, initialize, source));
#endif
	/* Standalone non-journal users may explicitly request deferred bcache
	 * writes. The VFS supplies stable sources and writes directly instead. */
	if (synchronous || (source && source->retain)) {
        if (!offset && length == bdev->lg_bsize && data) {
            struct kernel_block_span span = {lba * bdev->lg_bsize, data, bdev->lg_bsize};
            return ext4_trans_write_data_batch(bdev, &span, 1, false);
        }
		struct ext4_block cached = EXT4_BLOCK_ZERO();
		struct ext4_buf *old = ext4_bcache_find_get(bdev->bc, &cached, lba, NULL);
		void *assembled = NULL;
		const void *payload = data;
		int r = EOK;
		if (offset || length != bdev->lg_bsize) {
			assembled = ext4_malloc(bdev->lg_bsize);
			if (!assembled) r = ENOMEM;
			else if (initialize) memset(assembled, 0, bdev->lg_bsize);
			else if (old && ext4_bcache_test_flag(old, BC_UPTODATE)) memcpy(assembled, cached.data, bdev->lg_bsize);
			else r = ext4_blocks_get_direct(bdev, assembled, lba, 1);
			if (!r) {
				if (data) memcpy((uint8_t *)assembled + offset, data, length);
				else memset((uint8_t *)assembled + offset, 0, length);
			}
			payload = assembled;
		}
        if (!r && old) r=ext4_block_flush_buf(bdev,old);
        if (!r) {
            r=ext4_blocks_set_direct(bdev,payload,lba,1);
            if (r) ext4_bcache_invalidate_lba(bdev->bc,lba,1);
        }
		if (!r && old) {
			/* An explicitly held standalone bcache reference sees the new
			 * contents too; no stale dirty version may overwrite direct DMA. */
			ext4_block_payload_write(cached.payload);
			memcpy(cached.data, payload, bdev->lg_bsize);
			ext4_bcache_set_flag(old, BC_UPTODATE);
			ext4_bcache_clear_dirty(old);
		}
		ext4_free(assembled);
		if (old) {
			bdev->cache_write_back++;
			int cleanup = ext4_block_set(bdev, &cached);
			bdev->cache_write_back--;
			if (!r) r = cleanup;
		}
		return r;
	}
	struct ext4_block block = EXT4_BLOCK_ZERO();
	int r = initialize || (!offset && length == bdev->lg_bsize)
		? ext4_block_get_noread(bdev, &block, lba) : ext4_block_get(bdev, &block, lba);
	if (r) return r;
	ext4_block_payload_write(block.payload);
	if (initialize && (offset || length != bdev->lg_bsize))
		memset(block.data, 0, bdev->lg_bsize);
	if (data) memcpy(block.data + offset, data, length);
	else memset(block.data + offset, 0, length);
	ext4_bcache_set_dirty(block.buf);
	return ext4_block_set(bdev, &block);
}

int ext4_trans_write_data(struct ext4_blockdev *bdev, uint64_t lba,
    uint32_t offset, const void *data, uint32_t length, bool initialize,
    const struct file_data_source *source)
{ return write_data(bdev,lba,offset,data,length,initialize,source,false); }
int ext4_trans_write_data_sync(struct ext4_blockdev *bdev, uint64_t lba,
    uint32_t offset, const void *data, uint32_t length, bool initialize)
{
    if (bdev->fs && bdev->fs->jbd_journal) return EINVAL;
    return write_data(bdev,lba,offset,data,length,initialize,NULL,true);
}

int ext4_trans_try_revoke_range(struct ext4_blockdev *bdev __unused,
                              uint64_t first __unused, uint32_t count __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	struct ext4_fs *fs = bdev->fs;
	if (fs->jbd_journal) {
		struct jbd_trans *trans = ext4_current_trans(fs);
		if (trans) r = jbd_trans_try_revoke_range(trans, first, count);
		else for (uint32_t i = 0; i < count && r == EOK; i++)
			r = ext4_block_flush_lba(bdev, first + i);
	}
#endif
	return trans_error(bdev, r);
}

int ext4_trans_try_revoke_block(struct ext4_blockdev *bdev, uint64_t lba)
{ return ext4_trans_try_revoke_range(bdev, lba, 1); }

/**
 * @}
 */
