/* Included by mm.c: a swapped leaf is owned by the address space's operation
 * writer. The registry protects device publication and slot lifetime only.
 * No block operation, allocation or TLB shootdown holds the registry lock. */
#define SWAP_BATCH KERNEL_SWAP_BATCH
#define SWAP_CACHE_ENTRIES 64U
struct swap_cached_page {
    struct swap_slot *slot;
    struct swap_cached_page *next,**prev;
    uint64_t physical;
};
struct swap_slot {
    struct swap_area *dev;
    /* The embedded slot owns the disk bytes and the single swap charge.
     * Extra private PTEs have independent lifetime and name this slot. */
    struct swap_slot *base,*aliases;
    struct kernel_memory_object *object;
    struct kernel_mm_record *owner;
    struct kernel_cgroup *charge;
    uint64_t address,record_page;
    struct swap_slot *next,**previous,*hash_next,**hash_previous;
};
/* Only nonempty 64-page clusters participate in the free list. */
struct swap_cluster {
    uint64_t available;
    struct swap_cluster *next;
    unsigned faults;
};
struct swap_area {
    struct kernel_block_device *device;
    struct kernel_heap *heap;
    struct kernel_vfs_file file;
    uint64_t *offsets;
    struct swap_slot *slots;
    struct swap_cached_page cache[SWAP_CACHE_ENTRIES];
    struct swap_cluster *clusters,*free;
    uint32_t capacity,used,preparing,bad,type;
    int priority,draining;
    char name[256];
};
static struct swap_slot *swap_index[1024];
static struct swap_area *areas[KERNEL_SWAP_AREAS];
static struct swap_area *preferred;
/* The cache owns a physical reference until the reverse index is removed,
 * so a recycled frame can never find a previous occupant's swap slot. */
static struct swap_cached_page *swap_frames[128];
static uint64_t swap_cache_bytes;
uint64_t kernel_swap_cached_bytes(void)
{ return __atomic_load_n(&swap_cache_bytes,__ATOMIC_RELAXED); }

static struct swap_slot *backing_slot(struct swap_slot *s)
{ return s->base?s->base:s; }
static struct kernel_raw_lock swap_guard={
    .rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED
};

unsigned kernel_swap_enabled;

static unsigned swap_hash(struct kernel_mm_record *r,uint64_t address)
{
    return ((address>>BOAROS_PAGE_SHIFT) ^ r->futex_id) & 1023U;
}

static struct swap_slot *swap_find(struct kernel_mm_record *r,uint64_t address)
{
    if(!r->swapped)return NULL;
    address &= ~(uint64_t)BOAROS_PAGE_MASK;
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    for(struct swap_slot *s=swap_index[swap_hash(r,address)];s;s=s->hash_next)
        if(s->owner==r && s->address==address)return s;
    return NULL;
}

static uint64_t swap_pagemap(struct kernel_mm_record *r,uint64_t address,int reveal)
{
    struct swap_slot *s=swap_find(r,address);
    if(!s && r->vmas) {
        struct kernel_vma v;
        if(kernel_vma_set_lookup(r->vmas,address,&v) ||
           (v.kind!=KERNEL_VMA_KIND_ANON_SHARED && v.kind!=KERNEL_VMA_KIND_SYSV_SHM))return 0;
        uint64_t index=(v.backing_offset+address-v.start)>>BOAROS_PAGE_SHIFT;
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        for(s=swap_index[index%1024];s;s=s->hash_next)
            if(s->object==v.backing && s->address==index)
                return (UINT64_C(1)<<62) | (reveal?(((uint64_t)(s-s->dev->slots)<<5)|s->dev->type):0);
        return 0;
    }
    if(!s)return 0;
    s=backing_slot(s);
    return (UINT64_C(1)<<62) | (reveal?(((uint64_t)(s-s->dev->slots)<<5)|s->dev->type):0);
}

static void choose_area(void)
{
    unsigned active=0;
    preferred=NULL;
    for(unsigned i=0;i<KERNEL_SWAP_AREAS;i++) {
        struct swap_area *d=areas[i];
        if(!d || d->draining)continue;
        active=1;
        if(d->free && (!preferred || d->priority>preferred->priority))preferred=d;
    }
    __atomic_store_n(&kernel_swap_enabled,active,__ATOMIC_RELEASE);
}

static void return_slot(struct swap_slot *s)
{
    struct swap_area *d=s->dev;
    uint32_t index=s-d->slots;
    struct swap_cluster *c=&d->clusters[index/64];
    if(!c->available) {c->next=d->free;d->free=c;}
    c->available|=UINT64_C(1)<<(index%64);
    s->owner=NULL;s->object=NULL;s->aliases=NULL;s->charge=NULL;
    if(!d->draining && (!preferred || d->priority>preferred->priority))preferred=d;
}

static unsigned take_slots(unsigned count,struct swap_slot **first)
{
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    struct swap_area *d=preferred;
    if(!d)return 0;
    struct swap_cluster *c=d->free;
    c->faults=0;
    unsigned bit=kernel_first_set_u64(c->available);
    uint32_t index=(c-d->clusters)*64+bit;
    unsigned n=0;
    do {
        c->available&=~(UINT64_C(1)<<(bit+n));
        d->slots[index+n].dev=d;
        n++;
    } while(n<count && bit+n<64 && (c->available&(UINT64_C(1)<<(bit+n))));
    *first=&d->slots[index];
    d->preparing+=n;
    if(!c->available) {
        d->free=c->next;
        if(!d->free)choose_area();
    }
    return n;
}

static uint64_t disk_offset(struct swap_slot *s)
{
    s=backing_slot(s);
    uint64_t page=s-s->dev->slots;
    return s->dev->offsets?s->dev->offsets[page]:page<<BOAROS_PAGE_SHIFT;
}

