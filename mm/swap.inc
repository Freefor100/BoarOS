/* Included by mm.c: a swapped leaf is owned by the address space's operation
 * writer. The registry protects device publication and slot lifetime only.
 * No block operation, allocation or TLB shootdown holds the registry lock. */
struct swap_slot {
    struct kernel_mm_record *owner;
    struct kernel_cgroup *charge;
    uint64_t address,record_page;
    struct swap_slot *next,**previous,*hash_next,**hash_previous;
};
struct swap_area {
    struct kernel_block_device *device;
    struct kernel_heap *heap;
    struct swap_slot *free,*buckets[1024];
    uint32_t capacity,used,preparing,bad;
    void *claim;
    int priority,draining;
    char name[256];
    struct swap_slot slots[];
};
static struct kernel_raw_lock swap_guard={
    .rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED
};
static struct swap_area *area;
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
    for(struct swap_slot *s=area->buckets[swap_hash(r,address)];s;s=s->hash_next)
        if(s->owner==r && s->address==address)return s;
    return NULL;
}

static uint64_t swap_pagemap(struct kernel_mm_record *r,uint64_t address,int reveal)
{
    struct swap_slot *s=swap_find(r,address);
    if(!s)return 0;
    return (UINT64_C(1)<<62) | (reveal?((uint64_t)(s-area->slots)<<5):0);
}

static void swap_remove(struct swap_slot *s)
{
    struct kernel_cgroup *charge=s->charge;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        *s->previous=s->next;
        if(s->next)s->next->previous=s->previous;
        *s->hash_previous=s->hash_next;
        if(s->hash_next)s->hash_next->hash_previous=s->hash_previous;
        __atomic_fetch_sub(&s->owner->swap_count,1,__ATOMIC_RELAXED);
        *s=(struct swap_slot){.next=area->free};
        area->free=s;
        area->used--;
    }
    if(charge)kernel_cgroup_swap_release(charge);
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

static int swap_eligible(const struct kernel_vma *v)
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

static int swap_evict(struct kernel_mm_record *r,uint64_t record_page,
    const struct kernel_vma *v,uint64_t va,struct kernel_memory_scan *scan,
    struct kernel_memory_sweep *sweep)
{
    struct kernel_mm_leaf leaf;
    struct physical_page_allocator *a=r->space.allocator;
    if(arch_mmu_user_leaf_snapshot(&r->space,va,&leaf) || leaf.order || leaf.file_backed ||
       leaf.cow || !leaf.permissions || lazy_find(r,va))return 0;
    uint32_t refs;
    if(physical_page_reference_count(a,leaf.physical_address,&refs) || refs!=1)return 0;
    struct kernel_cgroup *charge=physical_page_charge_owner(a,leaf.physical_address);
    if(scan && (charge?!kernel_cgroup_reclaim_budget(charge,sweep,scan):scan->root!=NULL))return 0;
    struct swap_slot *s;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        if(!area || area->draining || !area->free)return -KERNEL_ENOSPC;
        s=area->free;
        area->free=s->next;
        area->preparing++;
    }
    int error=charge?kernel_cgroup_swap_reserve(charge):0;
    if(!error) {
        /* Revoke remote access before the device sees the bytes. Keep the
         * original mapping and its page until the entire write succeeds. */
        struct kernel_vma_edit edit={.start=va,.end=va+BOAROS_PAGE_SIZE};
        if(protect_vma_pages(r,&edit))__builtin_trap();
        void *bytes;
        if(physical_page_map_owned(a,leaf.physical_address,&bytes))__builtin_trap();
        uint64_t offset=(uint64_t)(s-area->slots)<<BOAROS_PAGE_SHIFT;
        if(kernel_block_write_at(area->device,offset,bytes,BOAROS_PAGE_SIZE)) {
            edit.permissions=v->permissions;
            if(protect_vma_pages(r,&edit))__builtin_trap();
            if(charge)kernel_cgroup_swap_release(charge);
            error=-KERNEL_EIO;
        } else if(unmap_space_range_mode(r,va,va+BOAROS_PAGE_SIZE,0))__builtin_trap();
    }
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    area->preparing--;
    if(error) {
        s->next=area->free;area->free=s;
        return error;
    }
    struct swap_slot **bucket=&area->buckets[swap_hash(r,va)];
    *s=(struct swap_slot){.owner=r,.charge=charge,.address=va,.record_page=record_page,
        .next=r->swapped,.previous=&r->swapped,.hash_next=*bucket,.hash_previous=bucket};
    if(s->next)s->next->previous=&s->next;
    if(s->hash_next)s->hash_next->hash_previous=&s->hash_next;
    *bucket=s;r->swapped=s;
    __atomic_fetch_add(&r->swap_count,1,__ATOMIC_RELAXED);
    area->used++;
    return 1;
}

