#ifndef BOAROS_KERNEL_VIRTIO_NET_H
#define BOAROS_KERNEL_VIRTIO_NET_H
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <kernel/scheduler.h>
#include <kernel/virtio_split_queue.h>
#include <stdint.h>

#define VIRTIO_NET_RX_QUEUE_SIZE 128U
#define VIRTIO_NET_TX_QUEUE_SIZE 64U
#define VIRTIO_NET_TX_RETIRE_SIZE 32U
#define VIRTIO_NET_TX_DEFERRED_SIZE 32U
#define VIRTIO_NET_BUFFERS 64U
#define VIRTIO_NET_RX_BUFFERS 256U
#define VIRTIO_NET_LOAN_LIMIT 128U
#define VIRTIO_NET_BUFFER_SIZE 2048U
#define VIRTIO_NET_TX_SEGMENTS 2U
#define VIRTIO_NET_TX_TABLE_OFFSET 64U

struct virtio_net_frame { void *data; uint32_t size; uint16_t buffer; uint8_t more_ready, lent; };
struct virtio_net_tx_segment { uint64_t physical_address; uint32_t length; };
struct virtio_net_deferred_tx {
    struct virtio_net_tx_segment segments[VIRTIO_NET_TX_SEGMENTS];
    void *owner;
    unsigned count;
};
struct virtio_net_progress {
    uint64_t tx_capacity_generation;
    uint16_t tx_done_count, ready_count, loaned;
    uint8_t configured, link_up, stopping, failed, rx_refill_pending, polling;
};
struct virtio_net_statistics {
    uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes, drops, errors, interrupts;
    uint64_t loan_packets, loan_bytes, loan_peak, copied_packets, copied_bytes;
    uint64_t tx_sg_packets, tx_copy_packets, tx_deferred_peak;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t tx_done_free_count, tx_done_free_ticks, tx_done_free_max;
    uint64_t tx_free_post_count, tx_free_post_ticks, tx_free_post_max;
    uint64_t tx_latency_overflow;
#endif
};
struct virtio_net_device {
    struct virtio_transport transport;
    struct virtio_split_queue split[2];
    struct physical_page_allocator *allocator;
    void *queues, *rx_memory, *tx_memory;
    uint64_t queue_phys, rx_phys, tx_phys, frequency;
    struct kernel_wait_queue progress;
    struct virtio_net_statistics statistics;
    uint64_t tx_time[VIRTIO_NET_BUFFERS];
#if BOAROS_COST_DIAGNOSTICS
    /* 只记录软件收割完成；未使用槽及 reset 撤销不能伪造 DMA 完成样本。 */
    uint64_t tx_done_time[VIRTIO_NET_BUFFERS], tx_free_time[VIRTIO_NET_BUFFERS];
    uint64_t tx_done_valid, tx_free_valid;
#endif
    uint64_t tx_capacity_generation, tx_available, tx_posted;
    uint32_t version, queue_order, buffer_order, rx_buffer_order, irq_source, feature_low;
    uint16_t rx_free[VIRTIO_NET_RX_BUFFERS], rx_ready[VIRTIO_NET_RX_BUFFERS];
    uint16_t tx_pending[VIRTIO_NET_BUFFERS];
    uint16_t rx_head, rx_count, ready_head, ready_count, tx_head, tx_count;
    uint16_t rx_map[VIRTIO_NET_RX_QUEUE_SIZE], tx_map[VIRTIO_NET_TX_QUEUE_SIZE];
    uint8_t tx_oldest, tx_newest;
    uint8_t tx_older[VIRTIO_NET_TX_QUEUE_SIZE], tx_newer[VIRTIO_NET_TX_QUEUE_SIZE];
    uint16_t rx_length[VIRTIO_NET_RX_BUFFERS];
    uint8_t rx_state[VIRTIO_NET_RX_BUFFERS], tx_state[VIRTIO_NET_BUFFERS];
    uint8_t mac[6], link_up, configured, irq_registered, stopping, failed, polling;
    uint8_t parallel_tx, poll_tail;
    uint16_t loaned;
    /* The posted slot owns the payload until hardware completes it. A
     * retired payload reference can outlive that slot's descriptor storage. */
    void *tx_owner[VIRTIO_NET_BUFFERS];
    uint16_t tx_table[VIRTIO_NET_BUFFERS];
    void *tx_retired[VIRTIO_NET_TX_RETIRE_SIZE];
    uint16_t tx_retired_head, tx_retired_count;
    uint16_t tx_done[VIRTIO_NET_BUFFERS];
    uint16_t tx_done_head, tx_done_count;
    /* Accepted scatter/gather frames waiting for a DMA slot. */
    struct virtio_net_deferred_tx tx_deferred[VIRTIO_NET_TX_DEFERRED_SIZE];
    uint16_t tx_deferred_head, tx_deferred_count;
    struct kernel_raw_lock state;
    const char *failure_reason;
    uint32_t failure_queue, failure_id, failure_length;
};
/* init要求新的零初始化对象；stop归还全部owner后，调用方可清零再复用存储。 */
int virtio_net_init(struct virtio_net_device *device,
    const struct virtio_transport *transport, struct physical_page_allocator *allocator,
    uint64_t frequency, uint32_t source);