/* Cache references are detached under the registry lock. Page allocator
 * calls always run after unlock, including eviction by a hash collision. */
static struct swap_cached_page *cache_entry(struct swap_slot *slot)
{
    struct swap_area *d=slot->dev;
    return &d->cache[(slot-d->slots)%SWAP_CACHE_ENTRIES];
}

int kernel_swap_resident(struct swap_slot *s)
{
    struct swap_slot *base=backing_slot(s);
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    return cache_entry(base)->slot==base;
}

static uint64_t cache_detach_locked(struct swap_slot *slot)
{
    struct swap_cached_page *c=cache_entry(slot);
    if(c->slot!=slot)return KERNEL_MM_NO_PAGE;
    *c->prev=c->next;
    if(c->next)c->next->prev=c->prev;
    c->slot=NULL;
    __atomic_fetch_sub(&swap_cache_bytes,BOAROS_PAGE_SIZE,__ATOMIC_RELAXED);
    return c->physical;
}

static void cache_retain(struct swap_slot *slot,uint64_t physical)
{
    struct physical_page_allocator *a=slot->dev->heap->page_allocator;
    if(physical_page_acquire(a,physical))__builtin_trap();
    uint64_t old=KERNEL_MM_NO_PAGE;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        struct swap_cached_page *c=cache_entry(slot);
        if(c->slot)old=cache_detach_locked(c->slot);
        struct swap_cached_page **head=&swap_frames[(physical>>BOAROS_PAGE_SHIFT)%128];
        *c=(struct swap_cached_page){.slot=slot,.physical=physical,.prev=head,.next=*head};
        if(*head)(*head)->prev=&c->next;
        *head=c;
        __atomic_fetch_add(&swap_cache_bytes,BOAROS_PAGE_SIZE,__ATOMIC_RELAXED);
    }
    if(old!=KERNEL_MM_NO_PAGE)physical_page_release(a,old);
}

uint64_t kernel_swap_cache_reclaim(struct kernel_cgroup *scope,uint64_t limit)
{
    uint64_t freed=0;
    for(unsigned i=0;i<KERNEL_SWAP_AREAS && freed<limit;i++) {
        for(unsigned j=0;j<SWAP_CACHE_ENTRIES && freed<limit;j++) {
            struct physical_page_allocator *a;
            uint64_t physical;
            {
                KERNEL_RAW_SCOPE(lock,&swap_guard);
                struct swap_area *d=areas[i];
                if(!d)break;
                struct swap_slot *s=d->cache[j].slot;
                if(!s || (scope && (!s->charge || !kernel_cgroup_memory_contains(scope,s->charge))))continue;
                a=d->heap->page_allocator;
                physical=cache_detach_locked(d->cache[j].slot);
            }
            physical_page_release(a,physical);
            freed++;
        }
    }
    return freed;
}

static void swap_link_locked(struct swap_slot *s,struct kernel_mm_record *r,uint64_t record_page,
                             uint64_t address,struct swap_slot *base)
{
    struct swap_slot **bucket=&swap_index[swap_hash(r,address)];
    *s=(struct swap_slot){.dev=base->dev,.owner=r,.charge=base->charge,.address=address,
        .record_page=record_page,.next=r->swapped,.previous=&r->swapped,
        .hash_next=*bucket,.hash_previous=bucket};
    if(s!=base) {
        s->base=base;
        s->aliases=base->aliases;
        base->aliases=s;
    }
    if(s->next)s->next->previous=&s->next;
    if(s->hash_next)s->hash_next->hash_previous=&s->hash_next;
    *bucket=s;r->swapped=s;
}

static void swap_unlink_locked(struct swap_slot *s)
{
    *s->previous=s->next;
    if(s->next)s->next->previous=s->previous;
    *s->hash_previous=s->hash_next;
    if(s->hash_next)s->hash_next->hash_previous=s->hash_previous;
    __atomic_fetch_sub(&s->owner->swap_count,1,__ATOMIC_RELAXED);
    s->owner=NULL;
}

/* A contiguous fault window excludes alias records. The MM writer pins
 * its entries and the read path already detached their cache references. */
static void swap_finish_run(struct swap_slot *s,unsigned count)
{
    struct kernel_cgroup *charge=s->charge;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        s->dev->used-=count;
        for(unsigned i=0;i<count;i++) {
            swap_unlink_locked(s+i);
            return_slot(s+i);
        }
    }
    if(charge)for(unsigned i=0;i<count;i++)kernel_cgroup_swap_release(charge);
}

static void swap_remove(struct swap_slot *s)
{
    struct swap_slot *base=backing_slot(s);
    struct kernel_heap *heap=base->dev->heap;
    struct kernel_cgroup *charge=NULL;
    uint64_t cached=KERNEL_MM_NO_PAGE;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        swap_unlink_locked(s);
        if(s!=base) {
            struct swap_slot **link=&base->aliases;
            while(*link!=s)link=&(*link)->aliases;
            *link=s->aliases;
        }
        if(!base->owner && !base->aliases) {
            charge=base->charge;
            cached=cache_detach_locked(base);
            base->dev->used--;
            return_slot(base);
        }
    }
    if(cached!=KERNEL_MM_NO_PAGE)physical_page_release(heap->page_allocator,cached);
    if(charge)kernel_cgroup_swap_release(charge);
    if(s!=base)kernel_heap_release(heap,s);
}

/* Reserve all alias records before fork can publish a child. The parent
 * writer keeps every original reference alive across the page table copy. */
