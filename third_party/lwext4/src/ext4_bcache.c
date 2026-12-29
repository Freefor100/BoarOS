/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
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
 * @file  ext4_bcache.c
 * @brief Block cache allocator.
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_debug.h>
#include <ext4_errno.h>
#include <kernel/cost.h>

#include <string.h>
#include <stdlib.h>

void ext4_block_payload_init(struct ext4_block_payload *payload, uint8_t *data,
    void (*release)(struct ext4_block_payload *))
{
    if (!payload || !data) __builtin_trap();
    *payload=(struct ext4_block_payload){.data=data,.references=1,.release=release};
}
void ext4_block_rebind(struct ext4_block *block, struct ext4_block_payload *payload)
{
    if (!block || !block->buf || !block->payload || !payload || !payload->data) __builtin_trap();
    if (block->payload==payload) return;
    ext4_block_payload_get(payload);
    struct ext4_block_payload *old=block->payload;
    block->payload=payload;block->data=payload->data;
    ext4_block_payload_put(old);
}
static void advance_version(struct ext4_buf *buf)
{
    if (!(buf->version=++buf->bc->next_version)) __builtin_trap();
}

static void publish_verification(struct ext4_block_payload *payload, uint64_t tree_key,
    uint32_t directory_layout)
{
    for (unsigned i = 0; i < 4; i++)
        __atomic_store_n(&payload->verified[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&payload->metadata_schema, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&payload->tree_verified, tree_key, __ATOMIC_RELAXED);
    __atomic_store_n(&payload->directory_layout,
        directory_layout == UINT32_MAX ? 0 : directory_layout, __ATOMIC_RELAXED);
}

static inline void scope_track_locked(struct ext4_buf *buf);

static inline void journal_publication_locked(struct ext4_buf *buf, struct ext4_block *redundant)
{
    scope_track_locked(buf);
    (void)__atomic_fetch_or(&buf->flags, (1 << BC_UPTODATE) | (1 << BC_DIRTY), __ATOMIC_RELAXED);
    if (!redundant) return;
    /* The running record keeps a descriptor and a journal home pin.
     * Neither count can reach zero here, so there is no idle, quota or
     * writeback work. Return the payload reference after unlocking. */
    if (!redundant->payload || buf->journal_pending < 2 || buf->refctr < 2)
        __builtin_trap();
    buf->journal_pending--;
    buf->refctr--;
    redundant->lb_id = 0;
    redundant->data = NULL;
    redundant->payload = NULL;
}

static inline bool patch_current_locked(struct ext4_block *block, unsigned owners,
    const struct ext4_block_patch *patches, unsigned count, uint64_t tree_key,
    uint32_t directory_layout, bool return_duplicate)
{
    struct ext4_buf *buf = block->buf;
    struct ext4_block_payload *payload = block->payload;
    if (buf->current_payload != payload ||
        __atomic_load_n(&payload->references, __ATOMIC_ACQUIRE) != owners)
        return false;
    /* The lock excludes new borrows and in-lock record copies. */
    for (unsigned i = 0; i < count; i++)
        memcpy(payload->data + patches[i].offset, patches[i].data, patches[i].length);
    publish_verification(payload, tree_key, directory_layout);
    advance_version(buf);
    journal_publication_locked(buf, return_duplicate ? block : NULL);
    return true;
}

bool ext4_bcache_patch_joined_locked(struct ext4_block *block,
    const struct ext4_block_patch *patches, unsigned count, uint64_t key, uint32_t layout)
{
    struct ext4_block_payload *payload = block->payload;
    if (!patch_current_locked(block,4,patches,count,key,layout,true)) return false;
    /* Three running owners remain. Never call a release callback here. */
    if (ext4_block_payload_drop(payload)) __builtin_trap();
    return true;
}

bool ext4_bcache_patch_current(struct ext4_block *block, unsigned owners,
    const struct ext4_block_patch *patches, unsigned count, uint64_t tree_key,
    uint32_t directory_layout, bool return_duplicate)
{
    struct ext4_block_payload *payload = block->payload;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &block->buf->bc->metadata);
        if (!patch_current_locked(block,owners,patches,count,tree_key,directory_layout,
                                  return_duplicate)) return false;
    }
    if (return_duplicate) ext4_block_payload_put(payload);
    return true;
}

