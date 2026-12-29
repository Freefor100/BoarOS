/* Journal storage is charged to a live budget owner, independent of journal
 * records. Cache readers and DMA can release their last payload after stop. */
#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_fs.h>
#include <ext4_journal.h>
#include <ext4_journal_memory.h>
#include <ext4_errno.h>
#include <kernel/raw_lock.h>
#include <string.h>
#include <stdlib.h>

/* Control allocator classes share the existing bounded pool. */
enum { JBD_ALLOCATION_CACHE_BUCKETS = 9 };

struct jbd_source {
    struct file_data_source owner;
    struct jbd_memory *memory;
    uint32_t references;
    RB_ENTRY(jbd_source) node;
};
static int source_compare(struct jbd_source *a,struct jbd_source *b)
{
    uintptr_t first=(uintptr_t)a->owner.context,second=(uintptr_t)b->owner.context;
    return first<second?-1:first>second;
}
RB_HEAD(jbd_source_tree,jbd_source);
RB_GENERATE_INTERNAL(jbd_source_tree,jbd_source,node,source_compare,static inline)

struct jbd_memory {
    /* Home pinning acquires cache metadata (rank 30) before this short lock. */
    struct kernel_raw_lock metadata;
    uint32_t references, block_size;
    size_t used, peak, limit, cached, reserved, borrowed;
    struct jbd_memory_account account;
    uint64_t budget_failures;
    struct jbd_image *image_cache;
    void *allocation_cache[JBD_ALLOCATION_CACHE_BUCKETS];
    struct jbd_source_tree sources;
    bool grouped, cache_disabled, closing;
};
union jbd_allocation {
    struct { struct jbd_memory *memory; size_t bytes; } owner;
    long double alignment;
};
_Static_assert(sizeof(struct jbd_trans) + sizeof(union jbd_allocation) <=
    (16U << (JBD_ALLOCATION_CACHE_BUCKETS - 1)), "transaction control exceeds journal cache classes");
_Static_assert(sizeof(struct jbd_source) + sizeof(union jbd_allocation) <= 1024 &&
    sizeof(struct jbd_data) + sizeof(union jbd_allocation) <= 1024,
    "ordered-write controls must fit the heap's small classes");