/* Platform owns device/transport. Network joins its worker and returns loans/
 * TX owners after quiesce, then platform stops device and destroys transport. */
int virtio_net_quiesce(struct virtio_net_device *device);
int virtio_net_stop(struct virtio_net_device *device);
void virtio_net_begin_stop(struct virtio_net_device *device);
struct virtio_net_progress virtio_net_get_progress(struct virtio_net_device *device);
/* Poll service masks queue interrupts for the worker's next bounded turn.
 * Regular service re-arms them and checks for completions before waiting. */
int virtio_net_poll_service(struct virtio_net_device *device);
int virtio_net_service(struct virtio_net_device *device);
uint64_t virtio_net_watchdog_deadline(struct virtio_net_device *device);
int virtio_net_receive(struct virtio_net_device *device, struct virtio_net_frame *frame);
/* Each returned frame owns a separate CPU lease. Process in FIFO order. */
unsigned virtio_net_receive_batch(struct virtio_net_device *device,
    struct virtio_net_frame *frames, unsigned capacity);
/* Same as receive_batch, but pre-lends frames up to VIRTIO_NET_LOAN_LIMIT
 * under the same lock acquisition, marking frame->lent = 1 for lent slots. */
unsigned virtio_net_receive_batch_lend(struct virtio_net_device *device,
    struct virtio_net_frame *frames, unsigned capacity);
unsigned virtio_net_loan_count(const struct virtio_net_device *device);
int virtio_net_lend(struct virtio_net_device *device, unsigned buffer);
void virtio_net_release(struct virtio_net_device *device, unsigned buffer);
/* Return a lease without waking the service thread when a free slot already
 * exists. Failure leaves the lease with the caller. */
int virtio_net_release_quiet(struct virtio_net_device *device, unsigned buffer);
int virtio_net_send(struct virtio_net_device *device, const void *data, uint32_t size);
int virtio_net_send_copy(struct virtio_net_device *device, uint32_t size,
    int (*copy)(const void *, void *, uint32_t), const void *context, int more);
/* Zero-copy TX: hold owner through DMA completion. The bounded admission
 * queue can hold the frame before it has a DMA slot. Needs indirect support. */
int virtio_net_send_segments(struct virtio_net_device *device,
    const struct virtio_net_tx_segment *segments, unsigned count, void *owner, int more);
/* End a producer batch. While polling with outstanding sends, the worker
 * can combine producer tails and publishes them before rearming interrupts. */
void virtio_net_tx_flush(struct virtio_net_device *device);
/* Detach a batch under the device lock, then pass the owner array to the
 * caller outside that lock. Abandon also detaches all accepted TX owners
 * after DMA stopped. */
unsigned virtio_net_tx_release(struct virtio_net_device *device,
    void (*release)(void *const *owners, unsigned count), int abandon);
/* A sender that ran out of slots may reclaim completed slots in a small batch. */
int virtio_net_tx_reclaim(struct virtio_net_device *device,
    void (*release)(void *const *owners, unsigned count));
#endif