static enum kernel_mm_status swap_restore(struct kernel_mm_record *r,struct swap_slot *s)
{
    struct kernel_vma vma;
    struct physical_page_allocator *a=r->space.allocator;
    uint64_t va=s->address,physical;
    if(kernel_vma_set_lookup(r->vmas,va,&vma))return KERNEL_MM_STATUS_NOT_MAPPED;
    if(physical_page_allocate(a,&physical))return KERNEL_MM_STATUS_NO_MEMORY;
    struct kernel_mm_leaf_preparation prepared=KERNEL_MM_LEAF_PREPARATION_INIT;
    enum kernel_mm_status result=KERNEL_MM_STATUS_NO_MEMORY;
    unsigned missing;
    if(arch_mmu_user_leaf_missing(&r->space,va,&missing))__builtin_trap();
    for(unsigned i=0;i<2;i++)if(missing&(1U<<i)) {
        void *table;
        if(physical_page_allocate(a,&prepared.tables[i]))goto fail;
        if(physical_page_map_owned(a,prepared.tables[i],&table))__builtin_trap();
        memset(table,0,BOAROS_PAGE_SIZE);
    }
    if(s->charge) {
        int denied=kernel_cgroup_swap_restore(s->charge,a,physical);
        if(denied==-KERNEL_EBUSY)result=KERNEL_MM_STATUS_BUS_FAULT;
        if(denied)goto fail;
    }
    void *bytes;
    if(physical_page_map_owned(a,physical,&bytes))__builtin_trap();
    uint64_t offset=(uint64_t)(s-area->slots)<<BOAROS_PAGE_SHIFT;
    if(kernel_block_read_at(area->device,offset,bytes,BOAROS_PAGE_SIZE)) {
        result=KERNEL_MM_STATUS_BUS_FAULT;
        goto fail;
    }
    struct kernel_mm_retirement batch={0};
    uint32_t targets;
    int execute=(vma.permissions&KERNEL_MM_EXECUTE)!=0;
    {
        KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);
        if(arch_mmu_user_map_prepared_page(&r->space,va,physical,
            backend_permissions_from_mm(vma.permissions),0,&prepared))__builtin_trap();
        targets=note_tlb_change_locked(r,&batch,execute);
    }
    finish_tlb_change(r,&batch,targets,va,BOAROS_PAGE_SIZE,execute);
    swap_remove(s);
    return KERNEL_MM_STATUS_OK;
fail:
    for(unsigned i=0;i<2;i++)if(prepared.tables[i]!=KERNEL_MM_NO_PAGE)
        physical_page_release(a,prepared.tables[i]);
    physical_page_release(a,physical);
    return result;
}

static enum kernel_mm_status swap_restore_range(struct kernel_mm_record *r,uint64_t start,uint64_t end)
{
    for(struct swap_slot *s=r->swapped,*next;s;s=next) {
        next=s->next;
        if(s->address>=start && s->address<end) {
            enum kernel_mm_status status=swap_restore(r,s);
            if(status)return status;
        }
    }
    return KERNEL_MM_STATUS_OK;
}

static uint64_t swap_range(struct kernel_mm_record *r,uint64_t record_page,
    const struct kernel_vma *v,uint64_t start,uint64_t end,struct kernel_memory_scan *scan,uint64_t target)
{
    struct kernel_memory_sweep sweep={0};
    uint64_t freed=0,va;
    while(freed<target && !arch_mmu_user_next_owned(&r->space,&start,end,&va)) {
        int status=swap_evict(r,record_page,v,va,scan,&sweep);
        if(scan && status>0)r->swap_cursor=va+BOAROS_PAGE_SIZE;
        if(status<0)break;
        freed+=status;
    }
    return freed;
}