static inline size_t allocation_class(size_t bytes, int *index)
{
    if (bytes<sizeof(void *)) bytes=sizeof(void *);
    if (bytes>SIZE_MAX-sizeof(union jbd_allocation)) return 0;
    bytes+=sizeof(union jbd_allocation);
    size_t charge=16;unsigned bucket=0;
    while (charge<bytes) { if (charge>SIZE_MAX/2) return 0;charge*=2;bucket++; }
    if (index) *index=bucket<JBD_ALLOCATION_CACHE_BUCKETS?(int)bucket:-1;
    return charge;
}
size_t jbd_allocation_charge(size_t bytes) { return allocation_class(bytes,NULL); }
static int cache_index(size_t charge)
{
    unsigned index=0;
    while (charge>16) { charge/=2;index++; }
    return index<JBD_ALLOCATION_CACHE_BUCKETS?(int)index:-1;
}
static size_t cache_limit(const struct jbd_memory *memory)
{ size_t limit=memory->limit/4;return limit<256*1024?limit:256*1024; }
static void reference_locked(struct jbd_memory *memory)
{
    if (!memory->references || memory->references==UINT32_MAX) __builtin_trap();
    memory->references++;
}
static bool dereference_many_locked(struct jbd_memory *memory,unsigned count)
{
    if (memory->references < count) __builtin_trap();
    memory->references -= count;
    if (memory->references) return false;
    if (memory->used || memory->reserved || memory->cached || memory->borrowed ||
        memory->image_cache || !RB_EMPTY(&memory->sources)) __builtin_trap();
    for (unsigned i=0;i<JBD_ALLOCATION_CACHE_BUCKETS;i++) if (memory->allocation_cache[i]) __builtin_trap();
    return true;
}
static bool dereference_locked(struct jbd_memory *memory)
{ return dereference_many_locked(memory,1); }
static void account_change(struct jbd_memory *memory,size_t bytes,bool acquiring)
{
    if (bytes && memory->account.context)
        memory->account.change(memory->account.context,bytes,acquiring);
}
static void destroy_memory(struct jbd_memory *memory)
{
    if (memory->account.context) memory->account.release(memory->account.context);
    ext4_free(memory);
}
void jbd_memory_set_account(struct jbd_memory *memory,const struct jbd_memory_account *account)
{
    if (!account || !account->context || !account->retain || !account->release || !account->change) __builtin_trap();
    account->retain(account->context);
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    if (memory->account.context || memory->closing || memory->used<memory->cached ||
        memory->used-memory->cached<memory->borrowed) __builtin_trap();
    memory->account=*account;
    account_change(memory,memory->used-memory->cached-memory->borrowed,true);
}
void jbd_memory_get(struct jbd_memory *memory)
{ KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);reference_locked(memory); }
void jbd_memory_put(struct jbd_memory *memory)
{
    bool destroy;
    { KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);destroy=dereference_locked(memory); }
    if (destroy) destroy_memory(memory);
}
int jbd_memory_start(struct jbd_journal *journal,uint32_t block_size)
{
    if (!journal || journal->memory || !block_size) __builtin_trap();
    struct jbd_memory *memory=ext4_calloc(1,sizeof(*memory));
    if (!memory) return ENOMEM;
    kernel_raw_lock_init(&memory->metadata,KERNEL_RAW_RANK_OBJECT+1);
    memory->references=1;memory->block_size=block_size;journal->memory=memory;
    return EOK;
}
void jbd_memory_snapshot(struct jbd_memory *memory,struct jbd_memory_stats *stats)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    *stats=(struct jbd_memory_stats){.used=memory->used,.peak=memory->peak,.limit=memory->limit,
        .cached=memory->cached,.reserved=memory->reserved,.borrowed=memory->borrowed,.budget_failures=memory->budget_failures};
}
static struct jbd_memory_stats journal_stats(const struct jbd_journal *journal)
{
    struct jbd_memory_stats stats={0};
    if (journal && journal->memory) jbd_memory_snapshot(journal->memory,&stats);
    return stats;
}
size_t jbd_memory_used(const struct jbd_journal *journal) { return journal_stats(journal).used; }
size_t jbd_memory_peak(const struct jbd_journal *journal) { return journal_stats(journal).peak; }
size_t jbd_memory_limit(const struct jbd_journal *journal) { return journal_stats(journal).limit; }
size_t jbd_memory_cached(const struct jbd_journal *journal) { return journal_stats(journal).cached; }
uint64_t jbd_memory_budget_failures(const struct jbd_journal *journal) { return journal_stats(journal).budget_failures; }
void jbd_memory_set_limit(struct jbd_journal *journal,size_t limit)
{ KERNEL_TASK_LOCK_SCOPE(guard,&journal->memory->metadata);journal->memory->limit=limit; }
void jbd_memory_set_grouped(struct jbd_journal *journal,bool grouped)
{ KERNEL_TASK_LOCK_SCOPE(guard,&journal->memory->metadata);journal->memory->grouped=grouped; }
void jbd_memory_set_cache_disabled(struct jbd_journal *journal,bool disabled)
{ KERNEL_TASK_LOCK_SCOPE(guard,&journal->memory->metadata);journal->memory->cache_disabled=disabled; }
unsigned jbd_memory_cached_images(const struct jbd_journal *journal)
{
    unsigned count=0;struct jbd_memory *memory=journal->memory;
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    for (struct jbd_image *image=memory->image_cache;image;image=image->next) count++;
    return count;
}
static bool room_locked(struct jbd_memory *memory,size_t bytes)
{
    if (!bytes) return true;
    if (memory->used>SIZE_MAX-memory->reserved) __builtin_trap();
    size_t total=memory->used+memory->reserved;
    return bytes<=SIZE_MAX-total &&
        (!memory->limit || (bytes<=memory->limit && total<=memory->limit-bytes));
}
static void charge_locked(struct jbd_memory *memory,size_t bytes)
{
    if (!room_locked(memory,bytes)) __builtin_trap();
    memory->used+=bytes;if (memory->peak<memory->used) memory->peak=memory->used;
    account_change(memory,bytes,true);
}
static void reserve_locked(struct jbd_memory *memory,size_t bytes)
{
    if (!room_locked(memory,bytes)) __builtin_trap();
    memory->reserved+=bytes;
}
static void finish_reservation(struct jbd_memory *memory,size_t bytes,bool committed)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    if (memory->reserved<bytes) __builtin_trap();
    memory->reserved-=bytes;
    if (committed) {
        if (memory->used>SIZE_MAX-bytes) __builtin_trap();
        memory->used+=bytes;
        account_change(memory,bytes,true);
        if (memory->peak<memory->used) memory->peak=memory->used;
    }
}
static void uncharge(struct jbd_memory *memory,size_t bytes,bool idle)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    if (memory->used<bytes) __builtin_trap();
    memory->used-=bytes;
    if (idle) {if (memory->cached<bytes) __builtin_trap();memory->cached-=bytes;}
    else account_change(memory,bytes,false);
}
void jbd_memory_owner_uncharge(struct jbd_memory *memory,size_t bytes)
{ uncharge(memory,bytes,false); }
static void release_borrow(struct jbd_memory *memory,size_t bytes)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    if (memory->used<bytes || memory->borrowed<bytes) __builtin_trap();
    memory->used-=bytes;memory->borrowed-=bytes;
}
static void budget_failure(struct jbd_journal *journal)
{
    struct jbd_memory *memory=journal->memory;
    { KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);memory->budget_failures++; }
    if (journal->jbd_fs) ext4_operation_memory_denied(journal->jbd_fs->inode_ref.fs);
}
static void free_allocation(union jbd_allocation *allocation,bool idle)
{
    struct jbd_memory *memory=allocation->owner.memory;size_t charge=allocation->owner.bytes;
    /* The allocation reference keeps the owner valid across the actual free.
     * Quota is reusable only after these bytes have reached the allocator. */
    ext4_free(allocation);
    bool destroy;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (memory->used<charge) __builtin_trap();
        memory->used-=charge;
        if (idle) {if (memory->cached<charge) __builtin_trap();memory->cached-=charge;}
        else account_change(memory,charge,false);
        destroy=dereference_locked(memory);
    }
    if (destroy) destroy_memory(memory);
}
static void trim_owner(struct jbd_memory *memory,size_t target)
{
    struct jbd_image *images;void *allocations[JBD_ALLOCATION_CACHE_BUCKETS];
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (memory->cached<=target) return;
        images=memory->image_cache;memory->image_cache=NULL;
        memcpy(allocations,memory->allocation_cache,sizeof(allocations));
        memset(memory->allocation_cache,0,sizeof(memory->allocation_cache));
        /* Detached idle objects stay classified as idle until actual free. */
    }
    /* Detach one bounded cache snapshot. Concurrent returns can populate the
     * new cache without making this reclaim loop chase fresh producers. */
    while (images) {
        struct jbd_image *next=images->next;
        if (images->active) __builtin_trap();
        ext4_free(images->data);uncharge(memory,memory->block_size,true);
        free_allocation((union jbd_allocation *)images-1,true);images=next;
    }
    for (unsigned i=0;i<JBD_ALLOCATION_CACHE_BUCKETS;i++) while (allocations[i]) {
        void *pointer=allocations[i];allocations[i]=*(void **)pointer;
        free_allocation((union jbd_allocation *)pointer-1,true);
    }
}
void jbd_trim_cache(struct jbd_journal *journal,size_t target)
{ trim_owner(journal->memory,target); }
void jbd_memory_stop(struct jbd_journal *journal)
{
    struct jbd_memory *memory=journal->memory;
    if (!memory) return;
    { KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);memory->closing=true;memory->grouped=false; }
    trim_owner(memory,0);journal->memory=NULL;jbd_memory_put(memory);
}
bool jbd_budget_room(struct jbd_journal *journal,size_t bytes)
{
    struct jbd_memory *memory=journal->memory;
    for (unsigned attempt=0;attempt<2;attempt++) {
        { KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);if (!memory->closing && room_locked(memory,bytes)) return true; }
        if (!attempt) trim_owner(memory,0);
    }
    budget_failure(journal);return false;
}
void jbd_source_get(struct jbd_source *source)
{
    uint32_t references=__atomic_fetch_add(&source->references,1,__ATOMIC_RELAXED);
    if (!references || references==UINT32_MAX) __builtin_trap();
}