static enum kernel_mm_status swap_fork(struct kernel_mm *destination,struct kernel_mm *source,
                                       struct kernel_mm_record *r,uint64_t *context)
{
    struct swap_slot *list=NULL;
    enum kernel_mm_status status=KERNEL_MM_STATUS_NO_MEMORY;
    for(struct swap_slot *s=r->swapped;s;s=s->next) {
        struct kernel_vma v;
        if(kernel_vma_set_lookup(r->vmas,s->address,&v))__builtin_trap();
        if(v.flags&(KERNEL_VMA_DONTFORK|KERNEL_VMA_WIPEONFORK))continue;
        struct swap_slot *copy;
        if(kernel_heap_allocate(s->dev->heap,sizeof(*copy),(void **)&copy))goto finish;
        copy->base=backing_slot(s);copy->address=s->address;
        copy->next=list;list=copy;
    }
    status=mm_fork_impl(destination,source,r,context);
finish:
    while(list) {
        struct swap_slot *s=list;
        list=s->next;
        if(status)kernel_heap_release(s->base->dev->heap,s);
        else {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            swap_link_locked(s,destination->record,destination->record_page_address,s->address,s->base);
            __atomic_fetch_add(&destination->record->swap_count,1,__ATOMIC_RELAXED);
        }
    }
    return status;
}

static void swap_discard(struct kernel_mm_record *r,uint64_t start,uint64_t end)
{
    if(end-start==BOAROS_PAGE_SIZE) {
        struct swap_slot *slot=swap_find(r,start);
        if(slot)swap_remove(slot);
        return;
    }
    for(struct swap_slot *s=r->swapped,*next;s;s=next) {
        next=s->next;
        if(s->address>=start && s->address<end)swap_remove(s);
    }
}

static int movable_private_vma(const struct kernel_vma *v)
{
    if(v->kind!=KERNEL_VMA_KIND_ANONYMOUS ||
       (v->role!=KERNEL_VMA_ROLE_MMAP && v->role!=KERNEL_VMA_ROLE_HEAP && v->role!=KERNEL_VMA_ROLE_STACK) ||
       (v->flags&(KERNEL_VMA_LOCKED|KERNEL_VMA_USERFAULT_MISSING|KERNEL_VMA_SECRET|
                  KERNEL_VMA_THP_TRACKED|KERNEL_VMA_DROPPABLE|KERNEL_VMA_AIO_RING)))return 0;
#if defined(BOAROS_ARCH_AARCH64)
    if(v->permissions&(KERNEL_MM_MTE|KERNEL_MM_GCS))return 0;
#endif
    return 1;
}

/* Reuse the immutable snapshot when another process still maps the
 * same write-protected frame. No device write or second swap charge. */
static int swap_join_cow(struct kernel_mm_record *r,uint64_t record_page,uint64_t va,
                         uint64_t physical,struct kernel_cgroup *charge)
{
    struct swap_slot *alias;
    if(kernel_heap_allocate(r->vma_heap,sizeof(*alias),(void **)&alias))return 0;
    int joined=0;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        for(struct swap_cached_page *c=swap_frames[(physical>>BOAROS_PAGE_SHIFT)%128];c;c=c->next) {
            struct swap_slot *base=c->slot;
            if(c->physical!=physical || base->dev->draining || base->charge!=charge ||
               base->dev->heap!=r->vma_heap || (!base->owner && !base->aliases))continue;
            swap_link_locked(alias,r,record_page,va,base);
            __atomic_fetch_add(&r->swap_count,1,__ATOMIC_RELAXED);
            joined=1;
            break;
        }
    }
    if(!joined)kernel_heap_release(r->vma_heap,alias);
    else if(unmap_space_range_mode(r,va,va+BOAROS_PAGE_SIZE,0))__builtin_trap();
    return joined;
}

static __attribute__((noinline)) int swap_evict(struct kernel_mm_record *r,uint64_t record_page,
    const struct kernel_vma *v,uint64_t va,struct kernel_memory_scan *scan,
    struct kernel_memory_sweep *sweep,uint64_t limit,bool cold_only)
{
    struct physical_page_allocator *a=r->space.allocator;
    struct kernel_block_span writes[SWAP_BATCH];
    uint64_t physical[SWAP_BATCH];
    int cow=0;
    unsigned shared_frames=0;
    struct kernel_cgroup *charge=NULL;
    unsigned n=0;
    for(;n<SWAP_BATCH && n<limit;n++) {
        struct kernel_mm_leaf leaf;
        uint64_t addr=va+(uint64_t)n*BOAROS_PAGE_SIZE;
        uint32_t refs;
        if(arch_mmu_user_leaf_snapshot(&r->space,addr,&leaf) || leaf.order || leaf.file_backed ||
           !leaf.permissions || leaf.physical_address==r->anonymous_zero_page ||
           (scan && leaf.physical_address==scan->fault_frame) ||
           (cold_only && !physical_page_is_cold(a,leaf.physical_address)) || lazy_find(r,addr) ||
           physical_page_reference_count(a,leaf.physical_address,&refs) || (!leaf.cow && refs!=1))break;
        if(n && (unsigned)cow!=leaf.cow)break;
        cow=leaf.cow;
        if(cow && refs>1)shared_frames|=1U<<n;
        physical[n]=leaf.physical_address;
        struct kernel_cgroup *owner=physical_page_charge_owner(a,leaf.physical_address);
        if(!n) {
            charge=owner;
            if(scan) {
                uint64_t budget=charge?kernel_cgroup_reclaim_budget(charge,sweep,scan):
                    (scan->root?0:limit);
                if(!budget)return 0;
                if(limit>budget)limit=budget;
            }
            if(cow && refs>1 && kernel_swap_cached_bytes() &&
               swap_join_cow(r,record_page,va,physical[n],owner))return 1;
        } else if(owner!=charge)break;
        void *bytes;
        if(physical_page_map_owned(a,leaf.physical_address,&bytes))__builtin_trap();
        writes[n]=(struct kernel_block_span){0,bytes,BOAROS_PAGE_SIZE};
    }
    if(!n)return 0;
    struct swap_slot *s;
    unsigned reserved=take_slots(n,&s);
    if(!reserved)return -KERNEL_ENOSPC;
    struct swap_area *d=s->dev;
    n=charge?kernel_cgroup_swap_reserve(charge,reserved):reserved;
    for(unsigned i=0;i<n;i++)writes[i].offset=disk_offset(s+i);
    int result=-KERNEL_ENOSPC;
    if(n) {
        struct kernel_vma_edit edit={.start=va,.end=va+n*BOAROS_PAGE_SIZE};
        if(!cow && protect_vma_pages(r,&edit))__builtin_trap();
        if(kernel_block_write_batch(d->device,writes,n)) {
            edit.permissions=v->permissions;
            if(!cow && protect_vma_pages(r,&edit))__builtin_trap();
            if(charge)for(unsigned i=0;i<n;i++)kernel_cgroup_swap_release(charge);
            result=-KERNEL_EIO;
        } else {
            /* Retaining an entire stream only evicts its own prefix. Keep
             * the tail or an already shared frame whose remaining aliases
             * can reuse this slot. The frame retains its resident charge. */
            int tail=!scan && !charge && limit<=SWAP_CACHE_ENTRIES;
            if((tail || shared_frames) && physical_page_available(a)>physical_page_min_free(a)+n)
                for(unsigned i=0;i<n;i++)
                    if(tail || (shared_frames&(1U<<i)))cache_retain(s+i,physical[i]);
            if(unmap_space_range_mode(r,va,edit.end,0))__builtin_trap();
            result=(int)n;
        }
    }
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    d->preparing-=reserved;
    for(unsigned i=result>0?n:0;i<reserved;i++)return_slot(s+i);
    if(result<0)return result;
    for(unsigned i=0;i<n;i++,va+=BOAROS_PAGE_SIZE,s++) {
        s->charge=charge;
        swap_link_locked(s,r,record_page,va,s);
    }
    __atomic_fetch_add(&r->swap_count,n,__ATOMIC_RELAXED);
    d->used+=n;
    return result;
}