static inline struct ext4_block_payload *publish_locked(struct ext4_buf *buf,
    struct ext4_block_payload *payload, uint64_t tree_key)
{
    if (!payload || !payload->data || !buf->refctr || (buf->loading && !buf->fresh_load))
        __builtin_trap();
    if (buf->current_payload==payload) return NULL;
    /* The private replacement is complete and has no remaining writer. */
    uint32_t directory = tree_key ?
        __atomic_load_n(&payload->directory_layout, __ATOMIC_RELAXED) : 0;
    publish_verification(payload, tree_key, directory);
    ext4_block_payload_get(payload);
    struct ext4_block_payload *old = buf->current_payload;
    buf->current_payload=payload;buf->data=payload->data;
    advance_version(buf);
    if (buf->fresh_load) {
        ext4_bcache_set_flag(buf, BC_UPTODATE);
        buf->fresh_load = buf->loading = false;
        if (buf->bc->bdev->bdif->wake_read) buf->bc->bdev->bdif->wake_read(buf);
    }
    return old;
}

bool ext4_bcache_patch_running(const struct ext4_running_patch *targets, unsigned count)
{
    if (!count || count > 2) __builtin_trap();
    struct ext4_bcache *cache = targets[0].block->buf->bc;
    KERNEL_TASK_LOCK_SCOPE(guard, &cache->metadata);
    for (unsigned i = 0; i < count; i++) {
        const struct ext4_block *block = targets[i].block;
        struct ext4_buf *buf = block->buf;
        if (buf->bc != cache || !buf->journal_pending) __builtin_trap();
        /* The cache, running image and running descriptor are the owners. */
        if (buf->version != targets[i].version || buf->current_payload != block->payload ||
            __atomic_load_n(&block->payload->references, __ATOMIC_ACQUIRE) != 3)
            return false;
    }
    for (unsigned i = 0; i < count; i++) {
        const struct ext4_block *block = targets[i].block;
        const struct ext4_block_patch *patches = targets[i].patches;
        for (unsigned j = 0; j < targets[i].count; j++)
            memcpy(block->data + patches[j].offset, patches[j].data, patches[j].length);
        struct ext4_block_payload *payload = block->payload;
        unsigned record = targets[i].inode_record;
        if (targets[i].inode_schema && record < 256 &&
            __atomic_load_n(&payload->metadata_schema, __ATOMIC_ACQUIRE) == targets[i].inode_schema &&
            (__atomic_load_n(&payload->verified[record / 64], __ATOMIC_ACQUIRE) &
             (UINT64_C(1) << (record % 64)))) {
            /* The checked record's new checksum covers its patched times.
             * No other record was changed. Whole-block proofs still expire. */
            __atomic_store_n(&payload->tree_verified, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&payload->directory_layout, 0, __ATOMIC_RELAXED);
        } else publish_verification(payload, 0, 0);
        advance_version(block->buf);
        journal_publication_locked(block->buf, NULL);
    }
    return true;
}

void ext4_bcache_publish(struct ext4_buf *buf, struct ext4_block_payload *payload, uint64_t tree_key)
{
    struct ext4_block_payload *old;
    if (!buf) __builtin_trap();
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&buf->bc->metadata);
        old = publish_locked(buf, payload, tree_key);
    }
    if (old) ext4_block_payload_put(old);
}

void ext4_bcache_publish_journal(struct ext4_block *block, struct ext4_block_payload *payload,
    uint64_t tree_key, bool merged)
{
    struct ext4_buf *buf = block->buf;
    struct ext4_block_payload *returned = merged ? block->payload : NULL;
    struct ext4_block_payload *old;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&buf->bc->metadata);
        old = publish_locked(buf, payload, tree_key);
        journal_publication_locked(buf, merged ? block : NULL);
    }
    if (old) ext4_block_payload_put(old);
    if (returned) ext4_block_payload_put(returned);
}