static bool source_unlink_last_locked(struct jbd_memory *memory,struct jbd_source *source)
{
    if (source->memory != memory) __builtin_trap();
    uint32_t references = __atomic_fetch_sub(&source->references,1,__ATOMIC_ACQ_REL);
    if (!references) __builtin_trap();
    if (references > 1) return false;
    /* Lookup and final retirement share this lock. Readers can still find
     * live sources, and a zero reference count cannot be resurrected. */
    RB_REMOVE(jbd_source_tree,&memory->sources,source);
    return true;
}

static bool source_drop(struct jbd_source *source)
{
    uint32_t references=__atomic_load_n(&source->references,__ATOMIC_RELAXED);
    while (references>1) {
        if (__atomic_compare_exchange_n(&source->references,&references,references-1,
            true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) return false;
    }
    struct jbd_memory *memory=source->memory;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (!source_unlink_last_locked(memory,source)) return false;
    }
    source->owner.release(source->owner.context);
    release_borrow(memory,source->owner.bytes);
    return true;
}

void jbd_source_put(struct jbd_source *source)
{ if (source_drop(source)) jbd_free(source); }

static int source_get_existing(struct jbd_source *source,const struct file_data_source *owner,
    struct jbd_source **out)
{
    if (source->owner.retain!=owner->retain || source->owner.release!=owner->release ||
        source->owner.bytes!=owner->bytes) return EINVAL;
    jbd_source_get(source);
    *out=source;
    return EOK;
}