/* Read ahead only for successive faults or an explicit drain. A batch
 * cannot cross a VMA or a leaf table. The demand page alone may reclaim. */
static __attribute__((noinline)) enum kernel_mm_status swap_restore(
    struct kernel_mm_record *r,struct swap_slot *s,int fault)
{
    struct kernel_vma vma;
    struct physical_page_allocator *a=r->space.allocator;
    uint64_t va=s->address,physical[SWAP_BATCH];
    if(kernel_vma_set_lookup(r->vmas,va,&vma))return KERNEL_MM_STATUS_NOT_MAPPED;
    struct kernel_mm_leaf_preparation prepared=KERNEL_MM_LEAF_PREPARATION_INIT;
    struct block_read_span reads[SWAP_BATCH];
    enum kernel_mm_status result=KERNEL_MM_STATUS_NO_MEMORY;
    unsigned n=0,missing;
    if(arch_mmu_user_leaf_missing(&r->space,va,&missing))__builtin_trap();
    for(unsigned i=0;i<2;i++)if(missing&(1U<<i)) {
        void *table;
        if(physical_page_allocate(a,&prepared.tables[i]))goto fail;
        if(physical_page_map_owned(a,prepared.tables[i],&table))__builtin_trap();
        memset(table,0,BOAROS_PAGE_SIZE);
    }
    unsigned window=1;
    struct swap_slot *base=backing_slot(s);
    uint64_t hit=KERNEL_MM_NO_PAGE;
    int shared;
    int sequential=fault==2 || r->swap_next==va;
    int prefetch=fault && (fault==2 || !(vma.flags&KERNEL_VMA_RANDOM_READ)) &&
                 physical_page_available(a)>physical_page_min_free(a)+SWAP_BATCH;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        shared=base->aliases!=NULL;
        hit=cache_detach_locked(base);
        if(!shared && !s->base && prefetch) {
            struct swap_cluster *cluster=&s->dev->clusters[(s-s->dev->slots)/64];
            /* Count demand misses, not prefetched pages. Increase a local
             * window only after repeated accesses to the same cluster. */
            unsigned misses=sequential || hit!=KERNEL_MM_NO_PAGE?0:++cluster->faults;
            unsigned limit=sequential || hit!=KERNEL_MM_NO_PAGE || misses>=8?
                SWAP_BATCH:misses>=4?4U:1U;
            while(window<limit && s+window<=s->dev->slots+s->dev->capacity) {
                uint64_t next=va+(uint64_t)window*BOAROS_PAGE_SIZE;
                if(next>=vma.end || ((va^next)>>21) || s[window].owner!=r ||
                   s[window].address!=next || s[window].charge!=s->charge || s[window].aliases ||
                   (cache_entry(s+window)->slot==s+window)!=(hit!=KERNEL_MM_NO_PAGE))break;
                /* Cached neighbours need neither an allocation nor a disk
                 * request. Transfer their references to one PTE batch. */
                if(hit!=KERNEL_MM_NO_PAGE)physical[window]=cache_detach_locked(s+window);
                window++;
            }
        }
    }
    if(hit!=KERNEL_MM_NO_PAGE) {
        physical[0]=hit;
        n=window;
    }
    for(;n<window;n++) {
        if(physical_page_allocate(a,&physical[n]))break;
        if(s->charge) {
            int denied=kernel_cgroup_swap_restore(s->charge,a,physical[n],n?0:(sequential?window:1),0);
            if(denied) {
                physical_page_release(a,physical[n]);
                if(denied==-KERNEL_EBUSY)result=KERNEL_MM_STATUS_BUS_FAULT;
                break;
            }
        }
        void *bytes;
        if(physical_page_map_owned(a,physical[n],&bytes))__builtin_trap();
        reads[n]=(struct block_read_span){.offset=disk_offset(s+n),.buffer=bytes,.size=BOAROS_PAGE_SIZE};
    }
    if(!n)goto fail;
    if(hit==KERNEL_MM_NO_PAGE && (n==1?kernel_block_read_at(s->dev->device,reads[0].offset,reads[0].buffer,BOAROS_PAGE_SIZE):
       kernel_block_read_batch(s->dev->device,reads,n,NULL))) {
        /* A failed speculative read must not turn a good demand page into
         * a bus error. Keep the remaining slots for later faults. */
        if(n==1 || kernel_block_read_at(s->dev->device,reads[0].offset,reads[0].buffer,BOAROS_PAGE_SIZE)) {
            result=KERNEL_MM_STATUS_BUS_FAULT;
            goto fail;
        }
        while(n>1)physical_page_release(a,physical[--n]);
    }
    int cow=0;
    if(shared) {
        cache_retain(base,physical[0]);
        cow=1;
    } else if(hit!=KERNEL_MM_NO_PAGE) {
        cow=((1U<<n)-1U)&~physical_page_exclusive_mask(a,physical,n);
    }
    struct kernel_mm_retirement batch={0};
    uint32_t targets;
    int execute=(vma.permissions&KERNEL_MM_EXECUTE)!=0;
    {
        KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);
        for(unsigned i=0;i<n;i++)
            if(arch_mmu_user_map_prepared_page(&r->space,va+i*BOAROS_PAGE_SIZE,physical[i],
                backend_permissions_from_mm(vma.permissions),(cow&(1U<<i))?KERNEL_MM_LEAF_COW:0,&prepared))__builtin_trap();
        targets=note_tlb_change_locked(r,&batch,execute);
    }
    finish_tlb_change(r,&batch,targets,va,n*BOAROS_PAGE_SIZE,execute);
    if(fault==1)r->swap_next=va+n*BOAROS_PAGE_SIZE;
    if(n>1)swap_finish_run(s,n);
    else swap_remove(s);
    return KERNEL_MM_STATUS_OK;