static int ext4_bcache_lba_compare(struct ext4_buf *a, struct ext4_buf *b)
{
	 if (a->lba > b->lba)
		 return 1;
	 else if (a->lba < b->lba)
		 return -1;
	 return 0;
}

RB_GENERATE_INTERNAL(ext4_buf_lba, ext4_buf, lba_node,
		     ext4_bcache_lba_compare, static inline)

static inline __attribute__((always_inline)) void idle_remove_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (!bc->idle_blocks) __builtin_trap();
    bc->idle_blocks--;
    if (buf->lru_previous) buf->lru_previous->lru_next=buf->lru_next;
    else {
        if (bc->lru_head!=buf) __builtin_trap();
        bc->lru_head=buf->lru_next;
    }
    if (buf->lru_next) buf->lru_next->lru_previous=buf->lru_previous;
    else {
        if (bc->lru_tail!=buf) __builtin_trap();
        bc->lru_tail=buf->lru_previous;
    }
    buf->lru_previous=buf->lru_next=NULL;
}
static inline __attribute__((always_inline)) void idle_append_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (buf->lru_previous || buf->lru_next || bc->lru_head==buf) __builtin_trap();
    if (bc->idle_blocks==UINT32_MAX) __builtin_trap();
    bc->idle_blocks++;
    buf->lru_previous=bc->lru_tail;
    if (bc->lru_tail) bc->lru_tail->lru_next=buf;
    else bc->lru_head=buf;
    bc->lru_tail=buf;
}

static struct ext4_buf *lookup_locked(struct ext4_bcache *bc, uint64_t lba)
{
    struct ext4_buf **slot=&bc->recent[lba%EXT4_BCACHE_RECENT];
    struct ext4_buf *buf=*slot;
    if (buf && buf->lba==lba) return buf;
    struct ext4_buf key = {.lba=lba};
    buf=RB_FIND(ext4_buf_lba,&bc->lba_root,&key);
    if (buf) *slot=buf;
    return buf;
}

uint64_t ext4_bcache_next_lba(struct ext4_bcache *bc, uint64_t first)
{
    KERNEL_TASK_LOCK_SCOPE(guard, &bc->metadata);
    struct ext4_buf key = {.lba = first};
    struct ext4_buf *buf = RB_NFIND(ext4_buf_lba, &bc->lba_root, &key);
    return buf ? buf->lba : UINT64_MAX;
}

static void remove_index_locked(struct ext4_bcache *bc,struct ext4_buf *buf)
{
    struct ext4_buf **slot=&bc->recent[buf->lba%EXT4_BCACHE_RECENT];
    if (*slot==buf) *slot=NULL;
    RB_REMOVE(ext4_buf_lba,&bc->lba_root,buf);
}
static void dirty_remove_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (!buf->on_dirty_list) return;
    SLIST_REMOVE(&bc->dirty_list,buf,ext4_buf,dirty_node);
    buf->on_dirty_list=false;
}
static void dirty_insert_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (buf->on_dirty_list) return;
    SLIST_INSERT_HEAD(&bc->dirty_list,buf,dirty_node);
    buf->on_dirty_list=true;
}
void ext4_bcache_remove_dirty_node(struct ext4_bcache *bc, struct ext4_buf *buf)
{ KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata); dirty_remove_locked(bc,buf); }
void ext4_bcache_insert_dirty_node(struct ext4_bcache *bc, struct ext4_buf *buf)
{ KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata); dirty_insert_locked(bc,buf); }
static void get_locked(struct ext4_bcache *bc, struct ext4_block *block, struct ext4_buf *buf)
{
    if (!buf->refctr) {
        idle_remove_locked(bc,buf);
        dirty_remove_locked(bc,buf);
    }
    if (buf->refctr==UINT32_MAX) __builtin_trap();
    buf->refctr++;
    ext4_block_payload_get(buf->current_payload);
    *block=(struct ext4_block){buf->lba,buf,buf->data,buf->current_payload};
}
static void drop_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (buf->refctr || buf->loading) __builtin_trap();
    idle_remove_locked(bc,buf);
    remove_index_locked(bc,buf);
    dirty_remove_locked(bc,buf);
    if (!bc->ref_blocks) __builtin_trap();
    bc->ref_blocks--;
}
static void free_buffer(struct ext4_buf *buf)
{
    uint8_t *original=buf->initial_payload.data;
    ext4_block_payload_put(buf->current_payload);
    if (__atomic_load_n(&buf->initial_payload.references,__ATOMIC_RELAXED)!=1) __builtin_trap();
    ext4_block_payload_put(&buf->initial_payload);
    ext4_free(original);ext4_free(buf);
}