static __attribute__((noinline)) void refill_source_controls(struct jbd_journal *journal,
    struct jbd_source_controls *controls, size_t source_bytes)
{
    int index;
    size_t charge = allocation_class(sizeof(struct jbd_source), &index);
    if (!charge || index < 0) return;
    unsigned limit = controls->remaining;
    if (limit > JBD_SOURCE_CONTROL_BATCH) limit = JBD_SOURCE_CONTROL_BATCH;
    struct jbd_memory *memory = journal->memory;
    unsigned fresh;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &memory->metadata);
        if (memory->closing || !room_locked(memory, source_bytes)) return;
        while (controls->count < limit && memory->allocation_cache[index]) {
            void *entry = memory->allocation_cache[index];
            memory->allocation_cache[index] = *(void **)entry;
            controls->entries[controls->count++] = entry;
        }
        size_t bytes = controls->count * charge;
        if (memory->cached < bytes) __builtin_trap();
        memory->cached -= bytes;
        account_change(memory, bytes, true);

        fresh = limit - controls->count;
        /* The current payload has priority over speculative controls. */
        while (fresh && (fresh * charge > SIZE_MAX - source_bytes ||
            !room_locked(memory, fresh * charge + source_bytes))) fresh--;
        if (fresh) {
            reserve_locked(memory, fresh * charge);
            if (!memory->references || memory->references > UINT32_MAX - fresh) __builtin_trap();
            memory->references += fresh;
        }
    }
    if (!fresh) return;

    void *new_entries[JBD_SOURCE_CONTROL_BATCH];
    unsigned allocated = 0;
#if CONFIG_USE_USER_BATCH_CALLOC
    allocated = ext4_user_calloc_batch_nosleep(fresh, charge, new_entries);
#else
    while (allocated < fresh) {
        void *entry = ext4_calloc(1, charge);
        if (!entry) break;
        new_entries[allocated++] = entry;
    }
#endif
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &memory->metadata);
        size_t reserved = fresh * charge, used = allocated * charge;
        unsigned unused = fresh - allocated;
        if (memory->reserved < reserved || memory->used > SIZE_MAX - used ||
            memory->references <= unused) __builtin_trap();
        memory->reserved -= reserved;
        memory->references -= unused;
        memory->used += used;
        if (memory->peak < memory->used) memory->peak = memory->used;
        account_change(memory, used, true);
    }
    for (unsigned i = 0; i < allocated; i++) {
        union jbd_allocation *entry = new_entries[i];
        entry->owner.memory = memory;
        entry->owner.bytes = charge;
        controls->entries[controls->count++] = entry + 1;
    }
}

int jbd_source_borrow_control(struct jbd_journal *journal, const struct file_data_source *owner,
    struct jbd_source **out, bool estimated_absent, struct jbd_source_controls *controls)
{
    struct jbd_memory *memory=journal->memory;
    struct jbd_source key={.owner.context=owner->context};
    if (!estimated_absent) {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        struct jbd_source *source=RB_FIND(jbd_source_tree,&memory->sources,&key);
        if (source) return source_get_existing(source,owner,out);
    }
    struct jbd_source *candidate = NULL;
    if (estimated_absent && controls && controls->remaining) {
        if (!controls->count) refill_source_controls(journal, controls, owner->bytes);
        if (controls->count) {
            controls->remaining--;
            candidate = controls->entries[--controls->count];
            memset(candidate, 0, sizeof(*candidate));
        } else {
            /* The ordinary allocator can refill a cold cache later. */
            controls->remaining = 0;
        }
    }
    if (!candidate) candidate = jbd_alloc(journal, sizeof(*candidate));
    if (candidate) {
        candidate->owner=*owner;
        candidate->memory=memory;
        candidate->references=1;
    }
    int result=ENOMEM;
    bool published=false;
    for (unsigned attempt=0;;attempt++) {
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
            struct jbd_source *source;
            if (candidate && !memory->closing && room_locked(memory,owner->bytes)) {
                /* The insertion detects a concurrently published owner and
                 * finds the insertion point in the same tree traversal. */
                source=RB_INSERT(jbd_source_tree,&memory->sources,candidate);
                if (!source) {
                    memory->used+=owner->bytes;memory->borrowed+=owner->bytes;
                    if (memory->peak<memory->used) memory->peak=memory->used;
                    *out=candidate;
                    published=true;
                    break;
                }
            } else {
                source=RB_FIND(jbd_source_tree,&memory->sources,&key);
            }
            if (source) {result=source_get_existing(source,owner,out);break;}
            if (!candidate) return ENOMEM;
        }
        if (attempt) {budget_failure(journal);break;}
        /* Let ordinary reclaim consume the staged slack before retrying. */
        if (controls) jbd_source_return_controls(controls);
        trim_owner(memory,0);
    }
    if (published) {
        /* The creating call still holds the input payload and owns the
         * first reference. No borrower can retire it before this retain. */
        owner->retain(owner->context);
        return EOK;
    }
    jbd_free(candidate);
    return result;
}

