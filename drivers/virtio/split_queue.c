#include <kernel/virtio_split_queue.h>
#include <arch/bus.h>
#include <string.h>
_Static_assert(sizeof(struct virtio_descriptor)==16,"split descriptor ABI");
_Static_assert(offsetof(struct virtio_available_ring,index)==2 &&
    _Alignof(struct virtio_available_ring)>=2,"atomic aligned available index");
_Static_assert(offsetof(struct virtio_used_ring,ring)==4 &&
    sizeof(struct virtio_used_element)==8 && _Alignof(struct virtio_used_ring)>=4,"used ABI");

enum virtio_status virtio_split_initialize(struct virtio_split_queue *q,void *memory,
    size_t capacity,uint16_t size,uint32_t available,uint32_t used)
{
    if(!q || !memory || ((uintptr_t)memory&15) || !size || size>VIRTIO_SPLIT_MAX_SIZE ||
        (size&(size-1)) || available<16U*size || (available&1) || (used&3) ||
        available>capacity || 6U+2U*size>capacity-available ||
        (uint64_t)used<(uint64_t)available+6U+2U*size ||
        used>capacity || 6U+8U*size>capacity-used)return VIRTIO_INVALID;
    if(q->inflight || q->transport)return VIRTIO_STATE;
    *q=(struct virtio_split_queue){.descriptors=memory,
        .available=(void *)((unsigned char *)memory+available),
        .used=(void *)((unsigned char *)memory+used),.size=size,.index_mask=(uint16_t)(size-1U)};
    memset(q->descriptors,0,16U*size);
    memset((void *)q->available,0,6U+2U*size);
    memset((void *)q->used,0,6U+8U*size);
    return VIRTIO_OK;
}
static inline enum virtio_status stage_check(const struct virtio_split_queue *q,const struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length)
{
    if(!q || !q->size || !t || !t->ops.write || !token || head>=q->size || min_length>max_length)return VIRTIO_INVALID;
    if(q->fault.reason || !t->started || t->quiescent ||
        (q->transport && q->transport!=t))return VIRTIO_STATE;
    if(q->inflight==q->size)return VIRTIO_FULL;
    return VIRTIO_OK;
}
static enum virtio_status descriptor_mask(const struct virtio_split_queue *q,
    const struct virtio_transport *t,uint16_t head,uint64_t *low,uint64_t *high)
{
    uint64_t mask=0,mask_high=0;uint16_t index=head;
    for(;;) {
        if(index>=q->size)return VIRTIO_STATE;
        if(index<64U) {
            if(mask&(UINT64_C(1)<<index))return VIRTIO_STATE;
            mask|=UINT64_C(1)<<index;
        } else {
            if(mask_high&(UINT64_C(1)<<(index-64U)))return VIRTIO_STATE;
            mask_high|=UINT64_C(1)<<(index-64U);
        }
        struct virtio_descriptor d=q->descriptors[index];
        if(d.address>UINT64_MAX-d.length)return VIRTIO_STATE;
        if(d.flags&~(VIRTIO_DESC_NEXT|VIRTIO_DESC_WRITE|VIRTIO_DESC_INDIRECT))return VIRTIO_STATE;
        if(d.flags&VIRTIO_DESC_INDIRECT) {
            if(!(t->features&VIRTIO_FEATURE_INDIRECT_DESC))return VIRTIO_UNSUPPORTED;
            if(index!=head || d.flags!=VIRTIO_DESC_INDIRECT || (d.address&15) || !d.length || (d.length&15))return VIRTIO_STATE;
            break;
        }
        if(!(d.flags&VIRTIO_DESC_NEXT))break;
        index=d.next;
    }
    *low=mask;*high=mask_high;
    return VIRTIO_OK;
}
static inline enum virtio_status stage_claim(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length,uint64_t mask,uint64_t mask_high)
{
    if((mask&q->claimed) || (mask_high&q->claimed_high) ||
       q->owners[head].token || q->available->index!=q->published_available)return VIRTIO_STATE;
    q->transport=t;q->owners[head].token=token;q->owners[head].mask=mask;q->owners[head].mask_high=mask_high;
    q->owners[head].min_length=min_length;q->owners[head].max_length=max_length;
    q->claimed|=mask;q->claimed_high|=mask_high;q->inflight++;
    q->available->ring[q->next_available++ & q->index_mask]=head;
    return VIRTIO_OK;
}
enum virtio_status virtio_split_stage(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length)
{
    enum virtio_status status=stage_check(q,t,head,token,min_length,max_length);
    if(status!=VIRTIO_OK)return status;
    uint64_t mask,mask_high;
    status=descriptor_mask(q,t,head,&mask,&mask_high);
    if(status!=VIRTIO_OK)return status;
    return stage_claim(q,t,head,token,min_length,max_length,mask,mask_high);
}
enum virtio_status virtio_split_stage_direct64(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length,uint64_t mask)
{
    enum virtio_status status=stage_check(q,t,head,token,min_length,max_length);
    if(status!=VIRTIO_OK)return status;
    if(q->size>64U || (q->size<64U && (mask>>q->size)) || !(mask&(UINT64_C(1)<<head)))return VIRTIO_INVALID;
#if BOAROS_LOCK_DEBUG
    uint64_t actual,high;
    status=descriptor_mask(q,t,head,&actual,&high);
    if(status!=VIRTIO_OK)return status;
    if(high || actual!=mask || (q->descriptors[head].flags&VIRTIO_DESC_INDIRECT))return VIRTIO_STATE;
#endif
    return stage_claim(q,t,head,token,min_length,max_length,mask,0);
}
enum virtio_status virtio_split_stage_single(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length)
{
    enum virtio_status status=stage_check(q,t,head,token,min_length,max_length);
    if(status!=VIRTIO_OK)return status;
    uint64_t mask=head<64U ? (UINT64_C(1)<<head) : 0U;
    uint64_t mask_high=head>=64U ? (UINT64_C(1)<<(head-64U)) : 0U;
#if BOAROS_LOCK_DEBUG
    uint64_t actual,high;
    status=descriptor_mask(q,t,head,&actual,&high);
    if(status!=VIRTIO_OK)return status;
    if(actual!=mask || high!=mask_high || (q->descriptors[head].flags&VIRTIO_DESC_INDIRECT))
        return VIRTIO_STATE;
#endif
    return stage_claim(q,t,head,token,min_length,max_length,mask,mask_high);
}
static void publish_available(struct virtio_split_queue *q)
{
    /* Publish all initialized descriptors and ring entries before the
     * aligned index store makes them visible to the device. */
    arch_dma_barrier();
    q->available->index=q->next_available;
    q->published_available=q->next_available;
}
enum virtio_status virtio_split_enqueue(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t head,void *token,uint32_t min_length,uint32_t max_length)
{
    enum virtio_status status=virtio_split_stage(q,t,head,token,min_length,max_length);
    if(status==VIRTIO_OK)publish_available(q);
    return status;
}
static inline enum virtio_status notify(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t queue,void (*observe)(void *,uint16_t),void *context)
{
    if(!q || !q->size || !t || !t->ops.write)return VIRTIO_INVALID;
    if(q->fault.reason || q->transport!=t || !t->started || t->quiescent)return VIRTIO_STATE;
    if(q->next_available!=q->published_available){
        uint16_t first=q->published_available;
        publish_available(q);
        if(observe)observe(context,first);
    }
    /* Publish the new index before reading the device's suppression hint. */
    arch_dma_barrier();
    if (!(q->used->flags & VIRTIO_USED_NO_NOTIFY))
        t->ops.write(t->context,VIRTIO_REG_QUEUE_NOTIFY,queue);
    return VIRTIO_OK;
}
enum virtio_status virtio_split_notify(struct virtio_split_queue *q,struct virtio_transport *t,uint16_t queue)
{ return notify(q,t,queue,NULL,NULL); }
enum virtio_status virtio_split_notify_observed(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t queue,void (*observe)(void *,uint16_t),void *context)
{ return notify(q,t,queue,observe,context); }
enum virtio_status virtio_split_publish(struct virtio_split_queue *q,struct virtio_transport *t,
    uint16_t queue,uint16_t head,void *token,uint32_t min_length,uint32_t max_length)
{
    enum virtio_status status=virtio_split_enqueue(q,t,head,token,min_length,max_length);
    return status==VIRTIO_OK ? virtio_split_notify(q,t,queue) : status;
}
static enum virtio_status fault(struct virtio_split_queue *q,enum virtio_queue_fault_reason reason,
    uint16_t observed,uint16_t count,uint32_t head,uint32_t length)
{
    q->fault=(struct virtio_queue_fault){reason,observed,count,q->last_used,head,length};
    return VIRTIO_DEVICE;
}
uint16_t virtio_split_completion_index(const struct virtio_split_queue *q)
{
    uint16_t end=q->used->index;
    /* An empty snapshot consumes neither a used entry nor its payload. */
    if (end != q->last_used) arch_dma_barrier();
    return end;
}
enum virtio_status virtio_split_take_before(struct virtio_split_queue *q,uint16_t observed,
    struct virtio_completion *done)
{
    if(!q || !q->size || !done)return VIRTIO_INVALID;
    if(q->fault.reason)return VIRTIO_STATE;
    uint16_t count=(uint16_t)(observed-q->last_used);
    if(count>q->size)return fault(q,VIRTIO_QUEUE_OVERFLOW,observed,count,UINT32_MAX,0);
    if(!count)return VIRTIO_EMPTY;
    struct virtio_used_element item=q->used->ring[q->last_used++ & q->index_mask];
    if(item.id>=q->size || !q->owners[item.id].token)return fault(q,VIRTIO_QUEUE_BAD_HEAD,observed,count,item.id,item.length);
    if(item.length<q->owners[item.id].min_length || item.length>q->owners[item.id].max_length)
        return fault(q,VIRTIO_QUEUE_BAD_LENGTH,observed,count,item.id,item.length);
    *done=(struct virtio_completion){q->owners[item.id].token,item.id,item.length};
    q->claimed&=~q->owners[item.id].mask;q->claimed_high&=~q->owners[item.id].mask_high;q->inflight--;
    q->owners[item.id].token=0;q->owners[item.id].mask=0;q->owners[item.id].mask_high=0;
    return VIRTIO_OK;
}
enum virtio_status virtio_split_take(struct virtio_split_queue *q,struct virtio_completion *done)
{
    if(!q || !q->size || !done)return VIRTIO_INVALID;
    if(q->fault.reason)return VIRTIO_STATE;
    return virtio_split_take_before(q,virtio_split_completion_index(q),done);
}
enum virtio_status virtio_split_reset(struct virtio_split_queue *q,const struct virtio_transport *t)
{
    if(!q || !q->size || !t)return VIRTIO_INVALID;
    if(!t->quiescent || t->started || (q->transport && q->transport!=t))return VIRTIO_STATE;
    memset(q->owners,0,sizeof(q->owners));q->inflight=0;q->claimed=0;q->claimed_high=0;
    q->last_used=0;q->next_available=0;q->published_available=0;
    q->transport=0;q->fault=(struct virtio_queue_fault){0};
    q->available->index=0;q->used->index=0;arch_dma_barrier();return VIRTIO_OK;
}