int ext4_bcache_init_dynamic(struct ext4_bcache *bc, uint32_t cnt, uint32_t itemsize)
{
    ext4_assert(bc && cnt && itemsize);
    memset(bc,0,sizeof(*bc));
    kernel_raw_lock_init(&bc->metadata,KERNEL_RAW_RANK_OBJECT);
    bc->cnt=cnt;bc->itemsize=itemsize;
    return EOK;
}
int ext4_bcache_fini_dynamic(struct ext4_bcache *bc)
{
    if (bc->ref_blocks) __builtin_trap();
    memset(bc,0,sizeof(*bc));
    return EOK;
}
void ext4_bcache_cleanup(struct ext4_bcache *bc)
{
    /* Unmount owns the mount writer and has drained inode/journal borrowers. */
    for (;;) {
        struct ext4_buf *buf;
        struct ext4_block borrowed;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
            buf=RB_MIN(ext4_buf_lba,&bc->lba_root);
            if (!buf) return;
            if (buf->refctr || buf->loading) __builtin_trap();
            get_locked(bc,&borrowed,buf);
        }
        ext4_block_flush_buf(bc->bdev,buf);
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
            if (buf->refctr!=1) __builtin_trap();
            buf->refctr=0;
            idle_append_locked(bc,buf);
            drop_locked(bc,buf);
        }
        ext4_block_payload_put(borrowed.payload);
        free_buffer(buf);
    }
}

static void read_state_locked(struct ext4_buf *buf, enum ext4_bcache_read_state *read)
{
    if (!read) return;
    if (buf->loading || buf->load_error) *read=EXT4_BCACHE_READ_WAIT;
    else if (ext4_bcache_test_flag(buf,BC_UPTODATE)) *read=EXT4_BCACHE_READ_READY;
    else { buf->loading=true;*read=EXT4_BCACHE_READ_LOAD; }
}
struct ext4_buf *ext4_bcache_find_get(struct ext4_bcache *bc, struct ext4_block *b,
    uint64_t lba, enum ext4_bcache_read_state *read)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    struct ext4_buf *buf=lookup_locked(bc,lba);
    if (buf) { get_locked(bc,b,buf);read_state_locked(buf,read); }
    return buf;
}

void ext4_bcache_begin_fresh(struct ext4_buf *buf)
{
    KERNEL_TASK_LOCK_SCOPE(guard, &buf->bc->metadata);
    if (!buf->loading || buf->fresh_load || ext4_bcache_test_flag(buf, BC_UPTODATE))
        __builtin_trap();
    buf->fresh_load = true;
}

static bool clean_idle_record(const struct ext4_buf *buf)
{
    return buf && !buf->refctr && !buf->loading && !buf->load_error &&
        (__atomic_load_n(&buf->flags,__ATOMIC_RELAXED)&
         ((1U<<BC_UPTODATE)|(1U<<BC_DIRTY)|(1U<<BC_TMP)))==(1U<<BC_UPTODATE);
}