bool jbd_source_estimate(struct jbd_journal *journal,const struct file_data_source *const *sources,
    unsigned count,size_t *minimum,uint64_t *absent)
{
    if (!count) return true;
    if (absent) memset(absent,0,((count+63U)/64U)*sizeof(*absent));
    struct jbd_memory *memory=journal->memory;
    size_t control=jbd_allocation_charge(sizeof(struct jbd_source));
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    for (unsigned i=0;i<count;i++) {
        struct jbd_source key={.owner.context=sources[i]->context};
        if (RB_FIND(jbd_source_tree,&memory->sources,&key)) continue;
        unsigned previous=0;
        while (previous<i && sources[previous]->context!=sources[i]->context) previous++;
        if (previous!=i) continue;
        if (absent) absent[i/64U]|=UINT64_C(1)<<(i%64U);
        if (sources[i]->bytes>SIZE_MAX-control || sources[i]->bytes+control>SIZE_MAX-*minimum)
            return false;
        *minimum+=sources[i]->bytes+control;
    }
    return true;
}

static struct jbd_image *take_image_locked(struct jbd_memory *memory, size_t *taken)
{
    struct jbd_image *image = memory->image_cache;
    if (!image) return NULL;
    memory->image_cache = image->next;
    size_t charge = memory->block_size + ((union jbd_allocation *)image - 1)->owner.bytes;
    if (image->active || memory->cached < charge) __builtin_trap();
    memory->cached -= charge;
    *taken += charge;
    return image;
}

static void *allocate_extra(struct jbd_journal *journal,size_t bytes,size_t extra,
    struct jbd_image **image)
{
    /* Rounding already identifies the control pool's class. Keep both results
     * from that pass instead of counting the same powers of two again. */
    int index;
    size_t charge=allocation_class(bytes,&index);if (!charge || extra>SIZE_MAX-charge) return NULL;
    struct jbd_memory *memory=journal->memory;
    for (unsigned attempt=0;attempt<2;attempt++) {
        void *cached=NULL;bool fresh=false;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
            if (!memory->closing) {
                size_t taken=0;
                if (index>=0 && memory->allocation_cache[index] && room_locked(memory,extra)) {
                    cached=memory->allocation_cache[index];memory->allocation_cache[index]=*(void **)cached;
                    if (memory->cached<charge) __builtin_trap();
                    memory->cached-=charge;taken=charge;
                    reserve_locked(memory,extra);
                } else if (room_locked(memory,charge+extra)) {
                    reserve_locked(memory,charge+extra);reference_locked(memory);fresh=true;
                }
                if (image && (cached || fresh)) *image=take_image_locked(memory,&taken);
                account_change(memory,taken,true);
            }
        }
        if (cached) { memset(cached,0,bytes);return cached; }
        if (fresh) {
            union jbd_allocation *allocation=ext4_calloc(1,charge);
            if (!allocation) {finish_reservation(memory,charge+extra,false);jbd_memory_put(memory);return NULL;}
            finish_reservation(memory,charge,true);
            allocation->owner.memory=memory;allocation->owner.bytes=charge;return allocation+1;
        }
        if (!attempt) trim_owner(memory,0);
    }
    budget_failure(journal);return NULL;
}
void *jbd_alloc(struct jbd_journal *journal,size_t bytes) { return allocate_extra(journal,bytes,0,NULL); }
static inline __attribute__((always_inline)) bool cache_control_locked(struct jbd_memory *memory,void *pointer,size_t charge)
{
    int index=cache_index(charge);size_t limit=cache_limit(memory);
    if (memory->closing || !memory->grouped || memory->cache_disabled || index<0 ||
        charge>limit || memory->cached>limit-charge) return false;
    *(void **)pointer=memory->allocation_cache[index];memory->allocation_cache[index]=pointer;
    memory->cached+=charge;
    return true;
}
void jbd_free(void *pointer)
{
    if (!pointer) return;
    union jbd_allocation *allocation=(union jbd_allocation *)pointer-1;
    struct jbd_memory *memory=allocation->owner.memory;size_t charge=allocation->owner.bytes;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (cache_control_locked(memory,pointer,charge)) {
            account_change(memory,charge,false);return;
        }
    }
    free_allocation(allocation,false);
}

