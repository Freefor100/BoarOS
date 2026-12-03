#include "private.h"
#include <kernel/errno.h>
#include <kernel/physical_page.h>
#include <string.h>

struct perf_ring_page { uint64_t physical; unsigned char *address; };
struct bpf_perf_ring {
    struct kernel_wait_queue readers;
    uint64_t head,lost;
    uint32_t size,pages,wakeup;
    struct perf_ring_page page[];
};
struct perf_ring_header {
    uint32_t type;
    uint16_t misc,size;
};
/* perf_event_mmap_page places the two positions and data extent at byte 1024. */
static uint64_t *metadata(struct bpf_perf_ring *ring)
{ return (void *)(ring->page[0].address+1024); }

static void ring_free(struct kernel_heap *heap,struct bpf_perf_ring *ring)
{
    kernel_wait_queue_pollfree(&ring->readers);
    if(kernel_wait_queue_destroy(&ring->readers))__builtin_trap();
    for(uint32_t i=0;i<ring->pages;i++)
        if(physical_page_release(heap->page_allocator,ring->page[i].physical))__builtin_trap();
    kernel_heap_release(heap,ring);
}
void bpf_perf_ring_destroy(struct bpf_perf *event)
{
    if(event->ring)ring_free(event->object.heap,event->ring);
}
int bpf_perf_mmap_begin(struct bpf_perf *event,uint64_t offset,uint64_t length,
    struct kernel_lock_guard *guard)
{
    if(!event->raw_output && !event->sample_period && !event->metadata_mask && !event->dummy)
        return -KERNEL_ENODEV;
    if(offset || length<=BOAROS_PAGE_SIZE || (length&BOAROS_PAGE_MASK) ||
        length-BOAROS_PAGE_SIZE>UINT32_MAX)return -KERNEL_EINVAL;
    uint32_t size=(uint32_t)(length-BOAROS_PAGE_SIZE);
    if(size&(size-1U))return -KERNEL_EINVAL;
    kernel_mutex_lock(&event->mapping_lock,guard);
    struct bpf_perf_ring *ring=event->ring;
    if(ring){
        if(size==ring->size)return 0;
        kernel_lock_release(guard);
        return -KERNEL_EINVAL;
    }
    struct kernel_heap *heap=event->object.heap;
    uint32_t pages=1U+(size>>BOAROS_PAGE_SHIFT);
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*ring)+pages*sizeof(ring->page[0]),(void **)&ring)){
        kernel_lock_release(guard);
        return -KERNEL_ENOMEM;
    }
    ring->size=size;
    kernel_wait_queue_init(&ring->readers);
    for(uint32_t i=0;i<pages;i++){
        struct perf_ring_page *page=&ring->page[i];
        if(physical_page_allocate(heap->page_allocator,&page->physical)){
            ring_free(heap,ring);
            kernel_lock_release(guard);
            return -KERNEL_ENOMEM;
        }
        ring->pages++;
        if(physical_page_map_owned(heap->page_allocator,page->physical,(void **)&page->address))
            __builtin_trap();
        memset(page->address,0,BOAROS_PAGE_SIZE);
    }
    metadata(ring)[2]=BOAROS_PAGE_SIZE;
    metadata(ring)[3]=size;
    __atomic_store_n(&event->ring,ring,__ATOMIC_RELEASE);
    return 0;
}
int bpf_perf_mmap_page(struct bpf_perf *event,uint64_t offset,uint64_t *physical)
{
    struct bpf_perf_ring *ring=__atomic_load_n(&event->ring,__ATOMIC_ACQUIRE);
    uint64_t index=offset>>BOAROS_PAGE_SHIFT;
    if(!ring || (offset&BOAROS_PAGE_MASK) || index>=ring->pages)return -KERNEL_EINVAL;
    *physical=ring->page[index].physical;
    if(physical_page_acquire(event->object.heap->page_allocator,*physical))__builtin_trap();
    return 0;
}
uint32_t bpf_perf_poll(struct bpf_perf *event,uint32_t requested,struct kernel_wait_queue **queue)
{
    struct bpf_perf_ring *ring=__atomic_load_n(&event->ring,__ATOMIC_ACQUIRE);
    if(!ring)return 0;
    if(queue)*queue=&ring->readers;
    uint64_t *position=metadata(ring);
    return __atomic_load_n(position,__ATOMIC_ACQUIRE)!=
        __atomic_load_n(position+1,__ATOMIC_RELAXED)?requested&1U:0;
}
static void copy_ring(struct bpf_perf_ring *ring,uint64_t at,const void *data,size_t length)
{
    const unsigned char *input=data;
    while(length){
        uint32_t offset=at&(ring->size-1U),within=offset&BOAROS_PAGE_MASK;
        size_t n=BOAROS_PAGE_SIZE-within;
        if(n>length)n=length;
        memcpy(ring->page[1+(offset>>BOAROS_PAGE_SHIFT)].address+within,input,n);
        input+=n;at+=n;length-=n;
    }
}
static unsigned record_id_words(const struct bpf_perf *event,
    const struct bpf_perf_record_id *identity, uint64_t *words)
{
    unsigned length=0;
    if(!(event->sample_flags&BPF_PERF_ATTR_SAMPLE_ID_ALL))return 0;
    uint64_t type=event->sample_type;
    if(type&BPF_PERF_TID)words[length++]=identity->pid|((uint64_t)identity->tid<<32);
    if(type&BPF_PERF_TIME)words[length++]=identity->time;
    if(type&BPF_PERF_ID)words[length++]=event->object.id;
    if(type&BPF_PERF_STREAM_ID)words[length++]=event->object.id;
    if(type&BPF_PERF_CPU)words[length++]=identity->cpu;
    if(type&BPF_PERF_IDENTIFIER)words[length++]=event->object.id;
    return length;
}