uint64_t kernel_swap_scan(struct kernel_mm_pagemap *view,struct kernel_memory_scan *scan,uint64_t target)
{
    struct kernel_mm_record *r=view->record;
    struct mm_operation op __attribute__((cleanup(mm_operation_end)))={.record=r};
    if(!kernel_rwlock_try_write(&r->operations,&op.guard))return 0;
    if(!kernel_mm_pagemap_live(view) || r->stage!=KERNEL_MM_RECORD_LIVE || !r->vmas) {
        kernel_lock_release(&op.guard);
        return 0;
    }
    {
        KERNEL_RAW_WRITE_SCOPE(guard,&r->metadata);
        if(!pin_state_read(&r->access_pins) && !pin_admission_closed(r)) {
            pin_admission_close(r,0);
            op.pins_closed=1;
        }
    }
    if(!op.pins_closed) {
        mm_gate_release(r,&op.guard);
        return 0;
    }
    /* Continue past the last victim so that a fault does not immediately
     * evict its predecessor. Wrap at most once per scan. */
    uint64_t cursor=r->swap_cursor,freed=0;
    for(unsigned pass=0;pass<2 && freed<target;pass++) {
        uint64_t va=pass?0:cursor,limit=pass?cursor:UINT64_MAX;
        struct kernel_vma v;
        while(va<limit && freed<target && (!kernel_vma_set_lookup(r->vmas,va,&v) ||
              !kernel_vma_set_next(r->vmas,va,&v))) {
            if(v.start>=limit)break;
            if(swap_eligible(&v))freed+=swap_range(r,view->record_page,&v,
                va>v.start?va:v.start,v.end<limit?v.end:limit,scan,target-freed);
            va=v.end;
        }
    }
    return freed;
}

static int swap_drain(struct swap_area *dev)
{
    for(uint32_t i=1;i<=dev->capacity;i++) {
        struct kernel_mm_pagemap view={0};
        struct swap_slot *s=&dev->slots[i];
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            if(!dev->used)break;
            if(!s->owner)continue;
            view=(struct kernel_mm_pagemap){s->owner,dev->heap->page_allocator,s->record_page};
            __atomic_fetch_add(&s->owner->record_references,1,__ATOMIC_RELAXED);
        }
        enum kernel_mm_status status=KERNEL_MM_STATUS_OK;
        {
            KERNEL_LOCK_SCOPE(gate);
            kernel_rwlock_write(&view.record->operations,&gate);
            if(s->owner==view.record) {
                if(!kernel_mm_pagemap_live(&view))status=KERNEL_MM_STATUS_STATE;
                else status=swap_restore(view.record,s);
            }
            mm_gate_release(view.record,&gate);
        }
        kernel_mm_pagemap_put(&view);
        if(status)return status==KERNEL_MM_STATUS_BUS_FAULT?-KERNEL_EIO:-KERNEL_ENOMEM;
    }
    return 0;
}

static void swap_free_area(struct swap_area *dev)
{
    kernel_block_release_claim(dev->device,dev->claim);
    kernel_heap_release(dev->heap,dev->claim);
    kernel_heap_release(dev->heap,dev);
}