/* These controls no longer own a payload borrow. Their allocation
 * references keep the owner alive through the actual free;
 * publish reclaimed quota only after the allocator has consumed the batch. */
static void free_controls(struct jbd_memory *memory,void **objects,unsigned count,size_t borrowed)
{
    size_t cached=0,released=0;
    unsigned retired_count=0;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (memory->used < borrowed || memory->borrowed < borrowed) __builtin_trap();
        memory->used -= borrowed;
        memory->borrowed -= borrowed;
        for (unsigned i=0;i<count;i++) {
            void *pointer=objects[i];
            union jbd_allocation *allocation=(union jbd_allocation *)pointer-1;
            if (allocation->owner.memory!=memory) __builtin_trap();
            size_t charge=allocation->owner.bytes;
            if (cache_control_locked(memory,pointer,charge)) cached+=charge;
            else {
                objects[retired_count++]=allocation;
                released+=charge;
            }
        }
        account_change(memory,cached,false);
    }
    if (!retired_count) return;
#if CONFIG_USE_USER_BATCH_FREE
    ext4_user_free_small_batch(objects,retired_count);
#else
    for (unsigned i=0;i<retired_count;i++) ext4_free(objects[i]);
#endif
    bool destroy=false;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        if (memory->used<released) __builtin_trap();
        memory->used-=released;account_change(memory,released,false);
        destroy=dereference_many_locked(memory,retired_count);
    }
    if (destroy) destroy_memory(memory);
}
void jbd_source_return_controls(struct jbd_source_controls *controls)
{
    if (!controls->count) return;
    struct jbd_memory *memory =
        ((union jbd_allocation *)controls->entries[0] - 1)->owner.memory;
    free_controls(memory, controls->entries, controls->count, 0);
    controls->count = 0;
}

void jbd_data_put(struct jbd_data *data)
{
    unsigned old=__atomic_fetch_sub(&data->references,1,__ATOMIC_ACQ_REL);
    if (!old) __builtin_trap();
    if (old!=1) return;
    if (data->source) jbd_source_put(data->source);
    jbd_image_free(data->image);
    jbd_free(data);
}

void jbd_data_free_list(struct jbd_data *data,unsigned count)
{
    while (data) {
        void *controls[32];unsigned n=0;
        bool has_source=false;
        for (unsigned i=0;data && i<16;i++) {
            struct jbd_data *next=TAILQ_NEXT(data,node);
            if (!count--) __builtin_trap();
            unsigned old=__atomic_fetch_sub(&data->references,1,__ATOMIC_ACQ_REL);
            if (!old) __builtin_trap();
            if (old!=1) {data=next;continue;}
            jbd_image_free(data->image);
            has_source |= data->source != NULL;
            controls[n++]=data;data=next;
        }
        if (!n) continue;
        struct jbd_memory *memory=((union jbd_allocation *)controls[0]-1)->owner.memory;
        size_t borrowed=0;
        if (has_source) {
            unsigned records=n;
            {
                KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
                for (unsigned i=0;i<records;i++) {
                    struct jbd_source *source=((struct jbd_data *)controls[i])->source;
                    if (source && source_unlink_last_locked(memory,source)) controls[n++]=source;
                }
            }
            /* These callbacks may release page-cache versions and notify
             * writers. Return the combined journal charge after they finish. */
            for (unsigned i=records;i<n;i++) {
                struct jbd_source *source=controls[i];
                source->owner.release(source->owner.context);
                borrowed+=source->owner.bytes;
            }
        }
        free_controls(memory,controls,n,borrowed);
    }
    if (count) __builtin_trap();
}

void *jbd_journal_alloc(struct jbd_journal *journal,size_t bytes) { return jbd_alloc(journal,bytes); }
void jbd_journal_free(void *pointer) { jbd_free(pointer); }
size_t jbd_image_charge(const struct jbd_journal *journal)
{ return journal->block_size+jbd_allocation_charge(sizeof(struct jbd_image)); }
static inline bool cache_image_locked(struct jbd_memory *memory, struct jbd_image *image,
    size_t *cached)
{
    size_t limit = cache_limit(memory);
    size_t charge = memory->block_size + ((union jbd_allocation *)image - 1)->owner.bytes;
    if (!image->active) __builtin_trap();
    image->active = false;
    if (memory->closing || !memory->grouped || memory->cache_disabled ||
        charge > limit || memory->cached > limit - charge) return false;
    image->next = memory->image_cache;
    memory->image_cache = image;
    memory->cached += charge;
    *cached += charge;
    return true;
}