bool ext4_bcache_copy_record(struct ext4_bcache *bc,uint64_t lba,uint32_t offset,
    uint64_t schema,unsigned record,void *destination,size_t length,struct ext4_bcache_verification *check)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    struct ext4_buf *buf=lookup_locked(bc,lba);
    if (!clean_idle_record(buf)) return false;
    struct ext4_block_payload *payload=buf->current_payload;
    uint64_t layout=__atomic_load_n(&payload->metadata_schema,__ATOMIC_ACQUIRE);
    if (layout==schema && (__atomic_load_n(&payload->verified[record/64],__ATOMIC_ACQUIRE)&
            (UINT64_C(1)<<(record%64)))) {
        if (check) check->version=0;
    } else {
        if (!check || (layout && layout!=schema)) return false;
        check->version=buf->version;
        destination=check->bytes;
        length=check->length;
    }

    /* A writer must acquire a buffer reference before changing these bytes. */
    memcpy(destination,payload->data+offset,length);
    if (bc->lru_tail!=buf) {
        idle_remove_locked(bc,buf);
        idle_append_locked(bc,buf);
    }
    return true;
}

void ext4_bcache_record_verified(struct ext4_bcache *bc,uint64_t lba,uint64_t schema,
    unsigned record,uint64_t version)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    struct ext4_buf *buf=lookup_locked(bc,lba);
    if (!clean_idle_record(buf) || buf->version!=version) return;
    struct ext4_block_payload *payload=buf->current_payload;
    uint64_t layout=__atomic_load_n(&payload->metadata_schema,__ATOMIC_RELAXED);
    /* In-place writes permanently disable this payload's checked layout. An
     * idle buffer with our version and layout still contains the copied bytes. */
    if (layout && layout!=schema) return;
    if (!layout) __atomic_store_n(&payload->metadata_schema,schema,__ATOMIC_RELEASE);
    __atomic_fetch_or(&payload->verified[record/64],UINT64_C(1)<<(record%64),__ATOMIC_RELEASE);
}

struct ext4_block_payload *ext4_bcache_bind_private_locked(struct ext4_block *client,
    struct ext4_block *accepted, struct ext4_block_payload *private_payload)
{
    if (!client || !client->buf || !client->payload || !accepted || client==accepted ||
        !private_payload || !private_payload->data) __builtin_trap();
    struct ext4_buf *buf=client->buf;
    struct ext4_block_payload *old=NULL;
    if (!buf->refctr || (buf->loading && !buf->fresh_load) || buf->refctr==UINT32_MAX)
        __builtin_trap();
    struct ext4_block_payload *current=buf->current_payload;
    if (client->payload!=current) {
        ext4_block_payload_get(current);
        old=client->payload;
    }
    /* 当前版本的原有 loan 直接交给 accepted；两份 descriptor 仍各持
     * 一个 buf 引用，client 另借已经分配好的私有 payload。 */
    buf->refctr++;
    *accepted=(struct ext4_block){buf->lba,buf,buf->data,current};
    ext4_block_payload_get(private_payload);
    client->data=private_payload->data;client->payload=private_payload;
    return old;
}

void ext4_bcache_prepare_private(struct ext4_block *client, struct ext4_block *accepted,
    struct ext4_block_payload *private_payload)
{
    ext4_block_payload_write(private_payload);
    struct ext4_block_payload *old;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&client->buf->bc->metadata);
        old=ext4_bcache_bind_private_locked(client, accepted, private_payload);
    }
    if (old) ext4_block_payload_put(old);
}

struct ext4_block_payload *ext4_bcache_borrow_owned(const struct ext4_block *owner,
    struct ext4_block_payload *view, bool snapshot, struct ext4_block *borrowed)
{
    if (!owner || !owner->buf || !owner->payload || !view || !borrowed || owner == borrowed)
        __builtin_trap();
    struct ext4_buf *buf = owner->buf;
    struct ext4_block_payload *newer = NULL;
    KERNEL_TASK_LOCK_SCOPE(guard, &buf->bc->metadata);
    if (!buf->refctr || buf->refctr == UINT32_MAX || (buf->loading && !buf->fresh_load))
        __builtin_trap();
    buf->refctr++;
    ext4_block_payload_get(view);
    *borrowed = (struct ext4_block){owner->lb_id, buf, view->data, view};
    if (snapshot && buf->current_payload != owner->payload) {
        newer = buf->current_payload;
        ext4_block_payload_get(newer);
    }
    return newer;
}