fail:
    for(unsigned i=0;i<2;i++)if(prepared.tables[i]!=KERNEL_MM_NO_PAGE)
        physical_page_release(a,prepared.tables[i]);
    while(n)physical_page_release(a,physical[--n]);
    return result;
}

static enum kernel_mm_status swap_restore_range(struct kernel_mm_record *r,uint64_t start,uint64_t end)
{
    for(struct swap_slot *s=r->swapped,*next;s;s=next) {
        next=s->next;
        if(s->address>=start && s->address<end) {
            enum kernel_mm_status status=swap_restore(r,s,0);
            if(status)return status;
        }
    }
    return KERNEL_MM_STATUS_OK;
}

static uint64_t swap_range(struct kernel_mm_record *r,uint64_t record_page,
    const struct kernel_vma *v,uint64_t start,uint64_t end,struct kernel_memory_scan *scan,
    uint64_t target,bool cold_only)
{
    struct kernel_memory_sweep sweep={0};
    uint64_t freed=0,va;
    while(freed<target && !arch_mmu_user_next_owned(&r->space,&start,end,&va)) {
        uint64_t limit=(end-va)>>BOAROS_PAGE_SHIFT;
        if(limit>target-freed)limit=target-freed;
        int status=swap_evict(r,record_page,v,va,scan,&sweep,limit,cold_only);
        if(status>0) {
            start=va+(uint64_t)status*BOAROS_PAGE_SIZE;
            if(cold_only)r->cold_start=start;
            else if(scan)r->swap_cursor=start;
        }
        if(status<0)break;
        freed+=status;
    }
    return freed;
}

/* Swap and compaction both change the physical identity of mapped pages.
 * A busy address space or a pinned buffer can be revisited on a later sweep. */
static int try_relocate_private(struct kernel_mm_pagemap *view,struct mm_operation *op)
{
    struct kernel_mm_record *r=view->record;
    if(!kernel_rwlock_try_write(&r->operations,&op->guard))return 0;
    if(!kernel_mm_pagemap_live(view) || r->stage!=KERNEL_MM_RECORD_LIVE || !r->vmas) {
        kernel_lock_release(&op->guard);
        return 0;
    }
    {
        KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);
        if(!pin_state_read(&r->access_pins) && !pin_admission_closed(r)) {
            pin_admission_close(r,0);
            op->pins_closed=1;
        }
    }
    if(!op->pins_closed)mm_gate_release(r,&op->guard);
    return op->pins_closed;
}

static uint64_t scan_private(struct kernel_mm_pagemap *view,struct kernel_memory_scan *scan,uint64_t target)
{
    struct kernel_mm_record *r=view->record;
    struct mm_operation op __attribute__((cleanup(mm_operation_end)))={.record=r};
    if(!try_relocate_private(view,&op))return 0;
    /* Continue past the last victim so that a fault does not immediately
     * evict its predecessor. Wrap at most once per scan. */
    uint64_t cursor=r->swap_cursor,freed=0;
    for(unsigned pass=r->cold_end?0:1;pass<3 && freed<target;pass++) {
        bool cold=pass==0;
        uint64_t va=cold?r->cold_start:pass==1?cursor:0;
        uint64_t limit=cold?r->cold_end:pass==1?UINT64_MAX:cursor;
        struct kernel_vma v;
        while(va<limit && freed<target && (!kernel_vma_set_lookup(r->vmas,va,&v) ||
              !kernel_vma_set_next(r->vmas,va,&v))) {
            if(v.start>=limit)break;
            if(movable_private_vma(&v))freed+=swap_range(r,view->record_page,&v,
                va>v.start?va:v.start,v.end<limit?v.end:limit,scan,target-freed,cold);
            va=v.end;
        }
        if(cold && (freed<target || r->cold_start>=r->cold_end))r->cold_end=0;
    }
    return freed;
}