static void free_image_storage(struct jbd_image *image)
{
    struct jbd_memory *memory = image->memory;
    ext4_free(image->data);
    jbd_memory_owner_uncharge(memory, memory->block_size);
    jbd_free(image);
}

static void payload_release(struct ext4_block_payload *payload)
{
    struct jbd_image *image = (void *)((uint8_t *)payload - offsetof(struct jbd_image,payload));
    struct jbd_memory *memory = image->memory;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        size_t cached = 0;
        if (cache_image_locked(memory, image, &cached)) {
            account_change(memory, cached, false);
            return;
        }
    }
    free_image_storage(image);
}

static void return_detached(struct jbd_buf *const *records, unsigned count,
                            void *const *controls, unsigned control_count)
{
    if (!count && !control_count) return;
    if (count > JBD_BUFFER_RETURN_BATCH || control_count > JBD_BUFFER_RETURN_BATCH) __builtin_trap();
    void *first = count ? records[0] : controls[0];
    struct jbd_memory *memory = ((union jbd_allocation *)first - 1)->owner.memory;
    for (unsigned i = 0; i < count; i++) {
        struct jbd_image *image = records[i]->after;
        if (!ext4_block_payload_drop(&image->payload)) records[i]->after = NULL;
    }

    struct jbd_image *retired = NULL;
    unsigned uncached = 0;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        size_t cached = 0;
        for (unsigned i = 0; i < count; i++) {
            struct jbd_buf *record = records[i];
            union jbd_allocation *allocation = (union jbd_allocation *)record - 1;
            struct jbd_image *image = record->after;
            if (allocation->owner.memory != memory) __builtin_trap();
            if (image && !cache_image_locked(memory, image, &cached)) {
                image->next = retired;
                retired = image;
            }
            size_t charge = allocation->owner.bytes;
            if (cache_control_locked(memory, record, charge)) cached += charge;
            else uncached |= 1U << i;
        }
        for (unsigned i = 0; i < control_count; i++) {
            union jbd_allocation *allocation = (union jbd_allocation *)controls[i] - 1;
            size_t charge = allocation->owner.bytes;
            if (allocation->owner.memory != memory) __builtin_trap();
            if (cache_control_locked(memory, controls[i], charge)) cached += charge;
            else uncached |= 1U << (count+i);
        }
        account_change(memory, cached, false);
    }
    while (retired) {
        struct jbd_image *image = retired;
        retired = image->next;
        free_image_storage(image);
    }
    for (unsigned i = 0; i < count; i++)
        if (uncached & (1U << i))
            free_allocation((union jbd_allocation *)records[i] - 1, false);
    for (unsigned i = 0; i < control_count; i++)
        if (uncached & (1U << (count+i)))
            free_allocation((union jbd_allocation *)controls[i] - 1, false);
}

void jbd_return_merged_buffers(struct jbd_buf *const *records, unsigned count)
{ return_detached(records, count, NULL, 0); }

void jbd_return_retired(struct jbd_retired *batch)
{
    return_detached(batch->buffers, batch->buffer_count, batch->controls, batch->control_count);
    while (batch->extra) {
        unsigned n=0;
        do {
            struct jbd_buf *jb=batch->extra;
            batch->extra=TAILQ_NEXT(jb,buf_node);
            batch->buffers[n++]=jb;
        } while (batch->extra && n<JBD_BUFFER_RETURN_BATCH);
        jbd_return_merged_buffers(batch->buffers,n);
    }
}
static void start_image(struct jbd_image *image)
{
    ext4_block_payload_init(&image->payload, image->data, payload_release);
    image->active = true;
    image->next = NULL;
}

void jbd_take_create_buffers(struct jbd_trans *trans, struct jbd_create_buffers *batch, unsigned limit)
{
    struct jbd_journal *journal = trans->journal;
    struct jbd_memory *memory = journal->memory;
    batch->count = 0;
    if (trans->create_buffers) __builtin_trap();
    /* Each cached pair retains its own memory reference and byte charge.
     * A miss never reserves quota for an edit that might not be needed. */
    const size_t bytes = jbd_private_record_size(journal);
    int index;
    size_t charge = allocation_class(bytes, &index);
    if (!charge || index < 0) return;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &memory->metadata);
        if (memory->closing || memory->cache_disabled) return;
        size_t taken = 0;
        if (limit > sizeof(batch->records)/sizeof(batch->records[0])) __builtin_trap();
        while (batch->count < limit &&
               memory->image_cache && memory->allocation_cache[index]) {
            void *control = memory->allocation_cache[index];
            memory->allocation_cache[index] = *(void **)control;
            memory->cached -= charge;
            taken += charge;
            struct jbd_buf *record = control;
            record->after = take_image_locked(memory, &taken);
            batch->records[batch->count++] = record;
        }
        account_change(memory, taken, true);
    }
    for (unsigned i=0; i<batch->count; i++) {
        struct jbd_buf *record = batch->records[i];
        struct jbd_image *image = record->after;
        memset(record, 0, bytes);
        start_image(image);
        record->after = image;
    }
    if (batch->count) trans->create_buffers = batch;
}