int ext4_bcache_alloc(struct ext4_bcache *bc, struct ext4_block *b,
    enum ext4_bcache_read_state *read)
{
    if (ext4_bcache_find_get(bc,b,b->lb_id,read)) return EOK;
    /* Candidates are private until the second lookup. Allocation may reclaim
     * or sleep while another CPU publishes the same block. */
    struct ext4_buf *candidate=ext4_calloc(1,sizeof(*candidate));
    if (candidate) {
        candidate->data=ext4_malloc(bc->itemsize);
        if (!candidate->data) { ext4_free(candidate);candidate=NULL; }
        else {
            ext4_block_payload_init(&candidate->initial_payload,candidate->data,NULL);
            candidate->current_payload=&candidate->initial_payload;
            ext4_block_payload_get(candidate->current_payload);
        }
    }
    struct ext4_buf *buf;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
        buf=lookup_locked(bc,b->lb_id);
        if (buf) {
            get_locked(bc,b,buf);
        } else if (candidate) {
            buf=candidate;candidate=NULL;
            buf->bc=bc;buf->lba=b->lb_id;buf->refctr=1;
            advance_version(buf);
            if (RB_INSERT(ext4_buf_lba,&bc->lba_root,buf)) __builtin_trap();
            bc->ref_blocks++;
            if (bc->max_ref_blocks<bc->ref_blocks) bc->max_ref_blocks=bc->ref_blocks;
            ext4_block_payload_get(buf->current_payload);
            *b=(struct ext4_block){buf->lba,buf,buf->data,buf->current_payload};
        }
        if (buf) read_state_locked(buf,read);
    }
    if (candidate) free_buffer(candidate);
    return buf ? EOK : ENOMEM;
}

/* Free/reuse ends this LBA identity. Existing readers retain their buffer
 * and exact payload; a later lookup must allocate a distinct object. */
static void detach_locked(struct ext4_bcache *bc, struct ext4_buf *buf)
{
    if (ext4_bcache_test_flag(buf,BC_DETACHED)) __builtin_trap();
    if (!buf->refctr) idle_remove_locked(bc,buf);
    remove_index_locked(bc,buf);
    dirty_remove_locked(bc,buf);
    ext4_bcache_clear_dirty(buf);
    ext4_bcache_set_flag(buf,BC_DETACHED);
}

void ext4_bcache_cancel_fresh(struct ext4_buf *buf)
{
    struct ext4_bcache *bc = buf->bc;
    KERNEL_TASK_LOCK_SCOPE(guard, &bc->metadata);
    if (!buf->fresh_load || !buf->refctr) __builtin_trap();
    detach_locked(bc, buf);
    buf->fresh_load = buf->loading = false;
    if (bc->bdev->bdif->wake_read) bc->bdev->bdif->wake_read(buf);
}

bool ext4_bcache_has_lba(struct ext4_bcache *bc, uint64_t first, uint64_t end)
{
    return ext4_bcache_next_lba(bc, first) < end;
}

void ext4_bcache_invalidate_lba(struct ext4_bcache *bc, uint64_t from, uint32_t cnt)
{
    if (!cnt) return;
    struct ext4_buf *garbage=NULL;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
        struct ext4_buf key={.lba=from};
        struct ext4_buf *buf=RB_NFIND(ext4_buf_lba,&bc->lba_root,&key);
        while (buf && buf->lba-from<cnt) {
            struct ext4_buf *next=RB_NEXT(ext4_buf_lba,&bc->lba_root,buf);
            detach_locked(bc,buf);
            if (!buf->refctr) {
                if (buf->loading || !bc->ref_blocks) __builtin_trap();
                bc->ref_blocks--;
                /* Detached idle objects need no persistent retirement list. */
                buf->lru_next=garbage;garbage=buf;
            }
            buf=next;
        }
    }
    while (garbage) {
        struct ext4_buf *next=garbage->lru_next;
        free_buffer(garbage);garbage=next;
    }
}