uint64_t kernel_swap_scan(struct kernel_mm_pagemap *view,struct kernel_memory_scan *scan,uint64_t target)
{
    uint64_t freed=scan_private(view,scan,target);
    if(freed)return freed;
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    if(held && held->lock->rank>=20)return 0;
    struct kernel_mm_record *r=view->record;
    struct kernel_memory_scan shared=*scan;
    shared.type=CG_MEM_SHMEM;
    shared.id=0;
    uint64_t va=0;
    while(va<ARCH_MMU_USER_LIMIT) {
        struct kernel_vma v;
        {
            struct mm_gate_scope gate __attribute__((cleanup(mm_gate_scope_end)))={.record=r};
            if(!kernel_rwlock_try_write(&r->operations,&gate.guard))break;
            if(!kernel_mm_pagemap_live(view) || r->stage!=KERNEL_MM_RECORD_LIVE || !r->vmas ||
               !r->shared_anon)break;
            do {
                if(kernel_vma_set_lookup(r->vmas,va,&v) && kernel_vma_set_next(r->vmas,va,&v))return 0;
                va=v.end;
            } while((v.kind!=KERNEL_VMA_KIND_ANON_SHARED && v.kind!=KERNEL_VMA_KIND_SYSV_SHM) ||
                    (v.flags&KERNEL_VMA_LOCK_MASK));
            if(kernel_memory_object_acquire(v.backing))continue;
        }
        struct kernel_memory_object *object=v.backing;
        freed=kernel_memory_object_pageout(object,v.backing_offset,
            v.backing_offset+(v.end-v.start),&shared,target);
        kernel_memory_object_release(&object);
        if(freed)break;
    }
    return freed;
}

/* The object epoch closes new faults while mappings are withdrawn.
 * A concurrent pin or locked alias makes this a skipped reclaim candidate. */
int kernel_swap_unmap_shared(void *owner,struct kernel_memory_object *object,uint64_t start,uint64_t end)
{
    struct kernel_mm_record *r=owner;
    struct mm_gate_scope gate __attribute__((cleanup(mm_gate_scope_end)))={.record=r};
    if(!kernel_rwlock_try_write(&r->operations,&gate.guard))return 0;
    if(r->stage!=KERNEL_MM_RECORD_LIVE)return 1;
    for(uint32_t i=0;i<kernel_vma_set_count(r->vmas);i++) {
        struct kernel_vma v;
        if(kernel_vma_set_get_at(r->vmas,i,&v))__builtin_trap();
        if(v.backing==object && v.backing_offset<end && start<v.backing_offset+v.end-v.start &&
           (v.flags&KERNEL_VMA_LOCK_MASK))return 0;
    }
    {
        KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);
        if(pin_state_read(&r->access_pins) || pin_admission_closed(r))return 0;
        pin_admission_close(r,0);
    }
    unmap_object_ranges(r,object,start,end);
    { KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);pin_admission_open(r); }
    wake_pin_waiters(r);
    return 1;
}

int kernel_swap_store_shared(struct kernel_memory_object *object,struct physical_page_allocator *a,
    uint64_t index,const uint64_t *physical,unsigned count,struct kernel_memory_scan *scan,
    struct swap_slot **out)
{
    struct kernel_cgroup *charge=physical_page_charge_owner(a,*physical);
    if(scan) {
        struct kernel_memory_sweep sweep={0};
        uint64_t budget=charge?kernel_cgroup_reclaim_budget(charge,&sweep,scan):scan->root?0:count;
        if(count>budget)count=budget;
    }
    if(!count)return 0;
    unsigned exclusive=physical_page_exclusive_mask(a,physical,count);
    struct kernel_block_span writes[SWAP_BATCH];
    unsigned n=0;
    for(;n<count && (exclusive&(1U<<n));n++) {
        if(n && physical_page_charge_owner(a,physical[n])!=charge)break;
        void *bytes;
        if(physical_page_map_owned(a,physical[n],&bytes))__builtin_trap();
        writes[n]=(struct kernel_block_span){0,bytes,BOAROS_PAGE_SIZE};
    }
    if(!n)return 0;
    struct swap_slot *s;
    unsigned reserved=take_slots(n,&s);
    if(!reserved)return -KERNEL_ENOSPC;
    struct swap_area *d=s->dev;
    n=charge?kernel_cgroup_swap_reserve(charge,reserved):reserved;
    for(unsigned i=0;i<n;i++)writes[i].offset=disk_offset(s+i);
    int error=0;
    if(!n)error=-KERNEL_ENOSPC;
    else if(kernel_block_write_batch(d->device,writes,n)) {
        if(charge)for(unsigned i=0;i<n;i++)kernel_cgroup_swap_release(charge);
        error=-KERNEL_EIO;
    } else if(!scan && !charge && physical_page_available(a)>physical_page_min_free(a)+n)
        for(unsigned i=0;i<n;i++)cache_retain(s+i,physical[i]);
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    d->preparing-=reserved;
    for(unsigned i=error?0:n;i<reserved;i++)return_slot(s+i);
    if(error)return error;
    for(unsigned i=0;i<n;i++,s++,index++) {
        struct swap_slot **bucket=&swap_index[index%1024];
        *s=(struct swap_slot){.object=object,.dev=d,.charge=charge,.address=index,
                              .hash_next=*bucket,.hash_previous=bucket};
        if(*bucket)(*bucket)->hash_previous=&s->hash_next;
        *bucket=s;
        out[i]=s;
    }
    d->used+=n;
    return n;
}