struct jbd_image *jbd_image_alloc(struct jbd_journal *journal)
{
    struct jbd_memory *memory=journal->memory;
    struct jbd_image *image;
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
        size_t taken = 0;
        image = take_image_locked(memory, &taken);
        account_change(memory, taken, true);
    }
    if (!image) {
        image=allocate_extra(journal,sizeof(*image),memory->block_size,NULL);if (!image) return NULL;
        image->data=ext4_malloc(memory->block_size);
        if (!image->data) {finish_reservation(memory,memory->block_size,false);jbd_free(image);return NULL;}
        finish_reservation(memory,memory->block_size,true);
        image->memory=memory;
    }
    start_image(image);
    return image;
}

/* Preparing a private block always needs both objects. Move any cached
 * storage to active accounting together, then allocate misses outside the lock. */
struct jbd_image *jbd_image_alloc_control(struct jbd_journal *journal, size_t bytes, void **out)
{
    struct jbd_image *image = NULL;
    void *control = allocate_extra(journal, bytes, 0, &image);
    if (image) start_image(image);
    if (!control) { jbd_image_free(image); return NULL; }
    if (!image) image = jbd_image_alloc(journal);
    if (!image) { jbd_free(control); return NULL; }
    *out = control;
    return image;
}
void jbd_image_free(struct jbd_image *image)
{ if (image) {if (!image->active) __builtin_trap();ext4_block_payload_put(&image->payload);} }
static size_t home_charge(struct jbd_memory *memory)
{
    size_t header=16;while (header<sizeof(struct ext4_buf)) header*=2;
    return memory->block_size+header;
}
static bool charge_home_locked(struct jbd_memory *memory)
{
    KERNEL_TASK_LOCK_SCOPE(guard,&memory->metadata);
    size_t charge=home_charge(memory);
    if (memory->closing || !room_locked(memory,charge)) return false;
    charge_locked(memory,charge);
    return true;
}

static inline __attribute__((always_inline)) bool
try_pin_home_locked(struct jbd_memory *memory,struct ext4_buf *buf)
{
    if (buf->journal_pending==UINT32_MAX) __builtin_trap();
    if (!buf->journal_pending && !charge_home_locked(memory)) return false;
    buf->journal_pending++;
    return true;
}

bool jbd_memory_pin_home(struct jbd_journal *journal,struct ext4_buf *buf)
{
    struct jbd_memory *memory=journal->memory;
    for (unsigned attempt=0;attempt<2;attempt++) {
        {
            KERNEL_TASK_LOCK_SCOPE(cache_guard,&buf->bc->metadata);
            if (try_pin_home_locked(memory,buf)) return true;
        }
        if (!attempt) trim_owner(memory,0);
    }
    budget_failure(journal);return false;
}

bool jbd_memory_bind_private(struct jbd_journal *journal, struct ext4_block *client,
    struct ext4_block *accepted, struct ext4_block_payload *private_payload)
{
    struct ext4_buf *buf=client->buf;
    struct jbd_memory *memory=journal->memory;
    ext4_block_payload_write(private_payload);
    for (unsigned attempt=0;attempt<2;attempt++) {
        struct ext4_block_payload *old=NULL;
        bool bound;
        {
            KERNEL_TASK_LOCK_SCOPE(cache_guard,&buf->bc->metadata);
            bound=!journal->grouped || try_pin_home_locked(memory,buf);
            if (bound) old=ext4_bcache_bind_private_locked(client,accepted,private_payload);
        }
        if (bound) {
            if (old) ext4_block_payload_put(old);
            return true;
        }
        if (!attempt) trim_owner(memory,0);
    }
    budget_failure(journal);
    return false;
}
void jbd_memory_unpin_home(struct jbd_journal *journal,struct ext4_buf *buf)
{
    KERNEL_TASK_LOCK_SCOPE(cache_guard,&buf->bc->metadata);
    if (!buf->journal_pending) __builtin_trap();
    if (!--buf->journal_pending) jbd_memory_owner_uncharge(journal->memory,home_charge(journal->memory));
}