static int ring_write(struct bpf_perf *event,unsigned cpu,uint32_t type,uint16_t misc,
    const void *fixed,size_t fixed_size,const void *bytes,uint32_t byte_size,
    const struct bpf_perf_record_id *identity)
{
    if(event->cpu>=0 && (unsigned)event->cpu!=cpu)return -KERNEL_EOPNOTSUPP;
    struct bpf_perf_ring *ring=__atomic_load_n(&event->ring,__ATOMIC_ACQUIRE);
    if(!ring)return -KERNEL_ENOENT;
    uint64_t words[6];
    size_t tail=record_id_words(event,identity,words)*sizeof(words[0]);
    size_t prefix=type==BPF_PERF_RECORD_SAMPLE && event->raw_output?sizeof(byte_size):0;
    uint64_t padded=((uint64_t)byte_size+prefix+7U)&~UINT64_C(7);
    uint64_t size=sizeof(struct perf_ring_header)+fixed_size+padded;
    if(type!=BPF_PERF_RECORD_SAMPLE)size+=tail;
    if(size>UINT16_MAX || size>ring->size)return -KERNEL_E2BIG;
    struct perf_ring_header header={type,misc,(uint16_t)size};
    KERNEL_RAW_SCOPE(guard,&event->clock_lock);
    if(!__atomic_load_n(&event->enabled,__ATOMIC_RELAXED))return -KERNEL_EINVAL;
    uint64_t *position=metadata(ring);
    uint64_t head=ring->head,used=head-__atomic_load_n(position+1,__ATOMIC_ACQUIRE);
    uint64_t room=used<=ring->size?ring->size-used:0;
    struct { struct perf_ring_header header; uint64_t id,lost; } lost={
        {BPF_PERF_RECORD_LOST,0,(uint16_t)(24+tail)},event->object.id,ring->lost};
    if(size+(ring->lost?lost.header.size:0)>room){
        ring->lost++;
        event->lost++;
        return -KERNEL_ENOSPC;
    }
    if(ring->lost){
        copy_ring(ring,head,&lost,sizeof(lost));head+=sizeof(lost);
        copy_ring(ring,head,words,tail);head+=tail;
        ring->lost=0;
    }
    copy_ring(ring,head,&header,sizeof(header));
    uint64_t at=head+sizeof(header);
    copy_ring(ring,at,fixed,fixed_size);at+=fixed_size;
    if(prefix)copy_ring(ring,at,&byte_size,prefix);
    copy_ring(ring,at+prefix,bytes,byte_size);
    uint64_t zero=0;
    copy_ring(ring,at+prefix+byte_size,&zero,padded-prefix-byte_size);
    if(type!=BPF_PERF_RECORD_SAMPLE)copy_ring(ring,at+padded,words,tail);
    ring->head=head+size;
    __atomic_store_n(position,ring->head,__ATOMIC_RELEASE);
    int notify=type!=BPF_PERF_RECORD_SAMPLE ||
        ++ring->wakeup>=(event->wakeup_events?event->wakeup_events:1U);
    if(notify)ring->wakeup=0;
    kernel_raw_lock_release(&guard);
    if(notify)kernel_wait_queue_wake_all(&ring->readers);
    return 0;
}

int bpf_perf_output(struct bpf_perf *event,unsigned cpu,uint16_t misc,const uint64_t *words,
    unsigned count,const void *raw,uint32_t raw_size,const struct bpf_perf_record_id *identity)
{
    return ring_write(event,cpu,BPF_PERF_RECORD_SAMPLE,misc,words,count*sizeof(*words),
        raw,raw_size,identity);
}

int bpf_perf_metadata_output(struct bpf_perf *event,uint32_t type,uint16_t misc,
    const void *fixed,size_t fixed_size,const char *name,size_t length,
    const struct bpf_perf_record_id *identity)
{
    return ring_write(event,identity->cpu,type,misc,fixed,fixed_size,name,(uint32_t)length,identity);
}
