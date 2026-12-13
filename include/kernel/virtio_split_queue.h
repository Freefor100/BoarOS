#ifndef BOAROS_KERNEL_VIRTIO_SPLIT_QUEUE_H
#define BOAROS_KERNEL_VIRTIO_SPLIT_QUEUE_H
#include <kernel/virtio_transport.h>
#include <stddef.h>
#define VIRTIO_SPLIT_MAX_SIZE 128U
#define VIRTIO_DESC_NEXT 1U
#define VIRTIO_DESC_WRITE 2U
#define VIRTIO_DESC_INDIRECT 4U
#define VIRTIO_AVAIL_NO_INTERRUPT 1U
#define VIRTIO_USED_NO_NOTIFY 1U
struct virtio_descriptor { uint64_t address; uint32_t length; uint16_t flags,next; };
struct virtio_available_ring {
    uint16_t flags,index,ring[VIRTIO_SPLIT_MAX_SIZE],used_event;
};
struct virtio_used_element { uint32_t id,length; };
struct virtio_used_ring {
    uint16_t flags,index;
    struct virtio_used_element ring[VIRTIO_SPLIT_MAX_SIZE];
    uint16_t available_event;
};
enum virtio_queue_fault_reason {
    VIRTIO_QUEUE_NO_FAULT, VIRTIO_QUEUE_OVERFLOW, VIRTIO_QUEUE_BAD_HEAD, VIRTIO_QUEUE_BAD_LENGTH
};
struct virtio_queue_fault {
    enum virtio_queue_fault_reason reason;
    uint16_t used_index,observed_count,consumed;
    uint32_t head,length;
};
struct virtio_completion { void *token; uint32_t head,length; };
struct virtio_split_queue {
    const struct virtio_transport *transport;
    struct virtio_descriptor *descriptors;
    volatile struct virtio_available_ring *available;
    volatile struct virtio_used_ring *used;
    uint16_t size,last_used,next_available,published_available,inflight,index_mask;
    uint64_t claimed,claimed_high;
    struct { void *token; uint64_t mask,mask_high; uint32_t min_length,max_length; } owners[VIRTIO_SPLIT_MAX_SIZE];
    struct virtio_queue_fault fault;
};
/* Caller serializes publish/take/reset against IRQ. Ring and business buffers are borrowed.
 * Taking a completion returns descriptor ownership, never frees the business token.
 * Abandoning outstanding tokens requires confirmed transport reset first. */
enum virtio_status virtio_split_initialize(struct virtio_split_queue *,void *,size_t,
    uint16_t,uint32_t,uint32_t);
enum virtio_status virtio_split_publish(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,uint16_t,void *,uint32_t,uint32_t);
/* Enqueue publishes one complete chain. Notify once after the caller's wave;
 * completion can already arrive between these operations. */
enum virtio_status virtio_split_enqueue(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,void *,uint32_t,uint32_t);
/* Reserve a descriptor chain without advancing the device-visible index.
 * The caller must publish the staged prefix with notify under the same guard. */
enum virtio_status virtio_split_stage(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,void *,uint32_t,uint32_t);
/* The caller built this direct chain and its exact descriptor mask under the
 * queue lock. Lock diagnostics also compare the mask against the wire chain. */
enum virtio_status virtio_split_stage_direct64(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,void *,uint32_t,uint32_t,uint64_t);
/* Single direct (non-chained, non-indirect) descriptor for queues up to 128 entries. */
enum virtio_status virtio_split_stage_single(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,void *,uint32_t,uint32_t);
enum virtio_status virtio_split_notify(struct virtio_split_queue *,struct virtio_transport *,uint16_t);
/* The observer reads the newly published prefix under the caller's queue
 * guard. It runs before the optional device notification. */
enum virtio_status virtio_split_notify_observed(struct virtio_split_queue *,struct virtio_transport *,
    uint16_t,void (*observe)(void *,uint16_t),void *);
/* Snapshot the device's completed prefix under the same queue guard used
 * to consume it. Entries published later belong to the next snapshot. */
uint16_t virtio_split_completion_index(const struct virtio_split_queue *);
enum virtio_status virtio_split_take_before(struct virtio_split_queue *,uint16_t,
    struct virtio_completion *);
enum virtio_status virtio_split_take(struct virtio_split_queue *,struct virtio_completion *);
enum virtio_status virtio_split_reset(struct virtio_split_queue *,const struct virtio_transport *);
#endif