void kernel_swap_drop_shared(struct swap_slot *s)
{
    struct kernel_cgroup *charge=s->charge;
    struct physical_page_allocator *a=s->dev->heap->page_allocator;
    uint64_t cached;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        *s->hash_previous=s->hash_next;
        if(s->hash_next)s->hash_next->hash_previous=s->hash_previous;
        cached=cache_detach_locked(s);
        s->dev->used--;
        return_slot(s);
    }
    if(cached!=KERNEL_MM_NO_PAGE)physical_page_release(a,cached);
    if(charge)kernel_cgroup_swap_release(charge);
}

int kernel_swap_load_shared(struct swap_slot *s,uint64_t *physical)
{
    struct physical_page_allocator *a=s->dev->heap->page_allocator;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        *physical=cache_detach_locked(s);
    }
    if(*physical!=KERNEL_MM_NO_PAGE)return 0;
    if(physical_page_allocate(a,physical))return -KERNEL_ENOMEM;
    int error=s->charge?kernel_cgroup_swap_restore(s->charge,a,*physical,1,1):0;
    if(!error) {
        void *bytes;
        if(physical_page_map_owned(a,*physical,&bytes))__builtin_trap();
        if(kernel_block_read_at(s->dev->device,disk_offset(s),bytes,BOAROS_PAGE_SIZE))
            error=-KERNEL_EIO;
    }
    if(error)physical_page_release(a,*physical);
    return error;
}

static int swap_drain(struct swap_area *dev)
{
    for(uint64_t i=1;i<=dev->capacity;) {
        struct kernel_mm_pagemap view={0};
        struct swap_slot *base=&dev->slots[i];
        uint64_t address;
        struct kernel_memory_object *object=NULL;
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            if(!dev->used)break;
            if(base->object) {
                object=base->object;
                address=base->address;
                if(kernel_memory_object_acquire(object))return -KERNEL_EBUSY;
            } else {
                struct swap_slot *s=base->owner?base:base->aliases;
                if(!s){i++;continue;}
                address=s->address;
                view=(struct kernel_mm_pagemap){s->owner,dev->heap->page_allocator,s->record_page};
                __atomic_fetch_add(&s->owner->record_references,1,__ATOMIC_RELAXED);
            }
        }
        if(object) {
            int error=kernel_memory_object_drain_slot(object,address,base);
            kernel_memory_object_release(&object);
            if(error)return error;
            continue;
        }
        enum kernel_mm_status status=KERNEL_MM_STATUS_OK;
        {
            KERNEL_LOCK_SCOPE(gate);
            kernel_rwlock_write(&view.record->operations,&gate);
            struct swap_slot *s=swap_find(view.record,address);
            if(s && backing_slot(s)==base) {
                if(!kernel_mm_pagemap_live(&view))status=KERNEL_MM_STATUS_STATE;
                else status=swap_restore(view.record,s,2);
            }
            mm_gate_release(view.record,&gate);
        }
        kernel_mm_pagemap_put(&view);
        if(status)return status==KERNEL_MM_STATUS_BUS_FAULT?-KERNEL_EIO:-KERNEL_ENOMEM;
    }
    return 0;
}

static void swap_free_area(struct swap_area *d)
{
    if(d->slots)kernel_heap_release(d->heap,d->slots);
    if(d->offsets) {
        kernel_heap_release(d->heap,d->offsets);
        kernel_vfs_swap_unpin(&d->file);
    } else if(d->device)kernel_block_release_claim(d->device,d);
    kernel_heap_release(d->heap,d);
}

static int swap_setup(struct swap_area *d,struct kernel_block_device *device,struct kernel_vfs_path *path)
{
    int error;
    if(path) {
        error=kernel_vfs_swap_pin(path,&d->file,&d->device,&d->offsets);
        if(error) {d->offsets=NULL;return error;}
    } else {
        if(kernel_block_read_only(device))return -KERNEL_EROFS;
        if(device->logical_block_size>BOAROS_PAGE_SIZE)return -KERNEL_EINVAL;
        error=kernel_block_claim_filesystem(device,d);
        if(error)return error;
        d->device=device;
    }
    unsigned char *header;
    if(kernel_heap_allocate(d->heap,BOAROS_PAGE_SIZE,(void **)&header))return -KERNEL_ENOMEM;
    if(kernel_block_read_at(d->device,d->offsets?d->offsets[0]:0,header,BOAROS_PAGE_SIZE))
        error=-KERNEL_EIO;
    uint32_t version,last,bad;
    if(!error) {
        memcpy(&version,header+1024,4);
        memcpy(&last,header+1028,4);
        memcpy(&bad,header+1032,4);
        uint64_t bytes=path?d->file.size:device->capacity_bytes;
        if(memcmp(header+BOAROS_PAGE_SIZE-10,"SWAPSPACE2",10) || version!=1 || !last ||
           last>=bytes/BOAROS_PAGE_SIZE || bad>(BOAROS_PAGE_SIZE-1546)/4)
            error=-KERNEL_EINVAL;
    }
    if(!error && kernel_heap_allocate_zeroed(d->heap,1,((size_t)last+1)*sizeof(*d->slots)+
        (last/64+1)*sizeof(*d->clusters),(void **)&d->slots))error=-KERNEL_ENOMEM;
    if(!error) {
        d->capacity=last;d->bad=bad;
        d->clusters=(struct swap_cluster *)(d->slots+(size_t)last+1);
        for(unsigned i=0;i<=last/64;i++)d->clusters[i].available=UINT64_MAX;
        d->clusters[last/64].available>>=63-last%64;
        d->clusters[0].available&=~UINT64_C(1);
        for(uint32_t i=0;i<bad;i++) {
            uint32_t slot;
            memcpy(&slot,header+1536+i*4,4);
            uint64_t bit=UINT64_C(1)<<(slot%64);
            if(slot>last || !(d->clusters[slot/64].available&bit)) {error=-KERNEL_EINVAL;break;}
            d->clusters[slot/64].available&=~bit;
        }
        /* A fragmented page cannot be transferred with one page span. */
        if(d->offsets)for(uint64_t i=1;i<=last;i++) {
            if(d->offsets[i]!=UINT64_MAX)continue;
            uint64_t bit=UINT64_C(1)<<(i%64);
            if(d->clusters[i/64].available&bit) {
                d->clusters[i/64].available&=~bit;
                d->bad++;
            }
        }
        for(unsigned i=last/64+1;i>0;i--) {
            struct swap_cluster *c=&d->clusters[i-1];
            if(c->available) {c->next=d->free;d->free=c;}
        }
        if(!d->free)error=-KERNEL_EINVAL;
    }
    kernel_heap_release(d->heap,header);
    return error;
}