/* Every metadata read returns here. Keep the RV translated hot path in one
 * code page; the existing layout check also bounds this function's size. */
static int __attribute__((aligned(1024))) put_buffer(struct ext4_bcache *bc, struct ext4_block *b, bool read_only)
{
    struct ext4_buf *buf=b->buf;
    struct ext4_block_payload *payload=b->payload;
    bool flush=false,drop=false;
    int result=EOK;
    if (!buf || !payload) __builtin_trap();
    b->lb_id=0;b->data=NULL;b->payload=NULL;
    /* Keep the buffer reference while returning an embedded initial payload.
     * Publishing an idle buffer first would let another CPU free that storage. */
    ext4_block_payload_put(payload);
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    if (!buf->refctr || buf->bc!=bc) __builtin_trap();
    flush=buf->refctr==1 && !read_only && !ext4_bcache_test_flag(buf,BC_DETACHED) && ext4_bcache_test_flag(buf,BC_DIRTY) &&
        ext4_bcache_test_flag(buf,BC_UPTODATE) && (!bc->bdev->cache_write_back ||
        ext4_bcache_test_flag(buf,BC_FLUSH) || ext4_bcache_test_flag(buf,BC_TMP));
    /* The context callback is a nonblocking query. Clean/shared references and
     * deferred dirty buffers need no flush decision from the calling task. */
    if (flush && bc->bdev->bdif->read_context && bc->bdev->bdif->read_context()) flush=false;
    /* The writer keeps its buffer reference across flush and device use.
     * A retired buffer's last return releases it without another home write. */
    if (flush) {
        kernel_task_lock_release(&guard);
        result=ext4_block_flush_buf(bc->bdev,buf);
        kernel_task_lock_acquire(&bc->metadata,&guard);
    }
    {
        if (flush && !result) ext4_bcache_clear_flag(buf,BC_FLUSH);
        if (!--buf->refctr) {
            if (ext4_bcache_test_flag(buf,BC_DETACHED)) {
                if (buf->loading || !bc->ref_blocks) __builtin_trap();
                bc->ref_blocks--;drop=true;
            } else {
                /* A zero-reference return is newest; no search or age counter. */
                idle_append_locked(bc,buf);
                if (ext4_bcache_test_flag(buf,BC_DIRTY) && ext4_bcache_test_flag(buf,BC_UPTODATE))
                    dirty_insert_locked(bc,buf);
                drop=!result && (!ext4_bcache_test_flag(buf,BC_UPTODATE) || ext4_bcache_test_flag(buf,BC_TMP));
                if (drop) drop_locked(bc,buf);
            }
        }
    }
    kernel_task_lock_release(&guard);
    if (drop) free_buffer(buf);
    return result;
}
int ext4_bcache_free_read(struct ext4_bcache *bc, struct ext4_block *b)
{ return put_buffer(bc,b,true); }
int ext4_bcache_free(struct ext4_bcache *bc, struct ext4_block *b)
{
    return put_buffer(bc,b,false);
}
struct ext4_buf *ext4_bcache_dirty_get(struct ext4_bcache *bc, struct ext4_block *b)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    struct ext4_buf *buf=SLIST_FIRST(&bc->dirty_list);
    if (buf) get_locked(bc,b,buf);
    return buf;
}
int ext4_bcache_shake(struct ext4_bcache *bc)
{
    int result=EOK;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
        /* A cold miss below the idle retention limit has no eviction work.
         * Stop at the first check instead of starting an empty shake. */
        if (bc->dont_shake || bc->idle_blocks<bc->cnt) return EOK;
        bc->dont_shake=true;
    }
    bool read_only=bc->bdev->bdif->read_context && bc->bdev->bdif->read_context();
    for (;;) {
        struct ext4_buf *buf;
        struct ext4_block owned;
        bool dirty;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
            buf=bc->lru_head;
            /* Borrowed journal/in-flight buffers cannot be reclaimed here.
             * Charging them against idle retention evicts every clean path
             * block while a transaction owns more than cnt buffers. */
            if (!buf || bc->idle_blocks<bc->cnt) break;
            dirty=ext4_bcache_test_flag(buf,BC_DIRTY);
            if (dirty && read_only) break;
            if (dirty) get_locked(bc,&owned,buf);
            else drop_locked(bc,buf);
        }
        if (dirty) {
            result=ext4_block_flush_buf(bc->bdev,buf);
            /* Do not retry a failed flush through put_buffer. */
            ext4_bcache_free_read(bc,&owned);
            if (result) break;
            continue;
        }
        COST_ADD(BLOCK_CACHE_EVICTIONS,1);
        free_buffer(buf);
    }
    { KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);bc->dont_shake=false; }
    return result;
}