int kernel_swap_control(struct kernel_heap *heap,struct kernel_block_device *device,
                        const char *name,unsigned flags,int enable)
{
    if(!enable) {
        struct swap_area *dev;
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            dev=area;
            if(!dev || dev->device!=device)return -KERNEL_EINVAL;
            if(dev->draining || dev->preparing)return -KERNEL_EBUSY;
            dev->draining=1;
            __atomic_store_n(&kernel_swap_enabled,0,__ATOMIC_RELEASE);
        }
        int result=swap_drain(dev);
        {
            KERNEL_RAW_SCOPE(lock,&swap_guard);
            if(result) {
                dev->draining=0;
                __atomic_store_n(&kernel_swap_enabled,1,__ATOMIC_RELEASE);
                return result;
            }
            if(dev->used)__builtin_trap();
            area=NULL;
        }
        swap_free_area(dev);
        return 0;
    }
    if(kernel_block_read_only(device))return -KERNEL_EROFS;
    if(strlen(name)>=sizeof(area->name))return -KERNEL_ENAMETOOLONG;
    if(device->logical_block_size>BOAROS_PAGE_SIZE)return -KERNEL_EINVAL;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        if(area)return area->device==device?-KERNEL_EBUSY:-KERNEL_ENOSPC;
    }
    unsigned char *header;
    if(kernel_heap_allocate(heap,BOAROS_PAGE_SIZE,(void **)&header))return -KERNEL_ENOMEM;
    int error=kernel_block_claim_filesystem(device,header);
    if(error) {kernel_heap_release(heap,header);return error;}
    struct swap_area *dev=NULL;
    if(kernel_block_read_at(device,0,header,BOAROS_PAGE_SIZE))error=-KERNEL_EIO;
    uint32_t version,last,bad;
    if(!error) {
        memcpy(&version,header+1024,4);
        memcpy(&last,header+1028,4);
        memcpy(&bad,header+1032,4);
        if(memcmp(header+BOAROS_PAGE_SIZE-10,"SWAPSPACE2",10) || version!=1 || !last ||
           last>=device->capacity_bytes/BOAROS_PAGE_SIZE || bad>(BOAROS_PAGE_SIZE-1546)/4)
            error=-KERNEL_EINVAL;
    }
    if(!error && kernel_heap_allocate_zeroed(heap,1,sizeof(*dev)+((uint64_t)last+1)*sizeof(*dev->slots),
                                             (void **)&dev))error=-KERNEL_ENOMEM;
    if(!error) {
        dev->heap=heap;dev->device=device;dev->capacity=last;
        dev->priority=flags&0x8000?(int)(flags&0x7fff):-2;
        strcpy(dev->name,name);
        for(uint32_t i=0;i<bad;i++) {
            uint32_t slot;
            memcpy(&slot,header+1536+i*4,4);
            if(!slot || slot>last || dev->slots[slot].previous) {error=-KERNEL_EINVAL;break;}
            dev->slots[slot].previous=&dev->free;
        }
        for(uint32_t i=last;i;i--) {
            if(dev->slots[i].previous)continue;
            dev->slots[i].next=dev->free;dev->free=&dev->slots[i];
        }
        dev->bad=bad;
        if(!dev->free)error=-KERNEL_EINVAL;
    }
    if(!error) {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        if(area)error=-KERNEL_ENOSPC;
        else {
            dev->claim=header;
            area=dev;
            __atomic_store_n(&kernel_swap_enabled,1,__ATOMIC_RELEASE);
        }
    }
    if(error) {
        kernel_block_release_claim(device,header);
        if(dev)kernel_heap_release(heap,dev);
        kernel_heap_release(heap,header);
    }
    return error;
}

void kernel_swap_totals(uint64_t *total,uint64_t *free_bytes)
{
    *total=*free_bytes=0;
    if(!kernel_swap_active())return;
    KERNEL_RAW_SCOPE(lock,&swap_guard);
    if(area && !area->draining) {
        *total=(uint64_t)(area->capacity-area->bad)<<BOAROS_PAGE_SHIFT;
        *free_bytes=*total-((uint64_t)(area->used+area->preparing)<<BOAROS_PAGE_SHIFT);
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
    if(capacity<512)return 0;
    size_t n=sizeof(title)-1;
    memcpy(out,title,n);
    uint64_t total,used;
    int priority;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        if(!area)return n;
        size_t len=strlen(area->name);
        memcpy(out+n,area->name,len);n+=len;
        total=area->capacity-area->bad;
        used=area->used;
        priority=area->priority;
    }
    memcpy(out+n,"\tpartition\t",11);n+=11;
    n+=swap_number(out+n,total<<(BOAROS_PAGE_SHIFT-10));out[n++]='\t';
    n+=swap_number(out+n,used<<(BOAROS_PAGE_SHIFT-10));out[n++]='\t';
    if(priority<0) {out[n++]='-';priority=-priority;}
    n+=swap_number(out+n,priority);out[n++]='\n';
    return n;
}

int kernel_swap_shutdown(void)
{
    struct swap_area *dev;
    {
        KERNEL_RAW_SCOPE(lock,&swap_guard);
        dev=area;
        if(!dev)return 0;
        if(dev->used || dev->preparing || dev->draining)return -KERNEL_EBUSY;
        __atomic_store_n(&kernel_swap_enabled,0,__ATOMIC_RELEASE);
        area=NULL;
    }
    swap_free_area(dev);
    return 0;
}