int kernel_swap_control(struct kernel_heap *heap,struct kernel_block_device *device,
                        struct kernel_vfs_path *path,const char *name,unsigned flags,int enable)
{
    struct swap_area *d=NULL;
    void *node=path?kernel_vfs_swap_identity(path):NULL;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        unsigned count=0;
        for(unsigned i=0;i<KERNEL_SWAP_AREAS;i++) {
            struct swap_area *a=areas[i];
            if(!a)continue;
            count++;
            if(path?a->file.private_data==node:(!a->offsets && a->device==device))d=a;
        }
        if(enable) {
            if(d)return -KERNEL_EBUSY;
            if(count==KERNEL_SWAP_AREAS)return -KERNEL_EPERM;
        } else {
            if(!d)return -KERNEL_EINVAL;
            if(d->draining || d->preparing)return -KERNEL_EBUSY;
            d->draining=1;
            choose_area();
        }
    }
    if(!enable) {
        int result=swap_drain(d);
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            if(result)d->draining=0;
            else areas[d->type]=NULL;
            choose_area();
        }
        if(!result)swap_free_area(d);
        return result;
    }
    if(strlen(name)>=sizeof(d->name))return -KERNEL_ENAMETOOLONG;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*d),(void **)&d))return -KERNEL_ENOMEM;
    d->heap=heap;
    /* Escape separators once, outside the registry lock. */
    size_t pos=0;
    for(const unsigned char *q=(const unsigned char *)name;*q;q++) {
        int escape=*q==' ' || *q=='\t' || *q=='\n' || *q=='\\';
        if(pos+(escape?4U:1U)>=sizeof(d->name)) {
            kernel_heap_release(heap,d);
            return -KERNEL_ENAMETOOLONG;
        }
        if(escape) {
            d->name[pos++]='\\';
            d->name[pos++]='0'+(*q>>6);
            d->name[pos++]='0'+((*q>>3)&7);
            d->name[pos++]='0'+(*q&7);
        } else d->name[pos++]=*q;
    }
    int error=swap_setup(d,device,path);
    if(!error) {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        unsigned i=0;
        while(i<KERNEL_SWAP_AREAS && areas[i])i++;
        if(i==KERNEL_SWAP_AREAS)error=-KERNEL_EPERM;
        else {
            d->priority=flags&0x8000?(int)(flags&0x7fff):-2-(int)i;
            d->type=i;
            areas[i]=d;
            choose_area();
        }
    }
    if(error)swap_free_area(d);
    return error;
}

void kernel_swap_totals(uint64_t *total,uint64_t *free_bytes)
{
    *total=*free_bytes=0;
    if(!kernel_swap_active())return;
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    for(unsigned i=0;i<KERNEL_SWAP_AREAS;i++) {
        struct swap_area *d=areas[i];
        if(!d || d->draining)continue;
        uint64_t pages=d->capacity-d->bad;
        *total+=pages<<BOAROS_PAGE_SHIFT;
        *free_bytes+=(pages-d->used-d->preparing)<<BOAROS_PAGE_SHIFT;
    }
}

static size_t swap_number(char *p,uint64_t n)
{
    char digits[21];
    size_t used=0;
    do { digits[used++]=(char)('0'+n%10);n/=10; } while(n);
    for(size_t i=0;i<used;i++)p[i]=digits[used-1-i];
    return used;
}

size_t kernel_swap_report(char *out,size_t capacity)
{
    static const char title[]="Filename\t\t\tType\t\tSize\t\tUsed\t\tPriority\n";
    if(capacity<KERNEL_SWAP_REPORT_BYTES)return 0;
    size_t n=sizeof(title)-1;
    memcpy(out,title,n);
    for(unsigned i=0;i<KERNEL_SWAP_AREAS;i++) {
        uint64_t total,used;
        int priority,file;
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            struct swap_area *d=areas[i];
            if(!d)continue;
            size_t len=strlen(d->name);
            memcpy(out+n,d->name,len);n+=len;
            total=d->capacity-d->bad;used=d->used;
            priority=d->priority;file=d->offsets!=NULL;
        }
        const char *kind=file?"\tfile\t":"\tpartition\t";
        memcpy(out+n,kind,strlen(kind));n+=strlen(kind);
        n+=swap_number(out+n,total<<(BOAROS_PAGE_SHIFT-10));out[n++]='\t';
        n+=swap_number(out+n,used<<(BOAROS_PAGE_SHIFT-10));out[n++]='\t';
        if(priority<0) {out[n++]='-';priority=-priority;}
        n+=swap_number(out+n,priority);out[n++]='\n';
    }
    return n;
}

int kernel_swap_shutdown(void)
{
    for(unsigned i=0;i<KERNEL_SWAP_AREAS;i++) {
        struct swap_area *d;
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            d=areas[i];
            if(!d)continue;
            if(d->used || d->preparing || d->draining)return -KERNEL_EBUSY;
            areas[i]=NULL;choose_area();
        }
        swap_free_area(d);
    }
    return 0;
}