uint32_t ext4_bcache_reclaim(struct ext4_bcache *bc)
{
    uint32_t remaining, reclaimed=0;
    { KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);remaining=bc->idle_blocks; }
    /* Bound this pass to the starting population. Rotate protected owners so
     * a dirty head cannot hide clean victims, without retaining an unlocked
     * list cursor that a concurrent borrower could remove and free. */
    while (remaining--) {
        struct ext4_buf *victim=NULL;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
            struct ext4_buf *buf=bc->lru_head;
            if (!buf) break;
            if (!buf->journal_pending && !ext4_bcache_test_flag(buf,BC_DIRTY)) {
                drop_locked(bc,buf);victim=buf;
            } else {
                idle_remove_locked(bc,buf);idle_append_locked(bc,buf);
            }
        }
        if (victim) { COST_ADD(BLOCK_CACHE_EVICTIONS,1);free_buffer(victim);reclaimed++; }
    }
    return reclaimed;
}

void ext4_bcache_scope_begin(struct ext4_bcache *bc, struct ext4_writeback_scope *scope)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
    scope->head=NULL;scope->previous=bc->writeback_scope;
    if (!bc->writeback_scope) bc->writeback_scope=scope;
    bc->bdev->cache_write_back++;
}
static inline void scope_track_locked(struct ext4_buf *buf)
{
    struct ext4_writeback_scope *scope=buf->bc->writeback_scope;
    if (!scope) return;
    scope->modified=true;
    if (buf->writeback_scope) return;
    if (!buf->refctr || buf->refctr==UINT32_MAX) __builtin_trap();
    buf->writeback_scope=scope;buf->writeback_next=scope->head;scope->head=buf;
    buf->refctr++;
}
void ext4_bcache_scope_track(struct ext4_buf *buf)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&buf->bc->metadata);
    scope_track_locked(buf);
}
int ext4_bcache_scope_end(struct ext4_bcache *bc, struct ext4_writeback_scope *scope)
{
    int result=EOK;
    struct ext4_buf *buf;
    { KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);buf=scope->head;if (!scope->previous) bc->writeback_scope=NULL; }
    bool batch=bc->bdev->cache_write_back==1 && scope->batch;
    if (batch) result=ext4_bcache_scope_flush(bc,scope);
    while (buf) {
        struct ext4_buf *next;
        struct ext4_block b;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);
            ext4_block_payload_get(buf->current_payload);
            b=(struct ext4_block){buf->lba,buf,buf->data,buf->current_payload};
        }
        if (!batch && bc->bdev->cache_write_back==1) {
            int r=ext4_block_flush_buf(bc->bdev,buf);if (!result) result=r;
        }
        { KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);next=buf->writeback_next;buf->writeback_scope=NULL;buf->writeback_next=NULL; }
        int r=ext4_bcache_free(bc,&b);if (!result) result=r;
        buf=next;
    }
    { KERNEL_TASK_LOCK_SCOPE(guard,&bc->metadata);bc->bdev->cache_write_back--;scope->head=NULL; }
    return result;
}
