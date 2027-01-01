/* Actual socket/ethernet/lwIP paths. Host heap, clock, callback wait queues and NIC
 * capacity are boundary models; TCP ownership and work queues are production. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <setjmp.h>
#include <kernel/random.h>
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <kernel/wait_internal.h>
#include "lwip/inet_chksum.h"
#include "lwip/tcp.h"
#include "lwip/priv/nd6_priv.h"
#include "lwip/prot/etharp.h"
#include "lwip/prot/iana.h"
static err_t copy_capacity_tcp_writev(struct tcp_pcb *,
    const struct kernel_socket_write_segment *,unsigned,u16_t,u8_t,u16_t *);
static err_t held_completion_tcp_output(struct tcp_pcb *);
#define boaros_lwip_tcp_writev copy_capacity_tcp_writev
#define tcp_output(pcb) held_completion_tcp_output(pcb)
#include "../../net/socket.c"
#undef tcp_output
#undef boaros_lwip_tcp_writev
#include "../../net/ethernet.c"
#include "../../net/net_namespace.c"
#include "../../kernel/pid.c"
#include "../../kernel/namespace.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)
struct kernel_net_namespace *kernel_netns_current(void)
{ return kernel_netns_initial(); }
int kernel_netns_from_fd(struct kernel_task *task,int fd,struct kernel_net_namespace **out)
{ (void)task;(void)fd;(void)out;return -KERNEL_EBADF; }
int kernel_netns_from_pid(int32_t pid,struct kernel_net_namespace **out)
{ (void)pid;(void)out;return -KERNEL_ESRCH; }
/* This fixture attaches a VirtIO interface. The other link backend is not used. */
void kernel_igb_mac_address(const struct kernel_igb_rx *device, uint8_t address[6])
{ (void)device;(void)address;abort(); }
void kernel_igb_tx_flush(struct kernel_igb_rx *device)
{ (void)device;abort(); }
int kernel_igb_tx_copy(struct kernel_igb_rx *device, unsigned length,
    int (*copy)(const void *,void *,uint32_t), const void *context, int more)
{ (void)device;(void)length;(void)copy;(void)context;(void)more;abort(); }

static struct {unsigned references,calls;uint32_t keep;} raw_filter_test,mld_filter_test[2];
static struct {unsigned references,calls;} tcp_train_filter;
static pthread_mutex_t raw_gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t raw_changed=PTHREAD_COND_INITIALIZER;
static unsigned raw_pause,raw_filter_entered,raw_close_waiting,raw_resume;
static _Thread_local unsigned raw_closing_actor;
static struct kernel_socket *accept_binding_probe;
static unsigned accept_binding_changed;
void __wrap_kernel_bpf_program_get(struct kernel_bpf_program *program)
{for(unsigned i=0;i<2;i++)if(program==(void *)&mld_filter_test[i]){mld_filter_test[i].references++;return;}
 if(program==(void *)&tcp_train_filter){tcp_train_filter.references++;return;}
 CHECK(program==(void *)&raw_filter_test);__atomic_fetch_add(&raw_filter_test.references,1,__ATOMIC_RELAXED);}
void __wrap_kernel_bpf_program_put(struct kernel_bpf_program *program)
{for(unsigned i=0;i<2;i++)if(program==(void *)&mld_filter_test[i]){CHECK(mld_filter_test[i].references--);return;}
 if(program==(void *)&tcp_train_filter){CHECK(tcp_train_filter.references--);return;}
 CHECK(program==(void *)&raw_filter_test && __atomic_fetch_sub(&raw_filter_test.references,1,__ATOMIC_RELAXED));}
uint32_t __wrap_kernel_bpf_filter(struct kernel_bpf_program *program,const struct kernel_bpf_packet *packet)
{
    for(unsigned i=0;i<2;i++)if(program==(void *)&mld_filter_test[i]) {
        CHECK(mld_filter_test[i].references && packet->protocol==0x86dd && packet->payload_offset==8 && packet->length==24);
        unsigned char data[16];CHECK(!packet->read(packet->object,8,data,16));
        for(unsigned j=0;j<16;j++)CHECK(data[j]==(unsigned char)((j+8)*13));
        mld_filter_test[i].calls++;return mld_filter_test[i].keep;
    }
    if (program==(void *)&tcp_train_filter) {
        CHECK(tcp_train_filter.references && packet->protocol==0x0800 &&
              packet->payload_offset==TCP_HLEN && packet->length==TCP_HLEN+2);
        tcp_train_filter.calls++;
        return UINT32_MAX;
    }
    CHECK(program==(void *)&raw_filter_test && raw_filter_test.references);
    CHECK(packet->protocol==0x0800 && packet->network_offset==0 && packet->payload_offset==28 && packet->length>=28);
    unsigned char header[20];CHECK(!packet->read(packet->object,0,header,sizeof(header)));
    CHECK(header[0]==0x45 && header[9]==1);
    raw_filter_test.calls++;
    CHECK(!pthread_mutex_lock(&raw_gate));
    if(raw_pause) {
        raw_filter_entered=1;CHECK(!pthread_cond_broadcast(&raw_changed));
        while(!raw_resume)CHECK(!pthread_cond_wait(&raw_changed,&raw_gate));
        raw_pause=0;
    }
    CHECK(!pthread_mutex_unlock(&raw_gate));return raw_filter_test.keep;
}
struct kernel_raw_lock kernel_wait_domain={.rank=KERNEL_RAW_RANK_SCHEDULER,.initialized=KERNEL_RAW_INITIALIZED};
static struct kernel_heap test_heap;
static uint64_t model_pid_bitmap[KERNEL_PID_BITMAP_WORDS(1024)];
static struct kernel_pid_allocator model_pid_numbers;
static struct kernel_pid_registry model_pid_registry={.numbers=&model_pid_numbers,.next_generation=1};
static struct kernel_pid model_pid;
static struct kernel_uid_account model_uid_account={.references=1};
static struct kernel_credentials model_credentials={.effective=KERNEL_CAP_VALID_MASK,.account=&model_uid_account};
struct model_socket_file {
    struct model_socket_file *next;
    struct kernel_socket *socket;
    uint32_t references, flags;
};
static struct model_socket_file *model_socket_files;
static unsigned model_flag_reads;
static unsigned regular_rights_no_graph, ordinary_control_no_graph, graph_acquisitions;
static uint64_t model_nofile_limit=KERNEL_RLIMIT_NOFILE_CAP;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct model_socket_file *target;
    unsigned fail, pause, entered, resume, attempts;
} control_release_probe={.lock=PTHREAD_MUTEX_INITIALIZER,.changed=PTHREAD_COND_INITIALIZER};
static _Thread_local struct kernel_io_context test_context;
_Thread_local uintptr_t network_host_irq = RISCV_SSTATUS_SIE;
_Thread_local unsigned network_host_irq_saves,network_host_irq_restores;
static unsigned scoped_lookup_contract;
static _Thread_local unsigned route_index_lookups;
struct netif *__real_netif_get_by_index(u8_t index);
struct netif *__wrap_netif_get_by_index(u8_t index)
{
    if(scoped_lookup_contract)CHECK(protocol_current_owner()==kernel_io_context_current());
    route_index_lookups++;
    return __real_netif_get_by_index(index);
}
static unsigned heap_allocations,protocol_services,allow_ofd_release,heap_fail_after,heap_fail_again;
static size_t heap_last_allocation_size;
static unsigned space_callbacks;
static _Thread_local unsigned reservation_actor,state_acquires;
static struct kernel_socket *lookup_close_target;
static struct kernel_socket *reset_retry_socket;
static unsigned reset_retry_observations;
static unsigned lookup_close_done;
static struct {
    struct kernel_socket *target,*peer;
    const unsigned char *bytes;
    unsigned length,observed;
} unix_close_name_probe;
static pthread_mutex_t reservation_gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reservation_changed=PTHREAD_COND_INITIALIZER;
static unsigned reservation_first, reservation_second, reservation_release;
static pthread_mutex_t remote_gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t remote_changed=PTHREAD_COND_INITIALIZER;
static unsigned remote_work,remote_done,remote_mode,remote_testing,remote_parked;
#if BOAROS_USER_SMP
static int udp_wire_pause, udp_wire_entered, udp_wire_release;
#endif
static unsigned copy_waiting,copy_release,stop_waiting,stop_done,stop_borrows;
static unsigned batch_waiting,batch_release;
static struct {
    struct kernel_socket *socket;
    unsigned entered, release;
} completion_output;
static struct kernel_socket *remote_socket;
static struct kernel_wait_queue *stop_probe_queue;
static unsigned stop_probe_notified;
static unsigned notify_testing,notify_entered,notify_release,notify_stopping;
static struct kernel_wait_queue notify_queue;
static struct kernel_wait_queue model_work_queue;
static _Thread_local struct kernel_task *remote_task;
static _Thread_local struct remote_waiter {
    struct kernel_socket_write_request *request;
    unsigned notified;
} remote_waiter;
static void reservation_arrive(void)
{
    CHECK(!pthread_mutex_lock(&reservation_gate));
    if(reservation_actor==1) {
        reservation_first=1;CHECK(!pthread_cond_broadcast(&reservation_changed));
        while(!reservation_release)CHECK(!pthread_cond_wait(&reservation_changed,&reservation_gate));
    } else {reservation_second=1;CHECK(!pthread_cond_broadcast(&reservation_changed));}
    CHECK(!pthread_mutex_unlock(&reservation_gate));
}
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *,struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock,struct kernel_raw_guard *guard)
{
    if(lock==&socket_state_lock) {
        state_acquires++;
    }
    if(reservation_actor==2)reservation_arrive();
    __real_kernel_raw_lock_acquire(lock,guard);
    if(lock==&socket_state_lock && reset_retry_socket &&
       reset_retry_socket->work_links[receive_wait.slot].queued) {
        CHECK(reset_retry_socket->receive_retry);
        reset_retry_observations++;
    }
}
uint64_t kernel_cost_clock(void) {return 0;}
struct kernel_cost_tag kernel_cost_capture(void) {return (struct kernel_cost_tag){0};}
void kernel_cost_add_tag(struct kernel_cost_tag tag,enum kernel_cost_metric metric,uint64_t value)
{(void)tag;kernel_cost_add(metric,value);}
struct kernel_cost_scope kernel_cost_enter(enum kernel_cost_metric metric) {return (struct kernel_cost_scope){.metric=metric};}
void kernel_cost_leave(struct kernel_cost_scope *scope) {(void)scope;}
void kernel_cost_raw_lock(struct kernel_cost_tag tag,unsigned rank,uint64_t wait,uint64_t hold)
{(void)tag;(void)rank;(void)wait;(void)hold;}
void kernel_cost_page_metadata(struct kernel_cost_tag tag,uint64_t checked,uint64_t written,uint64_t elapsed)
{(void)tag;(void)checked;(void)written;(void)elapsed;}
void kernel_cost_tcp_input_dequeue(uint64_t queued,uint64_t locking,uint64_t locked,
                                   uint64_t dispatch)
{(void)queued;(void)locking;(void)locked;(void)dispatch;}
void kernel_cost_add_io(unsigned offset,uint64_t value) { (void)offset;(void)value; }
void kernel_console_putc(char byte) { fputc((unsigned char)byte,stderr); }

void kernel_cost_add(enum kernel_cost_metric metric,uint64_t value)
{ if (metric==COST_NETWORK_SERVICE_CALLS) protocol_services+=(unsigned)value; }
static size_t user_remaining = SIZE_MAX;
#if BOAROS_USER_SMP
static _Thread_local struct kernel_socket_read_request *wire_read_pin;
static void (*wire_copy_check)(void);
#endif
static struct kernel_socket *close_during_copy;
static struct kernel_socket *shutdown_during_copy;
static struct kernel_socket *read_shutdown_during_copy;
static struct kernel_socket *unix_credit_copy_probe;
static unsigned unix_credit_copy_observed;
static unsigned heap_live, dma_eligible, nic_full, copy_attempts, copied_packets, segment_attempts, captured_size;
#if BOAROS_USER_SMP
static struct pbuf *parallel_dma[4];
static unsigned parallel_tx_probe, parallel_dma_count;
static unsigned link_flushes, link_deferred;
#endif
static void (*heap_release_once)(void *);
static uint64_t clock_ns = 1000000000ULL;
uint64_t kernel_time_realtime_ns(void) { return clock_ns; }
static unsigned char captured[1536],captured_dad_target[16];
static unsigned captured_dad_packets,captured_router_probes,captured_non_mld_packets;
static unsigned fixed_random;
static uint32_t random_value;

void kernel_assert_can_block(void) {CHECK(!kernel_cpu_current()->raw_locks);}
#if BOAROS_MAX_CPUS > 1
void kernel_assert_service_context(void) {CHECK(!kernel_cpu_current()->logical_id);}
void kernel_cpu_flush_notifications(void) {CHECK(!kernel_cpu_current()->outbound);}
#endif
int kernel_wait_cursor_prepare(struct kernel_wait_queue *queue,struct kernel_wait_cursor *cursor)
{
    CHECK(queue->initialized);
    KERNEL_RAW_SCOPE(guard,&queue->lock);
    if(queue->head) {queue->borrows++;queue->head->references++;*cursor=(struct kernel_wait_cursor){.queue=queue,.node=queue->head};return 1;}
    return 0;
}
int kernel_wait_cursor_prepare_event(struct kernel_wait_queue *queue,struct kernel_wait_cursor *cursor,uint64_t event,struct kernel_task *recipient)
{
    CHECK(!recipient);
    int prepared=kernel_wait_cursor_prepare(queue,cursor);
    if(prepared)cursor->event=event;
    return prepared;
}
int kernel_wait_notification_prepare(struct kernel_wait_queue *queue,
    struct kernel_wait_notification *notification, uint64_t event)
{
    if (!kernel_wait_cursor_prepare_event(queue, &notification->cursor, event, NULL)) return 0;
    notification->queue = queue;
    notification->direct = 0;
    return 1;
}
void kernel_wait_notification_wake(struct kernel_wait_notification *notification)
{
    CHECK(!notification->direct);
    kernel_wait_cursor_wake(&notification->cursor, 1);
    notification->queue = NULL;
}
void kernel_wait_cursor_wake(struct kernel_wait_cursor *cursor,int all)
{
    CHECK(all && cursor->queue->borrows && !kernel_cpu_current()->raw_locks);
    if(cursor->queue==stop_probe_queue)stop_probe_notified++;
    else {
        struct kernel_wait_node *node=cursor->node;
        CHECK(node && node->references);
        while(node) {
            struct kernel_wait_node *next=node->next;
            if(next)next->references++;
            CHECK(node->callback);
            if (!cursor->event || !node->readiness_mask || (node->readiness_mask & cursor->event)) {
                if(node->callback==unix_space_notify)space_callbacks++;
                node->callback(node,KERNEL_WAIT_WOKEN,cursor->event);
            }
            CHECK(node->references);node->references--;node=next;
        }
    }
    if(cursor->queue==stop_probe_queue) {CHECK(cursor->node->references);cursor->node->references--;}
    if(notify_testing && cursor->queue==&notify_queue) {
        CHECK(!pthread_mutex_lock(&remote_gate));
        {KERNEL_RAW_SCOPE(guard,&cursor->queue->lock);cursor->queue->borrows--;}
        CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    } else {KERNEL_RAW_SCOPE(guard,&cursor->queue->lock);cursor->queue->borrows--;}
    *cursor=(struct kernel_wait_cursor){0};
}
void kernel_rwlock_init(struct kernel_rwlock *lock, uint32_t rank, uintptr_t key)
{ *lock=(struct kernel_rwlock){.rank=rank,.key=key}; }
static pthread_mutex_t model_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t model_rights_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t model_unix_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t model_packet_mutex=PTHREAD_MUTEX_INITIALIZER;
static struct kernel_rwlock *packet_test_configuration_lock;
#if BOAROS_USER_SMP
static pthread_mutex_t model_ip_mutex=PTHREAD_MUTEX_INITIALIZER;
static unsigned model_ip_acquisitions;
static pthread_mutex_t model_tcp_mutex[BOAROS_MAX_CPUS-1];
static unsigned model_boot_cpus = 2;
static _Thread_local unsigned model_service_requests;
unsigned kernel_cpu_get_boot_count(void) { return model_boot_cpus; }
int kernel_service_scope_try_local(struct kernel_service_scope *scope)
{ (void)scope; model_service_requests++; return !kernel_cpu_current()->logical_id; }
void kernel_service_scope_begin(struct kernel_service_scope *scope)
{ CHECK(kernel_service_scope_try_local(scope)); }
void kernel_service_scope_end(struct kernel_service_scope *scope) { (void)scope; }
int kernel_lock_held(const struct kernel_rwlock *lock,int write)
{ CHECK(write);return lock->writer==&test_context; }
#endif
static pthread_mutex_t *model_lock(struct kernel_rwlock *lock)
{
    if(lock==&protocol_mutex.lock)return &model_mutex;
    if(lock==&rights_mutex.lock)return &model_rights_mutex;
    if(lock==packet_test_configuration_lock)return &model_packet_mutex;
#if BOAROS_USER_SMP
    if(lock->rank==27)return &model_ip_mutex;
    for (unsigned i=1;i<BOAROS_MAX_CPUS;i++)
        if(lock==&tcp_owner_at(i)->mutex.lock)return &model_tcp_mutex[i-1];
#endif
    CHECK(lock==&unix_control.lock);return &model_unix_mutex;
}
static pthread_mutex_t handshake=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t handshake_changed=PTHREAD_COND_INITIALIZER;
static unsigned competing, waiter_registered, acquired;
static struct kernel_socket *handoff_peer;
static unsigned handoff_bytes;
void kernel_rwlock_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{
    CHECK(!guard->lock);
    if(raw_closing_actor && lock==&protocol_mutex.lock) {
        CHECK(!pthread_mutex_lock(&raw_gate));raw_close_waiting=1;
        CHECK(!pthread_cond_broadcast(&raw_changed) && !pthread_mutex_unlock(&raw_gate));
    }
    if(lock==&rights_mutex.lock) {
        CHECK(!ordinary_control_no_graph);__atomic_fetch_add(&graph_acquisitions,1,__ATOMIC_RELAXED);
    }
    if(competing && lock==&protocol_mutex.lock) {
        CHECK(!pthread_mutex_lock(&handshake)); waiter_registered=1;
        CHECK(!pthread_cond_signal(&handshake_changed)); CHECK(!pthread_mutex_unlock(&handshake));
    }
    CHECK(!pthread_mutex_lock(model_lock(lock))); CHECK(!lock->writer);
    lock->writer=&test_context; *guard=(struct kernel_lock_guard){.lock=lock,.owner=&test_context};
#if BOAROS_USER_SMP
    guard->previous=test_context.locks;test_context.locks=guard;
    if (lock->rank == 27) model_ip_acquisitions++;
#endif
    if(lock==&protocol_mutex.lock)acquired++;
}
int kernel_rwlock_try_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{
    CHECK(!guard->lock);
    if (pthread_mutex_trylock(model_lock(lock))) return 0;
    CHECK(!lock->writer);
    lock->writer=&test_context; *guard=(struct kernel_lock_guard){.lock=lock,.owner=&test_context};
#if BOAROS_USER_SMP
    guard->previous=test_context.locks;test_context.locks=guard;
#endif
    if(lock==&protocol_mutex.lock)acquired++;
    return 1;
}
void kernel_lock_release(struct kernel_lock_guard *guard)
{
    CHECK(guard->lock && guard->owner==&test_context && guard->lock->writer==&test_context);
#if BOAROS_USER_SMP
    CHECK(test_context.locks==guard);test_context.locks=guard->previous;
#endif
    if (handoff_peer && guard->lock==&protocol_mutex.lock) { CHECK(handoff_peer->rx_bytes == handoff_bytes); handoff_peer=NULL; }
    pthread_mutex_t *mutex=model_lock(guard->lock);
    guard->lock->writer=0; guard->lock=0; CHECK(!pthread_mutex_unlock(mutex));
}
static int work_pending_snapshot(void)
{ struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope); int result=kernel_socket_work_pending(); kernel_socket_protocol_leave(&scope); return result; }
struct kernel_io_context *kernel_io_context_current(void) { return &test_context; }
struct kernel_task *kernel_task_current(void) { return remote_task; }
const struct kernel_credentials *kernel_credentials_current(void)
{
    return &model_credentials;
}
uint32_t kernel_credentials_visible_id(const struct kernel_credentials *cred,uint32_t id,int group)
{ (void)cred; (void)group; return id; }
const struct kernel_credentials *kernel_open_file_credentials(const struct kernel_open_file_description *file)
{ (void)file; return &model_credentials; }
uint64_t kernel_open_file_pseudo_identity(const struct kernel_open_file_description *file)
{ return (uintptr_t)file; }
/* The host boundary has one published process identity and one UID account.
 * Ancillary snapshots borrow them with the same reference ownership as tasks. */
int kernel_task_identity_get(int32_t pid,struct kernel_pid **owner)
{
    if(!owner)return -KERNEL_EINVAL;
    *owner=NULL;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_pid *identity=kernel_pid_find(&model_pid_registry,pid?pid:model_pid.number);
    if(!identity)return -KERNEL_ESRCH;
    kernel_pid_get(identity);*owner=identity;return 0;
}
void kernel_task_identity_retain(struct kernel_pid *identity)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    CHECK(identity==&model_pid && identity->references);
    kernel_pid_get(identity);
}
kernel_pid_t kernel_task_identity_user_number(const struct kernel_pid *identity)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    CHECK(!identity || identity==&model_pid);
    return kernel_pid_number_in(identity,&model_pid_registry);
}
void kernel_task_identity_put(struct kernel_pid *identity)
{
    CHECK(identity==&model_pid && identity->references>1);
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);kernel_pid_put(identity);
}
struct kernel_uid_account *kernel_uid_account_get_locked(struct kernel_uid_account *account)
{
    CHECK(account==&model_uid_account && account->references && account->references<UINT64_MAX);
    account->references++;return account;
}
void kernel_uid_account_put(struct kernel_uid_account *account)
{
    CHECK(account==&model_uid_account);
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);CHECK(account->references>1);account->references--;
}
enum kernel_task_status kernel_task_get_rlimit(const struct kernel_task *task,uint32_t resource,
    struct kernel_rlimit64 *limit)
{
    if(task!=kernel_task_current() || resource!=KERNEL_RLIMIT_NOFILE || !limit)
        return KERNEL_TASK_STATUS_INVALID_ARGUMENT;
    *limit=(struct kernel_rlimit64){.current=model_nofile_limit,.maximum=KERNEL_RLIMIT_NOFILE_CAP};
    return KERNEL_TASK_STATUS_OK;
}
int kernel_credentials_capable(const struct kernel_credentials *credentials, unsigned capability)
{ return capability <= KERNEL_CAP_LAST_CAP && (credentials->effective & (UINT64_C(1)<<capability)) != 0; }
enum kernel_signal_status kernel_signal_send_task(struct kernel_task *task, uint32_t signal, kernel_pid_t sender)
{ (void)task; (void)signal; (void)sender; abort(); }
enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *heap, size_t n, size_t size, void **out)
{ CHECK(heap == &test_heap);
  /* Close after unix_lookup pins the listener, before the child is
   * published under the descriptor graph lock. */
  if (lookup_close_target && size==sizeof(struct kernel_socket)) {
      struct kernel_socket *target=lookup_close_target;
      CHECK(target->unix_references==2 && !kernel_cpu_current()->raw_locks);
      lookup_close_target=NULL;
      kernel_socket_destroy(target);
      lookup_close_done++;
  }
  if(accept_binding_probe && size==sizeof(struct kernel_socket)) {
      struct kernel_socket *listener=accept_binding_probe;accept_binding_probe=NULL;
      CHECK(!kernel_socket_set_bound_device(listener,"eth0"));accept_binding_changed++;
  }
  if(heap_fail_after && !--heap_fail_after) {
      heap_fail_after=heap_fail_again;heap_fail_again=0;
      *out=NULL;return KERNEL_HEAP_STATUS_EMPTY;
  }
  *out = calloc(n, size); CHECK(*out); heap_last_allocation_size=n*size; ++heap_live; ++heap_allocations; return KERNEL_HEAP_STATUS_OK; }
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *heap, size_t size, void **out)
{ return kernel_heap_allocate_zeroed(heap, 1, size, out); }
enum kernel_heap_status kernel_heap_allocate_nosleep(struct kernel_heap *heap, size_t size, void **out)
{ return kernel_heap_allocate(heap, size, out); }
void kernel_heap_release(struct kernel_heap *heap, void *allocation)
{
    CHECK(heap == &test_heap && allocation && heap_live);
    if (heap_release_once) {
        void (*interleave)(void *)=heap_release_once;
        heap_release_once=0;
        interleave(allocation);
    }
    --heap_live;
    free(allocation);
}
void kernel_wait_node_init_callback(struct kernel_wait_node *node,
    kernel_wait_callback_fn callback,void *context)
{ CHECK(!node->queue && !node->references);*node=(struct kernel_wait_node){.callback=callback,.context=context}; }
void kernel_wait_queue_add(struct kernel_wait_queue *queue,struct kernel_wait_node *node)
{
    CHECK(queue->initialized && !queue->closed && !node->queue && !node->references);
    node->queue=queue;node->previous=queue->tail;node->sequence=++queue->sequence;
    if(queue->tail)queue->tail->next=node;else queue->head=node;
    queue->tail=node;queue->registrations++;
}
enum kernel_scheduler_status kernel_wait_node_remove_sync(struct kernel_wait_node *node)
{
    CHECK(!kernel_cpu_current()->raw_locks && !node->references);
    if(unix_close_name_probe.target && node==&unix_close_name_probe.target->unix_space) {
        /* Observe close after name removal from the namespace and before the
         * incoming edge transfers its fallback name to the live peer. */
        CHECK(unix_close_name_probe.target->destroying==1 &&
            unix_close_name_probe.peer->peer==unix_close_name_probe.target);
        struct kernel_socket_address address={0};
        CHECK(!kernel_socket_getpeer(unix_close_name_probe.peer,&address));
        CHECK(address.family==KERNEL_SOCKET_AF_UNIX && address.unix_length==unix_close_name_probe.length &&
            !memcmp(address.unix_path,unix_close_name_probe.bytes,address.unix_length));
        kernel_socket_address_release(&address);unix_close_name_probe.observed++;
        unix_close_name_probe.target=NULL;
    }
    struct kernel_wait_queue *queue=node->queue;
    if(queue) {
        CHECK(queue->registrations);
        if(node->previous)node->previous->next=node->next;else queue->head=node->next;
        if(node->next)node->next->previous=node->previous;else queue->tail=node->previous;
        queue->registrations--;node->queue=NULL;node->previous=node->next=NULL;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}
/* Abstract endpoint cases must never fabricate a pathname identity. Real VFS
 * socket inode lookup, permissions and unlink are checked by the VFS suite. */
enum kernel_task_status kernel_task_user_tgid(const struct kernel_task *task,kernel_pid_t *pid)
{ CHECK(task);*pid=model_pid.number;return KERNEL_TASK_STATUS_OK; }
enum kernel_task_status kernel_task_fs_context_borrow(const struct kernel_task *task,
    const struct kernel_fs_context **fs)
{ (void)task;*fs=NULL;return KERNEL_TASK_STATUS_INVALID_ARGUMENT; }
struct kernel_fs_paths kernel_fs_context_snapshot(const struct kernel_fs_context *fs)
{ CHECK(!fs);return (struct kernel_fs_paths){0}; }
void kernel_fs_paths_release(struct kernel_fs_paths *paths)
{ CHECK(!paths->root && !paths->cwd); }
int kernel_vfs_socket_bind_at(struct kernel_vfs_path *start,struct kernel_vfs_path *root,
    const char *path,uint32_t mode,struct kernel_vfs_path **owner,uint32_t umask)
{ (void)start;(void)root;(void)path;(void)mode;(void)umask;CHECK(!*owner);return -KERNEL_ENOENT; }
int kernel_vfs_socket_lookup_at(struct kernel_vfs_path *start,struct kernel_vfs_path *root,
    const char *path,struct kernel_vfs_path **owner)
{ (void)start;(void)root;(void)path;CHECK(!*owner);return -KERNEL_ENOENT; }
struct kernel_vfs_mount *kernel_vfs_path_mount(const struct kernel_vfs_path *path)
{ CHECK(!path);return NULL; }
uint64_t kernel_vfs_path_inode(const struct kernel_vfs_path *path)
{ CHECK(!path);return 0; }
int kernel_vfs_path_release(struct kernel_vfs_path **owner)
{ CHECK(!*owner);return 0; }
void kernel_wait_queue_init(struct kernel_wait_queue *queue)
{ *queue = (struct kernel_wait_queue){.initialized = 1};kernel_raw_lock_init(&queue->lock,KERNEL_RAW_RANK_WAIT_QUEUE); }
enum kernel_scheduler_status kernel_wait_queue_wake_all(struct kernel_wait_queue *queue)
{ CHECK(queue->initialized && !queue->head && !arch_interrupt_is_enabled()); return KERNEL_SCHEDULER_STATUS_OK; }
#if BOAROS_USER_SMP
static struct kernel_wait_queue *detached_wait;
#endif
enum kernel_scheduler_status kernel_wait_queue_close(struct kernel_wait_queue *q)
{
    CHECK(q->initialized && !q->head && !q->registrations);
#if BOAROS_USER_SMP
    if (q==detached_wait) {
        CHECK(!current_tcp_owner() && !kernel_cpu_current()->raw_locks);
        detached_wait=NULL;
    }
#endif
    q->closed=1;
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_queue_destroy(struct kernel_wait_queue *q)
{CHECK(q->closed && !q->head && !q->borrows);*q=(struct kernel_wait_queue){0};return KERNEL_SCHEDULER_STATUS_OK;}
void kernel_wait_backend_quiesce(void)
{
    CHECK(notify_testing && !kernel_cpu_current()->raw_locks);
    CHECK(!pthread_mutex_lock(&remote_gate));notify_stopping=1;
    CHECK(!pthread_cond_broadcast(&remote_changed));
    while(notify_queue.borrows)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
}
enum kernel_scheduler_status kernel_scheduler_yield_current(void)
{ abort(); }
uint64_t kernel_time_monotonic_ns(void) { return clock_ns; }
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t time, uint64_t *out)
{ *out = time; return KERNEL_TIME_STATUS_OK; }
int kernel_random_available(void) { return fixed_random; }
enum kernel_random_status kernel_random_fill(void *buffer, size_t size)
{ CHECK(fixed_random && size==sizeof(random_value));memcpy(buffer,&random_value,size);return KERNEL_RANDOM_STATUS_OK; }

int arch_dma_image_address(uint64_t address, uint64_t size, uint64_t *physical)
{ (void)size; *physical = address; return dma_eligible; }
unsigned virtio_net_loan_count(const struct virtio_net_device *device)
{ return device->loaned; }
void virtio_net_release(struct virtio_net_device *device, unsigned buffer)
{
    CHECK(!kernel_cpu_current()->raw_locks && device->loaned == 2U-buffer);
    CHECK(buffer<2 && !!caller_owns_protocol()==(buffer==1 && !boaros_lwip_parallel_enabled()));
    --device->loaned;
}
int virtio_net_release_quiet(struct virtio_net_device *device, unsigned buffer)
{
    CHECK(kernel_cpu_current()->raw_locks && device->loaned == 1 && buffer == 1);
    if (!device->rx_count) return 0;
    --device->loaned;
    device->rx_count++;
    return 1;
}
int virtio_net_send_segments(struct virtio_net_device *device,
    const struct virtio_net_tx_segment *segments, unsigned count, void *owner, int more)
{
    (void)device; (void)more; CHECK(segments && count && owner); ++segment_attempts;
#if BOAROS_USER_SMP
    if (parallel_tx_probe) {
        if (boaros_lwip_parallel_enabled()) {
            CHECK(current_tcp_owner() && !pthread_mutex_trylock(&model_ip_mutex));
            CHECK(!pthread_mutex_unlock(&model_ip_mutex));
        } else CHECK(caller_owns_protocol());
        if (nic_full) {
            kernel_socket_network_capacity();
            return -KERNEL_EAGAIN;
        }
        CHECK(parallel_dma_count < sizeof(parallel_dma) / sizeof(parallel_dma[0]));
        parallel_dma[parallel_dma_count++] = owner;
        if (more) link_deferred++;
        return 0;
    }
#endif
    return -KERNEL_ENOTSUP;
}
int virtio_net_tx_reclaim(struct virtio_net_device *device,
    void (*release)(void *const *, unsigned))
{ (void)device; (void)release; return 0; }
void virtio_net_tx_flush(struct virtio_net_device *device)
{
    (void)device;
#if BOAROS_USER_SMP
    CHECK(link_deferred);
    link_deferred = 0;
    link_flushes++;
#endif
}
int virtio_net_send_copy(struct virtio_net_device *device, uint32_t size,
    int (*copy)(const void *, void *, uint32_t), const void *context, int more)
{
    (void)device; (void)more; ++copy_attempts;
#if BOAROS_USER_SMP
    if (udp_wire_pause) {
        CHECK(!pthread_mutex_lock(&remote_gate));
        udp_wire_entered=1;
        CHECK(!pthread_cond_broadcast(&remote_changed));
        while (!udp_wire_release) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        CHECK(!pthread_mutex_unlock(&remote_gate));
    }
#endif
    if (nic_full) return -KERNEL_EAGAIN;
    CHECK(size <= sizeof(captured) && copy(context, captured, size));
    captured_size = size;
    unsigned icmp_at=0;
    if(size>54 && captured[12]==0x86 && captured[13]==0xdd) {
        if(captured[20]==58)icmp_at=54;
        else if(size>62 && captured[20]==0 && captured[54]==58 && captured[55]==0)icmp_at=62;
    }
    if(!icmp_at || captured[icmp_at]<130 || captured[icmp_at]>132)captured_non_mld_packets++;
    if(size>=78 && captured[12]==0x86 && captured[13]==0xdd && captured[20]==58 && captured[54]==135 &&
       !memcmp(captured+22,(unsigned char[16]){0},16)) {
        memcpy(captured_dad_target,captured+62,16);captured_dad_packets++;
    }
    if(size>=78 && captured[12]==0x86 && captured[13]==0xdd && captured[20]==58 && captured[54]==135 &&
       !memcmp(captured+62,(unsigned char[16]){0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2},16) &&
       memcmp(captured+22,(unsigned char[16]){0},16))captured_router_probes++;
    ++copied_packets;
    return 0;
}
static int copy_test_frame(const void *source,void *destination,uint32_t size)
{ memcpy(destination,source,size);return 1; }
int virtio_net_send(struct virtio_net_device *device,const void *data,uint32_t size)
{ return virtio_net_send_copy(device,size,copy_test_frame,data,0); }

static struct model_socket_file *model_socket_file(const struct kernel_open_file_description *file)
{
    for(struct model_socket_file *entry=model_socket_files;entry;entry=entry->next)
        if((const void *)entry==(const void *)file)return entry;
    return NULL;
}
static struct kernel_open_file_description *model_socket_file_create(struct kernel_socket *socket)
{
    struct model_socket_file *file=calloc(1,sizeof(*file));CHECK(file);
    file->socket=socket;file->references=1;file->next=model_socket_files;model_socket_files=file;
    if (socket) kernel_socket_attach_file(socket,(void *)file);
    return (void *)file;
}
struct kernel_socket *kernel_open_file_socket(struct kernel_open_file_description *f)
{ struct model_socket_file *file=model_socket_file(f);return file?file->socket:(struct kernel_socket *)(uintptr_t)f; }
uint32_t kernel_open_file_flags(const struct kernel_open_file_description *f)
{
    struct model_socket_file *file = model_socket_file(f);
    CHECK(file);
    model_flag_reads++;
    return file->flags;
}
uint32_t kernel_open_file_references(const struct kernel_open_file_description *description)
{ CHECK(!regular_rights_no_graph);struct model_socket_file *file=model_socket_file(description);CHECK(file);return __atomic_load_n(&file->references,__ATOMIC_ACQUIRE); }
enum kernel_open_file_status kernel_open_file_acquire(struct kernel_open_file_description *f)
{
    struct model_socket_file *file=model_socket_file(f);
    if(file) { uint32_t before=__atomic_fetch_add(&file->references,1,__ATOMIC_RELAXED);CHECK(before && before<UINT32_MAX);return KERNEL_OPEN_FILE_STATUS_OK; }
    CHECK(remote_testing && f==(void *)remote_socket);stop_borrows++;return KERNEL_OPEN_FILE_STATUS_OK;
}
enum kernel_open_file_status kernel_open_file_release(struct kernel_open_file_description **f)
{ CHECK(f && *f);
  struct model_socket_file *file=model_socket_file(*f);
  if(file) {
      if(file==control_release_probe.target) {
          CHECK(__atomic_load_n(&file->references,__ATOMIC_ACQUIRE)==1);
          CHECK(!kernel_cpu_current()->raw_locks);
          /* The production control owner must drop its graph mutex before
           * backend cleanup, including the injected failing last put. */
          CHECK(!pthread_mutex_trylock(&model_rights_mutex));
          CHECK(!pthread_mutex_unlock(&model_rights_mutex));
          CHECK(!pthread_mutex_lock(&control_release_probe.lock));
          control_release_probe.attempts++;
          if(control_release_probe.pause) {
              control_release_probe.entered=1;
              CHECK(!pthread_cond_broadcast(&control_release_probe.changed));
              while(!control_release_probe.resume)
                  CHECK(!pthread_cond_wait(&control_release_probe.changed,&control_release_probe.lock));
          }
          unsigned fail=control_release_probe.fail;
          CHECK(!pthread_mutex_unlock(&control_release_probe.lock));
          /* A failed cleanup retains this exact owner and its reference. */
          if(fail)return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
      }
      *f=NULL;uint32_t before=__atomic_fetch_sub(&file->references,1,__ATOMIC_ACQ_REL);CHECK(before);
      if(file->socket)kernel_socket_rights_changed();
      if(before==1) {
          struct model_socket_file **link=&model_socket_files;while(*link!=file) { CHECK(*link);link=&(*link)->next; }*link=file->next;
          if(file->socket)kernel_socket_destroy(file->socket);
          free(file);
      }
      return KERNEL_OPEN_FILE_STATUS_OK;
  }
  if(stop_borrows && *f==(void *)remote_socket)stop_borrows--;
  else {CHECK(allow_ofd_release);--allow_ofd_release;}
  *f=0;return KERNEL_OPEN_FILE_STATUS_OK; }
enum kernel_task_status kernel_task_socket_write_register(struct kernel_task *t, struct kernel_socket_write_request *r)
{CHECK(remote_testing && t==remote_task && !remote_waiter.request);remote_waiter.request=r;return KERNEL_TASK_STATUS_OK;}
enum kernel_task_status kernel_task_socket_write_clear(struct kernel_task *t, struct kernel_socket_write_request *r)
{CHECK(remote_testing && t==remote_task && remote_waiter.request==r);remote_waiter.request=NULL;return KERNEL_TASK_STATUS_OK;}
enum kernel_task_status kernel_task_socket_read_register(struct kernel_task *t, struct kernel_socket_read_request *r)
{
#if BOAROS_USER_SMP
    if (r->udp_wire_cpu) {
        CHECK(t == remote_task && !wire_read_pin);
        wire_read_pin = r;
        return KERNEL_TASK_STATUS_OK;
    }
#endif
    (void)t;(void)r;CHECK(reservation_actor);reservation_arrive();return KERNEL_TASK_STATUS_OK;
}
enum kernel_task_status kernel_task_socket_read_clear(struct kernel_task *t, struct kernel_socket_read_request *r)
{
#if BOAROS_USER_SMP
    if (r->udp_wire_cpu) {
        CHECK(t == remote_task && wire_read_pin == r);
        wire_read_pin = NULL;
        return KERNEL_TASK_STATUS_OK;
    }
#endif
    (void)t;(void)r;return KERNEL_TASK_STATUS_OK;
}
void kernel_signal_note_syscall_restart(struct kernel_task *t) { (void)t; abort(); }
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *q,uint64_t d,int i,struct kernel_wait_token *t)
{
    (void)d;(void)i;CHECK(q || remote_waiter.request);
    remote_waiter.notified=0;*t=(struct kernel_wait_token){(void *)&remote_waiter,1};
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_prepare_poll(struct kernel_wait_queue *q,uint64_t d,uint32_t mask,struct kernel_wait_token *t)
{
    (void)mask;
    return kernel_wait_prepare(q,d,1,t);
}
enum kernel_scheduler_status kernel_wait_prepare_consumer(struct kernel_wait_queue *q,
    uint64_t d,uint32_t mask,uint32_t consume,struct kernel_wait_token *t)
{
    CHECK(consume == (KERNEL_POLLIN | KERNEL_POLLRDNORM));
    return kernel_wait_prepare_poll(q,d,mask,t);
}
enum kernel_scheduler_status kernel_wait_notify(const struct kernel_wait_token *t,enum kernel_wait_wake_reason reason)
{
    struct remote_waiter *waiter=(void *)t->task;
    CHECK(reason==KERNEL_WAIT_WOKEN && waiter->request && t==&waiter->request->completion &&
          t->generation && !waiter->request->queued && !waiter->notified);
    waiter->notified=1;
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *t,enum kernel_wait_wake_reason *r)
{
    (void)t;CHECK(remote_testing && !kernel_cpu_current()->raw_locks);
    CHECK(remote_mode!=10);
    CHECK(!pthread_mutex_lock(&remote_gate));
    int stopping_actor=!kernel_cpu_current()->logical_id;
    if(stopping_actor) {stop_waiting=1;CHECK(!pthread_cond_broadcast(&remote_changed));}
    else if(remote_mode==9) {remote_parked++;CHECK(!pthread_cond_broadcast(&remote_changed));}
    for(;;) {
        int pending;
        if (stopping_actor) { SOCKET_ENDPOINT(state,remote_socket);pending=remote_socket->active_writes!=NULL; }
        else { SOCKET_STATE(state);pending=!remote_waiter.notified; }
        if(!pending)break;
        CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    }
    CHECK(!pthread_mutex_unlock(&remote_gate));*r=KERNEL_WAIT_WOKEN;return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *t)
{CHECK(remote_testing && t->generation);*t=(struct kernel_wait_token){0};return KERNEL_SCHEDULER_STATUS_OK;}
enum kernel_scheduler_status kernel_wait_park_and_finish(struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    enum kernel_scheduler_status status=kernel_wait_park(token,reason);
    return status ? status : kernel_wait_finish(token);
}
enum kernel_uaccess_status kernel_copy_from_user(struct kernel_mm *m,void *out,uint64_t in,size_t n,size_t *copied)
{
    (void)m;CHECK(!caller_owns_protocol() && !kernel_cpu_current()->raw_locks);*copied=n<user_remaining?n:user_remaining;
    if(unix_credit_copy_probe) {
        CHECK(unix_credit_copy_probe->tx_reserved &&
            !(kernel_socket_poll(unix_credit_copy_probe,NULL)&KERNEL_POLLOUT));
        unix_credit_copy_observed++;
    }
    memcpy(out,(void *)(uintptr_t)in,*copied);
    if(remote_testing && (remote_mode==2 || remote_mode==3)) {
        CHECK(boaros_lwip_parallel_enabled() && kernel_cpu_current()->logical_id==1 &&
            remote_waiter.request && remote_waiter.request->protocol_payload && !remote_waiter.request->operation);
    }
    if(remote_testing && remote_mode==3) {
        CHECK(!pthread_mutex_lock(&remote_gate));copy_waiting=1;
        CHECK(!pthread_cond_broadcast(&remote_changed));
        while(!copy_release)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        CHECK(!pthread_mutex_unlock(&remote_gate));
    }
    if(read_shutdown_during_copy) {
        struct kernel_socket *peer=read_shutdown_during_copy;read_shutdown_during_copy=NULL;
        CHECK(!kernel_socket_shutdown(peer,0));
    }
    if (shutdown_during_copy) {
        struct kernel_socket *peer=shutdown_during_copy;shutdown_during_copy=0;
        CHECK(!kernel_socket_shutdown(peer,1));
    }
    if (close_during_copy) {
        struct kernel_socket *peer=close_during_copy;close_during_copy=0;
        kernel_socket_destroy(peer);
    }
    if(user_remaining!=SIZE_MAX)user_remaining-=*copied;
    return *copied==n?KERNEL_UACCESS_STATUS_OK:KERNEL_UACCESS_STATUS_FAULT;
}

enum kernel_uaccess_status kernel_copy_to_user(struct kernel_mm *m,uint64_t out,const void *in,size_t n,size_t *copied)
{
    (void)m;CHECK(!caller_owns_protocol() && !kernel_cpu_current()->raw_locks);
#if BOAROS_USER_SMP
    if (wire_copy_check) wire_copy_check();
#endif
    *copied=n<user_remaining?n:user_remaining;
    memcpy((void *)(uintptr_t)out,in,*copied);
    if(user_remaining!=SIZE_MAX)user_remaining-=*copied;
    return *copied==n?KERNEL_UACCESS_STATUS_OK:KERNEL_UACCESS_STATUS_FAULT;
}

enum kernel_uaccess_status kernel_uaccess_write_cursor_copy(struct kernel_mm *mm,
    struct kernel_uaccess_write_cursor *pages,uint64_t out,const void *in,size_t count,size_t *copied)
{ (void)pages; return kernel_copy_to_user(mm,out,in,count,copied); }
void kernel_uaccess_write_cursor_finish(struct kernel_uaccess_write_cursor *pages)
{ (void)pages; CHECK(!caller_owns_protocol() && !kernel_cpu_current()->raw_locks); }

/* Host OFDs are boundary objects; exercise the production request ownership path. */
static int write_buffer(struct kernel_socket *socket, const void *data, uint32_t size, uint32_t flags)
{
    struct kernel_open_file_description *pin = (void *)socket;
    if (!kernel_socket_is_tcp(socket)) return kernel_socket_write_packet_buffer(&pin, data, size, flags);
    struct kernel_socket_write_request request = {0};
    kernel_socket_stream_begin(&request, &pin);
    int result = kernel_socket_stream_reserve(&request, size, flags);
    if (result > 0) result = kernel_socket_stream_commit(&request, data, (uint32_t)result, flags);
    kernel_socket_stream_finish(&request);
    return result;
}

static struct kernel_socket_write_request *copy_capacity_output_request;
static unsigned copy_capacity_outputs;
static err_t physical_output(struct netif *interface, struct pbuf *packet, const ip4_addr_t *destination)
{
    (void)destination;
    if(copy_capacity_output_request) {
        CHECK(!kernel_cpu_current()->raw_locks && caller_owns_protocol());
        CHECK(copy_capacity_output_request->result==3 && !copy_capacity_output_request->reserved);
        struct kernel_socket *socket=copy_capacity_output_request->socket;
        SOCKET_ENDPOINT(state,socket);
        CHECK(!socket->tx_reserved && socket->tx_budget==tcp_protocol_budget(socket));
        copy_capacity_outputs++;
    }
    return link_output(interface, packet);
}
static err_t physical_init(struct netif *interface)
{ interface->name[0] = 't'; interface->name[1] = 'e'; interface->mtu = 1500; interface->output = physical_output; return ERR_OK; }

static unsigned char route_frame[128];
static unsigned route_frame_size;
static unsigned route_fragments,route_fragment_bytes,route_df_packets,route_validate_packets;
static err_t route_link_output(struct netif *interface, struct pbuf *packet)
{
    (void)interface;
    route_frame_size = packet->tot_len < sizeof(route_frame) ? packet->tot_len : sizeof(route_frame);
    CHECK(pbuf_copy_partial(packet, route_frame, route_frame_size, 0) == route_frame_size);
    if(route_validate_packets && route_frame_size>=34 && route_frame[12]==8 && !route_frame[13]) {
        unsigned offset=((unsigned)route_frame[20]<<8)|route_frame[21];
        unsigned total=((unsigned)route_frame[16]<<8)|route_frame[17];
        unsigned header=(route_frame[14]&15U)*4U;
        CHECK(header>=20 && header<=60 && route_frame_size>=14+header && !inet_chksum(route_frame+14,header));
        if(offset&0x4000)route_df_packets++;
        if(offset&0x3fff) {
            CHECK(!(offset&0x4000) && total>header);
            route_fragments++;route_fragment_bytes+=total-header;
        }
    }
    return ERR_OK;
}
static err_t route_interface_init(struct netif *interface)
{
    interface->name[0] = 'e'; interface->name[1] = 't'; interface->mtu = 1500;
    interface->hwaddr_len = 6; interface->hwaddr[0] = 2;
    interface->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    interface->output = etharp_output; interface->linkoutput = route_link_output;
    return ERR_OK;
}
static err_t route_link_submit(struct netif *interface,struct pbuf *packet,int more)
{
    (void)more;
    return route_link_output(interface,packet);
}
static void ipv4_route_output(void)
{
    kernel_socket_network_initialize();
    struct netif interface = {0};
    ip4_addr_t local, mask, empty, gateway, remote;
    IP4_ADDR(&local, 10, 77, 0, 2); IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gateway, 10, 77, 0, 1); IP4_ADDR(&remote, 192, 0, 2, 1);
    ip4_addr_set_zero(&empty);
    CHECK(netif_add(&interface, &local, &mask, &empty, NULL, route_interface_init, ip_input));
    netif_set_up(&interface); netif_set_link_up(&interface);
    CHECK(!kernel_socket_default_route(NULL, "eth0", gateway.addr, 0));
    CHECK(ip4_route(&remote) == &interface);
    struct pbuf *packet = pbuf_alloc(PBUF_IP, 20, PBUF_RAM); CHECK(packet);
    memset(packet->payload, 0, 20); ((unsigned char *)packet->payload)[0] = 0x45;
    memcpy((unsigned char *)packet->payload + 16, &remote.addr, 4);
    CHECK(etharp_output(&interface, packet, &remote) == ERR_OK);
    CHECK(route_frame_size >= 42 && route_frame[12] == 8 && route_frame[13] == 6);
    CHECK(!memcmp(route_frame + 38, &gateway.addr, 4));
    const unsigned char gateway_mac[6] = {2, 1, 2, 3, 4, 5};
    unsigned char reply[42] = {0};
    memcpy(reply, interface.hwaddr, 6); memcpy(reply + 6, gateway_mac, 6);
    reply[12] = 8; reply[13] = 6; reply[15] = 1; reply[16] = 8;
    reply[18] = 6; reply[19] = 4; reply[21] = 2;
    memcpy(reply + 22, gateway_mac, 6); memcpy(reply + 28, &gateway.addr, 4);
    memcpy(reply + 32, interface.hwaddr, 6); memcpy(reply + 38, &local.addr, 4);
    struct pbuf *arp = pbuf_alloc(PBUF_RAW, sizeof(reply), PBUF_RAM); CHECK(arp);
    CHECK(pbuf_take(arp, reply, sizeof(reply)) == ERR_OK);
    CHECK(ethernet_input(arp, &interface) == ERR_OK);
    CHECK(route_frame_size >= 34 && !memcmp(route_frame, gateway_mac, 6));
    CHECK(route_frame[12] == 8 && route_frame[13] == 0 && !memcmp(route_frame + 30, &remote.addr, 4));
    CHECK(!kernel_socket_default_route(NULL, "eth0", gateway.addr, 1));
    CHECK(etharp_output(&interface, packet, &remote) == ERR_RTE);

    struct kernel_net_namespace *ns=kernel_netns_initial();
    unsigned index=netif_get_index(&interface);
    struct kernel_ipv4_route_update route={.destination=remote.addr,.gateway=gateway.addr,
        .index=index,.prefix=32};
    CHECK(!kernel_net_ipv4_route_change(ns,&route,IPV4_ROUTE_CREATE,1,&test_heap));
    unsigned before=route_index_lookups;
    CHECK(boaros_netns_ip4_route(0,&remote)==&interface);
    CHECK(route_index_lookups==before+1);
    CHECK(etharp_output(&interface,packet,&remote)==ERR_OK);
    CHECK(route_index_lookups==before+1 && !memcmp(route_frame,gateway_mac,6));
    interface.boaros_link_submit=route_link_submit;
    struct boaros_ipv4_path cached;
    boaros_ipv4_path_resolve(&cached,&interface,&local,&remote,0,BOAROS_IPV4_PMTUDISC_WANT,IP_PROTO_UDP);
    CHECK(cached.generation && !memcmp(&cached.link_destination,gateway_mac,6));
    CHECK(route_index_lookups==before+1);

    netif_set_link_down(&interface);
    CHECK(!boaros_netns_ip4_route(0,&remote));
    netif_set_link_up(&interface);
    CHECK(boaros_netns_ip4_route(0,&remote)==&interface);
    IP4_ADDR(&gateway,10,77,0,3);
    route.gateway=gateway.addr;
    CHECK(!kernel_net_ipv4_route_change(ns,&route,IPV4_ROUTE_REPLACE,1,&test_heap));
    CHECK(etharp_output(&interface,packet,&remote)==ERR_OK);
    CHECK(route_frame[12]==8 && route_frame[13]==6 && !memcmp(route_frame+38,&gateway.addr,4));
    boaros_ipv4_path_resolve(&cached,&interface,&local,&remote,0,BOAROS_IPV4_PMTUDISC_WANT,IP_PROTO_UDP);
    CHECK(!cached.generation);

    struct kernel_ipv4_route_update extra=route;
    unsigned starting_allocations=heap_live;
    for (unsigned i=1;i<KERNEL_IPV4_ROUTE_MAX;i++) {
        extra.destination=lwip_htonl(0x0a800000U+i);
        if (i==16) {
            heap_fail_after=1;
            CHECK(kernel_net_ipv4_route_change(ns,&extra,IPV4_ROUTE_CREATE,1,&test_heap)==-KERNEL_ENOMEM);
            CHECK(!heap_fail_after && heap_live==starting_allocations);
        }
        CHECK(!kernel_net_ipv4_route_change(ns,&extra,IPV4_ROUTE_CREATE,1,&test_heap));
    }
    extra.destination=lwip_htonl(0x0a900000U);
    CHECK(kernel_net_ipv4_route_change(ns,&extra,IPV4_ROUTE_CREATE,1,&test_heap)==-KERNEL_ENOSPC);
    for (unsigned i=1;i<KERNEL_IPV4_ROUTE_MAX;i++) {
        extra.destination=lwip_htonl(0x0a800000U+i);
        CHECK(!kernel_net_ipv4_route_change(ns,&extra,0,0,&test_heap));
    }
    pbuf_free(packet);
    netif_remove(&interface);
    CHECK(!netif_get_by_index((u8_t)index) && !boaros_netns_ip4_route(0,&remote));
    CHECK(!kernel_net_ipv4_route_change(ns,&route,0,0,&test_heap));
    CHECK(!ns->route_heap);
    puts("PASS IPv4 route and ARP share selection, then refresh after link, route and interface changes");
}
static void test_arp_reply(struct netif *netif, const ip4_addr_t *peer, unsigned char last)
{
    struct pbuf *packet = pbuf_alloc(PBUF_RAW, SIZEOF_ETHARP_HDR, PBUF_RAM);
    CHECK(packet);
    struct etharp_hdr *header = packet->payload;
    *header = (struct etharp_hdr){
        .hwtype = PP_HTONS(LWIP_IANA_HWTYPE_ETHERNET), .proto = PP_HTONS(ETHTYPE_IP),
        .hwlen = ETH_HWADDR_LEN, .protolen = sizeof(ip4_addr_t), .opcode = PP_HTONS(ARP_REPLY),
        .shwaddr = {{2, 0, 0, 0, 0, last}}
    };
    IPADDR_WORDALIGNED_COPY_FROM_IP4_ADDR_T(&header->sipaddr, peer);
    IPADDR_WORDALIGNED_COPY_FROM_IP4_ADDR_T(&header->dipaddr, netif_ip4_addr(netif));
    etharp_input(packet, netif);
}

static void redirect_policy(enum kernel_ipv4_redirect_control control,unsigned key,unsigned value)
{
    CHECK(!kernel_netns_ipv4_redirect_control(control,key,1,&value));
}

static void redirect_feedback(struct netif *interface,const struct kernel_socket *socket,
    const ip4_addr_t *sender,const ip4_addr_t *gateway,int valid_checksum)
{
    enum { SIZE=2*IP_HLEN+sizeof(struct icmp_hdr)+sizeof(struct udp_hdr) };
    struct pbuf *p=pbuf_alloc(PBUF_RAW,SIZE,PBUF_RAM);
    CHECK(p);
    memset(p->payload,0,SIZE);
    struct ip_hdr *outer=p->payload;
    struct icmp_hdr *icmp=(void *)(outer+1);
    struct ip_hdr *quote=(void *)(icmp+1);
    struct udp_hdr *transport=(void *)(quote+1);
    ip4_addr_copy(outer->src,*sender);
    ip4_addr_copy(outer->dest,*netif_ip4_addr(interface));
    IPH_VHL_SET(outer,4,5);
    IPH_LEN_SET(outer,lwip_htons(SIZE));
    IPH_TTL_SET(outer,64);
    IPH_PROTO_SET(outer,IP_PROTO_ICMP);
    IPH_CHKSUM_SET(outer,inet_chksum(outer,IP_HLEN));

    icmp->type=ICMP_RD;
    icmp->code=1;
    icmp->data=gateway->addr;
    IPH_VHL_SET(quote,4,5);
    IPH_LEN_SET(quote,lwip_htons(IP_HLEN+sizeof(*transport)+1));
    IPH_PROTO_SET(quote,IP_PROTO_UDP);
    ip4_addr_copy(quote->src,*ip_2_ip4(&socket->udp->local_ip));
    ip4_addr_copy(quote->dest,*ip_2_ip4(&socket->udp->remote_ip));
    transport->src=lwip_htons(socket->udp->local_port);
    transport->dest=lwip_htons(socket->udp->remote_port);
    transport->len=lwip_htons(sizeof(*transport)+1);
    icmp->chksum=inet_chksum(icmp,SIZE-IP_HLEN);
    if (!valid_checksum) icmp->chksum^=1;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(ip4_input(p,interface)==ERR_OK);
    kernel_socket_protocol_leave(&scope);
}

static void redirect_check_output(struct kernel_socket *sender,unsigned char neighbor)
{
    CHECK(write_buffer(sender,"x",1,0)==1);
    CHECK(route_frame_size>=34 && route_frame[12]==8 && route_frame[13]==0 && route_frame[5]==neighbor);
}

static void ipv4_redirect_output(void)
{
    kernel_socket_network_initialize();
    struct netif interface={0};
    ip4_addr_t local,mask,router,alternate,other;
    IP4_ADDR(&local,10,77,0,2);
    IP4_ADDR(&mask,255,255,255,0);
    IP4_ADDR(&router,10,77,0,1);
    IP4_ADDR(&alternate,10,77,0,3);
    IP4_ADDR(&other,10,77,0,4);
    CHECK(netif_add(&interface,&local,&mask,&router,NULL,route_interface_init,ip_input));
    netif_set_up(&interface);
    netif_set_link_up(&interface);
    netif_set_default(&interface);
    interface.boaros_link_submit=route_link_submit;
    test_arp_reply(&interface,&router,1);
    test_arp_reply(&interface,&other,4);
    unsigned key=interface_key(&interface);
    CHECK(key);

    struct kernel_socket_address remote={.family=KERNEL_SOCKET_AF_INET,.bytes={192,0,2,1},.port=23000};
    struct kernel_socket *sender=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&sender));
    CHECK(!kernel_socket_connect(sender,&remote,0));

    redirect_policy(KERNEL_IPV4_ACCEPT_REDIRECTS,0,0);
    redirect_policy(KERNEL_IPV4_ACCEPT_REDIRECTS,key,0);
    test_arp_reply(&interface,&alternate,3);
    redirect_check_output(sender,1);
    redirect_feedback(&interface,sender,&router,&alternate,1);
    redirect_check_output(sender,1);

    redirect_policy(KERNEL_IPV4_ACCEPT_REDIRECTS,key,1);
    redirect_policy(KERNEL_IPV4_SHARED_MEDIA,0,0);
    redirect_policy(KERNEL_IPV4_SHARED_MEDIA,key,0);
    redirect_feedback(&interface,sender,&router,&alternate,1);
    redirect_check_output(sender,1);

    redirect_policy(KERNEL_IPV4_SECURE_REDIRECTS,0,0);
    redirect_policy(KERNEL_IPV4_SECURE_REDIRECTS,key,0);
    redirect_feedback(&interface,sender,&other,&alternate,1);
    redirect_check_output(sender,1);
    redirect_feedback(&interface,sender,&router,&alternate,0);
    redirect_check_output(sender,1);

    redirect_feedback(&interface,sender,&router,&alternate,1);
    redirect_check_output(sender,3);
    struct kernel_ipv4_redirect_snapshot snapshot[KERNEL_IPV4_REDIRECT_MAX];
    CHECK(kernel_netns_redirects_locked(kernel_netns_initial(),snapshot)==1 &&
          snapshot[0].gateway==alternate.addr);
    redirect_feedback(&interface,sender,&router,&other,1);
    redirect_check_output(sender,3);
    clock_ns+=(uint64_t)IPV4_REDIRECT_LIFETIME_MS*1000000;
    boaros_ipv4_redirect_expire();
    redirect_check_output(sender,1);

    int value=-1;
    CHECK(!kernel_socket_set_option(sender,KERNEL_SOCKET_DONTROUTE,1));
    CHECK(!kernel_socket_get_option(sender,KERNEL_SOCKET_DONTROUTE,&value) && value==1);
    CHECK(write_buffer(sender,"x",1,0)==-KERNEL_ENETUNREACH);
    memcpy(remote.bytes,&other.addr,4);
    CHECK(!kernel_socket_connect(sender,&remote,0));
    redirect_check_output(sender,4);
    CHECK(!kernel_socket_set_option(sender,KERNEL_SOCKET_DONTROUTE,0));
    kernel_socket_destroy(sender);
    netif_remove(&interface);
    puts("PASS IPv4 redirects select the actual Ethernet next hop; policy, sender and checksum gate acceptance");
}

static void tcp_ephemeral_ports(void)
{
    static const struct {uint32_t seed;uint16_t occupied,want;} cases[]={
        {0xffff,0,49152},{0xfffe,0,65535},
        {0xffff,49152,49153},{0xfffe,65535,49152}
    };
    kernel_socket_network_initialize();
    for(unsigned connecting=0;connecting<2;connecting++)for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);i++) {
        struct kernel_socket *occupied=NULL,*listener=NULL,*endpoint=NULL,*accepted=NULL;
        struct kernel_socket_address local={.family=KERNEL_SOCKET_AF_INET,.bytes={127,0,0,1}};
        struct kernel_socket_address remote=local;remote.port=23000;
        /* tcp_init resets the PCB context, so seed it before publishing any
         * occupied endpoint or listener that this iteration must retain. */
        fixed_random=1;random_value=cases[i].seed;
        struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
        tcp_init();kernel_socket_protocol_leave(&scope);
        if(cases[i].occupied) {
            CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM, 0,&occupied));
            local.port=cases[i].occupied;CHECK(!kernel_socket_bind(occupied,&local));local.port=0;
        }
        if(connecting) {
            CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM, 0,&listener));
            CHECK(!kernel_socket_bind(listener,&remote) && !kernel_socket_listen(listener,1));
        }
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM, 0,&endpoint));
        if(connecting) {
            int result=kernel_socket_connect(endpoint,&remote,0);
            CHECK(!result || result==-KERNEL_EINPROGRESS);
            for(unsigned turn=0;turn<4;turn++)
                (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
            CHECK(endpoint->connected && !kernel_socket_accept(listener,&accepted,NULL));
        } else CHECK(!kernel_socket_bind(endpoint,&local));
        struct kernel_socket_address actual={0};CHECK(!kernel_socket_getname(endpoint,&actual));
        CHECK(actual.port==cases[i].want && (!occupied || actual.port!=cases[i].occupied));
        fixed_random=0;
        kernel_socket_protocol_enter(&scope);
        if(connecting) {tcp_abort(endpoint->tcp);if(accepted->tcp)tcp_abort(accepted->tcp);}
        kernel_socket_protocol_leave(&scope);
        kernel_socket_destroy(endpoint);
        if(accepted)kernel_socket_destroy(accepted);
        if(listener)kernel_socket_destroy(listener);
        if(occupied)kernel_socket_destroy(occupied);
        for(unsigned turn=0;turn<4;turn++)
            (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
        CHECK(!heap_live && !tcp_bound_pcbs && !tcp_active_pcbs && !tcp_tw_pcbs && !tcp_listen_pcbs.pcbs);
    }
    puts("PASS TCP ephemeral ports: first bind/connect at randomized upper endpoint, last port before wrap, occupied-port skip and exact owner return");
}

static void ipv4_address_shutdown(void)
{
    kernel_socket_network_initialize();
    struct netif interface = {0};
    ip4_addr_t local, mask, empty, changed;
    IP4_ADDR(&local, 10, 77, 0, 2); IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&changed, 10, 77, 0, 3); ip4_addr_set_zero(&empty);
    CHECK(netif_add(&interface, &local, &mask, &empty, NULL, route_interface_init, ip_input));
    netif_set_up(&interface); netif_set_link_up(&interface);
    struct kernel_socket *socket = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &socket));
    socket->connected = 1; socket->tcp->state = ESTABLISHED;
    ip_addr_copy_from_ip4(socket->tcp->local_ip, local);
    IP_ADDR4(&socket->tcp->remote_ip, 10, 77, 0, 1);
    socket->tcp->local_port = 22000; socket->tcp->remote_port = 22001;
    socket->tcp->cwnd = TCP_MSS; socket->tcp->snd_wnd = socket->tcp->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(socket->tcp);
    const char name[16] = "eth0";
    CHECK(!kernel_socket_interface_set_ipv4(NULL, name, 0x8916, changed.addr));
    CHECK(socket->tcp && ip4_addr_eq(ip_2_ip4(&socket->tcp->local_ip), &local));
    struct kernel_socket *survivor = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &survivor));
    survivor->connected = 1; survivor->tcp->state = ESTABLISHED;
    ip_addr_copy_from_ip4(survivor->tcp->local_ip, changed);
    IP_ADDR4(&survivor->tcp->remote_ip, 10, 77, 0, 1);
    survivor->tcp->local_port = 22002; survivor->tcp->remote_port = 22001;
    survivor->tcp->cwnd = TCP_MSS; survivor->tcp->snd_wnd = survivor->tcp->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(survivor->tcp);
    kernel_socket_destroy(socket);
    CHECK(tcp_active_pcbs);
    kernel_socket_network_purge_orphans();
    CHECK(tcp_active_pcbs == survivor->tcp && survivor->tcp->callback_arg == survivor);
    kernel_socket_destroy(survivor);
    kernel_socket_network_purge_orphans();
    netif_set_down(&interface); netif_remove(&interface);
    CHECK(!tcp_active_pcbs);
    puts("PASS address change and device shutdown release prior TCP owners");
}

static void nodelay_pending(unsigned blocked)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device = {0};
    struct kernel_network network = {.device = &device};
    ip4_addr_t local, mask, gateway;
    IP4_ADDR(&local, 10, 77, 0, 2); IP4_ADDR(&mask, 255, 255, 255, 0);
    ip4_addr_set_zero(&gateway);
    CHECK(netif_add(&network.interface, &local, &mask, &gateway, &network, physical_init, ip_input));
    netif_set_up(&network.interface); netif_set_link_up(&network.interface);
    struct kernel_socket *socket = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &socket));
    socket->connected = 1; socket->tcp->state = ESTABLISHED;
    ip_addr_copy_from_ip4(socket->tcp->local_ip, local);
    IP_ADDR4(&socket->tcp->remote_ip, 10, 77, 0, 1);
    socket->tcp->local_port = 22000; socket->tcp->remote_port = 22001;
    socket->tcp->cwnd = TCP_MSS; socket->tcp->snd_wnd = socket->tcp->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(socket->tcp); tcp_bind_netif(socket->tcp, &network.interface);
    {SOCKET_ENDPOINT(state,socket);tcp_publish_capacity_locked(socket);}
    uint64_t frozen = clock_ns;
    CHECK(write_buffer(socket, "a", 1, 0) == 1);
    CHECK(copied_packets == 1 && socket->tcp->unacked && !socket->tcp->unsent);
    CHECK(write_buffer(socket, "b", 1, 0) == 1);
    CHECK(copied_packets == 1 && socket->tcp->unsent);
    CHECK(!kernel_socket_set_option(socket, KERNEL_SOCKET_NODELAY, 0));
    CHECK(copied_packets == 1 && socket->tcp->unsent);
    nic_full = blocked;
    if (blocked==2) {
        struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
        struct tcp_pcb *pcb=socket->tcp;
        struct pbuf *packet=pbuf_alloc(PBUF_RAW,TCP_HLEN,PBUF_RAM);CHECK(packet);
        struct tcp_hdr *hdr=packet->payload;
        *hdr=(struct tcp_hdr){.src=lwip_htons(pcb->remote_port),.dest=lwip_htons(pcb->local_port),
            .seqno=lwip_htonl(pcb->rcv_nxt),.ackno=lwip_htonl(pcb->snd_nxt),.wnd=lwip_htons(TCP_WND)};
        TCPH_HDRLEN_FLAGS_SET(hdr,5,TCP_ACK);
        hdr->chksum=ip_chksum_pseudo(packet,IP_PROTO_TCP,TCP_HLEN,&pcb->remote_ip,&pcb->local_ip);
        struct ip_globals saved=ip_data;
        ip_data.current_iphdr_src=pcb->remote_ip;ip_data.current_iphdr_dest=pcb->local_ip;
        ip_data.current_netif=ip_data.current_input_netif=&network.interface;
        tcp_input(packet,&network.interface);
        ip_data=saved;
        CHECK(!pcb->unacked && !socket->work_links[ready_work.slot].queued);
        kernel_socket_protocol_leave(&scope);
    } else CHECK(!kernel_socket_set_option(socket, KERNEL_SOCKET_NODELAY, 1));
    if (blocked) {
        CHECK(copied_packets == 1 && socket->tcp->unsent);
        CHECK(socket->work_links[nic_wait.slot].queued);
        nic_full = 0; kernel_socket_network_capacity();
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 0, 0});
    }
    CHECK(copied_packets == 2 && !socket->tcp->unsent && clock_ns == frozen);
    CHECK(!kernel_socket_set_option(socket, KERNEL_SOCKET_NODELAY, 1));
    CHECK(copied_packets == 2);
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    tcp_abort(socket->tcp); kernel_socket_destroy(socket);
    netif_remove(&network.interface);
    kernel_socket_protocol_leave(&irq);
    if (blocked==2) puts("PASS input output: NIC retry follows real failure without a speculative ready job or timer");
    else printf("PASS NODELAY pending output and %s without ACK or timer progress\n", blocked ? "NIC capacity retry" : "immediate transmission");
}

static struct {
    struct kernel_socket *socket;
    struct kernel_socket_write_request *request;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned stage,returned,writes;
    uint32_t available;
} copy_capacity_interleave={.lock=PTHREAD_MUTEX_INITIALIZER,.changed=PTHREAD_COND_INITIALIZER};

static void copy_capacity_pause(unsigned stage)
{
    CHECK(!pthread_mutex_lock(&copy_capacity_interleave.lock));
    copy_capacity_interleave.stage=stage;
    CHECK(!pthread_cond_broadcast(&copy_capacity_interleave.changed));
    while(copy_capacity_interleave.returned!=stage)
        CHECK(!pthread_cond_wait(&copy_capacity_interleave.changed,&copy_capacity_interleave.lock));
    CHECK(!pthread_mutex_unlock(&copy_capacity_interleave.lock));
}
/* Another CPU can reserve both before COPY and after the prefix is in the
 * PCB but before the owner publishes its new budget. */
static err_t copy_capacity_tcp_writev(struct tcp_pcb *pcb,
    const struct kernel_socket_write_segment *segments,unsigned count,u16_t size,u8_t flags,u16_t *written)
{
    CHECK(!kernel_cpu_current()->raw_locks && caller_owns_protocol());
    int observe=copy_capacity_interleave.socket && pcb==copy_capacity_interleave.socket->tcp;
    if(observe) {
        CHECK(copy_capacity_interleave.request->reserved==3 && count==3);
        copy_capacity_interleave.writes++;
        copy_capacity_pause(1);
    }
    err_t result=boaros_lwip_tcp_writev(pcb,segments,count,size,flags,written);
    if(observe) {
        CHECK(result==ERR_OK && *written==3 && copy_capacity_interleave.request->reserved==3);
        copy_capacity_pause(2);
    }
    return result;
}
static void *copy_capacity_reserver(void *unused)
{
    (void)unused;kernel_cpu_current()->logical_id=1;
    struct kernel_open_file_description *owner=(void *)copy_capacity_interleave.socket;
    struct kernel_socket_write_request other={0};
    kernel_socket_stream_begin(&other,&owner);
    for(unsigned stage=1;stage<=2;stage++) {
        CHECK(!pthread_mutex_lock(&copy_capacity_interleave.lock));
        while(copy_capacity_interleave.stage!=stage)
            CHECK(!pthread_cond_wait(&copy_capacity_interleave.changed,&copy_capacity_interleave.lock));
        CHECK(!pthread_mutex_unlock(&copy_capacity_interleave.lock));
        if(stage==1) {
            CHECK(kernel_socket_stream_reserve(&other,copy_capacity_interleave.available,0)==(int)copy_capacity_interleave.available);
        }
        CHECK(!(kernel_socket_poll(copy_capacity_interleave.socket,NULL)&KERNEL_POLLOUT));
        {SOCKET_ENDPOINT(state,copy_capacity_interleave.socket);CHECK(!tcp_admission_capacity_locked(copy_capacity_interleave.socket));}
        if(stage==2) {
            kernel_socket_stream_cancel(&other);
            CHECK(kernel_socket_stream_reserve(&other,copy_capacity_interleave.available,0)==(int)copy_capacity_interleave.available);
            CHECK(!(kernel_socket_poll(copy_capacity_interleave.socket,NULL)&KERNEL_POLLOUT));
            kernel_socket_stream_finish(&other);
            CHECK(owner==(void *)copy_capacity_interleave.socket);
        }
        CHECK(!pthread_mutex_lock(&copy_capacity_interleave.lock));copy_capacity_interleave.returned=stage;
        CHECK(!pthread_cond_broadcast(&copy_capacity_interleave.changed) && !pthread_mutex_unlock(&copy_capacity_interleave.lock));
    }
    return NULL;
}
static void copy_capacity_batch(struct kernel_socket_write_request *request)
{
    CHECK(kernel_socket_stream_reserve(request,3,0)==3);
    unsigned before=state_acquires;
    CHECK(kernel_socket_stream_commit(request,"bcd",3,KERNEL_SOCKET_IO_MORE)==3);
    unsigned single=state_acquires-before;
    const struct kernel_socket_write_segment segments[]={{"b",1},{"c",1},{"d",1}};
    CHECK(kernel_socket_stream_reserve(request,3,0)==3);before=state_acquires;
    struct kernel_socket_statistics stats_before, stats_after;
    kernel_socket_get_statistics(&stats_before);
    CHECK(kernel_socket_stream_commitv(request,segments,3,KERNEL_SOCKET_IO_MORE)==3);
    kernel_socket_get_statistics(&stats_after);
    CHECK(stats_after.tcp_write_calls-stats_before.tcp_write_calls==1);
    CHECK(stats_after.tcp_written_bytes-stats_before.tcp_written_bytes==3);
    printf("TCP capacity locks: single=%u split=%u\n",single,state_acquires-before);
    CHECK(state_acquires-before==single);

    struct kernel_open_file_description *held_owner=(void *)request->socket;
    struct kernel_socket_write_request held={0};
    kernel_socket_stream_begin(&held,&held_owner);CHECK(kernel_socket_stream_reserve(&held,1,0)==1);
    CHECK(kernel_socket_stream_reserve(request,3,0)==3);
    copy_capacity_interleave.socket=request->socket;copy_capacity_interleave.request=request;
    {SOCKET_ENDPOINT(state,request->socket);copy_capacity_interleave.available=tcp_admission_capacity_locked(request->socket);}
    CHECK(copy_capacity_interleave.available);
    uint32_t budget=request->socket->tx_budget;
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,copy_capacity_reserver,NULL));
    CHECK(kernel_socket_stream_commitv(request,segments,3,KERNEL_SOCKET_IO_MORE)==3);
    CHECK(!pthread_join(thread,NULL));
    CHECK(copy_capacity_interleave.writes==1 && request->socket->tx_reserved==1);
    CHECK(request->socket->tx_budget==budget-3 && !request->reserved);
    copy_capacity_interleave.socket=NULL;copy_capacity_interleave.request=NULL;
    kernel_socket_stream_finish(&held);CHECK(held_owner==(void *)request->socket && !request->socket->tx_reserved);
}

static void copy_capacity(unsigned eligible, unsigned gather)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    kernel_socket_network_initialize();
    struct virtio_net_device device = {0};
    struct kernel_network network = {.device=&device};
    ip4_addr_t local, mask, gateway;
    IP4_ADDR(&local, 10, 77, 0, 2); IP4_ADDR(&mask, 255, 255, 255, 0); ip4_addr_set_zero(&gateway);
    CHECK(netif_add(&network.interface, &local, &mask, &gateway, &network, physical_init, ip_input));
    netif_set_up(&network.interface); netif_set_link_up(&network.interface);
    struct kernel_socket *socket = NULL;
    CHECK(kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &socket) == 0);
    /* Establish the transport fixture without a simulated remote handshake;
     * all send admission, protocol output and NIC wait routing remain real. */
    socket->connected = 1; socket->tcp->state = ESTABLISHED;
    ip_addr_copy_from_ip4(socket->tcp->local_ip, local);
    IP_ADDR4(&socket->tcp->remote_ip, 10, 77, 0, 1);
    socket->tcp->local_port = 22000; socket->tcp->remote_port = 22001;
    socket->tcp->cwnd = TCP_MSS; socket->tcp->snd_wnd = socket->tcp->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(socket->tcp); tcp_bind_netif(socket->tcp, &network.interface);
    {SOCKET_ENDPOINT(state,socket);tcp_publish_capacity_locked(socket);}
    dma_eligible = eligible; nic_full = 1; copy_attempts = copied_packets = segment_attempts = 0;
    kernel_socket_protocol_leave(&irq);protocol_services=0;
    if (gather) {
        struct kernel_open_file_description *owner=(void *)socket;
        struct kernel_socket_write_request request={0};
        kernel_socket_stream_begin(&request,&owner);
        if(gather==1)copy_capacity_batch(&request);
        unsigned prefix=gather==2?2:5;
        CHECK(kernel_socket_stream_reserve(&request,prefix,0)==(int)prefix);
        CHECK(kernel_socket_stream_commit(&request,"owner",prefix,KERNEL_SOCKET_IO_MORE)==(int)prefix);
        CHECK(!copy_attempts && !segment_attempts && !protocol_services);
        CHECK(!work_pending_snapshot());
        if (gather==2) {
            CHECK(kernel_socket_stream_reserve(&request,3,0)==3);
            copy_capacity_output_request=&request;
            CHECK(kernel_socket_stream_commit(&request,"ner",3,0)==3);
            copy_capacity_output_request=NULL;CHECK(copy_capacity_outputs==1);
            CHECK(copy_attempts==1 && protocol_services==1);
        }
        if (gather==4) {
            CHECK(kernel_socket_stream_reserve(&request,3,0)==3);
            socket->pending_error=-KERNEL_ECONNRESET;
            CHECK(kernel_socket_stream_commit(&request,"ner",3,0)==-KERNEL_ECONNRESET);
            CHECK(socket->pending_error==-KERNEL_ECONNRESET && !socket->tx_reserved);
        }
        if (gather==3) {
            allow_ofd_release=1;kernel_socket_abort_write(&request);
            CHECK(!owner && !allow_ofd_release && !request.pin);
        } else {
            kernel_socket_stream_finish(&request);
            CHECK(owner==(void *)socket && protocol_services==1);
            if (gather==4) {
                CHECK(socket->pending_error==-KERNEL_ECONNRESET);
                CHECK(write_buffer(socket,"next",4,KERNEL_SOCKET_MSG_NOSIGNAL)==-KERNEL_ECONNRESET);
                CHECK(!socket->pending_error && protocol_services==1);
            }
        }
    } else {
        CHECK(write_buffer(socket, "owner", 5, 0) == 5);
        CHECK(protocol_services==1);
    }
    kernel_socket_protocol_enter(&irq);
    CHECK(socket->tcp->unsent && copy_attempts == 1 && segment_attempts == eligible && !copied_packets);
    kernel_socket_protocol_leave(&irq);
    uint64_t generation = pool_generation, before_time = clock_ns;
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 0, 0});
    CHECK(copy_attempts == 1 && !copied_packets);
    nic_full = 0; kernel_socket_network_capacity();
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 0, 0});
    CHECK(copied_packets == 1 && !socket->tcp->unsent);
    CHECK(pool_generation == generation && clock_ns == before_time);
    CHECK(captured_size >= 5 && !memcmp(captured + captured_size - 5, "owner", 5));
    kernel_socket_protocol_enter(&irq);
    tcp_abort(socket->tcp); kernel_socket_destroy(socket);
    netif_remove(&network.interface);
    kernel_socket_protocol_leave(&irq);
    CHECK(!heap_live);
    if (gather) printf("PASS TCP batch %u: bounded output/service calls, retained prefix and NIC-only retry\n",gather);
    else printf("PASS copy fallback %s: NIC capacity alone retries real TCP output\n", eligible ? "no indirect" : "SG unsuitable");
}

static void udp_bind_ownership(void)
{
    struct kernel_socket *v6=NULL,*v4=NULL;
    struct kernel_socket_address any6={.family=KERNEL_SOCKET_AF_INET6,.port=23001};
    struct kernel_socket_address any4={.family=KERNEL_SOCKET_AF_INET,.port=23001};
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET6,SOCKET_DGRAM, 0,&v6));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&v4));
    CHECK(!kernel_socket_bind(v6,&any6));
    CHECK(kernel_socket_bind(v4,&any4)==-KERNEL_EADDRINUSE);
    CHECK(!kernel_socket_set_option(v4,KERNEL_SOCKET_REUSEADDR,1));
    CHECK(kernel_socket_bind(v4,&any4)==-KERNEL_EADDRINUSE);
    CHECK(!kernel_socket_set_option(v6,KERNEL_SOCKET_REUSEADDR,1));
    CHECK(!kernel_socket_bind(v4,&any4));
    kernel_socket_destroy(v6);kernel_socket_destroy(v4);
    v6=NULL;v4=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET6,SOCKET_DGRAM, 0,&v6));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&v4));
    CHECK(!kernel_socket_set_option(v6,KERNEL_SOCKET_V6ONLY,1));
    CHECK(!kernel_socket_bind(v6,&any6) && !kernel_socket_bind(v4,&any4));
    kernel_socket_destroy(v4);kernel_socket_destroy(v6);

    struct kernel_socket *sender=NULL,*receiver=NULL;
    struct kernel_socket_address old={0},unspec={0};
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&sender));
    CHECK(!kernel_socket_connect(sender,&any4,0) && !kernel_socket_getname(sender,&old) && old.port);
    CHECK(!kernel_socket_connect(sender,&unspec,0));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&receiver));
    CHECK(!kernel_socket_bind(receiver,&old));
    CHECK(!kernel_socket_connect(sender,&old,0));
    CHECK(write_buffer(sender,"x",1,0)==1 && receiver->rx_bytes==1 && !sender->rx_bytes);
    kernel_socket_destroy(sender);kernel_socket_destroy(receiver);

    v6=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET6,SOCKET_DGRAM,0,&v6));
    CHECK(!kernel_socket_set_option(v6,KERNEL_SOCKET_BIND_ADDRESS_NO_PORT,1));
    any6.port=0;
    CHECK(!kernel_socket_bind(v6,&any6) && !v6->udp->local_port);
    struct kernel_socket_address mapped={.family=KERNEL_SOCKET_AF_INET6,.port=23501,
        .bytes={[10]=255,255,127,0,0,1}};
    CHECK(!kernel_socket_connect(v6,&mapped,0) && v6->udp->local_port);
    int family;
    CHECK(!kernel_socket_get_option(v6,KERNEL_SOCKET_IPV6_ADDRFORM,&family) && family==KERNEL_SOCKET_AF_INET6);
    CHECK(!kernel_socket_set_option(v6,KERNEL_SOCKET_IPV6_ADDRFORM,KERNEL_SOCKET_AF_INET));
    CHECK(!kernel_socket_getpeer(v6,&old) && old.family==KERNEL_SOCKET_AF_INET && old.port==mapped.port);
    CHECK(old.bytes[0]==127 && old.bytes[3]==1 && !v6->udp->boaros_reuseport_v6);
    CHECK(!kernel_socket_connect(v6,&unspec,0));
    CHECK(IP_IS_V4(&v6->udp->local_ip) && ip_addr_isany(&v6->udp->local_ip) && !v6->udp->local_port);
    kernel_socket_destroy(v6);
}

static void udp_loopback_worker_wake(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    (void)event;
    CHECK(reason==KERNEL_WAIT_WOKEN);
    (*(unsigned *)node->context)++;
}

static void udp_loopback_payload(void)
{
    struct netif *loop=netif_get_loopif();
    for (unsigned ipv6=0;ipv6<2;ipv6++) {
        uint32_t memory=STATS_GET(mem.used);
        struct kernel_socket_address address={.family=ipv6?KERNEL_SOCKET_AF_INET6:KERNEL_SOCKET_AF_INET};
        address.bytes[ipv6?15:3]=1;
        if (!ipv6) address.bytes[0]=127;
        struct kernel_socket *sender=NULL,*receiver=NULL;
        CHECK(!kernel_socket_create(&test_heap,address.family,SOCKET_DGRAM,0,&sender));
        CHECK(!kernel_socket_create(&test_heap,address.family,SOCKET_DGRAM,0,&receiver));
        CHECK(!kernel_socket_bind(receiver,&address) && !kernel_socket_getname(receiver,&address));

        unsigned wakes=0;
        struct kernel_wait_node work_node={.callback=udp_loopback_worker_wake,.context=&wakes};
        struct kernel_wait_queue work;
        kernel_wait_queue_init(&work);work.head=work.tail=&work_node;
        kernel_socket_network_hooks(&work,NULL,NULL,NULL);
        struct pbuf *payloads[2];
        struct kernel_socket_protocol_scope scope;
        kernel_socket_protocol_enter(&scope);
        CHECK(!loop->loop_first);
        for (unsigned i=0;i<2;i++) {
            struct kernel_open_file_description *pin=(void *)sender;
            struct kernel_socket_write_request request={0};
            unsigned length=i?0:3;
            CHECK(!kernel_socket_packet_prepare(&request,&pin,length,0,&address,1,NULL));
            payloads[i]=request.protocol_payload;
            CHECK(kernel_socket_packet_write(&request,NULL,NULL,"udp",NULL,NULL)==(int)length);
            CHECK(pin==(void *)sender && !request.protocol_payload && !receiver->packets_head);
            CHECK(loop->loop_last==payloads[i] && payloads[i]->ref==1);
        }
        CHECK(loop->loop_first==payloads[0] && payloads[0]->next==payloads[1]);
        kernel_socket_protocol_leave(&scope);
        CHECK(kernel_socket_service_pending((struct kernel_socket_service_budget){0,1,0}).packets==1);
        CHECK(receiver->rx_bytes==3 && receiver->packets_head->payload==payloads[0] &&
            loop->loop_first==payloads[1]);
        struct kernel_open_file_description *pin=(void *)sender;
        struct kernel_socket_write_request request={0};
        CHECK(!kernel_socket_packet_prepare(&request,&pin,3,0,&address,1,NULL));
        struct pbuf *fifo_payload=request.protocol_payload;
        CHECK(kernel_socket_packet_write(&request,NULL,NULL,"fifo",NULL,NULL)==3);
        CHECK(receiver->rx_bytes==7 && receiver->packets_head->next->payload==payloads[1] &&
            receiver->packets_tail->payload==fifo_payload && !loop->loop_first);
        CHECK(!payloads[0]->next && !payloads[1]->next && payloads[1]->tot_len==0);
        char data[3];
        CHECK(pbuf_copy_partial(payloads[0],data,sizeof(data),0)==sizeof(data) && !memcmp(data,"udp",3));
        CHECK(wakes==1);

        /* An isolated syscall delivers its own record without waking the
         * worker. Delivery still publishes normal receive readiness. */
        while (receiver->packets_head) {
            struct kernel_open_file_description *read_pin=(void *)receiver;
            struct kernel_socket_read_request read={0};
            int received=kernel_socket_reserve_read(receiver,NULL,&read,&read_pin,sizeof(data),0,NULL);
            CHECK(received>=0 && read.socket==receiver);
            CHECK(kernel_socket_finish_read(&read,0)==(unsigned)received);
        }
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
        unsigned wakes_after_reads=wakes;
        CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(data),0,&address,1,NULL));
        struct pbuf *inline_payload=request.protocol_payload;
        unsigned char *ip_headroom=NULL;
        if (!ipv6) {
            CHECK(!pbuf_add_header(inline_payload,28));
            ip_headroom=inline_payload->payload;
            memset(ip_headroom,0xa5,28);
            CHECK(!pbuf_remove_header(inline_payload,28));
        }
        CHECK(kernel_socket_packet_write(&request,NULL,NULL,"now",NULL,NULL)==sizeof(data));
        CHECK(pin==(void *)sender && receiver->packets_tail->payload==inline_payload);
        CHECK(pbuf_copy_partial(inline_payload,data,sizeof(data),0)==sizeof(data) && !memcmp(data,"now",3));
        CHECK(!loop->loop_first && wakes==wakes_after_reads && (kernel_socket_poll(receiver,NULL)&KERNEL_POLLIN));
        if (ip_headroom) for (unsigned i=0;i<28;i++) CHECK(ip_headroom[i]==0xa5);
        if (!ipv6) {
            uint32_t receive_limit=receiver->rx_limit;
            receiver->rx_limit=8;
            CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(data),0,&address,1,NULL));
            struct pbuf *queued_payload=request.protocol_payload;
            CHECK(!pbuf_add_header(queued_payload,28));
            unsigned char *queued_headroom=queued_payload->payload;
            memset(queued_headroom,0xa5,28);
            CHECK(!pbuf_remove_header(queued_payload,28));
            CHECK(kernel_socket_packet_write(&request,NULL,NULL,"new",NULL,NULL)==sizeof(data));
            CHECK(receiver->packets_head->payload==inline_payload &&
                receiver->packets_tail->payload==queued_payload && !loop->loop_first);
            for (unsigned i=0;i<28;i++) CHECK(queued_headroom[i]==0xa5);
            CHECK(request.progressed & SOCKET_WRITE_RECEIVER_BACKLOG);
            CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(data),0,&address,1,NULL));
            CHECK(kernel_socket_packet_write(&request,NULL,NULL,"drop",NULL,NULL)==sizeof(data));
            CHECK(receiver->packets_tail->payload==queued_payload &&
                !(request.progressed & SOCKET_WRITE_RECEIVER_BACKLOG));
            receiver->rx_limit=receive_limit;
        }
        struct kernel_open_file_description *read_pin=(void *)receiver;
        struct kernel_socket_read_request read={0};
        CHECK(kernel_socket_reserve_read(receiver,NULL,&read,&read_pin,sizeof(data),0,NULL)==sizeof(data));
        kernel_socket_copy_read(&read,0,data,sizeof(data));
        CHECK(kernel_socket_finish_read(&read,0)==sizeof(data) && !memcmp(data,"now",3));
        CHECK((!ipv6 && receiver->udp_retire_pending==1 && receiver->retired_head) ||
            (ipv6 && !receiver->retired_head));
        CHECK(wakes==wakes_after_reads);
        if (!ipv6) {
            CHECK(kernel_socket_reserve_read(receiver,NULL,&read,&read_pin,sizeof(data),0,NULL)==sizeof(data));
            kernel_socket_copy_read(&read,0,data,sizeof(data));
            CHECK(kernel_socket_finish_read(&read,0)==sizeof(data) && !memcmp(data,"new",3));
            CHECK(!receiver->retired_head && !receiver->udp_retire_pending);
        }

        CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(data),0,&address,1,NULL));
        CHECK(kernel_socket_packet_write(&request,NULL,NULL,"end",NULL,NULL)==sizeof(data));
        CHECK(kernel_socket_reserve_read(receiver,NULL,&read,&read_pin,sizeof(data),0,NULL)==sizeof(data));
        CHECK(!pthread_mutex_lock(&model_mutex));
        CHECK(kernel_socket_finish_read(&read,0)==sizeof(data) && receiver->retired_head);
        CHECK(!pthread_mutex_unlock(&model_mutex));
        CHECK(wakes==wakes_after_reads+1);
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
        CHECK(!receiver->retired_head);
        kernel_socket_destroy(sender);kernel_socket_destroy(receiver);
        kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
        CHECK(STATS_GET(mem.used)==memory && !heap_live);
    }
}

static unsigned udp_receive_assist(void *context)
{
    CHECK(protocol_depth==1 && caller_owns_protocol());
    (*(unsigned *)context)++;
    return 0;
}

static void udp_receive_queue(void)
{
    kernel_socket_network_initialize();
    unsigned assists=0;
    struct kernel_wait_queue work;
    kernel_wait_queue_init(&work);
    kernel_socket_network_hooks(&work,NULL,udp_receive_assist,&assists);
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&socket));
    int size;
    CHECK(!kernel_socket_get_option(socket,KERNEL_SOCKET_RCVBUF,&size) && size==(int)UDP_RECEIVE_DEFAULT);
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_RCVBUF,256*1024));
    CHECK(!kernel_socket_get_option(socket,KERNEL_SOCKET_RCVBUF,&size) && size==(int)UDP_RECEIVE_LIMIT);
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_RCVBUF,0));
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    ip_addr_t source;
    IP_ADDR4(&source,192,0,2,2);
    for (unsigned i=0;i<3;i++) {
        struct pbuf *payload=pbuf_alloc(PBUF_RAW,1200,PBUF_RAM);
        CHECK(payload);
        *(unsigned char *)payload->payload=(unsigned char)('a'+i);
        unsigned allocated=heap_allocations;
        udp_received(socket,socket->udp,payload,&source,23001+i);
        CHECK(socket->rx_bytes==1200 && heap_allocations==allocated+(i==0));
    }
    struct pbuf *borrowed=pbuf_alloc(PBUF_RAW,1200+UDP_HLEN,PBUF_RAM);
    CHECK(borrowed);
    borrowed->boaros_udp_rx_borrowed=1;
    CHECK(!socket_udp_ingress_filter(socket->udp,borrowed,NULL,0,NULL,0,UDP_HLEN));
    pbuf_free(borrowed);
    kernel_socket_protocol_leave(&scope);
    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request request={0};
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,1,0,NULL)==1);
    struct kernel_socket_address peer;
    uint32_t length;
    kernel_socket_read_info(&request,&peer,&length);
    CHECK(peer.port==23001 && length==1200);
    char first;
    kernel_socket_copy_read(&request,0,&first,1);
    CHECK(first=='a' && kernel_socket_finish_read(&request,0)==1 && !socket->rx_bytes);
    CHECK(!socket->retired_head && socket->udp_spare_count==1 && assists==1);

    unsigned allocated=heap_allocations;
    kernel_socket_protocol_enter(&scope);
    struct pbuf *payload=pbuf_alloc(PBUF_RAW,0,PBUF_RAM);
    CHECK(payload);
    udp_received(socket,socket->udp,payload,&source,23004);
    kernel_socket_protocol_leave(&scope);
    CHECK(heap_allocations==allocated && socket->rx_bytes==1);
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,0,0,NULL)==0 && request.socket==socket);
    kernel_socket_read_info(&request,&peer,&length);
    CHECK(peer.port==23004 && !length);
    CHECK(!kernel_socket_finish_read(&request,0) && !socket->rx_bytes);
    CHECK(assists==2);

    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_RCVBUF,16384));
    struct virtio_net_device device={.loaned=2};
    struct network_rx loans[2];
    unsigned char body[2]={'x','y'};
    kernel_socket_protocol_enter(&scope);
    for (unsigned i=0;i<2;i++) {
        loans[i]=(struct network_rx){.custom.custom_free_function=rx_free,
            .device=&device,.buffer=i};
        payload=pbuf_alloced_custom(PBUF_RAW,1,PBUF_REF,&loans[i].custom,body+i,1);
        CHECK(payload);
        udp_received(socket,socket->udp,payload,&source,23005);
    }
    kernel_socket_protocol_leave(&scope);
    CHECK(socket->rx_bytes==2);
    for (unsigned i=0;i<2;i++) {
        CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,1,0,NULL)==1);
        kernel_socket_copy_read(&request,0,&first,1);
        CHECK(first==body[i] && kernel_socket_finish_read(&request,0)==1);
        CHECK(device.loaned==1U-i && assists==2U+i);
    }
    kernel_socket_destroy(socket);
    kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
    CHECK(!heap_live && !STATS_GET(mem.used));
}

static int udp_idle_nic(void *context)
{
    (void)context;
    return 1;
}

static void udp_loopback_heap_pressure(void)
{
    /* Idle NIC slots cannot hold a loopback PBUF_RAM. Fill independent
     * queues without running a reader, then make room on one of them. */
    static const unsigned char body[16384]={0xac};
    enum { receivers=8, rounds=9 };
    struct kernel_socket *tx=NULL,*rx[receivers]={0};
    struct kernel_socket_address addr[receivers];
    struct kernel_wait_queue work;
    kernel_wait_queue_init(&work);
    kernel_socket_network_hooks(&work,udp_idle_nic,NULL,NULL);
    uint32_t initial=STATS_GET(mem.used);
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&tx));
    for (unsigned i=0;i<receivers;i++) {
        addr[i]=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_INET,.bytes={127,0,0,1}};
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&rx[i]));
        CHECK(!kernel_socket_bind(rx[i],&addr[i]) && !kernel_socket_getname(rx[i],&addr[i]));
    }
    struct kernel_open_file_description *pin=(void *)tx;
    unsigned handoffs=0;
    for (unsigned n=0;n<rounds;n++) for (unsigned i=0;i<receivers;i++) {
        struct kernel_socket_write_request request={0};
        CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(body),0,&addr[i],1,NULL));
        CHECK(kernel_socket_packet_write(&request,NULL,NULL,body,NULL,NULL)==sizeof(body));
        if (request.progressed & SOCKET_WRITE_RECEIVER_BACKLOG) handoffs++;
    }
    /* No individual queue has reached its high-water mark. Only the last
     * accepted packet should request a handoff; later drops must not spin. */
    CHECK(handoffs==1 && STATS_GET(mem.used)<=MEM_SIZE-68U*1024U);
    struct pbuf *largest=pbuf_alloc(PBUF_TRANSPORT,UDP_MAX_PAYLOAD,PBUF_RAM);
    CHECK(largest && pbuf_free(largest)==1);
    CHECK(rx[0]->rx_bytes && rx[0]->rx_bytes<rounds*sizeof(body));
    uint32_t held=rx[0]->rx_bytes;
    struct kernel_open_file_description *reader=(void *)rx[0];
    struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(rx[0],NULL,&read,&reader,sizeof(body),0,NULL)==sizeof(body));
    unsigned char first=0;
    kernel_socket_copy_read(&read,0,&first,1);
    CHECK(first==body[0] && kernel_socket_finish_read(&read,0)==sizeof(body));
    CHECK(rx[0]->rx_bytes==held-sizeof(body));
    CHECK(!kernel_socket_connect(tx,&addr[0],0));
    CHECK(write_buffer(tx,body,sizeof(body),0)==sizeof(body) && rx[0]->rx_bytes==held);
    for (unsigned i=0;i<receivers;i++) kernel_socket_destroy(rx[i]);
    kernel_socket_destroy(tx);
    kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
    CHECK(STATS_GET(mem.used)==initial && !heap_live);
}

static void udp_final_payload(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *socket=0;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&socket));
    struct kernel_open_file_description *owner=(void *)socket;
    char first[]="alpha",second[]="beta";
    struct kernel_uaccess_iovec iov[]={{(uintptr_t)first,5},{(uintptr_t)second,4}};
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.port=23001,.bytes={127,0,0,1}};
    unsigned before=heap_allocations;
    CHECK(kernel_socket_write_datagram(&owner,(void *)socket,iov,2,9,0,&address, NULL)==9);
    CHECK(owner==(void *)socket && heap_allocations==before);
    uint32_t memory=lwip_stats.mem.used;
    user_remaining=6;
    CHECK(kernel_socket_write_datagram(&owner,(void *)socket,iov,2,9,0,&address, NULL)==-KERNEL_EFAULT);
    CHECK(owner==(void *)socket && lwip_stats.mem.used==memory && !socket->tx_reserved);
    user_remaining=SIZE_MAX;
    kernel_socket_destroy(socket);
    udp_bind_ownership();
    udp_receive_queue();
    udp_loopback_payload();
    udp_loopback_heap_pressure();
    puts("PASS UDP final payload and bind: gather, fault rollback, dual-stack ports and IPv4/IPv6 loopback ownership");
}

static void unix_final_payload(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *sender=0,*receiver=0;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&sender,&receiver));
    struct kernel_open_file_description *owner=(void *)sender;
    char first[]="alpha",second[]="beta";
    struct kernel_uaccess_iovec iov[]={{(uintptr_t)first,5},{(uintptr_t)second,4}};
    struct kernel_uaccess_iov_cursor cursor={iov,2,0,0};
    unsigned before=heap_allocations;
    shutdown_during_copy=receiver;
    CHECK(kernel_socket_write_unix(&owner,(void *)sender,&cursor,9,KERNEL_SOCKET_MSG_DONTWAIT,0, NULL)==9);
    CHECK(!shutdown_during_copy && sender->peer_closed && !receiver->read_closed &&
        owner==(void *)sender && heap_allocations==before+1 && receiver->rx_bytes==9);
    CHECK(!memcmp(receiver->packets_head->data,"alphabeta",9) && !sender->tx_reserved);
    uint64_t charged=sender->unix_memory;
    cursor=(struct kernel_uaccess_iov_cursor){iov,2,0,0};user_remaining=6;
    CHECK(kernel_socket_write_unix(&owner,(void *)sender,&cursor,9,KERNEL_SOCKET_MSG_DONTWAIT,0, NULL)==6);
    CHECK(receiver->packets_tail->length==6 && !memcmp(receiver->packets_tail->data,"alphab",6));
    CHECK(sender->unix_memory>charged && !sender->tx_reserved);user_remaining=SIZE_MAX;
    cursor=(struct kernel_uaccess_iov_cursor){iov,2,0,0};close_during_copy=receiver;
    CHECK(kernel_socket_write_unix(&owner,(void *)sender,&cursor,9,KERNEL_SOCKET_MSG_DONTWAIT,0, NULL)==-KERNEL_EPIPE);
    CHECK(!close_during_copy && owner==(void *)sender && heap_live==1 &&
        !sender->tx_reserved && !sender->unix_memory && !sender->unix_packets && sender->pending_error==-KERNEL_ECONNRESET);
    kernel_socket_destroy(sender);
    puts("PASS UNIX final queue payload: half-close before/during send, gather fill, fault prefix and peer-close reservation rollback");
}

static void unix_stream_packet_boundary(void)
{
    kernel_socket_network_initialize();
    static unsigned char source[32768],received[32768];
    for(unsigned i=0;i<sizeof(source);i++)source[i]=(unsigned char)(i*19U+7U);
    struct kernel_socket *sender=NULL,*receiver=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&sender,&receiver));
    const int sendbuf[]={106496,0,4<<20};
    for(unsigned i=0;i<sizeof(sendbuf)/sizeof(sendbuf[0]);i++) {
        CHECK(!kernel_socket_set_option(sender,KERNEL_SOCKET_SNDBUF,sendbuf[i]));
        uint32_t packet_limit=sender->tx_limit/2U;
        if(packet_limit>32768U)packet_limit=32768U;
        uint32_t payload_limit=packet_limit-(uint32_t)sizeof(struct socket_packet);
        const struct kernel_uaccess_iovec iov[]={{(uintptr_t)source,4093},
            {(uintptr_t)source+4093,sizeof(source)-4093}};
        struct kernel_uaccess_iov_cursor cursor={iov,2,0,0};
        struct kernel_open_file_description *pin=(void *)sender;
        unsigned before=heap_allocations;
        int result=kernel_socket_write_unix(&pin,NULL,&cursor,sizeof(source),KERNEL_SOCKET_MSG_DONTWAIT,NULL, NULL);
        CHECK(result==(int)payload_limit && pin==(void *)sender && heap_allocations==before+1);
        CHECK(heap_last_allocation_size==packet_limit && sender->unix_memory==packet_limit &&
            sender->unix_packets==1 && !sender->tx_reserved && receiver->rx_bytes==payload_limit);
        struct kernel_socket_read_request read={0};pin=(void *)receiver;
        CHECK(kernel_socket_reserve_read(receiver,NULL,&read,&pin,sizeof(received),1, NULL)==result && !pin);
        kernel_socket_copy_read(&read,0,received,payload_limit);
        CHECK(!memcmp(received,source,payload_limit));
        CHECK(kernel_socket_finish_read(&read,0)==payload_limit && pin==(void *)receiver &&
            !sender->unix_memory && !sender->unix_packets && !sender->tx_reserved && !receiver->rx_bytes);
    }
    kernel_socket_destroy(sender);kernel_socket_destroy(receiver);CHECK(!heap_live);
    puts("PASS UNIX stream packet boundary: metadata fits half-sndbuf/32KiB allocation, gather prefix content and sender accounting returned");
}

static void count_udp_readiness(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    CHECK(reason==KERNEL_WAIT_WOKEN && (event & node->readiness_mask));
    (*(unsigned *)node->context)++;
}

static void receive_payload(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *sender=0,*receiver=0;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&sender,&receiver));
    CHECK(write_buffer(sender,"alphabeta",9,0)==9);
    struct kernel_open_file_description *owner=(void *)receiver;
    struct kernel_socket_read_request request={0};
    char first[2]={0},second[7]={0};
    struct kernel_uaccess_iovec iov[]={{(uintptr_t)first,2},{(uintptr_t)second,7}};
    struct kernel_uaccess_iov_cursor cursor={iov,2,0,0};
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,9,0, NULL)==9);
    user_remaining=6;
    CHECK(kernel_socket_read_user(&request,(void *)receiver,&cursor)==-KERNEL_EFAULT);
    kernel_socket_finish_read(&request,1);
    CHECK(receiver->rx_bytes==9 && owner==(void *)receiver);
    cursor=(struct kernel_uaccess_iov_cursor){iov,2,0,0};user_remaining=SIZE_MAX;
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,9,0, NULL)==9);
    CHECK(!kernel_socket_read_user(&request,(void *)receiver,&cursor));
    kernel_socket_finish_read(&request,0);
    CHECK(!memcmp(first,"al",2) && !memcmp(second,"phabeta",7) && !receiver->rx_bytes);
    kernel_socket_destroy(sender);kernel_socket_destroy(receiver);receiver=0;

    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&receiver));
    struct pbuf *head=pbuf_alloc(PBUF_RAW,3,PBUF_RAM),*tail=pbuf_alloc(PBUF_RAW,6,PBUF_RAM);
    CHECK(head && tail && pbuf_take(head,"abc",3)==ERR_OK && pbuf_take(tail,"defghi",6)==ERR_OK);
    pbuf_cat(head,tail);
    ip_addr_t peer;IP_ADDR4(&peer,127,0,0,1);
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);udp_received(receiver,receiver->udp,head,&peer,23001);kernel_socket_protocol_leave(&irq);
    owner=(void *)receiver;cursor=(struct kernel_uaccess_iov_cursor){iov,2,0,0};
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,9,0, NULL)==9);
    user_remaining=6;
    CHECK(kernel_socket_read_user(&request,(void *)receiver,&cursor)==-KERNEL_EFAULT);
    kernel_socket_finish_read(&request,1);user_remaining=SIZE_MAX;
    CHECK(!receiver->rx_bytes && !receiver->packets_head);

    unsigned readable=0,writable=0;
    struct kernel_wait_node reader={0},writer={0};
    kernel_wait_node_init_callback(&reader,count_udp_readiness,&readable);
    kernel_wait_node_init_callback(&writer,count_udp_readiness,&writable);
    reader.readiness_mask=KERNEL_POLLIN;
    writer.readiness_mask=KERNEL_POLLOUT;
    kernel_wait_queue_add(&receiver->wait,&reader);
    kernel_wait_queue_add(&receiver->wait,&writer);
    kernel_socket_protocol_enter(&irq);
    head=pbuf_alloc(PBUF_RAW,1,PBUF_RAM);
    CHECK(head);
    udp_received(receiver,receiver->udp,head,&peer,23001);
    kernel_socket_protocol_leave(&irq);
    CHECK(readable==1 && !writable);
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,1,0,NULL)==1);
    kernel_socket_protocol_enter(&irq);
    tail=pbuf_alloc(PBUF_RAW,1,PBUF_RAM);
    CHECK(tail);
    udp_received(receiver,receiver->udp,tail,&peer,23001);
    kernel_socket_protocol_leave(&irq);
    CHECK(readable==1 && !writable && !kernel_socket_receive_ready(receiver));
    kernel_socket_finish_read(&request,1);
    CHECK(readable==2 && !writable && kernel_socket_receive_ready(receiver));
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,1,0,NULL)==1);
    kernel_socket_finish_read(&request,1);
    CHECK(readable==2 && !writable && !kernel_socket_receive_ready(receiver));
    CHECK(!kernel_wait_node_remove_sync(&reader) && !kernel_wait_node_remove_sync(&writer));
    struct netif wire={.hwaddr_len=6};
    {
        SOCKET_ENDPOINT(state,receiver);
        receiver->rx_bytes=UDP_RECEIVE_DEFAULT;
        CHECK(!udp_receive_admit_locked(receiver,1,&wire));
        receiver->udp_recv_consumed=1;
        CHECK(!udp_receive_admit_locked(receiver,1,netif_get_loopif()));
        CHECK(udp_receive_admit_locked(receiver,1,&wire) && receiver->rx_limit==UDP_RECEIVE_LIMIT);
        receiver->rx_bytes=UDP_RECEIVE_LIMIT;
        CHECK(!udp_receive_admit_locked(receiver,1,&wire));
        receiver->udp_recv_consumed=UDP_RECEIVE_DEFAULT;
        CHECK(udp_receive_admit_locked(receiver,1,&wire) && receiver->rx_limit==UDP_RECEIVE_BURST_LIMIT);
        receiver->rx_bytes=UDP_RECEIVE_BURST_LIMIT;
        CHECK(!udp_receive_admit_locked(receiver,1,&wire));
        receiver->rx_bytes=0;
    }
    kernel_socket_protocol_enter(&irq);
    head=pbuf_alloc(PBUF_RAW,1,PBUF_RAM);
    CHECK(head);
    udp_received(receiver,receiver->udp,head,&peer,23001);
    kernel_socket_protocol_leave(&irq);
    CHECK(kernel_socket_reserve_read(receiver,0,&request,&owner,1,0,NULL)==1);
    kernel_socket_finish_read(&request,1);
    CHECK(receiver->rx_limit==UDP_RECEIVE_DEFAULT && !receiver->udp_recv_consumed);
    CHECK(!kernel_socket_set_option(receiver,KERNEL_SOCKET_RCVBUF,UDP_RECEIVE_DEFAULT/2));
    {
        SOCKET_ENDPOINT(state,receiver);
        receiver->rx_bytes=UDP_RECEIVE_DEFAULT;
        receiver->udp_recv_consumed=UDP_RECEIVE_DEFAULT;
        CHECK(!udp_receive_admit_locked(receiver,1,&wire) && receiver->rx_limit==UDP_RECEIVE_DEFAULT);
        receiver->rx_bytes=0;
    }
    kernel_socket_destroy(receiver);
    puts("PASS direct receive: multi-iovec, chained pbuf, STREAM fault replay, UDP fault discard and readiness handoff");
}

static void connected_pair(struct kernel_socket **listener, struct kernel_socket **client, struct kernel_socket **server)
{
    struct kernel_socket_address address = {.family = KERNEL_SOCKET_AF_INET, .bytes = {127, 0, 0, 1}};
    CHECK(kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, listener) == 0);
    CHECK(kernel_socket_bind(*listener, &address) == 0 && kernel_socket_listen(*listener, 4) == 0);
    CHECK(kernel_socket_getname(*listener, &address) == 0);
    CHECK(kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, client) == 0);
    int result = kernel_socket_connect(*client, &address, 0);
    CHECK(result == 0 || result == -KERNEL_EINPROGRESS);
    for (unsigned i = 0; i < 8 && !(*client)->connected; ++i)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 8, 0});
    CHECK((*client)->connected && kernel_socket_accept(*listener, server, NULL) == 0);
}

static void tcp_nonblocking_connect(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_address address = {.family = KERNEL_SOCKET_AF_INET, .bytes = {127, 0, 0, 1}};
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &listener));
    CHECK(!kernel_socket_bind(listener, &address) && !kernel_socket_listen(listener, 640));
    struct tcp_pcb_listen *list=(struct tcp_pcb_listen *)listener->tcp;
    CHECK(list->backlog==640);
    struct kernel_socket_protocol_scope pending_scope;
    kernel_socket_protocol_enter(&pending_scope);
    struct tcp_pcb *waiting=calloc(256,sizeof(*waiting));
    CHECK(waiting);
    for (unsigned i=0;i<256;i++) {
        waiting[i].listener=list;
        tcp_backlog_delayed(&waiting[i]);
    }
    CHECK(list->accepts_pending==256);
    kernel_socket_protocol_leave(&pending_scope);
    CHECK(!kernel_socket_listen(listener,4));
    CHECK(list->backlog==4 && list->accepts_pending==256);
    kernel_socket_protocol_enter(&pending_scope);
    for (unsigned i=0;i<256;i++) tcp_backlog_accepted(&waiting[i]);
    kernel_socket_protocol_leave(&pending_scope);
    free(waiting);
    CHECK(!list->accepts_pending);
    CHECK(!kernel_socket_listen(listener,8192) && list->backlog==4096);
    CHECK(!kernel_socket_getname(listener, &address));

    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &client));
    int result = kernel_socket_connect(client, &address, 1);
    CHECK(!kernel_socket_connection_result(client));
    CHECK(result == 0);
    CHECK(kernel_socket_connect(client, &address, 1) == -KERNEL_EISCONN);
    struct kernel_socket *other_listener=NULL, *other_sender=NULL, *other_receiver=NULL;
    connected_pair(&other_listener,&other_sender,&other_receiver);
    CHECK(write_buffer(other_sender,"x",1,KERNEL_SOCKET_MSG_MORE)==1);
    socket_schedule(other_sender,SOCKET_WORK_OUTPUT | SOCKET_WORK_PUSH);
    CHECK(other_sender->work_links[ready_work.slot].queued);
    CHECK(!kernel_socket_accept(listener, &server, NULL));
    CHECK(other_sender->work_links[ready_work.slot].queued);
    kernel_socket_destroy(other_sender);
    kernel_socket_destroy(other_receiver);
    kernel_socket_destroy(other_listener);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    for (unsigned i=0;i<4;i++)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 8, 0});
    client = server = NULL;

    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &client));
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(kernel_socket_connect(client, &address, 1) == -KERNEL_EINPROGRESS);
    CHECK(kernel_socket_connection_result(client) == -KERNEL_EINPROGRESS);
    CHECK(kernel_socket_connect(client, &address, 1) == -KERNEL_EALREADY);
    CHECK(netif_poll_budget(loopback_netif(), 2) == 2);
    CHECK(!kernel_socket_connection_result(client));
    CHECK(kernel_socket_poll(client, NULL) & KERNEL_POLLOUT);
    CHECK(client->tx_budget && !client->work_flags);
    kernel_socket_protocol_leave(&scope);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8, 8, 0});
    CHECK(!kernel_socket_connection_result(client));
    CHECK(!kernel_socket_accept(listener, &server, NULL));
    struct kernel_socket_address reset={0};
    uint64_t previous=client->disconnects;
    struct kernel_socket_address previous_name,disconnected_name;
    CHECK(!kernel_socket_getname(client,&previous_name));
    CHECK(!kernel_socket_connect(client,&reset,0));
    CHECK(!kernel_socket_getname(client,&disconnected_name));
    CHECK(previous_name.port && previous_name.port==disconnected_name.port && !disconnected_name.bytes[0]);
    CHECK(!client->connected && !client->connecting && client->tcp->state==CLOSED);
    CHECK(kernel_socket_wait_connected(client,0,previous)==-KERNEL_EPIPE);
    int reset_error;
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_ERROR,&reset_error) && reset_error==KERNEL_ECONNRESET);
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_ERROR,&reset_error) && !reset_error);
    kernel_socket_destroy(server);
    server=NULL;
    struct kernel_socket_address bound={.family=KERNEL_SOCKET_AF_INET,.port=44523,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_bind(client,&bound));
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_KEEPALIVE,1));
    uint64_t next=0;
    result=kernel_socket_connect_tracked(client,&address,1,&next);
    CHECK(!result || result==-KERNEL_EINPROGRESS);
    for (unsigned i=0;i<8 && !client->connected;i++)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,0});
    CHECK(client->connected && !kernel_socket_accept(listener,&server,NULL));
    CHECK(next!=previous && kernel_socket_wait_connected(client,0,previous)==-KERNEL_EPIPE);
    CHECK(!kernel_socket_wait_connected(client,0,next));
    CHECK(!kernel_socket_connect(client,&reset,0));
    CHECK(client->tcp->local_port==bound.port && ip_get_option(client->tcp,SOF_KEEPALIVE));
    CHECK(kernel_socket_bind(client,&bound)==-KERNEL_EINVAL);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);

    client = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &client));
    CHECK(kernel_socket_connect(client, &address, 1) == -KERNEL_EINPROGRESS);
    CHECK(kernel_socket_poll(client, NULL) & KERNEL_POLLERR);
    int error;
    CHECK(!kernel_socket_get_option(client, KERNEL_SOCKET_ERROR, &error) && error == KERNEL_ECONNREFUSED);
    CHECK(!kernel_socket_get_option(client, KERNEL_SOCKET_ERROR, &error) && error == 0);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_KEEPALIVE,1));
    CHECK(!kernel_socket_connect(client,&reset,0));
    CHECK(client->tcp && ip_get_option(client->tcp,SOF_KEEPALIVE));
    kernel_socket_destroy(client);
    kernel_socket_network_purge_orphans();
    CHECK(!heap_live);
    puts("PASS nonblocking TCP connect: synchronous success, pending handshake, and SO_ERROR refusal");
}

static unsigned inline_receive_calls, inline_receive_target, inline_receive_count;
static unsigned inline_receive_credit(void *context)
{
    CHECK(caller_owns_protocol() && !kernel_cpu_current()->raw_locks);
    struct kernel_socket *client = context;
    SOCKET_ENDPOINT(state,client);
    CHECK(!tcp_admission_capacity_locked(client));
    if (++inline_receive_calls == inline_receive_target) {
        tcp_publish_capacity_locked(client);
        CHECK(tcp_admission_capacity_locked(client));
    }
    return inline_receive_count;
}

static void tcp_receive_before_wait_contract(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    connected_pair(&listener, &client, &server);
    struct kernel_wait_queue queue;
    kernel_wait_queue_init(&queue);
    kernel_socket_network_hooks(&queue, NULL, inline_receive_credit, client);
    inline_receive_target = 2;
    inline_receive_count = KERNEL_NETWORK_RECEIVE_BATCH;
    client->tx_budget = 0;
    CHECK(kernel_socket_wait_ready(client, KERNEL_POLLOUT, 0, KERNEL_SOCKET_MSG_DONTWAIT) == -KERNEL_EAGAIN);
    CHECK(!inline_receive_calls);
    CHECK(!kernel_socket_wait_ready(client, KERNEL_POLLOUT, 0, 0));
    CHECK(inline_receive_calls == 2);
    CHECK(!kernel_socket_wait_ready(client, KERNEL_POLLOUT, 0, 0));
    CHECK(inline_receive_calls == 2);
    client->tx_budget = 0;
    inline_receive_calls = 0;
    inline_receive_target = 0;
    socket_receive_before_wait(client);
    CHECK(inline_receive_calls == 4 && !client->tx_budget);
    inline_receive_calls = 0;
    inline_receive_count = 1;
    socket_receive_before_wait(client);
    CHECK(inline_receive_calls == 1 && !client->tx_budget);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    tcp_abandon(client->tcp, 0);
    tcp_abandon(server->tcp, 0);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_network_hooks(NULL, NULL, NULL, NULL);
    kernel_socket_destroy(client);
    kernel_socket_destroy(server);
    kernel_socket_destroy(listener);
    CHECK(!heap_live);
    puts("PASS single-CPU blocked TCP sender stops at returned credit or the receive budget");
}

#if BOAROS_USER_SMP
/* Start the secondary context without a scheduler thread so the test can
 * choose exactly when it drains each queued input packet. */
static struct socket_tcp_owner *tcp_lookup_test_start(void)
{
    struct socket_tcp_owner *owner=tcp_owner_at(1);
    owner->index=1;
    kernel_raw_lock_init(&owner->ingress,KERNEL_RAW_RANK_OBJECT+1);
    kernel_wait_queue_init(&owner->work);
    kernel_mutex_init(&owner->mutex,26,(uintptr_t)&owner->mutex);
    boaros_lwip_tcp_context_init(&owner->context);
    tcp_owner_count=1;
    return owner;
}

static struct pbuf *tcp_lookup_test_packet(const struct tcp_pcb *, struct netif *);
static void tcp_lookup_test_dispatch(struct pbuf *, struct netif *, const struct tcp_pcb *);
static void tcp_lookup_test_drain(struct socket_tcp_owner *);

static void tcp_inline_ack_ready(struct kernel_wait_node *node, uint32_t reason, uint64_t event)
{
    CHECK(reason == KERNEL_WAIT_WOKEN && !current_tcp_owner());
    CHECK(!node->readiness_mask || (event & node->readiness_mask));
    CHECK(!pthread_mutex_trylock(&model_ip_mutex));
    CHECK(!pthread_mutex_unlock(&model_ip_mutex));
    (*(unsigned *)node->context)++;
}

static unsigned physically_acked_callbacks, physically_acked_bytes;
static err_t count_physical_acks(void *context, struct tcp_pcb *pcb, u16_t credit)
{
    physically_acked_callbacks++;
    physically_acked_bytes += credit;
    return tcp_data_sent(context,pcb,credit);
}

static void tcp_resolved_output_contract(int serial)
{
    if (serial) model_boot_cpus = 1;
    kernel_socket_network_initialize();
    struct socket_tcp_owner *owner = serial ? NULL : tcp_lookup_test_start();
    struct virtio_net_device device = {.mac = {2, 0, 0, 0, 0, 2}};
    struct kernel_network network = {.device = &device};
    struct netif *netif = &network.interface;
    struct kernel_socket_protocol_scope scope;
    ip4_addr_t local, mask, peer, gateway = {0};
    IP4_ADDR(&local, 10, 77, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&peer, 10, 77, 0, 1);
    kernel_socket_protocol_enter(&scope);
    CHECK(netif_add(netif, &local, &mask, &gateway, &network, interface_init, ip_input));
    netif_set_up(netif);
    netif_set_link_up(netif);
    test_arp_reply(netif, &peer, 1);
    struct kernel_socket *socket = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &socket));
    struct tcp_pcb *pcb = socket->tcp;
    socket->connected = 1;
    pcb->state = ESTABLISHED;
    ip_addr_copy_from_ip4(pcb->local_ip, local);
    ip_addr_copy_from_ip4(pcb->remote_ip, peer);
    pcb->local_port = 22000;
    pcb->remote_port = 22001;
    pcb->cwnd = pcb->snd_wnd = pcb->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(pcb);
    if (owner) CHECK(tcp_promote(socket, &scope));
    kernel_socket_protocol_leave(&scope);

    if (owner) CHECK(tcp_owner_lock(&scope, owner, 0));
    else kernel_socket_protocol_enter(&scope);
    parallel_tx_probe = dma_eligible = 1;
    CHECK(tcp_send_empty_ack(pcb) == ERR_OK && parallel_dma_count == 1);
    CHECK(pcb->boaros_path4.generation);
    unsigned ack_locks = model_ip_acquisitions;
    CHECK(tcp_send_empty_ack(pcb) == ERR_OK && parallel_dma_count == 2);
    CHECK(model_ip_acquisitions == ack_locks && !link_flushes);
    for (unsigned i = 0; i < parallel_dma_count; i++) {
        struct pbuf *frame = parallel_dma[i];
        struct tcp_hdr header;
        CHECK(frame->ref == 1 && frame->tot_len == SIZEOF_ETH_HDR + IP_HLEN + TCP_HLEN);
        CHECK(((const struct eth_hdr *)frame->payload)->dest.addr[5] == 1);
        CHECK(pbuf_copy_partial(frame, &header, TCP_HLEN, SIZEOF_ETH_HDR + IP_HLEN) == TCP_HLEN);
        struct pbuf checksum = {.payload = &header, .len = TCP_HLEN, .tot_len = TCP_HLEN};
        CHECK(TCPH_FLAGS(&header) == TCP_ACK &&
              !ip_chksum_pseudo(&checksum, IP_PROTO_TCP, TCP_HLEN, &pcb->local_ip, &pcb->remote_ip));
        kernel_socket_pbuf_free(frame);
    }
    parallel_dma_count = 0;
    tcp_nagle_disable(pcb);
    CHECK(tcp_write(pcb, "a", 1, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && parallel_dma_count == 1);
    uint64_t route_generation = pcb->boaros_path4.generation;
    CHECK(route_generation);
    unsigned locked = model_ip_acquisitions;
    CHECK(tcp_write(pcb, "b", 1, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && parallel_dma_count == 2);
    CHECK(model_ip_acquisitions == locked);
    kernel_socket_protocol_leave(&scope);

    kernel_socket_protocol_enter(&scope);
    test_arp_reply(netif, &peer, 7);
    kernel_socket_protocol_leave(&scope);
    if (owner) CHECK(tcp_owner_lock(&scope, owner, 0));
    else kernel_socket_protocol_enter(&scope);
    CHECK(tcp_write(pcb, "c", 1, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && parallel_dma_count == 3);
    CHECK(link_flushes == 3 && !link_deferred);
    CHECK(pcb->boaros_path4.generation && pcb->boaros_path4.generation != route_generation);
    u32_t sequence = 0;
    for (unsigned i = 0; i < 3; i++) {
        struct pbuf *frame = parallel_dma[i];
        const struct eth_hdr *ethernet = frame->payload;
        struct ip_hdr ip;
        struct tcp_hdr tcp;
        CHECK(ethernet->type == PP_HTONS(ETHTYPE_IP));
        CHECK(ethernet->dest.addr[5] == (i == 2 ? 7 : 1));
        CHECK(ethernet->src.addr[5] == 2);
        CHECK(pbuf_copy_partial(frame, &ip, IP_HLEN, SIZEOF_ETH_HDR) == IP_HLEN);
        CHECK(IPH_LEN(&ip) == lwip_htons(IP_HLEN + TCP_HLEN + 1) && !inet_chksum(&ip, IP_HLEN));
        CHECK(pbuf_copy_partial(frame, &tcp, TCP_HLEN, SIZEOF_ETH_HDR + IP_HLEN) == TCP_HLEN);
        if (!i) sequence = lwip_ntohl(tcp.seqno);
        CHECK(lwip_ntohl(tcp.seqno) == sequence + i);
        CHECK(pbuf_get_at(frame, frame->tot_len - 1) == 'a' + i);
    }
    route_generation = pcb->boaros_path4.generation;
    kernel_socket_protocol_leave(&scope);
    kernel_socket_protocol_enter(&scope);
    test_arp_reply(netif, &peer, 9);
    kernel_socket_protocol_leave(&scope);
    if (owner) CHECK(tcp_owner_lock(&scope, owner, 0));
    else kernel_socket_protocol_enter(&scope);
    CHECK(tcp_send_empty_ack(pcb) == ERR_OK && parallel_dma_count == 4);
    CHECK(pcb->boaros_path4.generation != route_generation && link_flushes == 3);
    CHECK(((const struct eth_hdr *)parallel_dma[3]->payload)->dest.addr[5] == 9);
    if (owner) {
        for (unsigned i = 0; i < parallel_dma_count; i++) {
            CHECK(parallel_dma[i]->ref == (i < 3 ? 2 : 1));
            kernel_socket_pbuf_free(parallel_dma[i]);
        }
        parallel_dma_count = 0;
        struct pbuf *confirmation = tcp_lookup_test_packet(pcb, netif);
        struct tcp_hdr *confirmed = confirmation->payload;
        confirmed->ackno = lwip_htonl(pcb->snd_nxt);
        confirmed->chksum = 0;
        confirmed->chksum = ip_chksum_pseudo(confirmation, IP_PROTO_TCP, confirmation->tot_len,
                                           &pcb->remote_ip, &pcb->local_ip);
        const struct socket_tcp_input input = {
            .packet = confirmation, .interface = netif, .route_bucket = pcb->boaros_route_bucket,
            .src = pcb->remote_ip, .dst = pcb->local_ip,
        };
        tcp_owner_receive(owner, &input);
        CHECK(!pcb->unacked && !parallel_dma_count);
        for (unsigned count = 1; count <= 2; count++) {
            for (unsigned i = 0; i < count; i++) {
                struct pbuf *packet = tcp_lookup_test_packet(pcb, netif);
                struct tcp_hdr *header = packet->payload;
                /* Each input requests an immediate ACK for the current window. */
                header->seqno = lwip_htonl(pcb->rcv_nxt + pcb->rcv_wnd + 1);
                header->chksum = 0;
                header->chksum = ip_chksum_pseudo(packet, IP_PROTO_TCP, packet->tot_len,
                                                &pcb->remote_ip, &pcb->local_ip);
                struct kernel_wait_cursor wake = {0};
                KERNEL_RAW_SCOPE(ingress, &owner->ingress);
                CHECK(tcp_queue_input_locked(owner, packet, netif, &pcb->remote_ip,
                                            &pcb->local_ip, pcb->boaros_route_bucket, &wake));
                CHECK(!wake.queue);
            }
            unsigned flushes = link_flushes;
            CHECK(tcp_owner_receive_batch(owner, TCP_RX_BATCH, 0, 0, 0) == count);
            CHECK(link_flushes == flushes + (count > 1) && !link_deferred);
            CHECK(!owner->count && parallel_dma_count == count);
            for (unsigned i = 0; i < count; i++) {
                struct pbuf *frame = parallel_dma[i];
                CHECK(frame->ref == 1 && frame->tot_len == SIZEOF_ETH_HDR + IP_HLEN + TCP_HLEN);
                CHECK(((const struct eth_hdr *)frame->payload)->dest.addr[5] == 9);
                kernel_socket_pbuf_free(frame);
            }
            parallel_dma_count = 0;
        }
        /* A FIN keeps a retransmission reference even when the device
         * can submit it using the same route as the preceding data. */
        struct tcp_pcb probe=*pcb;
        probe.mss=UINT16_MAX;
        unsigned before=model_ip_acquisitions;
        CHECK(boaros_lwip_tcp_handshake_mss(&probe)==netif->mtu-IP_HLEN-TCP_HLEN);
        CHECK(tcp_shutdown(pcb,0,1)==ERR_OK && parallel_dma_count==1 && pcb->unacked);
        CHECK(before==model_ip_acquisitions && parallel_dma[0]->ref==2);
        struct tcp_hdr fin;
        CHECK(pbuf_copy_partial(parallel_dma[0],&fin,TCP_HLEN,SIZEOF_ETH_HDR+IP_HLEN)==TCP_HLEN);
        CHECK((TCPH_FLAGS(&fin)&(TCP_FIN|TCP_ACK))==(TCP_FIN|TCP_ACK));
    }
    tcp_abandon(pcb, 0);
    socket->tcp = NULL;
    kernel_socket_protocol_leave(&scope);
    for (unsigned i = 0; i < parallel_dma_count; i++) {
        CHECK(parallel_dma[i]->ref == 1);
        kernel_socket_pbuf_free(parallel_dma[i]);
    }
    parallel_tx_probe = dma_eligible = 0;
    kernel_socket_destroy(socket);
    netif_remove(netif);
    CHECK(!heap_live && (!owner || !owner->context.active));
    puts("PASS IPv4 TCP data and empty ACKs share a resolved route and refresh the Ethernet neighbor");
}

static void tcp_physical_submit_contract(void)
{
    kernel_socket_network_initialize();
    kernel_wait_queue_init(&model_work_queue);
    kernel_socket_network_hooks(&model_work_queue, NULL, NULL, NULL);
    struct socket_tcp_owner *owner = tcp_lookup_test_start();
    struct virtio_net_device device = {0};
    struct kernel_network network = {.device = &device};
    ip4_addr_t local, mask, gateway = {0};
    IP4_ADDR(&local, 10, 77, 0, 2); IP4_ADDR(&mask, 255, 255, 255, 0);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(netif_add(&network.interface,&local,&mask,&gateway,&network,physical_init,ip_input));
    network.interface.linkoutput = link_output;
    network.interface.hwaddr_len = 6;
    netif_set_up(&network.interface); netif_set_link_up(&network.interface);
    struct kernel_socket *socket = NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&socket));
    struct tcp_pcb *pcb = socket->tcp;
    socket->connected = 1; pcb->state = ESTABLISHED;
    ip_addr_copy_from_ip4(pcb->local_ip,local);
    IP_ADDR4(&pcb->remote_ip,10,77,0,1);
    pcb->local_port = 22000; pcb->remote_port = 22001;
    pcb->cwnd = pcb->snd_wnd = pcb->snd_wnd_max = TCP_WND;
    TCP_REG_ACTIVE(pcb); tcp_bind_netif(pcb,&network.interface);
    CHECK(tcp_promote(socket,&scope));
    kernel_socket_protocol_leave(&scope);

    CHECK(tcp_owner_lock(&scope,owner,0));
    parallel_tx_probe = dma_eligible = 1;
    nic_full = 1;
    CHECK(tcp_write(pcb,"a",1,TCP_WRITE_FLAG_COPY) == ERR_OK);
    socket_tcp_output(pcb);
    CHECK(pcb->unsent && !pcb->unacked && !parallel_dma_count);
    CHECK(capacity_ready(&nic_wait,nic_generation));
    nic_full = 0;
    socket_tcp_output(pcb);
    tcp_nagle_disable(pcb);
    CHECK(tcp_write(pcb,"b",1,TCP_WRITE_FLAG_COPY) == ERR_OK);
    socket_tcp_output(pcb);
    CHECK(!pcb->unsent && parallel_dma_count == 2);
    CHECK(pbuf_get_at(parallel_dma[0],parallel_dma[0]->tot_len-1) == 'a');
    CHECK(pbuf_get_at(parallel_dma[1],parallel_dma[1]->tot_len-1) == 'b');
    { SOCKET_ENDPOINT(state,socket); tcp_publish_capacity_locked(socket); }
    kernel_socket_protocol_leave(&scope);

    kernel_socket_protocol_enter(&scope);
    u32_t received = pcb->boaros_segs_in;
    owner->waiting = 1;
    unsigned notifications = 0, read_notifications = 0;
    struct kernel_wait_node observer = {0}, reader = {0};
    kernel_wait_node_init_callback(&observer,tcp_inline_ack_ready,&notifications);
    kernel_wait_node_init_callback(&reader,tcp_inline_ack_ready,&read_notifications);
    observer.readiness_mask = KERNEL_POLLOUT;
    reader.readiness_mask = KERNEL_POLLIN | KERNEL_POLLERR | KERNEL_POLLHUP;
    kernel_wait_queue_add(&socket->wait,&reader);
    kernel_wait_queue_add(&socket->wait,&observer);
    struct pbuf *ack = tcp_lookup_test_packet(pcb,&network.interface);
    struct tcp_hdr *header = ack->payload;
    header->ackno = lwip_htonl(pcb->snd_nxt);
    header->chksum = 0;
    header->chksum = ip_chksum_pseudo(ack,IP_PROTO_TCP,ack->tot_len,&pcb->remote_ip,&pcb->local_ip);
    uint32_t writable=tcp_admission_capacity_locked(socket);
    CHECK(writable>0);
    tcp_lookup_test_dispatch(ack,&network.interface,pcb);
    CHECK(!owner->count && pcb->boaros_segs_in == received + 1 && !pcb->unacked);
    CHECK(tcp_admission_capacity_locked(socket)==writable+2);
    CHECK(!notifications && kernel_wait_node_remove_sync(&observer) == KERNEL_SCHEDULER_STATUS_OK);
    CHECK(!read_notifications && kernel_wait_node_remove_sync(&reader) == KERNEL_SCHEDULER_STATUS_OK);
    owner->waiting = 1;
    ack = tcp_lookup_test_packet(pcb, &network.interface);
    ack->flags |= PBUF_FLAG_BOAROS_RX_BACKLOG;
    tcp_lookup_test_dispatch(ack, &network.interface, pcb);
    CHECK(owner->count == 1 && pcb->boaros_segs_in == received + 1);
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope, owner, 0));
    tcp_lookup_test_drain(owner);
    CHECK(!owner->count && pcb->boaros_segs_in == received + 2);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_protocol_enter(&scope);
    CHECK(!pthread_mutex_lock(&model_tcp_mutex[0]));
    tcp_lookup_test_dispatch(tcp_lookup_test_packet(pcb,&network.interface),&network.interface,pcb);
    CHECK(!pthread_mutex_unlock(&model_tcp_mutex[0]));
    tcp_lookup_test_dispatch(tcp_lookup_test_packet(pcb,&network.interface),&network.interface,pcb);
    CHECK(owner->count == 2 && pcb->boaros_segs_in == received + 2);
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope,owner,0));
    tcp_lookup_test_drain(owner);
    tcp_lookup_test_drain(owner);
    CHECK(!owner->count && pcb->boaros_segs_in == received + 4);
    for (unsigned i = 0; i < parallel_dma_count; i++) {
        CHECK(parallel_dma[i]->ref == 1);
        kernel_socket_pbuf_free(parallel_dma[i]);
    }
    parallel_dma_count = 0;

    u32_t first_ack = pcb->lastack;
    u32_t original_segs = pcb->boaros_segs_in;
    tcp_sent(pcb,count_physical_acks);
    for (unsigned i=0;i<3;i++) {
        CHECK(tcp_write(pcb,"a",1,TCP_WRITE_FLAG_COPY) == ERR_OK);
        socket_tcp_output(pcb);
    }
    CHECK(pcb->snd_nxt == first_ack + 3 && parallel_dma_count == 3);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_protocol_enter(&scope);
    for (unsigned i=0;i<3;i++) {
        struct pbuf *packet = tcp_lookup_test_packet(pcb,&network.interface);
        struct tcp_hdr *h = packet->payload;
        h->ackno = lwip_htonl(first_ack+i+1);
        h->chksum = 0;
        h->chksum = ip_chksum_pseudo(packet,IP_PROTO_TCP,packet->tot_len,&pcb->remote_ip,&pcb->local_ip);
        if (i==2) h->chksum ^= 1;
        packet->flags |= PBUF_FLAG_BOAROS_RX_BACKLOG;
        tcp_lookup_test_dispatch(packet,&network.interface,pcb);
    }
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope,owner,0));
    CHECK(tcp_owner_receive_batch(owner,TCP_RX_BATCH,0,0,0) == 3);
    CHECK(physically_acked_callbacks == 1 && physically_acked_bytes == 2);
    CHECK(pcb->lastack == first_ack + 2 && pcb->boaros_segs_in == original_segs + 2);
    CHECK(pcb->unacked && pcb->unacked == pcb->unacked_tail);
    struct pbuf *last_ack = tcp_lookup_test_packet(pcb,&network.interface);
    struct tcp_hdr *last_header = last_ack->payload;
    last_header->ackno = lwip_htonl(first_ack+3);
    last_header->chksum = 0;
    last_header->chksum = ip_chksum_pseudo(last_ack,IP_PROTO_TCP,last_ack->tot_len,&pcb->remote_ip,&pcb->local_ip);
    boaros_lwip_tcp_input_packet(last_ack,&network.interface,&pcb->remote_ip,&pcb->local_ip,
        (const char *)last_ack->payload-IP_HLEN,IP_HLEN,&owner->input_buckets[pcb->boaros_route_bucket]);
    CHECK(physically_acked_callbacks == 2 && physically_acked_bytes == 3 && !pcb->unacked);
    tcp_sent(pcb,tcp_data_sent);
    for (unsigned i=0;i<parallel_dma_count;i++) kernel_socket_pbuf_free(parallel_dma[i]);
    parallel_dma_count = 0;

    struct kernel_open_file_description *open = (void *)socket;
    struct kernel_socket_write_request request = {0};
    char payload[TCP_MSS];
    unsigned mss = tcp_mss(pcb);
    CHECK(mss > 1 && mss <= sizeof(payload));
    /* Exhaust the socket budget so the cumulative ACK below really does
     * restore writability, unlike the two-byte credit return above. */
    socket->tx_limit=2*mss+1;
    { SOCKET_ENDPOINT(state,socket); tcp_publish_capacity_locked(socket); }
    memset(payload, 'c', sizeof(payload));
    kernel_socket_stream_begin(&request, &open);
    CHECK(kernel_socket_stream_reserve(&request, mss - 1, 0) == (int)mss - 1);
    CHECK(kernel_socket_stream_commit(&request, payload, mss - 1,
                                      KERNEL_SOCKET_IO_MORE) == (int)mss - 1);
    CHECK(!parallel_dma_count && !pcb->unacked && pcb->unsent);
    CHECK(kernel_socket_stream_reserve(&request, 1, 0) == 1);
    CHECK(kernel_socket_stream_commit(&request, "d", 1, KERNEL_SOCKET_IO_MORE) == 1);
    CHECK(parallel_dma_count == 1 && pcb->unacked && !pcb->unsent);
    CHECK(pbuf_get_at(parallel_dma[0], parallel_dma[0]->tot_len - 1) == 'd');

    CHECK(kernel_socket_stream_reserve(&request, mss, 0) == (int)mss);
    CHECK(kernel_socket_stream_commit(&request, payload, mss, KERNEL_SOCKET_IO_MORE) == (int)mss);
    CHECK(parallel_dma_count == 1 && pcb->unsent);
    CHECK(kernel_socket_stream_reserve(&request, 1, 0) == 1);
    CHECK(kernel_socket_stream_commit(&request, "e", 1, 0) == 1);
    kernel_socket_stream_finish(&request);
    CHECK(open == (void *)socket && parallel_dma_count == 3 && !pcb->unsent);
    CHECK(pbuf_get_at(parallel_dma[1], parallel_dma[1]->tot_len - 1) == 'c');
    CHECK(pbuf_get_at(parallel_dma[2], parallel_dma[2]->tot_len - 1) == 'e');
    CHECK(!tcp_admission_capacity_locked(socket));
    kernel_socket_protocol_leave(&scope);
    parallel_tx_probe = dma_eligible = 0;

    /* An incoming data segment may publish only input or both directions. */
    for (unsigned confirms_output = 0; confirms_output <= 1; confirms_output++) {
        notifications = read_notifications = 0;
        kernel_wait_queue_add(&socket->wait, &reader);
        kernel_wait_queue_add(&socket->wait, &observer);
        kernel_socket_protocol_enter(&scope);
        struct pbuf *data = tcp_lookup_test_packet(pcb, &network.interface);
        struct pbuf *body = pbuf_alloc(PBUF_RAW, 1, PBUF_RAM);
        CHECK(body && pbuf_take(body, "f", 1) == ERR_OK);
        pbuf_cat(data, body);
        struct tcp_hdr *data_header = data->payload;
        if (confirms_output) data_header->ackno = lwip_htonl(pcb->snd_nxt);
        data_header->chksum = 0;
        data_header->chksum = ip_chksum_pseudo(data, IP_PROTO_TCP, data->tot_len,
                                              &pcb->remote_ip, &pcb->local_ip);
        owner->waiting = 1;
        if (confirms_output) data->flags |= PBUF_FLAG_BOAROS_RX_BACKLOG;
        tcp_lookup_test_dispatch(data, &network.interface, pcb);
        kernel_socket_protocol_leave(&scope);
        CHECK(tcp_try_receive_prefix(owner) == confirms_output);
        CHECK(read_notifications == 1 && notifications == confirms_output);
        CHECK(kernel_wait_node_remove_sync(&reader) == KERNEL_SCHEDULER_STATUS_OK);
        CHECK(kernel_wait_node_remove_sync(&observer) == KERNEL_SCHEDULER_STATUS_OK);
    }
    CHECK(socket->rx_bytes == 2 && !pcb->unacked);
    CHECK(tcp_owner_lock(&scope,owner,0));
    tcp_abandon(pcb,0);
    kernel_socket_protocol_leave(&scope);
    for (unsigned i = 0; i < parallel_dma_count; i++) {
        CHECK(parallel_dma[i]->ref == 1);
        kernel_socket_pbuf_free(parallel_dma[i]);
    }
    kernel_socket_destroy(socket);
    netif_remove(&network.interface);
    kernel_socket_network_hooks(NULL, NULL, NULL, NULL);
    CHECK(kernel_wait_queue_close(&model_work_queue) == KERNEL_SCHEDULER_STATUS_OK);
    CHECK(kernel_wait_queue_destroy(&model_work_queue) == KERNEL_SCHEDULER_STATUS_OK);
    CHECK(!heap_live && !owner->context.active);
    puts("PASS physical TCP submit outside IP mutex preserves order, retry and DMA lifetime");
}

static struct pbuf *tcp_lookup_test_packet(const struct tcp_pcb *pcb,
                                           struct netif *interface)
{
    struct pbuf *packet=pbuf_alloc(PBUF_RAW,IP_HLEN+TCP_HLEN,PBUF_RAM);
    CHECK(packet && !pbuf_remove_header(packet,IP_HLEN));
    struct tcp_hdr *header=packet->payload;
    *header=(struct tcp_hdr){.src=lwip_htons(pcb->remote_port),
                            .dest=lwip_htons(pcb->local_port),
                            .seqno=lwip_htonl(pcb->rcv_nxt),
                            .ackno=lwip_htonl(pcb->lastack),
                            .wnd=lwip_htons((u16_t)pcb->snd_wnd)};
    TCPH_HDRLEN_FLAGS_SET(header,5,TCP_ACK);
    header->chksum=ip_chksum_pseudo(packet,IP_PROTO_TCP,packet->tot_len,
                                  &pcb->remote_ip,&pcb->local_ip);
    packet->if_idx=netif_get_index(interface);
    return packet;
}

static void tcp_lookup_test_dispatch(struct pbuf *packet,struct netif *interface,
                                     const struct tcp_pcb *pcb)
{
    const struct ip_globals saved=ip_data;
    ip_data.current_ip4_header=(void *)((unsigned char *)packet->payload-IP_HLEN);
    ip_data.current_ip_header_tot_len=IP_HLEN;
    CHECK(tcp_dispatch(packet,interface,&pcb->remote_ip,&pcb->local_ip));
    ip_data=saved;
}

static void tcp_lookup_test_drain(struct socket_tcp_owner *owner)
{
    struct socket_tcp_input input;
    CHECK(tcp_owner_take_input(owner,&input,1)==1);
    tcp_owner_receive(owner,&input);
}

static void tcp_full_ingress(struct socket_tcp_owner *owner,struct netif *netif,
                             const struct tcp_pcb *pcb,struct pbuf *wire)
{
    /* Occupy the ring with older, malformed headers. Processing them must
     * free space without changing the half-open connection. */
    for (unsigned i=0;i<TCP_RX_RING;i++) {
        struct pbuf *p=pbuf_alloc(PBUF_RAW,TCP_HLEN,PBUF_RAM);
        CHECK(p);
        memset(p->payload,0,TCP_HLEN);
        struct kernel_wait_cursor wake={0};
        KERNEL_RAW_SCOPE(guard,&owner->ingress);
        CHECK(tcp_queue_input_locked(owner,p,netif,&pcb->remote_ip,&pcb->local_ip,
                                     pcb->boaros_route_bucket,&wake));
        CHECK(!wake.queue);
    }
    struct pbuf *incoming[KERNEL_NETWORK_RECEIVE_BATCH];
    for (unsigned i=0;i<KERNEL_NETWORK_RECEIVE_BATCH;i++) {
        incoming[i]=pbuf_clone(PBUF_RAW,PBUF_RAM,wire);
        CHECK(incoming[i]);
        struct tcp_hdr *tcp=(void *)((unsigned char *)incoming[i]->payload+34);
        tcp->seqno=lwip_htonl(i+1);
    }
    unsigned controls=acquired;
    kernel_socket_tcp_input_batch(netif,incoming,KERNEL_NETWORK_RECEIVE_BATCH);
    CHECK(controls==acquired && owner->count==TCP_RX_RING);
    for (unsigned i=0;i<TCP_RX_RING;i++) {
        struct socket_tcp_input packet;
        CHECK(tcp_owner_take_input(owner,&packet,1)==1);
        unsigned tail=TCP_RX_RING-KERNEL_NETWORK_RECEIVE_BATCH;
        if (i>=tail) {
            CHECK(!incoming[i-tail]);
            const struct tcp_hdr *tcp=packet.packet->payload;
            CHECK(packet.network_length==IP_HLEN && lwip_ntohl(tcp->seqno)==i-tail+1);
        } else CHECK(!packet.network_length);
        pbuf_free(packet.packet);
    }
    CHECK(!owner->count);
}

static void tcp_shard_wire(int hold_dma)
{
    if (!hold_dma) clock_ns=((uint64_t)UINT32_MAX-200)*1000000;
    kernel_socket_network_initialize();
    struct socket_tcp_owner *owner = tcp_lookup_test_start();
    struct virtio_net_device device = {.mac = {2, 0, 0, 0, 0, 2}};
    struct kernel_network network = {.device = &device};
    struct netif *netif = &network.interface;
    struct kernel_socket_protocol_scope scope;
    ip4_addr_t local, mask, peer, gateway = {0};
    IP4_ADDR(&local, 10, 77, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&peer, 10, 77, 0, 1);
    kernel_socket_protocol_enter(&scope);
    CHECK(netif_add(netif, &local, &mask, &gateway, &network, interface_init, ip_input));
    netif_set_up(netif);
    netif_set_link_up(netif);
    test_arp_reply(netif, &peer, 1);
    kernel_socket_protocol_leave(&scope);
    struct kernel_socket *client=NULL,*other=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&client));
    struct kernel_socket_address addr={.family=KERNEL_SOCKET_AF_INET,.port=8080,.bytes={10,77,0,1}};
    /* Port selection wraps at the inclusive upper bound and must skip
     * a listener even when the call starts on a different owner. */
    struct kernel_socket_address wildcard={.family=KERNEL_SOCKET_AF_INET,.port=49152};
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&other));
    CHECK(!kernel_socket_bind(other,&wildcard) && !kernel_socket_listen(other,1));
    boaros_lwip_tcp_default_context.local_port=UINT16_MAX;
    parallel_tx_probe=dma_eligible=1;
    unsigned controls=acquired;
    CHECK(kernel_socket_connect(client,&addr,1)==-KERNEL_EINPROGRESS);
    struct tcp_pcb *pcb=client->tcp;
    CHECK(acquired==controls && tcp_socket_cpu(client)==owner->index && pcb->state==SYN_SENT);
    CHECK(pcb->local_port==49153 && pcb->boaros_counted_port==49153);
    CHECK(owner->context.active==pcb && parallel_dma_count==1);
    /* A slow tick immediately after the SYN must not shorten its deadline.
     * Withhold the reply and the device completion independently. */
    CHECK(tcp_owner_lock(&scope,owner,0));
    CHECK(pcb->rto*TCP_SLOW_INTERVAL==1000 && pcb->rttest);
    if (!hold_dma) kernel_socket_pbuf_free(parallel_dma[0]);
    tcp_slowtmr();
    clock_ns+=500000000;
    tcp_slowtmr();
    CHECK(!pcb->nrtx && parallel_dma_count==1);
    clock_ns+=500000000;
    tcp_slowtmr();
    if (hold_dma) {
        CHECK(!pcb->nrtx && parallel_dma_count==1);
        kernel_socket_pbuf_free(parallel_dma[0]);
        clock_ns+=500000000;
        tcp_slowtmr();
    }
    CHECK(pcb->nrtx==1 && parallel_dma_count==2 && !pcb->rttest);
    CHECK(pcb->rto*TCP_SLOW_INTERVAL==LWIP_TCP_RTO_TIME);
    kernel_socket_pbuf_free(parallel_dma[1]);
    kernel_socket_protocol_leave(&scope);
    parallel_dma_count=parallel_tx_probe=dma_eligible=0;
    kernel_socket_destroy(other);
    other=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&other));
    wildcard.port=pcb->local_port;
    CHECK(kernel_socket_bind(other,&wildcard)==-KERNEL_EADDRINUSE);

    /* The last frame must not pass the third frame awaiting IP input. */
    struct pbuf *frames[4];
    for (unsigned i=0;i<4;i++) {
        struct pbuf *p=frames[i]=pbuf_alloc(PBUF_RAW,54,PBUF_RAM);
        CHECK(p && p->len==54);
        unsigned char *wire=p->payload;
        memset(wire,0,54);
        memcpy(wire,device.mac,6);
        wire[12]=8;
        struct ip_hdr *ip=(void *)(wire+14);
        IPH_VHL_SET(ip,4,5);
        IPH_LEN_SET(ip,lwip_htons(40));
        IPH_PROTO_SET(ip,IP_PROTO_TCP);
        ip->dest.addr=local.addr;
        ip->src.addr=peer.addr;
        IPH_CHKSUM_SET(ip,inet_chksum(ip,IP_HLEN));
        struct tcp_hdr *tcp=(void *)(wire+34);
        tcp->src=lwip_htons(pcb->remote_port);
        tcp->dest=lwip_htons(pcb->local_port);
        tcp->seqno=lwip_htonl(i+1);
        TCPH_HDRLEN_FLAGS_SET(tcp,5,TCP_ACK);
        if (i==2) wire[24]^=1;
    }
    struct kernel_wait_node observer={0};
    unsigned wakes=0;
    kernel_wait_node_init_callback(&observer,tcp_inline_ack_ready,&wakes);
    kernel_wait_queue_add(&owner->work,&observer);
    owner->waiting=1;
    controls=acquired;
    kernel_socket_tcp_input_batch(netif,frames,4);
    CHECK(acquired==controls && !frames[0] && !frames[1] && frames[2] && frames[3]);
    CHECK(wakes==1 && !owner->waiting && owner->count==2);
    CHECK(!kernel_wait_node_remove_sync(&observer));
    CHECK(tcp_owner_lock(&scope,owner,0));
    struct socket_tcp_input packet[2];
    CHECK(tcp_owner_take_input(owner,packet,2)==2);
    for (unsigned i=0;i<2;i++) {
        const struct tcp_hdr *tcp=packet[i].packet->payload;
        CHECK(lwip_ntohl(tcp->seqno)==i+1 && packet[i].network_length==IP_HLEN);
        pbuf_free(packet[i].packet);
    }
    kernel_socket_protocol_leave(&scope);
    if (hold_dma) tcp_full_ingress(owner,netif,pcb,frames[3]);
    pbuf_free(frames[2]);
    pbuf_free(frames[3]);
    CHECK(tcp_owner_lock(&scope,owner,0));
    tcp_abandon(pcb,0);
    client->tcp=NULL;
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);
    boaros_lwip_tcp_default_context.local_port=UINT16_MAX;
    wildcard.port=0;
    CHECK(!kernel_socket_bind(other,&wildcard) && other->tcp->local_port==49152);
    kernel_socket_destroy(other);
    other=NULL;
    boaros_lwip_tcp_default_context.local_port=49152;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&other));
    CHECK(!kernel_socket_bind(other,&wildcard) && other->tcp->local_port==49153);
    kernel_socket_destroy(other);
    client=NULL;other=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&client));
    wildcard.port=49152;
    CHECK(!kernel_socket_bind(client,&wildcard));
    /* The explicitly bound SYN starts on the default owner. Capture its
     * frames through the unbatched device, then disconnect on its shard. */
    netif->boaros_link_flush=NULL;
    uint64_t generation=UINT64_MAX;
    CHECK(kernel_socket_connect_tracked(client,&addr,0,&generation)==-KERNEL_EINPROGRESS);
    CHECK(tcp_socket_cpu(client)==owner->index && client->tcp->boaros_counted_port==49152);
    socket_schedule(client,SOCKET_WORK_OUTPUT);
    CHECK(owner->ready.head==client);
    struct kernel_socket_address reset={0};
    CHECK(!kernel_socket_connect(client,&reset,0));
    CHECK(!tcp_socket_cpu(client) && !owner->ready.head && !owner->context.active);
    CHECK(client->tcp->boaros_counted_port==49152 && client->tcp->local_port==49152);
    CHECK(kernel_socket_wait_connected(client,0,generation)==-KERNEL_EPIPE);
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&other));
    boaros_lwip_tcp_default_context.local_port=UINT16_MAX;
    wildcard.port=0;
    CHECK(!kernel_socket_bind(other,&wildcard) && other->tcp->local_port==49153);
    kernel_socket_destroy(other);
    kernel_socket_destroy(client);
    other=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&other));
    boaros_lwip_tcp_default_context.local_port=UINT16_MAX;
    CHECK(!kernel_socket_bind(other,&wildcard) && other->tcp->local_port==49152);
    kernel_socket_destroy(other);
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    netif_remove(netif);
    CHECK(!heap_live && !owner->context.active);
    puts("PASS TCP physical open reserves a port before SYN, dispatches a FIFO prefix and wakes once");
}

static void tcp_shard_caller(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.bytes={127,0,0,1}};
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&listener));
    CHECK(!kernel_socket_bind(listener,&address) && !kernel_socket_listen(listener,4));
    CHECK(!kernel_socket_getname(listener,&address));
    struct socket_tcp_owner *owner=tcp_lookup_test_start();
    unsigned requests=model_service_requests;
    kernel_cpu_current()->logical_id=1;
    unsigned controls=acquired;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&client));
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    CHECK(controls==acquired && client->nodelay);
    CHECK(!kernel_socket_connect(client,&address,1));
    CHECK(tcp_nagle_disabled(client->tcp));
    /* Both handshake directions completed before the first slow tick. */
    CHECK(client->tcp->rto==1000/TCP_SLOW_INTERVAL && !client->tcp->rttest);
    CHECK(listener->pending_head->child->tcp->rto==client->tcp->rto);
    struct tcp_pcb_listen *list=(struct tcp_pcb_listen *)listener->tcp;
    CHECK(listener->pending_live==1 && list->accepts_pending==1 && !list->boaros_handed_off);
    /* Stop between handoff and accept. The child has left the default
     * protocol, but its backlog slot is still occupied. */
    struct kernel_socket_protocol_scope handoff;
    CHECK(tcp_control_local(&handoff,1));
    CHECK(tcp_promote(listener->pending_head->child,&handoff));
    kernel_socket_protocol_leave(&handoff);
    CHECK(listener->pending_live==1 && !list->accepts_pending && list->boaros_handed_off==1);
    controls=acquired;
    CHECK(!kernel_socket_accept(listener,&server,NULL));
    CHECK(!listener->pending_live && !list->accepts_pending && !list->boaros_handed_off);
    CHECK(controls==acquired && tcp_socket_cpu(client)==1 && tcp_socket_cpu(server)==1);
    CHECK(tcp_control_local(&handoff,1));
    FOR_EACH_INET(item) {
        if (item==server) CHECK(!inet_unregister(server,true));
    }
    kernel_socket_protocol_leave(&handoff);
    CHECK(!inet_walkers);
    struct tcp_pcb probe={0};
    uint16_t port=client->tcp->local_port;
    CHECK(tcp_route_conflict(&probe,NULL,port,NULL,0));
    CHECK(!tcp_route_conflict(&probe,NULL,(uint16_t)(port^TCP_PORT_BUCKETS),NULL,0));
    probe.boaros_netns=client->tcp->boaros_netns+1;
    CHECK(!tcp_route_conflict(&probe,NULL,port,NULL,0));
    probe.boaros_netns=client->tcp->boaros_netns;
    CHECK(!kernel_socket_shutdown(client,1));
    CHECK(!owner->ready.head);
    CHECK(model_service_requests==requests);
    CHECK(tcp_try_receive_prefix(owner) && server->peer_closed);
    struct kernel_socket_protocol_scope scope;
    CHECK(tcp_owner_lock(&scope,owner,0));
    while (owner->count) tcp_lookup_test_drain(owner);
    CHECK(client->tcp->state==FIN_WAIT_2 && server->tcp->state==CLOSE_WAIT);
    kernel_socket_protocol_leave(&scope);
    controls=acquired;
    detached_wait=&server->async_events;
    kernel_socket_destroy(server);
    CHECK(!detached_wait);
    detached_wait=&client->wait;
    kernel_socket_destroy(client);
    CHECK(!detached_wait && controls==acquired);
    CHECK(tcp_owner_lock(&scope,owner,0));
    while (owner->count) tcp_lookup_test_drain(owner);
    CHECK(!tcp_active_pcbs && tcp_tw_pcbs && tcp_tw_pcbs->state==TIME_WAIT);
    CHECK(tcp_route_conflict(&probe,NULL,port,NULL,0));
    for (unsigned i=0;i<=2U*TCP_MSL/TCP_SLOW_INTERVAL+1;i++) tcp_slowtmr();
    CHECK(!tcp_tw_pcbs);
    CHECK(!tcp_route_conflict(&probe,NULL,port,NULL,0));
    kernel_socket_protocol_leave(&scope);
    CHECK(model_service_requests==requests && !protocol_current_owner() && !current_tcp_owner());
    kernel_cpu_current()->logical_id=0;

    /* Reset a handed-off child before userspace can take its descriptor.
     * Reaping the dead queue entry nests its shard in the listener scope. */
    client=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&client));
    CHECK(!kernel_socket_connect(client,&address,1));
    kernel_socket_protocol_enter(&scope);
    struct kernel_socket *child=listener->pending_head->child;
    CHECK(tcp_promote(child,&scope) && list->boaros_handed_off==1);
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope,owner,0));
    tcp_abandon(child->tcp,0);
    CHECK(!listener->pending_live && !list->boaros_handed_off);
    tcp_abandon(client->tcp,0);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_protocol_enter(&scope);
    purge_dead_pending(listener);
    CHECK(!listener->pending_head && !listener->pending_tail && scope.ip_guard.lock);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    puts("PASS TCP control: create, connect, accept, half-close and release on a secondary CPU");
}

static void tcp_reconnect_syn(struct tcp_pcb *old, uint32_t seq, int corrupt)
{
    struct netif *loop=loopback_netif();
    struct pbuf *p=tcp_lookup_test_packet(old,loop);
    /* Inject a wire packet with checksum validation, even on the test
     * loopback interface whose locally generated packets omit it. */
    uint16_t checks=loop->chksum_flags;
    loop->chksum_flags=NETIF_CHECKSUM_ENABLE_ALL;
    struct tcp_hdr *h=p->payload;
    TCPH_HDRLEN_FLAGS_SET(h,5,TCP_SYN);
    h->seqno=lwip_htonl(seq);
    h->ackno=h->chksum=0;
    h->chksum=ip_chksum_pseudo(p,IP_PROTO_TCP,p->tot_len,&old->remote_ip,&old->local_ip);
    if (corrupt) h->chksum^=1;
    struct ip_globals saved=ip_data;
    ip_data.current_ip4_header=(void *)((unsigned char *)p->payload-IP_HLEN);
    ip_data.current_ip_header_tot_len=IP_HLEN;
    ip_data.current_netif=ip_data.current_input_netif=loop;
    ip_addr_copy(ip_data.current_iphdr_src,old->remote_ip);
    ip_addr_copy(ip_data.current_iphdr_dest,old->local_ip);
    tcp_input(p,loop);
    loop->chksum_flags=checks;
    ip_data=saved;
}

static void tcp_timewait_reopen(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct socket_tcp_owner *owner=tcp_lookup_test_start();
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(tcp_promote(server,&scope));
    tcp_abandon(client->tcp,0);
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope,owner,0));
    struct tcp_pcb *old=server->tcp;
    TCP_RMV_ACTIVE(old);
    tcp_set_state(old,TIME_WAIT);
    boaros_lwip_tcp_pcb_timewait(old);
    boaros_lwip_tcp_timewait_register(old);
    uint32_t edge=old->rcv_nxt,iss=old->snd_nxt+65537U;
    kernel_socket_protocol_leave(&scope);

    kernel_socket_protocol_enter(&scope);
    tcp_reconnect_syn(old,edge+1,1);
    CHECK(server->tcp==old && owner->context.timewait==old);
    tcp_reconnect_syn(old,edge-1,0);
    CHECK(server->tcp==old && owner->context.timewait==old);
    tcp_reconnect_syn(old,edge+1,0);
    CHECK(!server->tcp && !owner->context.timewait);
    CHECK(tcp_active_pcbs && tcp_active_pcbs->state==SYN_RCVD &&
          tcp_active_pcbs->rcv_nxt==edge+2 && tcp_active_pcbs->lastack==iss);
    tcp_abandon(tcp_active_pcbs,0);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,0});
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    puts("PASS TCP reconnect: invalid and stale SYN retain TIME_WAIT, a newer SYN restarts the handshake");
}

static void tcp_timewait_order(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct boaros_lwip_tcp_context *ctx=boaros_lwip_tcp_context_current();
    CHECK(!ctx->timewait && !ctx->timewait_oldest);
    struct tcp_pcb *a=tcp_new(),*b=tcp_new(),*c=tcp_new();
    CHECK(a && b && c);
    tcp_set_state(a,TIME_WAIT); tcp_set_state(b,TIME_WAIT); tcp_set_state(c,TIME_WAIT);
    boaros_lwip_tcp_timewait_register(a);
    boaros_lwip_tcp_timewait_register(b);
    boaros_lwip_tcp_timewait_register(c);
    CHECK(ctx->timewait_oldest==a && ctx->timewait==c);
    tcp_slowtmr();
    boaros_lwip_tcp_timewait_restart(a);
    CHECK(ctx->timewait_oldest==b && ctx->timewait==a);
    /* The oldest tuple can still be borrowed by the current input. */
    ctx->input=b;
    struct tcp_pcb *storage=boaros_lwip_tcp_take_timewait();
    CHECK(storage==c && !storage->next && !storage->boaros_tw_newer);
    memp_free(MEMP_TCP_PCB,storage);
    CHECK(a->next==b && b->boaros_tw_newer==a);
    ctx->input=NULL;
    for (unsigned i=0;i<2U*TCP_MSL/TCP_SLOW_INTERVAL;i++) tcp_slowtmr();
    CHECK(ctx->timewait==a && ctx->timewait_oldest==a && !a->next);
    tcp_slowtmr();
    CHECK(!ctx->timewait && !ctx->timewait_oldest);
    kernel_socket_protocol_leave(&scope);
    puts("PASS TCP TIME_WAIT: FIN restarts expiry, pressure skips borrowed tuple, both ends retire");
}

static void tcp_shard_local_send(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct socket_tcp_owner *owner=tcp_lookup_test_start();
    kernel_wait_queue_init(&model_work_queue);
    kernel_socket_network_hooks(&model_work_queue,NULL,NULL,NULL);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    owner->waiting=1;
    CHECK(tcp_promote(server,&scope) && !owner->waiting && owner->context.timer_armed);
    owner->waiting=1;
    CHECK(tcp_promote(client,&scope) && owner->waiting);
    kernel_socket_protocol_leave(&scope);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));

    owner->waiting=1;
    unsigned head=owner->head;
    CHECK(write_buffer(client,"a",1,0)==1);
    CHECK(server->rx_bytes==1 && !owner->count && owner->waiting);
    CHECK(owner->head==head && !owner->local_prefix);
    CHECK(pbuf_get_at(server->packets_head->payload,0)=='a');
    CHECK(!owner->defer_local_wake && !owner->local_input_queued);

    struct netif *loop=loopback_netif();
    kernel_socket_protocol_enter(&scope);
    struct pbuf *older=tcp_lookup_test_packet(client->tcp,loop);
    tcp_lookup_test_dispatch(older,loop,client->tcp);
    kernel_socket_protocol_leave(&scope);
    CHECK(!owner->waiting && owner->count==1);
    CHECK(write_buffer(client,"b",1,0)==1);
    CHECK(server->rx_bytes==1 && owner->count==2 && owner->ring[owner->head].packet==older);
    CHECK(tcp_try_receive_prefix(owner)==2 && server->rx_bytes==2);
    CHECK(pbuf_get_at(server->packets_tail->payload,0)=='b');

    /* Read twice before letting the owner run. The first read leaves data
     * queued. The second must add its credit to the same outstanding job. */
    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request read={0};
    uint32_t window=server->tcp->rcv_wnd;
    for (unsigned i=0;i<2;i++) {
        char byte;
        CHECK(kernel_socket_reserve_read(server,NULL,&read,&pin,1,0,NULL)==1);
        kernel_socket_copy_read(&read,0,&byte,1);
        CHECK(byte=="ab"[i] && kernel_socket_finish_read(&read,0)==1);
        CHECK(server->receive_credit==i+1 && server->tcp->rcv_wnd==window);
        CHECK(owner->ready.head==server && owner->ready.tail==server &&
              (server->work_flags&SOCKET_WORK_REAP));
    }
    CHECK(tcp_owner_lock(&scope,owner,0));
    CHECK(service_ready_socket(4,&owner->ready,&scope));
    CHECK(!server->receive_credit && server->tcp->rcv_wnd==window+2 &&
          !owner->ready.head && !server->read_request && pin==(void *)server);
    while (owner->count) tcp_lookup_test_drain(owner);
    /* Nagle is disabled and the sender has room. Reading b restores
     * receive credit without forcing an extra standalone ACK. The next
     * segment must publish a cumulative ACK for both bytes. */
    CHECK((server->tcp->flags & TF_ACK_DELAY) && client->tcp->unacked);
    kernel_socket_protocol_leave(&scope);
    CHECK(write_buffer(client,"c",1,0)==1);
    CHECK(!(server->tcp->flags & TF_ACK_DELAY) && !client->tcp->unacked &&
          client->tcp->lastack==client->tcp->snd_nxt);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,0));
    CHECK(write_buffer(client,"d",1,0)==1);
    char reply[2];
    CHECK(kernel_socket_reserve_read(server,NULL,&read,&pin,2,0,NULL)==2);
    kernel_socket_copy_read(&read,0,reply,2);
    CHECK(!memcmp(reply,"cd",2) && kernel_socket_finish_read(&read,0)==2);
    CHECK(tcp_owner_lock(&scope,owner,0));
    CHECK(!server->receive_credit && !owner->ready.head);
    while (owner->count) tcp_lookup_test_drain(owner);
    CHECK(!client->tcp->unacked && !(server->tcp->flags & TF_ACK_DELAY));
    owner->waiting=1;
    for (unsigned i=0;i<TCP_RX_INLINE_BUDGET+1;i++) {
        struct tcp_pcb *pcb=server->tcp;
        struct pbuf *ack=tcp_lookup_test_packet(pcb,loop);
        KERNEL_RAW_SCOPE(ingress,&owner->ingress);
        CHECK(tcp_queue_input_locked(owner,ack,loop,&pcb->remote_ip,&pcb->local_ip,
            pcb->boaros_route_bucket,NULL));
    }
    tcp_drain_local_input(owner);
    CHECK(owner->count==1 && !owner->waiting);

    while (owner->count) tcp_lookup_test_drain(owner);
    kernel_socket_protocol_leave(&scope);
    /* The accepted side has only received traffic. Its first write must
     * consume the latest option before the first segment is queued. */
    CHECK(server->tcp_before_write && !tcp_nagle_disabled(server->tcp));
    CHECK(!kernel_socket_set_option(server,KERNEL_SOCKET_NODELAY,1));
    CHECK(!kernel_socket_set_option(server,KERNEL_SOCKET_NODELAY,0));
    CHECK(!kernel_socket_set_option(server,KERNEL_SOCKET_NODELAY,1));
    CHECK(server->nodelay && !tcp_nagle_disabled(server->tcp));
    CHECK(write_buffer(server,"s",1,0)==1);
    CHECK(!server->tcp_before_write && tcp_nagle_disabled(server->tcp));
    CHECK(!kernel_socket_set_option(server,KERNEL_SOCKET_NODELAY,0));
    CHECK(!tcp_nagle_disabled(server->tcp));
    CHECK(tcp_owner_lock(&scope,owner,0));
    tcp_abandon(client->tcp,0);
    tcp_abandon(server->tcp,0);
    while (owner->count) tcp_lookup_test_drain(owner);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);
    kernel_socket_destroy(server);
    kernel_socket_destroy(listener);
    for (unsigned i=0;i<8 && loopback_pending;i++)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
    CHECK(!kernel_wait_queue_close(&model_work_queue) && !kernel_wait_queue_destroy(&model_work_queue));
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    CHECK(!heap_live);
    puts("PASS short TCP loopback writes deliver from the owned FIFO and preserve older input");
}

static void tcp_shard_receive_before_wait(void)
{
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    connected_pair(&listener,&client,&server);
    struct socket_tcp_owner *owner = tcp_lookup_test_start();
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *loop = loopback_netif();
    CHECK(tcp_promote(server,&scope) && tcp_promote(client,&scope));
    for (unsigned i = 1; i < TCP_RX_LOOPBACK_BATCH; i++)
        tcp_lookup_test_dispatch(tcp_lookup_test_packet(client->tcp,loop),loop,client->tcp);
    kernel_socket_protocol_leave(&scope);

    CHECK(tcp_owner_lock(&scope,owner,0));
    CHECK(tcp_write(client->tcp,"a",1,TCP_WRITE_FLAG_COPY)==ERR_OK);
    socket_tcp_output(client->tcp);
    CHECK(owner->count==TCP_RX_LOOPBACK_BATCH && client->tcp->unacked);
    client->tx_budget=0;
    kernel_socket_protocol_leave(&scope);

    kernel_socket_protocol_enter(&scope);
    struct pbuf *suffix = tcp_lookup_test_packet(client->tcp,loop);
    struct tcp_hdr *ack=suffix->payload;
    ack->ackno=lwip_htonl(client->tcp->snd_nxt);
    ack->chksum=0;
    ack->chksum=ip_chksum_pseudo(suffix,IP_PROTO_TCP,suffix->tot_len,&client->tcp->remote_ip,&client->tcp->local_ip);
    tcp_lookup_test_dispatch(suffix,loop,client->tcp);
    kernel_socket_protocol_leave(&scope);
    CHECK(owner->count==TCP_RX_LOOPBACK_BATCH+1 && !kernel_socket_receive_ready(server));
    CHECK(kernel_socket_wait_ready(server,KERNEL_POLLIN,0,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EAGAIN);
    CHECK(owner->count==TCP_RX_LOOPBACK_BATCH+1);

    CHECK(!pthread_mutex_lock(&model_tcp_mutex[0]));
    tcp_owner_receive_before_wait(owner);
    CHECK(owner->count==TCP_RX_LOOPBACK_BATCH+1);
    CHECK(!pthread_mutex_unlock(&model_tcp_mutex[0]));

    CHECK(!kernel_socket_wait_ready(server,KERNEL_POLLIN,0,0));
    CHECK(kernel_socket_receive_ready(server) && server->rx_bytes==1);
    CHECK(pbuf_get_at(server->packets_head->payload,0)=='a');
    /* Receiving the byte can append an ACK, which must follow the suffix. */
    CHECK(owner->count && owner->ring[owner->head].packet==suffix);

    unsigned notifications=0;
    struct kernel_wait_node observer={0};
    kernel_wait_node_init_callback(&observer,tcp_inline_ack_ready,&notifications);
    kernel_wait_queue_add(&client->wait,&observer);
    CHECK(!(kernel_socket_poll(client,NULL)&KERNEL_POLLOUT));
    CHECK(!kernel_socket_wait_ready(client,KERNEL_POLLOUT,0,0));
    CHECK(kernel_socket_poll(client,NULL)&KERNEL_POLLOUT);
    CHECK(!client->tcp->unacked && notifications==1);
    CHECK(kernel_wait_node_remove_sync(&observer)==KERNEL_SCHEDULER_STATUS_OK);

    CHECK(tcp_owner_lock(&scope,owner,0));
    unsigned pending = owner->count;
    CHECK(tcp_send_empty_ack(server->tcp)==ERR_OK);
    CHECK(owner->count==pending+1);
    struct pbuf *control = owner->ring[(owner->head+pending)%TCP_RX_RING].packet;
    CHECK(control->boaros_loopback_transfer==BOAROS_LOOPBACK_QUEUED &&
          control->len==control->tot_len && control->ref==1);
    tcp_abandon(client->tcp,0);
    tcp_abandon(server->tcp,0);
    /* Retire the queued suffix and any replies after removing both routes. */
    for (unsigned count=owner->count; count; count--) tcp_lookup_test_drain(owner);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    CHECK(!owner->count);
    CHECK(!owner->context.active && !heap_live);
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    puts("PASS blocked TCP reader and writer process ordered shard input before parking");
}

static void tcp_owner_lookup(void)
{
    struct kernel_socket *listener[2]={0},*client[2]={0},*server[2]={0};
    connected_pair(&listener[0],&client[0],&server[0]);
    connected_pair(&listener[1],&client[1],&server[1]);
    CHECK(tcp_pcb_hash(server[0]->tcp)%TCP_ROUTE_BUCKETS!=tcp_pcb_hash(server[1]->tcp)%TCP_ROUTE_BUCKETS);
    struct socket_tcp_owner *owner=tcp_lookup_test_start();
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *loop=loopback_netif();
    for(unsigned i=0;i<2;i++)CHECK(tcp_promote(server[i],&scope));
    CHECK(!owner->count);
    owner->head=TCP_RX_RING-2;
    struct pbuf *queued[5];
    for (unsigned i=0;i<5;i++) {
        struct tcp_pcb *pcb=server[i%2]->tcp;
        queued[i]=tcp_lookup_test_packet(pcb,loop);
        tcp_lookup_test_dispatch(queued[i],loop,pcb);
    }
    kernel_socket_protocol_leave(&scope);

    CHECK(tcp_owner_lock(&scope,owner,0));
    unsigned before=STATS_GET(tcp.cachehit);
    u32_t packets[2]={server[0]->tcp->boaros_segs_in,server[1]->tcp->boaros_segs_in};
    struct socket_tcp_input input[4];
    unsigned saves=network_host_irq_saves;
    CHECK(tcp_owner_take_input(owner,input,4)==4);
    CHECK(network_host_irq_saves==saves+1 && owner->head==2 && owner->count==1);
    for (unsigned i=0;i<4;i++) {
        CHECK(input[i].packet==queued[i]);
        tcp_owner_receive(owner,&input[i]);
    }
    CHECK(server[0]->tcp->boaros_segs_in==packets[0]+2 &&
          server[1]->tcp->boaros_segs_in==packets[1]+2);
    CHECK(STATS_GET(tcp.cachehit)==before+4);
    CHECK(tcp_owner_take_input(owner,input,4)==1 && input[0].packet==queued[4]);
    tcp_owner_receive(owner,&input[0]);
    CHECK(!owner->count && STATS_GET(tcp.cachehit)==before+5);
    kernel_socket_protocol_leave(&scope);

    struct netif other={.num=(u8_t)(loop->num+1)};
    kernel_socket_protocol_enter(&scope);
    CHECK(tcp_promote(client[1],&scope));
    tcp_lookup_test_dispatch(tcp_lookup_test_packet(server[1]->tcp,&other),&other,server[1]->tcp);
    kernel_socket_protocol_leave(&scope);
    CHECK(!kernel_socket_set_bound_device(server[1],"lo"));

    CHECK(tcp_owner_lock(&scope,owner,0));
    unsigned drops=STATS_GET(tcp.drop);
    tcp_lookup_test_drain(owner);
    CHECK(STATS_GET(tcp.drop)==drops+1 && server[1]->tcp->boaros_segs_in==packets[1]+2);
    struct tcp_pcb *sender=client[1]->tcp;
    struct pbuf *direct=tcp_lookup_test_packet(server[1]->tcp,loop);
    int result;
    CHECK(tcp_local_output(sender,direct,loop,&sender->local_ip,&sender->remote_ip,&result) && result==ERR_OK);
    pbuf_free(direct);
    tcp_lookup_test_drain(owner);
    CHECK(server[1]->tcp->boaros_segs_in==packets[1]+3);
    tcp_abandon(sender,0);
    kernel_socket_protocol_leave(&scope);

    /* A queued packet reaches the TIME_WAIT branch after the active socket
     * changes state, then is dropped after owner-side retirement. */
    kernel_socket_protocol_enter(&scope);
    CHECK(tcp_promote(client[0],&scope));
    for(unsigned j=0;j<2;j++)
        tcp_lookup_test_dispatch(tcp_lookup_test_packet(server[0]->tcp,loop),loop,server[0]->tcp);
    kernel_socket_protocol_leave(&scope);
    CHECK(tcp_owner_lock(&scope,owner,0));
    struct tcp_pcb *retired=server[0]->tcp;
    u32_t opposite=client[0]->tcp->boaros_segs_in;
    TCP_RMV_ACTIVE(retired);
    tcp_set_state(retired,TIME_WAIT);
    boaros_lwip_tcp_pcb_timewait(retired);
    boaros_lwip_tcp_timewait_register(retired);
    drops=STATS_GET(tcp.drop);
    tcp_lookup_test_drain(owner);
    CHECK(STATS_GET(tcp.drop)==drops);
    tcp_abandon(retired,0);
    CHECK(!server[0]->tcp);
    tcp_lookup_test_drain(owner);
    CHECK(STATS_GET(tcp.drop)==drops+1 && client[0]->tcp->boaros_segs_in==opposite);
    tcp_abandon(client[0]->tcp,0);
    tcp_abandon(server[1]->tcp,0);
    kernel_socket_protocol_leave(&scope);

    for(unsigned i=0;i<2;i++) {
        kernel_socket_destroy(server[i]);
        kernel_socket_destroy(client[i]);
        kernel_socket_destroy(listener[i]);
    }
    CHECK(!owner->count && !owner->context.active && !owner->context.timewait);
    CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    tcp_owner_count=0;
    puts("PASS owned TCP lookup: batched FIFO wrap, binding changes, direct loopback, TIME_WAIT and retirement");
}

static void tcp_owner_placement(void)
{
    enum { OWNERS = 3, PAIRS = OWNERS+1 };
    struct kernel_socket *listener[PAIRS]={0},*client[PAIRS]={0},*server[PAIRS]={0};
    for (unsigned i=0;i<PAIRS;i++) connected_pair(&listener[i],&client[i],&server[i]);
    tcp_lookup_test_start();
    for (unsigned cpu=2;cpu<=OWNERS;cpu++) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        owner->index=cpu;
        kernel_raw_lock_init(&owner->ingress,KERNEL_RAW_RANK_OBJECT+1);
        kernel_wait_queue_init(&owner->work);
        kernel_mutex_init(&owner->mutex,26,(uintptr_t)&owner->mutex);
        boaros_lwip_tcp_context_init(&owner->context);
    }
    tcp_owner_count=OWNERS;
    /* One device completion can unblock orphaned FINs on every shard. */
    struct kernel_wait_node nodes[OWNERS]={0};
    unsigned wakes[OWNERS]={0};
    for (unsigned cpu=1;cpu<=OWNERS;cpu++) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        kernel_wait_node_init_callback(&nodes[cpu-1],tcp_inline_ack_ready,&wakes[cpu-1]);
        kernel_wait_queue_add(&owner->work,&nodes[cpu-1]);
        owner->waiting=1;
        orphan_nic_wait|=1U<<cpu;
    }
    kernel_socket_network_capacity();
    kernel_socket_network_capacity();
    CHECK(orphan_nic_ready==orphan_nic_wait);
    for (unsigned cpu=1;cpu<=OWNERS;cpu++) {
        CHECK(wakes[cpu-1]==1 && !tcp_owner_at(cpu)->waiting);
        CHECK(!kernel_wait_node_remove_sync(&nodes[cpu-1]));
    }
    orphan_nic_ready=orphan_nic_wait=0;

    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    for (unsigned i=0;i<PAIRS;i++) {
        struct tcp_pcb *pcb=client[i]->tcp;
        /* Distinct listener ports allow different connects to share one
         * preferred owner without sharing any actual tuple. */
        unsigned port=50000;
        while (tcp_flow_hash(&pcb->local_ip,port,&pcb->remote_ip,pcb->remote_port)%OWNERS)
            port++;
        pcb->local_port=server[i]->tcp->remote_port=port;
    }
    unsigned used=0;
    for (unsigned i=0;i<OWNERS;i++) {
        CHECK(tcp_promote(client[i],&scope));
        unsigned cpu=tcp_socket_cpu(client[i]);
        struct tcp_pcb reverse=*server[i]->tcp;
        reverse.boaros_loopback=0;
        unsigned peers;
        CHECK(tcp_pick_owner(&reverse,OWNERS,tcp_pcb_hash(&reverse),&peers)==cpu && !peers);
        CHECK(tcp_promote(server[i],&scope));
        CHECK(cpu && cpu==tcp_socket_cpu(server[i]) && !(used & (1U<<cpu)));
        used |= 1U<<cpu;
        CHECK(client[i]->tcp->boaros_loopback_peer==server[i]->tcp);
    }
    kernel_socket_protocol_leave(&scope);

    unsigned freed=tcp_socket_cpu(client[1]);
    CHECK(tcp_owner_lock(&scope,tcp_owner_at(freed),0));
    struct tcp_pcb *closed[2]={client[1]->tcp,server[1]->tcp};
    for (unsigned i=0;i<2;i++) {
        struct tcp_pcb *pcb=closed[i];
        TCP_RMV_ACTIVE(pcb);
        tcp_set_state(pcb,TIME_WAIT);
        boaros_lwip_tcp_pcb_timewait(pcb);
        boaros_lwip_tcp_timewait_register(pcb);
    }
    kernel_socket_protocol_leave(&scope);
    kernel_socket_protocol_enter(&scope);
    CHECK(tcp_promote(client[OWNERS],&scope) && tcp_promote(server[OWNERS],&scope));
    CHECK(tcp_socket_cpu(client[OWNERS])==freed && tcp_socket_cpu(server[OWNERS])==freed);
    kernel_socket_protocol_leave(&scope);

    for (unsigned i=0;i<PAIRS;i++) {
        CHECK(tcp_owner_lock(&scope,tcp_owner_at(tcp_socket_cpu(client[i])),0));
        tcp_abandon(client[i]->tcp,0);
        tcp_abandon(server[i]->tcp,0);
        kernel_socket_protocol_leave(&scope);
        kernel_socket_destroy(client[i]);
        kernel_socket_destroy(server[i]);
        kernel_socket_destroy(listener[i]);
    }
    for (unsigned cpu=1;cpu<=OWNERS;cpu++) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        CHECK(!tcp_owner_active[cpu] && !owner->context.active && !owner->context.timewait);
        CHECK(!kernel_wait_queue_close(&owner->work) && !kernel_wait_queue_destroy(&owner->work));
    }
    puts("PASS TCP owner placement: colliding tuples, paired peers and retired route capacity");
}
#endif

static void tcp_more_service(void)
{
    for(unsigned i=0;i<8;i++)
        kernel_socket_service_pending((struct kernel_socket_service_budget){16,16,1});
}

static void tcp_more_read(struct kernel_socket *socket, const char *bytes, unsigned size)
{
    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request read={0};
    char output[32768];
    CHECK(size<=sizeof(output));
    CHECK(kernel_socket_reserve_read(socket,0,&read,&pin,size,KERNEL_SOCKET_MSG_DONTWAIT,NULL)==(int)size);
    kernel_socket_copy_read(&read,0,output,size);
    CHECK(kernel_socket_finish_read(&read,0)==size && !memcmp(output,bytes,size));
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     tcp_ack_now(socket->tcp);CHECK(tcp_output(socket->tcp)==ERR_OK);kernel_socket_protocol_leave(&scope);}
    tcp_more_service();
}

static void tcp_more_contract(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    CHECK(write_buffer(client,"abc",3,KERNEL_SOCKET_MSG_MORE)==3);
    tcp_more_service();
    CHECK(!server->rx_bytes && client->tcp->unsent && client->tcp->boaros_cork_pending);
    uint32_t deadline=client->tcp->boaros_cork_deadline;
    CHECK(boaros_lwip_tcp_cork_delay(sys_now())==200);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     struct boaros_lwip_tcp_context moved;boaros_lwip_tcp_context_init(&moved);
     CHECK(boaros_lwip_tcp_context_move_active(&boaros_lwip_tcp_default_context,&moved,client->tcp));
     CHECK(boaros_lwip_tcp_cork_delay(sys_now())==UINT32_MAX && moved.active==client->tcp);
     CHECK(moved.active->boaros_cork_deadline==deadline);
     CHECK(boaros_lwip_tcp_context_move_active(&moved,&boaros_lwip_tcp_default_context,client->tcp));
     CHECK(!moved.active && boaros_lwip_tcp_cork_delay(sys_now())==200);
     kernel_socket_protocol_leave(&scope);}
    clock_ns+=100000000;
    CHECK(write_buffer(client,"def",3,KERNEL_SOCKET_MSG_MORE)==3);
    tcp_more_service();
    CHECK(!server->rx_bytes && client->tcp->boaros_cork_deadline==deadline);
    CHECK(write_buffer(client,"g",1,0)==1);
    tcp_more_service();tcp_more_read(server,"abcdefg",7);
    CHECK(!client->tcp->boaros_cork_pending);

    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    CHECK(write_buffer(client,"n",1,KERNEL_SOCKET_MSG_MORE)==1);
    tcp_more_service();CHECK(!server->rx_bytes);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    tcp_more_service();tcp_more_read(server,"n",1);

    CHECK(write_buffer(client,"timeout",7,KERNEL_SOCKET_MSG_MORE)==7);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     clock_ns+=199000000;CHECK(!boaros_lwip_tcp_cork_due(1) && !server->rx_bytes);
     clock_ns+=1000000;CHECK(boaros_lwip_tcp_cork_due(1)==1);
     kernel_socket_protocol_leave(&scope);}
    tcp_more_service();tcp_more_read(server,"timeout",7);
    CHECK(!client->tcp->boaros_cork_pending);

    /* Control output sends the ACK while retaining the application tail. */
    CHECK(write_buffer(client,"ack",3,KERNEL_SOCKET_MSG_MORE)==3);
    tcp_more_service();CHECK(!server->rx_bytes);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     tcp_ack_now(client->tcp);
     CHECK(tcp_output(client->tcp)==ERR_OK && !(client->tcp->flags&TF_ACK_NOW));
     kernel_socket_protocol_leave(&scope);}
    tcp_more_service();CHECK(!server->rx_bytes && client->tcp->unsent);
    CHECK(write_buffer(client,"!",1,0)==1);
    tcp_more_service();tcp_more_read(server,"ack!",4);

    unsigned mss=tcp_mss(client->tcp);static char payload[32768];
    CHECK(mss+3<sizeof(payload));memset(payload,'m',mss+3);
    CHECK(write_buffer(client,payload,mss+3,KERNEL_SOCKET_MSG_MORE)==(int)mss+3);
    /* Output has published the full segment even before incoming ACK processing. */
    CHECK(TCP_SEQ_GEQ(client->tcp->snd_nxt,client->tcp->snd_lbb-3));
    tcp_more_service();CHECK(server->rx_bytes>=mss);
    clock_ns+=200000000;tcp_more_service();tcp_more_read(server,payload,mss+3);

    /* Absolute millisecond deadlines survive clock wraparound. */
    clock_ns=((uint64_t)UINT32_MAX-100)*1000000;
    CHECK(write_buffer(client,"wrap",4,KERNEL_SOCKET_MSG_MORE)==4);
    CHECK(boaros_lwip_tcp_cork_delay(sys_now())==200);
    clock_ns+=200000000;tcp_more_service();tcp_more_read(server,"wrap",4);
    CHECK(write_buffer(client,"fin",3,KERNEL_SOCKET_MSG_MORE)==3);
    CHECK(!kernel_socket_shutdown(client,1));tcp_more_service();tcp_more_read(server,"fin",3);
    CHECK(server->peer_closed);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    tcp_more_service();kernel_socket_network_purge_orphans();tcp_more_service();
    CHECK(!heap_live && boaros_lwip_tcp_cork_delay(sys_now())==UINT32_MAX);

    struct kernel_socket *second_listener=NULL,*second_client=NULL,*second_server=NULL;
    listener=client=server=NULL;
    connected_pair(&listener,&client,&server);
    connected_pair(&second_listener,&second_client,&second_server);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    CHECK(!kernel_socket_set_option(second_client,KERNEL_SOCKET_CORK,1));
    CHECK(write_buffer(client,"older",5,0)==5);
    struct boaros_lwip_tcp_context moved;
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     boaros_lwip_tcp_context_init(&moved);
     CHECK(boaros_lwip_tcp_context_move_active(&boaros_lwip_tcp_default_context,&moved,client->tcp));
     kernel_socket_protocol_leave(&scope);}
    clock_ns+=100000000;
    CHECK(write_buffer(second_client,"later",5,0)==5);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     CHECK(boaros_lwip_tcp_context_move_active(&moved,&boaros_lwip_tcp_default_context,client->tcp));
     kernel_socket_protocol_leave(&scope);}
    clock_ns+=100000000;tcp_more_service();
    CHECK(!second_server->rx_bytes);
    tcp_more_read(server,"older",5);
    clock_ns+=100000000;tcp_more_service();
    tcp_more_read(second_server,"later",5);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    kernel_socket_destroy(second_client);kernel_socket_destroy(second_server);kernel_socket_destroy(second_listener);
    tcp_more_service();kernel_socket_network_purge_orphans();tcp_more_service();
    CHECK(!heap_live && boaros_lwip_tcp_cork_delay(sys_now())==UINT32_MAX);
    puts("PASS TCP MSG_MORE: syscall tail, separate ACK, full MSS, fixed deadline/wrap, NODELAY push, FIN and timer ownership");
}

static void tcp_cork_contract(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);int value;
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_CORK,&value) && value==1);
    CHECK(write_buffer(client,"abc",3,0)==3 && write_buffer(client,"d",1,KERNEL_SOCKET_MSG_MORE)==1);
    tcp_more_service();CHECK(!server->rx_bytes);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     CHECK(tcp_output(client->tcp)==ERR_OK);kernel_socket_protocol_leave(&scope);}
    tcp_more_service();CHECK(!server->rx_bytes);
    clock_ns+=199000000;tcp_more_service();CHECK(!server->rx_bytes);
    clock_ns+=1000000;tcp_more_service();tcp_more_read(server,"abcd",4);
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_CORK,&value) && value==1);
    CHECK(write_buffer(client,"e",1,0)==1);tcp_more_service();CHECK(!server->rx_bytes);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    tcp_more_service();tcp_more_read(server,"e",1);
    CHECK(write_buffer(client,"f",1,0)==1);tcp_more_service();CHECK(!server->rx_bytes);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,0));
    tcp_more_service();tcp_more_read(server,"f",1);

    /* Uncork without NODELAY does not erase an outstanding small segment. */
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,0));
    CHECK(write_buffer(client,"r",1,0)==1);tcp_more_service();CHECK(client->tcp->unacked);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    CHECK(write_buffer(client,"s",1,0)==1 && !kernel_socket_set_option(client,KERNEL_SOCKET_CORK,0));
    tcp_more_service();CHECK(server->rx_bytes==1 && client->tcp->unsent);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     tcp_ack_now(server->tcp);CHECK(tcp_output(server->tcp)==ERR_OK);kernel_socket_protocol_leave(&scope);}
    tcp_more_service();tcp_more_read(server,"rs",2);

    unsigned mss=tcp_mss(client->tcp);static char payload[32768];memset(payload,'m',sizeof(payload));
    CHECK(mss+1<sizeof(payload) && !kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    CHECK(write_buffer(client,payload,mss+1,0)==(int)mss+1);tcp_more_service();
    CHECK(server->rx_bytes==mss && client->tcp->unsent && client->tcp->unsent->len==1);
    tcp_more_read(server,payload,mss);CHECK(!server->rx_bytes);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,0));tcp_more_service();tcp_more_read(server,payload,1);

    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    CHECK(write_buffer(client,"tail",4,0)==4 && write_buffer(server,"q",1,0)==1);
    tcp_more_service();tcp_more_read(client,"q",1);
    CHECK(!server->rx_bytes && !server->tcp->unacked && client->tcp->unsent);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,0));tcp_more_service();tcp_more_read(server,"tail",4);

    /* Retransmission is older sequence space, never a withheld new tail. */
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     CHECK(tcp_write(client->tcp,"r",1,TCP_WRITE_FLAG_COPY)==ERR_OK && tcp_output(client->tcp)==ERR_OK);
     CHECK(client->tcp->unacked && !client->tcp->unsent);
     CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
     CHECK(tcp_write(client->tcp,"tail",4,TCP_WRITE_FLAG_COPY)==ERR_OK);
     CHECK(tcp_rexmit(client->tcp)==ERR_OK && tcp_output(client->tcp)==ERR_OK);
     CHECK(client->tcp->unsent && client->tcp->unsent->len==4);
     kernel_socket_protocol_leave(&scope);}
    tcp_more_service();CHECK(server->rx_bytes==1);tcp_more_read(server,"r",1);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,0));tcp_more_service();tcp_more_read(server,"tail",4);

    /* A window update retains a newer MORE suffix merged with an older push. */
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_CORK,1));
    tcpwnd_size_t window=client->tcp->snd_wnd;client->tcp->snd_wnd=0;
    CHECK(write_buffer(client,"a",1,0)==1 && !kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    CHECK(write_buffer(client,"b",1,KERNEL_SOCKET_MSG_MORE)==1);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     client->tcp->snd_wnd=window;CHECK(tcp_output(client->tcp)==ERR_OK && client->tcp->unsent);
     kernel_socket_protocol_leave(&scope);}
    tcp_more_service();CHECK(!server->rx_bytes);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    tcp_more_service();tcp_more_read(server,"ab",2);

    /* A full application admission budget must push before waiting for room,
     * even when CORK and MSG_MORE are both active. */
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_SNDBUF,0));
    window=client->tcp->snd_wnd;client->tcp->snd_wnd=0;
    struct kernel_open_file_description *pin=(void *)client;
    struct kernel_socket_write_request write={0};kernel_socket_stream_begin(&write,&pin);
    CHECK(kernel_socket_stream_reserve(&write,4608,KERNEL_SOCKET_MSG_MORE)==4608);
    CHECK(kernel_socket_stream_commit(&write,payload,4608,KERNEL_SOCKET_MSG_MORE)==4608);
    CHECK(kernel_socket_stream_reserve(&write,1,KERNEL_SOCKET_MSG_MORE)==-KERNEL_EAGAIN);
    client->tcp->snd_wnd=window;tcp_more_service();
    kernel_socket_stream_finish(&write);CHECK(pin==(void *)client);
    tcp_more_read(server,payload,4608);

    CHECK(write_buffer(client,"abort",5,0)==5);tcp_more_service();CHECK(client->tcp->boaros_cork_pending);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
     tcp_abort(client->tcp);CHECK(!client->tcp);kernel_socket_protocol_leave(&scope);}
    tcp_more_service();CHECK(boaros_lwip_tcp_cork_delay(sys_now())==UINT32_MAX);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    tcp_more_service();kernel_socket_network_purge_orphans();tcp_more_service();CHECK(!heap_live);
    puts("PASS TCP_CORK: persistent tail, deadline, NODELAY/uncork Minshall, MSS, retransmission, window/push, pressure and abort cleanup");
}

static void tcp_detached_copy(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=client->tcp;
    u16_t mss=boaros_lwip_tcp_detached_mss(pcb);
    u32_t sequence=pcb->snd_lbb;
    tcpwnd_size_t room=pcb->snd_buf;
    CHECK(!pcb->unsent && !pcb->snd_queuelen && mss>16 && 2U*mss+7<=room);
    kernel_socket_protocol_leave(&scope);
    static unsigned char source[2 * BOAROS_LWIP_LOOPBACK_MSS + 7];
    static unsigned char output[sizeof(source)];
    unsigned length=2U*mss+7;
    CHECK(length<=sizeof(source));
    for (unsigned i=0;i<length;i++) source[i]=(unsigned char)(31*i+3);
    const struct kernel_socket_write_segment vector[]={{source,17},{source+17,length-17}};
    unsigned pool=MEMP_STATS_GET(used,MEMP_TCP_SEG);
    struct tcp_seg *prepared=NULL;
    CHECK(boaros_lwip_tcp_preparev(vector,2,(u16_t)length,mss,&prepared)==ERR_OK);
    CHECK(prepared && prepared->next && prepared->next->next && !prepared->next->next->next);
    CHECK(MEMP_STATS_GET(used,MEMP_TCP_SEG)==pool);
    memset(source,0,length);

    kernel_socket_protocol_enter(&scope);
    u16_t written;
    CHECK(!pcb->unsent && pcb->snd_lbb==sequence && pcb->snd_buf==room);
    struct tcp_seg *first=prepared, *suffix=first->next;
    CHECK(boaros_lwip_tcp_publishv(pcb,&prepared,mss-1,0,&written)==ERR_WOULDBLOCK);
    CHECK(!written && prepared==first && !pcb->unsent && pcb->snd_lbb==sequence);
    CHECK(boaros_lwip_tcp_publishv(pcb,&prepared,mss,0,&written)==ERR_OK && written==mss);
    CHECK(prepared==suffix && pcb->unsent==first && !first->next && pcb->snd_queuelen==1);
    CHECK(pcb->snd_lbb==sequence+mss && pcb->snd_buf==room-mss);
    CHECK(!(TCPH_FLAGS(first->tcphdr)&TCP_PSH) && tcp_output(pcb)==ERR_OK);
    kernel_socket_protocol_leave(&scope);
    tcp_segs_free(prepared); prepared=NULL;
    for (unsigned i=0;i<8 && !server->rx_bytes;i++)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(server,0,&read,&pin,mss,0,NULL)==mss);
    kernel_socket_copy_read(&read,0,output,mss);
    CHECK(kernel_socket_finish_read(&read,0)==mss && pin==(void *)server);
    for (unsigned i=0;i<mss;i++) CHECK(output[i]==(unsigned char)(31*i+3));

    /* Leave room for one full segment. A prepared prefix survives a later
     * allocation failure and the device can still retain its packet. */
    struct tcp_seg *held[MEMP_NUM_TCP_SEG] = {0}; unsigned count=0;
    while (count<MEMP_NUM_TCP_SEG &&
           boaros_lwip_tcp_preparev(vector,2,mss,mss,&held[count])==ERR_OK) count++;
    CHECK(count>1 && count<MEMP_NUM_TCP_SEG && !held[count]);
    tcp_segs_free(held[--count]);
    mem_size_t heap=STATS_GET(mem.used);
    CHECK(boaros_lwip_tcp_preparev(vector,2,(u16_t)(2*mss),mss,&prepared)==ERR_MEM);
    CHECK(prepared && prepared->len==mss && !prepared->next);
    struct pbuf *submitted=prepared->p;
    u16_t trimmed = submitted->tot_len - 8;
    pbuf_realloc(submitted, trimmed);
    CHECK(submitted->tot_len == trimmed);
    pbuf_ref(submitted);
    tcp_segs_free(prepared);
    CHECK(STATS_GET(mem.used)>heap);
    pbuf_free(submitted);
    CHECK(STATS_GET(mem.used)==heap);
    while (count) tcp_segs_free(held[--count]);
    kernel_socket_protocol_enter(&scope);
    if (client->tcp) tcp_abort(client->tcp);
    if (server->tcp) tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    for (unsigned i=0;i<8;i++) (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(MEMP_STATS_GET(used,MEMP_TCP_SEG)==pool && !heap_live);
    puts("PASS detached TCP COPY: immutable final pbuf, live prefix publication, untouched suffix and allocation rollback");
}

static void tcp_reset_receive_retry(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    tcp_nagle_disable(client->tcp);
    CHECK(write_buffer(client,"kept",4,0)==4);
    netif_poll_all();
    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(server,0,&read,&pin,4,0,NULL)==4);
    heap_fail_after=1;
#if BOAROS_USER_SMP
    heap_fail_again=1;
#endif
    CHECK(write_buffer(client,"x",1,0)==1);
    netif_poll_all();
    CHECK(!heap_fail_after && server->receive_retry && server->tcp->refused_data &&
          server->work_links[receive_wait.slot].queued);
#if BOAROS_USER_SMP
    uint64_t generation=receive_generation;
    receive_capacity();
    CHECK(receive_generation==generation+1);
#endif
    reset_retry_socket=server;
    tcp_abort(server->tcp);
    reset_retry_socket=NULL;
    CHECK(reset_retry_observations && !server->tcp && !server->receive_retry &&
          !server->work_links[receive_wait.slot].queued && server->pending_error==-KERNEL_ECONNABORTED);
#if BOAROS_USER_SMP
    unsigned work_locks=state_acquires;
    receive_capacity();
    CHECK(state_acquires==work_locks);
#endif
    kernel_socket_protocol_leave(&scope);
    char bytes[4];kernel_socket_copy_read(&read,0,bytes,sizeof(bytes));
    CHECK(kernel_socket_finish_read(&read,0)==4 && !memcmp(bytes,"kept",4) && pin==(void *)server);
    kernel_socket_protocol_enter(&scope);
    if (client->tcp) tcp_abort(client->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_live && !receive_wait.head);
    puts("PASS TCP abort: retry state and list end together, reserved receive prefix survives, resources returned");
}

static uint16_t checksum_reference(const unsigned char *data, size_t size)
{
    uint64_t sum=0;
    for (size_t i=0; i<size; i++) sum+=(uint32_t)data[i] << (i&1U ? 8 : 0);
    while (sum>>16) sum=(sum&UINT16_MAX)+(sum>>16);
    return (uint16_t)~sum;
}

static void internet_checksum(void)
{
    kernel_socket_network_initialize();
    unsigned char bytes[UINT16_MAX+16];
    for (unsigned i=0; i<sizeof(bytes); i++) bytes[i]=(unsigned char)(i*61^(i>>4));
    for (unsigned offset=0; offset<16; offset++) {
        for (unsigned size=0; size<128; size++)
            CHECK(inet_chksum(bytes+offset,(uint16_t)size)==checksum_reference(bytes+offset,size));
        for (unsigned size=1400; size<1500; size++)
            CHECK(inet_chksum(bytes+offset,(uint16_t)size)==checksum_reference(bytes+offset,size));
        size_t size=UINT16_MAX;
        CHECK(inet_chksum(bytes+offset,(uint16_t)size)==checksum_reference(bytes+offset,size));
    }
    memset(bytes,0xff,sizeof(bytes));
    CHECK(inet_chksum(bytes+7,UINT16_MAX)==checksum_reference(bytes+7,UINT16_MAX));
    for (unsigned i=0; i<sizeof(bytes); i++) bytes[i]=(unsigned char)(i*61^(i>>4));
    unsigned char copy_buf[1600];
    static const unsigned copy_sizes[]={0,1,2,3,4,5,7,8,9,11,12,13,15,16,31,32,33,47,63,64,65,127,128,1459,1460,1461,1472,1500};
    for (unsigned dst_off=0; dst_off<8; dst_off++) {
        for (unsigned src_off=0; src_off<8; src_off++) {
            for (unsigned k=0; k<sizeof(copy_sizes)/sizeof(copy_sizes[0]); k++) {
                uint16_t sz=(uint16_t)copy_sizes[k];
                memset(copy_buf,0xa5,sizeof(copy_buf));
                uint16_t sum=boaros_lwip_internet_copy_sum(copy_buf+dst_off,bytes+src_off,sz);
                CHECK(!memcmp(copy_buf+dst_off,bytes+src_off,sz));
                CHECK((uint16_t)~sum==checksum_reference(bytes+src_off,sz));
            }
        }
    }
    puts("PASS Internet checksum: all alignments, odd tails, MTU-size input, copy-sum and carry folding");
}

static void tcp_loopback_checksum(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *loop=loopback_netif();
    struct netif ethernet={0};
    ip4_addr_t local,mask,empty;
    IP4_ADDR(&local,10,77,0,2);IP4_ADDR(&mask,255,255,255,0);ip4_addr_set_zero(&empty);
    CHECK(loop && netif_add(&ethernet,&local,&mask,&empty,NULL,route_interface_init,ip_input));
#if LWIP_CHECKSUM_CTRL_PER_NETIF
    CHECK(ethernet.chksum_flags==NETIF_CHECKSUM_ENABLE_ALL &&
          loop->chksum_flags==(NETIF_CHECKSUM_ENABLE_ALL &
              ~(NETIF_CHECKSUM_GEN_TCP|NETIF_CHECKSUM_CHECK_TCP)));
#endif
    const struct ip_globals saved=ip_data;
    ip_data.current_netif=loop;
    ip_addr_copy(ip_data.current_iphdr_src,server->tcp->remote_ip);
    ip_addr_copy(ip_data.current_iphdr_dest,server->tcp->local_ip);
    struct pbuf *wire=pbuf_alloc(PBUF_RAW,TCP_HLEN+1,PBUF_RAM);CHECK(wire);
    struct tcp_hdr *header=wire->payload;
    memset(header,0,TCP_HLEN);
    header->src=lwip_htons(server->tcp->remote_port);
    header->dest=lwip_htons(server->tcp->local_port);
    header->seqno=lwip_htonl(server->tcp->rcv_nxt);
    header->ackno=lwip_htonl(server->tcp->lastack);
    header->wnd=lwip_htons(8192);
    TCPH_HDRLEN_FLAGS_SET(header,5,TCP_ACK);
    ((char *)header)[TCP_HLEN]='x';
    header->chksum=ip_chksum_pseudo(wire,IP_PROTO_TCP,wire->tot_len,
        ip_current_src_addr(),ip_current_dest_addr())^lwip_htons(1);
    CHECK(ip_chksum_pseudo(wire,IP_PROTO_TCP,wire->tot_len,ip_current_src_addr(),ip_current_dest_addr()));
    struct pbuf *local_packet=pbuf_clone(PBUF_RAW,PBUF_RAM,wire);CHECK(local_packet);
    unsigned errors=STATS_GET(tcp.chkerr);
    /* The destination interface is lo in both calls; ingress is what matters. */
    ip_data.current_input_netif=&ethernet;
    tcp_input(wire,&ethernet);
    CHECK(STATS_GET(tcp.chkerr)==errors+1 && !server->rx_bytes);
    ip_data.current_input_netif=loop;
    tcp_input(local_packet,loop);
    char received=0;
    CHECK(STATS_GET(tcp.chkerr)==errors+1 && server->rx_bytes==1 &&
          pbuf_copy_partial(server->packets_head->payload,&received,1,0)==1 && received=='x');
    ip_data=saved;
    netif_remove(&ethernet);
    if(client->tcp)tcp_abandon(client->tcp,0);
    if(server->tcp)tcp_abandon(server->tcp,0);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,0});
    puts("PASS TCP checksum: the same bad checksum is rejected on Ethernet ingress and ignored on internal lo");
}

static struct pbuf *tcp_train_test_packet(const struct tcp_pcb *pcb,
                                         uint32_t seq, const void *data, u16_t bytes,
                                         int bad_checksum)
{
    struct pbuf *p=pbuf_alloc(PBUF_RAW,IP_HLEN+TCP_HLEN+bytes,PBUF_RAM);
    CHECK(p);
    memset(p->payload,0,p->len);
    CHECK(!pbuf_remove_header(p,IP_HLEN));
    struct tcp_hdr *h=p->payload;
    h->src=lwip_htons(pcb->remote_port);
    h->dest=lwip_htons(pcb->local_port);
    h->seqno=lwip_htonl(seq);
    h->ackno=lwip_htonl(pcb->lastack);
    h->wnd=lwip_htons(8192);
    TCPH_HDRLEN_FLAGS_SET(h,5,TCP_ACK);
    memcpy((char *)p->payload+TCP_HLEN,data,bytes);
    h->chksum=ip_chksum_pseudo(p,IP_PROTO_TCP,p->tot_len,&pcb->remote_ip,&pcb->local_ip);
    if (bad_checksum) h->chksum^=1;
    return p;
}

static void tcp_train_input(struct kernel_socket *server, struct netif *ethernet, int bad_checksum)
{
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=server->tcp;
    const struct ip_globals old=ip_data;
    ip_data.current_netif=ethernet;
    ip_data.current_input_netif=ethernet;
    ip_addr_copy(ip_data.current_iphdr_src,pcb->remote_ip);
    ip_addr_copy(ip_data.current_iphdr_dest,pcb->local_ip);
    ip_data.current_ip_header_tot_len=IP_HLEN;
#if BOAROS_USER_SMP
    int serial=!tcp_socket_cpu(server);
#else
    int serial=1;
#endif
    if (serial) boaros_lwip_tcp_ack_batch_begin();
    struct pbuf *frames[]={tcp_train_test_packet(pcb,pcb->rcv_nxt,"ab",2,0),
                          tcp_train_test_packet(pcb,pcb->rcv_nxt+2,"cd",2,bad_checksum)};
    for (unsigned i=0;i<2;i++) {
        ip_data.current_ip4_header=(void *)((char *)frames[i]->payload-IP_HLEN);
        tcp_input(frames[i],ethernet);
    }
    if (serial) boaros_lwip_tcp_ack_batch_end();
    ip_data=old;
    kernel_socket_protocol_leave(&scope);
#if BOAROS_USER_SMP
    if (!serial) CHECK(tcp_try_receive_prefix(tcp_owner_at(tcp_socket_cpu(server)))==2);
#endif
}

static void tcp_receive_train_contract(int multicores)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    kernel_socket_network_initialize();
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif ethernet={0};
    ip4_addr_t local,mask,empty;
    IP4_ADDR(&local,10,77,0,2);IP4_ADDR(&mask,255,255,255,0);ip4_addr_set_zero(&empty);
    CHECK(netif_add(&ethernet,&local,&mask,&empty,NULL,route_interface_init,ip_input));
#if BOAROS_USER_SMP
    if (multicores) {
        tcp_lookup_test_start();
        CHECK(tcp_promote(server,&scope));
    }
#else
    (void)multicores;
#endif
    kernel_socket_protocol_leave(&scope);

    uint32_t seq=server->tcp->rcv_nxt;
    uint32_t segments=server->tcp->boaros_segs_in;
    tcp_train_input(server,&ethernet,0);
    CHECK(server->tcp->rcv_nxt==seq+4 && server->tcp->snd_wl1==seq+2 &&
          server->tcp->boaros_segs_in==segments+2 && server->tcp->boaros_rcv_mss==2 && server->rx_bytes==4 &&
          server->packets_head==server->packets_tail && server->packets_head->payload->boaros_tcp_coalesced);
    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request request={0};
    char data[8]={0};
    struct kernel_uaccess_iovec iov={(uintptr_t)data,4};
    struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
    CHECK(kernel_socket_reserve_read(server,NULL,&request,&pin,4,0,NULL)==4);
    user_remaining=3;
    CHECK(kernel_socket_read_user(&request,NULL,&cursor)==-KERNEL_EFAULT && request.completed_bytes==2);
    user_remaining=SIZE_MAX;
    CHECK(kernel_socket_finish_read(&request,1)==2 && server->rx_bytes==2);
    CHECK(kernel_socket_reserve_read(server,NULL,&request,&pin,2,0,NULL)==2);
    kernel_socket_copy_read(&request,0,data,2);
    CHECK(!memcmp(data,"cd",2) && kernel_socket_finish_read(&request,0)==2);

    unsigned errors=STATS_GET(tcp.chkerr);
    tcp_train_input(server,&ethernet,1);
    CHECK(STATS_GET(tcp.chkerr)==errors+1 && server->rx_bytes==2);
    CHECK(kernel_socket_reserve_read(server,NULL,&request,&pin,2,0,NULL)==2);
    CHECK(kernel_socket_finish_read(&request,0)==2);
    tcp_train_filter.references=1;
    CHECK(!kernel_socket_filter_set(server,(void *)&tcp_train_filter));
    tcp_train_input(server,&ethernet,0);
    CHECK(tcp_train_filter.calls==2 && server->rx_bytes==4 &&
          server->packets_head!=server->packets_tail && !server->packets_head->payload->boaros_tcp_coalesced);
    CHECK(!kernel_socket_filter_set(server,NULL) && !tcp_train_filter.references);

#if BOAROS_USER_SMP
    if (multicores) {
        CHECK(tcp_owner_lock(&scope,tcp_owner_at(tcp_socket_cpu(server)),0));
        if (server->tcp) tcp_abandon(server->tcp,0);
        kernel_socket_protocol_leave(&scope);
    }
#endif
    kernel_socket_protocol_enter(&scope);
    if (server->tcp) tcp_abandon(server->tcp,0);
    if (client->tcp) tcp_abandon(client->tcp,0);
    netif_remove(&ethernet);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,0});
    puts("PASS TCP receive train: wire accounting, original copy-fault boundary, bad checksum and per-frame filter");
}

static void queue_loopback_tcp_frame(const struct tcp_pcb *pcb, struct pbuf *frame)
{
    CHECK(!pbuf_add_header(frame, IP_HLEN));
    struct ip_hdr *network = frame->payload;
    IPH_VHL_SET(network, 4, 5);
    IPH_LEN_SET(network, lwip_htons(frame->tot_len));
    IPH_PROTO_SET(network, IP_PROTO_TCP);
    IPH_TTL_SET(network, 64);
    ip4_addr_copy(network->src, *ip_2_ip4(&pcb->remote_ip));
    ip4_addr_copy(network->dest, *ip_2_ip4(&pcb->local_ip));
    IPH_CHKSUM_SET(network, inet_chksum(network, IP_HLEN));
    CHECK(netif_loop_output(loopback_netif(), frame) == ERR_OK);
    pbuf_free(frame);
}

static void queue_loopback_train_frame(const struct tcp_pcb *pcb, uint32_t seq,
    const unsigned char *data, u16_t bytes, int split_view)
{
    struct pbuf *frame = tcp_train_test_packet(pcb, seq, data, bytes, 0);
    if (split_view) {
        pbuf_realloc(frame, TCP_HLEN + bytes - 1);
        struct pbuf *last = pbuf_alloc(PBUF_RAW, 1, PBUF_RAM);
        CHECK(last);
        *(unsigned char *)last->payload = data[bytes - 1];
        pbuf_cat(frame, last);
    }
    queue_loopback_tcp_frame(pcb, frame);
}

static void tcp_loopback_train_contract(void)
{
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    kernel_socket_network_initialize();
    connected_pair(&listener, &client, &server);
    static unsigned char body[2 * BOAROS_LWIP_LOOPBACK_MSS];
    static unsigned char user_buffer[sizeof(body) + 8] __attribute__((aligned(8)));
    for (unsigned i = 0; i < sizeof(body); i++) body[i] = (unsigned char)(i * 17U + i / 251U);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    unsigned mss = tcp_mss(client->tcp);
    CHECK(mss && 2 * mss <= sizeof(body));
    client->tcp->cwnd = 2 * mss;
    CHECK(tcp_write(client->tcp, body, (u16_t)(2 * mss), TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(client->tcp) == ERR_OK);
    netif_poll_all();
    CHECK(server->rx_bytes == 2 * mss && server->packets_head == server->packets_tail);
    CHECK(server->packets_head->payload->boaros_tcp_coalesced &&
          pbuf_clen(server->packets_head->payload) == 4);
    kernel_socket_protocol_leave(&scope);

    unsigned char *user = user_buffer + 3;
    struct kernel_open_file_description *pin = (void *)server;
    struct kernel_socket_read_request request = {0};
    struct kernel_uaccess_iovec iov = {(uintptr_t)user, 2 * mss};
    struct kernel_uaccess_iov_cursor cursor = {&iov, 1, 0, 0};
    CHECK(kernel_socket_reserve_read(server, NULL, &request, &pin, 2 * mss, 0, NULL) == (int)(2 * mss));
    user_remaining = mss + 1;
    CHECK(kernel_socket_read_user(&request, NULL, &cursor) == -KERNEL_EFAULT && request.completed_bytes == mss);
    user_remaining = SIZE_MAX;
    CHECK(!memcmp(user, body, mss));
    CHECK(kernel_socket_finish_read(&request, 1) == mss && server->rx_bytes == mss);
    CHECK(kernel_socket_reserve_read(server, NULL, &request, &pin, mss, 0, NULL) == (int)mss);
    kernel_socket_copy_read(&request, 0, user, mss);
    CHECK(!memcmp(user, body + mss, mss) && kernel_socket_finish_read(&request, 0) == mss);

    const u16_t header_splits[]={8, IP_HLEN+5};
    for (unsigned i=0;i<LWIP_ARRAYSIZE(header_splits);i++) {
        tcp_more_service();
        kernel_socket_protocol_enter(&scope);
        struct netif *loop=loopback_netif();
        CHECK(!loop->loop_first);
        tcp_nagle_disable(client->tcp);
        CHECK(tcp_write(client->tcp,"ok",2,TCP_WRITE_FLAG_COPY)==ERR_OK);
        CHECK(tcp_output(client->tcp)==ERR_OK && loop->loop_first);
        struct pbuf *frame=loop->loop_first;
        CHECK(frame->tot_len==IP_HLEN+TCP_HLEN+2 && frame->next==loop->loop_last);
        struct pbuf *first=pbuf_alloc(PBUF_RAW,header_splits[i],PBUF_RAM);
        struct pbuf *rest=pbuf_alloc(PBUF_RAW,frame->tot_len-header_splits[i],PBUF_RAM);
        CHECK(first && rest);
        pbuf_cat(first,rest);
        CHECK(pbuf_copy(first,frame)==ERR_OK);
        loop->loop_first=loop->loop_last=NULL;
        pbuf_free(frame);
        CHECK(netif_loop_output(loop,first)==ERR_OK && loop->loop_first->len==IP_HLEN+TCP_HLEN);
        pbuf_free(first);
        netif_poll_all();
        kernel_socket_protocol_leave(&scope);
        tcp_more_read(server,"ok",2);
    }

    /* Two payload views in the first wire frame cannot become independent
     * fault boundaries inside a coalesced receive. Keep both frames separate. */
    kernel_socket_protocol_enter(&scope);
    uint32_t seq = server->tcp->rcv_nxt;
    queue_loopback_train_frame(server->tcp, seq, body, mss, 1);
    queue_loopback_train_frame(server->tcp, seq + mss, body + mss, mss, 0);
    netif_poll_all();
    CHECK(server->rx_bytes == 2 * mss && server->packets_head != server->packets_tail);
    CHECK(!server->packets_head->payload->boaros_tcp_coalesced &&
          pbuf_clen(server->packets_head->payload) == 3);
    if (server->tcp) tcp_abandon(server->tcp, 0);
    if (client->tcp) tcp_abandon(client->tcp, 0);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server); kernel_socket_destroy(client); kernel_socket_destroy(listener);
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,0});
    puts("PASS loopback TCP receive train: shared body views preserve an unaligned fault prefix and reject a split frame");
}

static void deliver_plain_ack(struct tcp_pcb *pcb, struct netif *inp, u32_t ack)
{
    struct pbuf *p = pbuf_alloc(PBUF_RAW, TCP_HLEN, PBUF_RAM);
    CHECK(p);
    struct tcp_hdr *h = p->payload;
    memset(h, 0, sizeof(*h));
    h->src = lwip_htons(pcb->remote_port);
    h->dest = lwip_htons(pcb->local_port);
    h->seqno = lwip_htonl(pcb->rcv_nxt);
    h->ackno = lwip_htonl(ack);
    h->wnd = lwip_htons(TCPWND16(pcb->snd_wnd));
#if LWIP_WND_SCALE
    h->wnd = lwip_htons(TCPWND16(pcb->snd_wnd >> pcb->snd_scale));
#endif
    TCPH_HDRLEN_FLAGS_SET(h, 5, TCP_ACK);
    h->chksum = ip_chksum_pseudo(p, IP_PROTO_TCP, TCP_HLEN, &pcb->remote_ip, &pcb->local_ip);
    tcp_input(p, inp);
}

static void tcp_ack_receive_batch(void)
{
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    connected_pair(&listener, &client, &server);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb = client->tcp;
    struct netif *loop = loopback_netif();
    const struct ip_globals saved = ip_data;
    struct ip_hdr network = {0};
    IPH_VHL_SET(&network, 4, 5);
    ip_data.current_ip4_header = &network;
    ip_data.current_ip_header_tot_len = IP_HLEN;
    ip_data.current_netif = loop;
    ip_data.current_input_netif = loop;
    ip_addr_copy(ip_data.current_iphdr_src, pcb->remote_ip);
    ip_addr_copy(ip_data.current_iphdr_dest, pcb->local_ip);
    static unsigned char bytes[2 * BOAROS_LWIP_LOOPBACK_MSS];
    u16_t mss = tcp_mss(pcb);
    CHECK(2U*mss <= sizeof(bytes));
    pcb->cwnd = 2U*mss;
    pcb->ssthresh = 3U*mss;
    u32_t start = pcb->lastack;
    CHECK(tcp_write(pcb, bytes, 2U*mss, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && pcb->snd_nxt == start + 2U*mss && pcb->unacked);
    CHECK(pcb->unacked->next == pcb->unacked_tail && !pcb->unacked_tail->next);
    boaros_lwip_tcp_ack_batch_begin();
    deliver_plain_ack(pcb, loop, start + mss);
    CHECK(pcb->lastack == start);
    deliver_plain_ack(pcb, loop, start + 2U*mss);
    CHECK(pcb->lastack == start);
    boaros_lwip_tcp_ack_batch_end();
    CHECK(pcb->lastack == start + 2U*mss && !pcb->unacked && !pcb->unacked_tail);
    CHECK(pcb->cwnd == 3U*mss && pcb->bytes_acked == mss);
    start = pcb->lastack;
    CHECK(tcp_write(pcb, bytes, 2U*mss, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && pcb->snd_nxt == start + 2U*mss);
    boaros_lwip_tcp_ack_batch_begin();
    deliver_plain_ack(pcb, loop, start + mss);
    CHECK(pcb->lastack == start);
    deliver_plain_ack(pcb, loop, start + mss);
    CHECK(pcb->lastack == start + mss && pcb->dupacks == 1);
    CHECK(pcb->unacked && pcb->unacked == pcb->unacked_tail);
    deliver_plain_ack(pcb, loop, start + 3U*mss);
    CHECK(pcb->lastack == start + mss && pcb->unacked);
    deliver_plain_ack(pcb, loop, start + 2U*mss);
    boaros_lwip_tcp_ack_batch_end();
    CHECK(pcb->lastack == start + 2U*mss && !pcb->unacked && !pcb->unacked_tail);

    CHECK(tcp_write(pcb, bytes, 2U*mss, TCP_WRITE_FLAG_COPY) == ERR_OK);
    CHECK(tcp_output(pcb) == ERR_OK && pcb->unacked && pcb->unacked->next);
    struct tcp_seg *first = pcb->unacked, *last = pcb->unacked_tail;
    CHECK(tcp_rexmit(pcb) == ERR_OK && pcb->unacked == last && pcb->unacked_tail == last);
    CHECK(tcp_output(pcb) == ERR_OK && pcb->unacked == first && first->next == last);
    CHECK(pcb->unacked_tail == last && !last->next);
    CHECK(tcp_rexmit_rto_prepare(pcb) == ERR_OK && !pcb->unacked && !pcb->unacked_tail);
    CHECK(pcb->unsent == first && pcb->unsent_tail == last);
    CHECK(tcp_output(pcb) == ERR_OK && pcb->unacked == first && pcb->unacked_tail == last);
    ip_data = saved;
    tcp_abandon(client->tcp, 0);
    tcp_abandon(server->tcp, 0);
    netif_poll_all();
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    CHECK(!heap_live);
    puts("PASS TCP ACK receive batch retains per-ACK congestion accounting");
}

static struct {
    unsigned calls;
    struct { u16_t credit; tcpwnd_size_t window; uint32_t received; } events[7];
} loopback_ack_observation;

static err_t observe_loopback_ack(void *context, struct tcp_pcb *pcb, u16_t credit)
{
    struct kernel_socket *socket = context;
    unsigned i = loopback_ack_observation.calls++;
    CHECK(i < LWIP_ARRAYSIZE(loopback_ack_observation.events));
    loopback_ack_observation.events[i].credit = credit;
    loopback_ack_observation.events[i].window = pcb->snd_wnd;
    loopback_ack_observation.events[i].received = socket->rx_bytes;
    return tcp_data_sent(socket, pcb, credit);
}

static void queue_loopback_ack(const struct tcp_pcb *pcb, u32_t seq, u32_t ack,
                               u16_t wnd, const char *body, u16_t length)
{
    struct pbuf *frame = tcp_train_test_packet(pcb, seq, body, length, 0);
    struct tcp_hdr *tcp = frame->payload;
    tcp->ackno = lwip_htonl(ack);
    tcp->wnd = lwip_htons(wnd);
    tcp->chksum = 0;
    tcp->chksum = ip_chksum_pseudo(frame, IP_PROTO_TCP, frame->tot_len,
                                  &pcb->remote_ip, &pcb->local_ip);
    queue_loopback_tcp_frame(pcb, frame);
}

static void queue_loopback_control_ack(struct tcp_pcb *peer, u32_t seq, u32_t ack,
                                       tcpwnd_size_t window)
{
    u32_t saved_snd_nxt = peer->snd_nxt, saved_rcv_nxt = peer->rcv_nxt;
    u32_t saved_right_edge = peer->rcv_ann_right_edge;
    tcpwnd_size_t saved_window = peer->rcv_ann_wnd;
    peer->snd_nxt = seq;
    peer->rcv_nxt = ack;
    peer->rcv_ann_wnd = window;
    CHECK(tcp_send_empty_ack(peer) == ERR_OK);
    CHECK(loopback_netif()->loop_last->boaros_loopback_transfer == BOAROS_LOOPBACK_QUEUED);
    peer->snd_nxt = saved_snd_nxt;
    peer->rcv_nxt = saved_rcv_nxt;
    peer->rcv_ann_right_edge = saved_right_edge;
    peer->rcv_ann_wnd = saved_window;
}

static void tcp_loopback_ack_receive_batch(void)
{
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    connected_pair(&listener, &client, &server);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *loop = loopback_netif();
    struct tcp_pcb *pcb = client->tcp;
    tcpwnd_size_t window = pcb->snd_wnd;
    u16_t wire_window = TCPWND16(window);
#if LWIP_WND_SCALE
    wire_window = TCPWND16(window >> pcb->snd_scale);
#endif
    u16_t bytes = 256;
    u16_t initial_credit = tcp_sndbuf(pcb);
    u32_t start = pcb->lastack, seq = pcb->rcv_nxt;
    u32_t segments = pcb->boaros_segs_in;
    CHECK(!loop->loop_first && wire_window && window >= 6U*bytes);
    pcb->cwnd = 6U*bytes;
    tcp_nagle_disable(pcb);
    tcp_sent(pcb, observe_loopback_ack);

    /* Queue input first so this budget handles only the fixture's inbound
     * frames. tcp_output below puts six real segments on the unacked list. */
    mem_size_t control_heap = STATS_GET(mem.used);
    queue_loopback_control_ack(server->tcp, seq, start + bytes, window);
    queue_loopback_control_ack(server->tcp, seq, start + 2U*bytes, window);
    queue_loopback_control_ack(server->tcp, seq, start + 2U*bytes, window);
    queue_loopback_control_ack(server->tcp, seq, start + 3U*bytes, 0);
    queue_loopback_control_ack(server->tcp, seq, start + 4U*bytes, window);
    queue_loopback_control_ack(server->tcp, seq, start + 5U*bytes, window);
    CHECK(STATS_GET(mem.used) == control_heap);
    queue_loopback_ack(pcb, seq, start + 4U*bytes, wire_window, "x", 1);
    queue_loopback_control_ack(server->tcp, seq + 1, start + 6U*bytes, window);
    unsigned char payload[256] = {0};
    for (unsigned i = 0; i < 6; i++) {
        CHECK(tcp_write(pcb, payload, bytes, TCP_WRITE_FLAG_COPY) == ERR_OK);
        CHECK(tcp_output(pcb) == ERR_OK);
    }
    CHECK(pcb->snd_nxt == start + 6U*bytes && !pcb->unsent && !pcb->unsent_tail && pcb->unacked);
    CHECK(netif_poll_budget(loop, 3) == 3);
    CHECK(pcb->lastack == start + 2U*bytes && pcb->dupacks == 1 &&
          loopback_ack_observation.calls == 2);
    CHECK(netif_poll_budget(loop, 5) == 5);
    CHECK(loopback_ack_observation.calls == 6);
    for (unsigned i = 0; i < 6; i++) {
        CHECK(loopback_ack_observation.events[i].credit == bytes);
    }
    CHECK(loopback_ack_observation.events[0].window == window &&
          loopback_ack_observation.events[1].window == window);
    CHECK(loopback_ack_observation.events[2].window == 0);
    CHECK(loopback_ack_observation.events[3].window == window &&
          !loopback_ack_observation.events[4].received &&
          loopback_ack_observation.events[5].received == 1);
    CHECK(pcb->lastack == start + 6U*bytes && !pcb->unacked &&
          tcp_sndbuf(pcb) == initial_credit && pcb->boaros_segs_in == segments + 8);
    CHECK(client->rx_bytes == 1 && pbuf_get_at(client->packets_head->payload, 0) == 'x');

    struct pbuf *borrowed[BOAROS_LWIP_LOOPBACK_ACK_SLOTS];
    unsigned free_slots = BOAROS_LWIP_LOOPBACK_ACK_SLOTS - MEMP_STATS_GET(used, MEMP_TCP_LOOPBACK_ACK);
    for (unsigned i = 0; i < free_slots; ++i) {
        borrowed[i] = boaros_lwip_pbuf_alloc_loopback_ack();
        CHECK(borrowed[i]);
    }
    control_heap = STATS_GET(mem.used);
    queue_loopback_control_ack(server->tcp, seq, start + 6U*bytes, window);
    CHECK(STATS_GET(mem.used) > control_heap);
    for (unsigned i = 0; i < free_slots; ++i) pbuf_free(borrowed[i]);

    tcp_abandon(client->tcp, 0);
    tcp_abandon(server->tcp, 0);
    netif_poll_all();
    CHECK(!MEMP_STATS_GET(used, MEMP_TCP_LOOPBACK_ACK));
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    CHECK(!heap_live);
    puts("PASS loopback TCP ACK receive batch returns credit in window and data order");
}

static struct tcp_pcb *close_to_timewait(struct kernel_socket *client, struct kernel_socket *server)
{
    /* Only protocol packets advance. No budget is given to deferred socket work. */
    struct tcp_pcb *pcb=client->tcp;
    CHECK(kernel_socket_shutdown(client, 1) == 0);
    netif_poll_all();
    CHECK(kernel_socket_shutdown(server, 1) == 0);
    netif_poll_all();
    CHECK(pcb->state==TIME_WAIT && !pcb->callback_arg && !pcb->errf);
    CHECK(!client->tcp && !server->tcp && client->peer_closed);
    return pcb;
}

static void timewait_owner(unsigned mode)
{
    struct kernel_socket *listener = NULL, *client = NULL, *server = NULL;
    connected_pair(&listener, &client, &server);
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    struct tcp_pcb *borrowed = close_to_timewait(client, server);
    unsigned owned_before = heap_live;
    if (mode == 0) {
        unsigned limit = MEMP_STATS_GET(avail, MEMP_TCP_PCB);
        CHECK(limit > 32);
        void **held = calloc(limit, sizeof(*held));
        CHECK(held);
        struct tcp_pcb *closing = tcp_new(), *last_ack = tcp_new();
        CHECK(closing && last_ack);
        tcp_set_state(closing, CLOSING);
        tcp_set_state(last_ack, LAST_ACK);
        TCP_REG_ACTIVE(closing);
        TCP_REG_ACTIVE(last_ack);
        unsigned count = 0;
        while (MEMP_STATS_GET(used, MEMP_TCP_PCB) < limit) {
            held[count] = memp_malloc(MEMP_TCP_PCB);
            CHECK(held[count++]);
        }
        CHECK(tcp_tw_pcbs == borrowed && !memp_malloc(MEMP_TCP_PCB));
        struct tcp_pcb *next = tcp_new();
        CHECK(next==borrowed && next->state==CLOSED && !next->callback_arg);
        CHECK(!tcp_tw_pcbs && MEMP_STATS_GET(used, MEMP_TCP_PCB) == limit);
        CHECK(!tcp_new() && tcp_active_pcbs == last_ack && last_ack->next == closing);
        CHECK(client->tcp == NULL && client->peer_closed && heap_live == owned_before);
        tcp_abandon(last_ack, 0);
        tcp_abandon(closing, 0);
        tcp_abort(next);
        for (unsigned i = 0; i < count; ++i) memp_free(MEMP_TCP_PCB, held[i]);
        free(held);
    } else if (mode == 1) {
        for (unsigned i = 0; i <= 2U * TCP_MSL / TCP_SLOW_INTERVAL + 1; ++i) tcp_slowtmr();
        CHECK(client->tcp == NULL && client->peer_closed && heap_live == owned_before);
    } else {
        kernel_socket_destroy(client); client = NULL;
        CHECK(borrowed->callback_arg == NULL && borrowed->errf == NULL);
        tcp_abort(borrowed);
        CHECK(heap_live + 1 == owned_before);
    }
    if (client) kernel_socket_destroy(client);
    kernel_socket_destroy(server); kernel_socket_destroy(listener);
    kernel_socket_protocol_leave(&irq);
    CHECK(!heap_live && !tcp_tw_pcbs);
    printf("PASS TIME_WAIT owner %s without deferred socket service\n", mode == 0 ? "bounded admission and closing-state preservation" : mode == 1 ? "timer expiry" : "already destroyed");
}

static void raw_error(void *context, err_t error) { (void)context; (void)error; abort(); }
static void raw_owner_control(void)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    unsigned marker = 17;
    for (unsigned with_arg = 0; with_arg < 2; ++with_arg) {
        struct tcp_pcb *pcb = tcp_new(); CHECK(pcb);
        tcp_arg(pcb, with_arg ? &marker : NULL); tcp_err(pcb, raw_error);
        pcb->state = TIME_WAIT; boaros_lwip_tcp_timewait_register(pcb);
        tcp_abort(pcb);
    }
    kernel_socket_protocol_leave(&irq);
    CHECK(marker == 17 && !heap_live);
    puts("PASS unowned raw TIME_WAIT PCBs do not invoke a socket owner");
}

struct raw_tcp_observation {
    struct tcp_pcb *accepted;
    const char *payload;
    unsigned bytes, closed;
};
static err_t raw_tcp_received(void *context,struct tcp_pcb *pcb,struct pbuf *p,err_t error)
{
    struct raw_tcp_observation *observation=context;
    CHECK(error==ERR_OK);
    if (!p) { observation->closed++; return ERR_OK; }
    char bytes[3];
    CHECK(p->tot_len==sizeof(bytes) && pbuf_copy_partial(p,bytes,sizeof(bytes),0)==sizeof(bytes));
    CHECK(!memcmp(bytes,observation->payload,sizeof(bytes)));
    observation->bytes+=sizeof(bytes);tcp_recved(pcb,p->tot_len);pbuf_free(p);
    return ERR_OK;
}
static void raw_tcp_error(void *context,err_t error)
{
    struct raw_tcp_observation *observation=context;
    CHECK(error==ERR_CLSD);observation->accepted=NULL;
}
static err_t raw_tcp_accepted(void *context,struct tcp_pcb *pcb,err_t error)
{
    struct raw_tcp_observation *observation=context;
    CHECK(error==ERR_OK && !observation->accepted);
    observation->accepted=pcb;
    tcp_arg(pcb,context);tcp_recv(pcb,raw_tcp_received);tcp_err(pcb,raw_tcp_error);
    return ERR_OK;
}
static void raw_tcp_ingress(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    for (unsigned ipv6=0;ipv6<2;ipv6++) {
        struct raw_tcp_observation observation={.payload="raw"};
        ip_addr_t address;
        if (ipv6) IP_ADDR6_HOST(&address,0,0,0,1);
        else IP_ADDR4(&address,127,0,0,1);
        struct tcp_pcb *listener=tcp_new_ip_type(ipv6?IPADDR_TYPE_V6:IPADDR_TYPE_V4);
        struct tcp_pcb *client=tcp_new_ip_type(ipv6?IPADDR_TYPE_V6:IPADDR_TYPE_V4);
        CHECK(listener && client && tcp_bind(listener,&address,0)==ERR_OK);
        listener=tcp_listen(listener);CHECK(listener);
        tcp_arg(listener,&observation);tcp_accept(listener,raw_tcp_accepted);
        tcp_arg(client,&observation);tcp_recv(client,raw_tcp_received);tcp_err(client,raw_error);
        CHECK(tcp_connect(client,&address,listener->local_port,NULL)==ERR_OK);
        netif_poll_all();
        CHECK(observation.accepted && client->state==ESTABLISHED);
        CHECK(tcp_write(client,observation.payload,3,TCP_WRITE_FLAG_COPY)==ERR_OK && tcp_output(client)==ERR_OK);
        netif_poll_all();CHECK(observation.bytes==3);
        CHECK(tcp_shutdown(client,0,1)==ERR_OK);netif_poll_all();
        CHECK(observation.closed==1);
        CHECK(tcp_shutdown(observation.accepted,0,1)==ERR_OK);netif_poll_all();
        CHECK(observation.closed==2 && !observation.accepted && client->state==TIME_WAIT);
        /* A late segment traverses the TIME_WAIT ingress path with the raw
         * callback argument still owned by this caller. RST leaves it alive. */
        tcp_rst(client,client->rcv_nxt,client->snd_nxt,&client->remote_ip,&client->local_ip,
                client->remote_port,client->local_port);
        netif_poll_all();CHECK(client->state==TIME_WAIT && client->callback_arg==&observation);
        tcp_abort(client);CHECK(tcp_close(listener)==ERR_OK);netif_poll_all();
        CHECK(!tcp_active_pcbs && !tcp_tw_pcbs && !lwip_stats.mem.used && !heap_live);
        printf("PASS IPv%u raw TCP callback context survives listen, handshake, data and TIME_WAIT ingress\n",ipv6?6:4);
    }
    kernel_socket_protocol_leave(&scope);
}

static struct {
    struct kernel_socket *sender;
    struct socket_packet *incoming;
    struct kernel_socket_read_request *read;
    unsigned live;
} unix_destroy_race;

static void finish_during_unix_destroy(void *allocation)
{
    CHECK(allocation==unix_destroy_race.incoming && arch_interrupt_is_enabled());
    CHECK(unix_destroy_race.sender->destroying==1 && unix_destroy_race.sender->unix_packets==1);
    CHECK(kernel_socket_finish_read(unix_destroy_race.read,0)==4);
    /* The closer still uses sender after this callback. Returning its last
     * packet must not transfer final release until that cleanup is complete. */
    CHECK(unix_destroy_race.sender->destroying==1 && !unix_destroy_race.sender->unix_packets &&
        !unix_destroy_race.sender->unix_memory && heap_live+1==unix_destroy_race.live);
}

static void unix_destroy_interleaving(void)
{
    unsigned before=heap_live;
    struct kernel_socket *sender=0,*receiver=0;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&sender,&receiver));
    CHECK(write_buffer(sender,"sent",4,0)==4);
    CHECK(write_buffer(receiver,"back",4,0)==4);
    struct kernel_open_file_description *owner=(void *)receiver;
    struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(receiver,0,&read,&owner,4,0, NULL)==4 && !owner);
    char bytes[4];
    kernel_socket_copy_read(&read,0,bytes,sizeof(bytes));
    CHECK(!memcmp(bytes,"sent",sizeof(bytes)) && heap_live==before+4);
    unix_destroy_race.sender=sender;
    unix_destroy_race.incoming=sender->packets_head;
    unix_destroy_race.read=&read;
    unix_destroy_race.live=heap_live;
    heap_release_once=finish_during_unix_destroy;
    kernel_socket_destroy(sender);
    CHECK(!heap_release_once && !read.socket && owner==(void *)receiver && !receiver->rx_bytes);
    CHECK(heap_live==before+1);
    kernel_socket_destroy(receiver);
    CHECK(heap_live==before);
    memset(&unix_destroy_race,0,sizeof(unix_destroy_race));
    puts("PASS UNIX destroy preemption: last sent packet returned during incoming cleanup, closer retains final release");
}

static void unix_sender_owner(void)
{
    kernel_socket_network_initialize();
    static unsigned char bytes[65537];
    for(unsigned reverse=0;reverse<2;reverse++) {
        struct kernel_socket *sender=0,*receiver=0;
        CHECK(kernel_socket_pair(&test_heap,SOCKET_DGRAM,&sender,&receiver)==0);
        CHECK(kernel_socket_set_option(receiver,KERNEL_SOCKET_RCVBUF,0)==0);
        CHECK(write_buffer(sender,bytes,sizeof(bytes),0)==sizeof(bytes));
        if(reverse) {
            kernel_socket_destroy(receiver);
            CHECK(write_buffer(sender,bytes,1,KERNEL_SOCKET_MSG_NOSIGNAL)==-KERNEL_ECONNREFUSED);
            CHECK(write_buffer(sender,bytes,1,KERNEL_SOCKET_MSG_NOSIGNAL)==-KERNEL_ENOTCONN);
            kernel_socket_destroy(sender);
        } else {
            kernel_socket_destroy(sender);
            /* Receiver still owns message and dead sender accounting until final drain. */
            kernel_socket_destroy(receiver);
        }
        CHECK(!heap_live);
    }
    unix_destroy_interleaving();
    puts("PASS UNIX queued sender survives endpoint close and returns accounting once in either close order");
}

struct loopback_observation {
    struct udp_pcb *sender;
    ip_addr_t address;
    struct pbuf *payload;
    u16_t port;
    unsigned wakes, received;
    err_t error;
};

static void loopback_wake(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event;CHECK(reason==KERNEL_WAIT_WOKEN);((struct loopback_observation *)node->context)->wakes++;}

static void loopback_receive(void *context, struct udp_pcb *pcb, struct pbuf *packet,
    const ip_addr_t *address, u16_t port)
{
    (void)pcb; (void)address; (void)port;
    char data[3];
    CHECK(packet->tot_len == 3 && pbuf_copy_partial(packet, data, 3, 0) == 3);
    CHECK(!memcmp(data, "new", 3));
    ((struct loopback_observation *)context)->received++;
    pbuf_free(packet);
}

static void loopback_emit(void *context)
{
    struct loopback_observation *observation = context;
    observation->error = udp_sendto(observation->sender, observation->payload,
        &observation->address, observation->port);
    pbuf_free(observation->payload);
    observation->payload = NULL;
}

static void loopback_prepare(struct loopback_observation *observation)
{
    CHECK(!observation->payload);
    observation->payload = pbuf_alloc(PBUF_TRANSPORT, 3, PBUF_RAM);
    CHECK(observation->payload && pbuf_take(observation->payload, "new", 3) == ERR_OK);
}

static void loopback_work(void)
{
    kernel_socket_network_initialize();
    uint64_t frozen = clock_ns;
    u32_t initial_memory = lwip_stats.mem.used;
    u32_t initial_udp = lwip_stats.memp[MEMP_UDP_PCB]->used;
    for (unsigned ipv6 = 0; ipv6 < 2; ++ipv6) {
        struct loopback_observation observation = {0};
        if (ipv6) IP_ADDR6_HOST(&observation.address, 0, 0, 0, 1);
        else IP_ADDR4(&observation.address, 127, 0, 0, 1);
        struct udp_pcb *receiver = udp_new_ip_type(ipv6 ? IPADDR_TYPE_V6 : IPADDR_TYPE_V4);
        observation.sender = udp_new_ip_type(ipv6 ? IPADDR_TYPE_V6 : IPADDR_TYPE_V4);
        CHECK(receiver && observation.sender);
        CHECK(udp_bind(receiver, &observation.address, 0) == ERR_OK);
        observation.port = receiver->local_port;
        udp_recv(receiver, loopback_receive, &observation);
        loopback_prepare(&observation);
        struct kernel_wait_node work_node={.callback=loopback_wake,.context=&observation};
        kernel_wait_queue_init(&model_work_queue);model_work_queue.head=model_work_queue.tail=&work_node;
        kernel_socket_network_hooks(&model_work_queue, NULL, NULL, &observation);
        struct kernel_socket_service_result service = kernel_socket_service_pending(
            (struct kernel_socket_service_budget){0, 8, 0});
        CHECK(!service.runnable && !work_pending_snapshot());
        struct kernel_socket_protocol_scope empty_scope;
        kernel_socket_protocol_enter(&empty_scope);
        unsigned empty_locks = state_acquires;
        service = socket_service_owned(&empty_scope, (struct kernel_socket_service_budget){8, 0, 0}, 0);
        CHECK(!service.sockets && state_acquires == empty_locks + 1);
        kernel_socket_protocol_leave(&empty_scope);

        /* 不运行 timer 或 inline service；真实入队必须发布可运行工作并请求唤醒。 */
        struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
        loopback_emit(&observation);
        loopback_prepare(&observation);loopback_emit(&observation);
        kernel_socket_protocol_leave(&irq);
        CHECK(observation.error == ERR_OK && !observation.received);
        CHECK(work_pending_snapshot() && observation.wakes==1);
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){0, 1, 0});
        CHECK(service.packets == 1 && !service.timers && observation.received == 1 && service.runnable);
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){0, 1, 0});
        CHECK(service.packets == 1 && observation.received == 2 && !service.runnable);

        /* 模拟 protocol timer 在本批 loopback 阶段之后入队；返回值仍须报告新工作。 */
        unsigned before_wakes = observation.wakes;
        loopback_prepare(&observation);
        sys_timeout(0, loopback_emit, &observation);
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){0, 1, 1});
        CHECK(observation.error == ERR_OK && service.packets == 0 && service.timers == 1);
        CHECK(service.runnable && work_pending_snapshot() && observation.wakes > before_wakes);
        CHECK(observation.received == 2);
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){0, 1, 0});
        CHECK(service.packets == 1 && !service.timers && observation.received == 3);
        CHECK(!service.runnable && !work_pending_snapshot());

        void *held[MEM_SIZE / 1024 + 128];
        unsigned count = 0;
        void *allocation;
        u32_t before_memory = lwip_stats.mem.used;
        loopback_prepare(&observation);
        while ((allocation = mem_malloc(1024)) != NULL) {
            CHECK(count < sizeof(held) / sizeof(held[0])); held[count++] = allocation;
        }
        while ((allocation = mem_malloc(1)) != NULL) {
            CHECK(count < sizeof(held) / sizeof(held[0])); held[count++] = allocation;
        }
        before_wakes = observation.wakes;
        kernel_socket_protocol_enter(&irq);
        loopback_emit(&observation);
        kernel_socket_protocol_leave(&irq);
        CHECK(observation.error == ERR_MEM && observation.wakes == before_wakes);
        CHECK(!work_pending_snapshot() && observation.received == 3);
        while (count) mem_free(held[--count]);
        CHECK(lwip_stats.mem.used == before_memory);
        loopback_prepare(&observation);
        kernel_socket_protocol_enter(&irq);
        loopback_emit(&observation);
        kernel_socket_protocol_leave(&irq);
        CHECK(observation.error == ERR_OK && work_pending_snapshot());
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){0, 1, 0});
        CHECK(service.packets == 1 && !service.timers && observation.received == 4);

        before_wakes = observation.wakes;
        loopback_prepare(&observation);
        kernel_socket_protocol_enter(&irq);
        loopback_emit(&observation);
        service = kernel_socket_service_owned(&irq,(struct kernel_socket_service_budget){0, 1, 0});
        kernel_socket_protocol_leave(&irq);
        CHECK(service.packets == 1 && observation.received == 5 && !service.runnable);
        CHECK(observation.wakes == before_wakes);

        struct kernel_socket *socket = NULL;
        CHECK(!kernel_socket_create(&test_heap, ipv6 ? KERNEL_SOCKET_AF_INET6 : KERNEL_SOCKET_AF_INET,
            SOCKET_DGRAM, 0, &socket));
        kernel_socket_protocol_enter(&irq);
        socket_schedule(socket, SOCKET_WORK_OUTPUT);
        CHECK(work_pending_snapshot());
        service = kernel_socket_service_owned(&irq, (struct kernel_socket_service_budget){1, 0, 0});
        kernel_socket_protocol_leave(&irq);
        CHECK(service.sockets == 1 && !service.runnable && observation.wakes == before_wakes);

        kernel_socket_protocol_enter(&irq);
        socket_schedule(socket, SOCKET_WORK_OUTPUT);
        kernel_socket_protocol_leave(&irq);
        CHECK(work_pending_snapshot() && observation.wakes == before_wakes + 1);
        service = kernel_socket_service_pending((struct kernel_socket_service_budget){1, 0, 0});
        CHECK(service.sockets == 1 && !service.runnable);
        kernel_socket_destroy(socket);

        udp_remove(observation.sender); udp_remove(receiver);
        kernel_socket_network_hooks(NULL, NULL, NULL, NULL);
        CHECK(clock_ns == frozen && lwip_stats.mem.used == initial_memory);
        CHECK(lwip_stats.memp[MEMP_UDP_PCB]->used == initial_udp);
        printf("PASS IPv%u loopback work publication, late enqueue and OOM rollback with frozen clock\n", ipv6 ? 6 : 4);
    }
}

static void *competing_owner(void *unused)
{
    (void)unused;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(arch_interrupt_is_enabled() && protocol_owner==&test_context && protocol_depth==1);
    CHECK(test_context.allocation_depth==1);
    kernel_socket_protocol_leave(&scope);
    CHECK(arch_interrupt_is_enabled() && !test_context.allocation_depth);
    return NULL;
}
static void protocol_ownership(void)
{
    network_host_irq=0;
    struct kernel_socket_protocol_scope outer,nested;
    kernel_socket_protocol_enter(&outer);
    CHECK(arch_interrupt_is_enabled() && protocol_depth==1 && acquired==1);
    CHECK(protocol_owner==&test_context && test_context.allocation_depth==1);
    uintptr_t enabled=arch_interrupt_save();
    for(unsigned on=0;on<2;on++) {
        if(on) arch_interrupt_restore(enabled);
        unsigned saves=network_host_irq_saves,restores=network_host_irq_restores;
        kernel_socket_protocol_enter(&nested);
        CHECK(arch_interrupt_is_enabled()==(int)on && protocol_depth==2 && acquired==1);
        kernel_socket_protocol_leave(&nested);
        CHECK(arch_interrupt_is_enabled()==(int)on && protocol_depth==1);
        CHECK(network_host_irq_saves==saves && network_host_irq_restores==restores);
        CHECK(acquired==1 && test_context.allocation_depth==1);
    }
    competing=1;
    pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,competing_owner,NULL));
    CHECK(!pthread_mutex_lock(&handshake));
    while(!waiter_registered) CHECK(!pthread_cond_wait(&handshake_changed,&handshake));
    CHECK(acquired==1 && protocol_owner==&test_context);
    CHECK(!pthread_mutex_unlock(&handshake));
    kernel_socket_protocol_leave(&outer);
    CHECK(!arch_interrupt_is_enabled() && !test_context.allocation_depth);
    CHECK(!pthread_join(thread,NULL));
    CHECK(acquired==2 && !protocol_depth && !protocol_owner);
    puts("PASS protocol owner: outer IRQ enabled, nested preserves IRQ on/off without IRQ operations, competing owner waits, entry IRQ and allocation depth restored");
}

static void protocol_transaction(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.port=23100,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM, 0,&listener));
    CHECK(!kernel_socket_bind(listener,&address) && !kernel_socket_listen(listener,4));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM, 0,&client));
    int connected=kernel_socket_connect(client,&address,0);
    CHECK(!connected || connected==-KERNEL_EINPROGRESS);
    for(unsigned i=0;i<4;i++) (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!kernel_socket_accept(listener,&server, NULL));
    struct kernel_open_file_description *pin=(void *)client;
    struct kernel_socket_write_request write={0};
    kernel_socket_stream_begin(&write,&pin);
    CHECK(kernel_socket_stream_reserve(&write,1,0)==1);
    unsigned locks=acquired,services=protocol_services;
    /* 模拟outer归还时获得资格的下一调用者，必须已经看到本批服务结果。 */
    handoff_peer=server;handoff_bytes=1;
    CHECK(kernel_socket_stream_commit(&write,"x",1,0)==1);
    CHECK(!handoff_peer && acquired==locks+1 && protocol_services==services+1);
    locks=acquired;
    kernel_socket_stream_finish(&write);
    CHECK(pin==(void *)client && acquired==locks);
    struct kernel_open_file_description *reader=(void *)server;
    struct kernel_socket_read_request read={0};
    locks=acquired;services=protocol_services;
    CHECK(kernel_socket_reserve_read(server,NULL,&read,&reader,1,0, NULL)==1);
    CHECK(acquired==locks && protocol_services==services);
    CHECK(kernel_socket_finish_read(&read,0)==1 && reader==(void *)server);
    CHECK(acquired==locks+1 && protocol_services==services);
    CHECK(!server->receive_credit && !server->retired_head && !(server->work_flags & SOCKET_WORK_REAP));
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    locks=acquired;services=protocol_services;
    CHECK(write_buffer(client,"y",1,0)==1);
    CHECK(acquired==locks && protocol_services==services);
    kernel_socket_protocol_leave(&scope);
    locks=acquired;
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(acquired==locks+1);
    kernel_socket_protocol_enter(&scope);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    for(unsigned i=0;i<4;i++) (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    puts("PASS socket transaction: send service before handoff, inline read retirement, no nested service");
}

static void receive_prefix(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *sender=NULL,*receiver=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&sender,&receiver));
    CHECK(write_buffer(sender,"abc",3,0)==3);
    CHECK(write_buffer(sender,"defg",4,0)==4);
    CHECK(write_buffer(sender,"hijkl",5,0)==5);
    struct kernel_open_file_description *pin=(void *)receiver;
    struct kernel_socket_read_request request={0};
    unsigned locks=acquired;
    CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,10,0, NULL)==10);
    char a[2]={0},b[8]={0};
    struct kernel_uaccess_iovec iov[]={{(uintptr_t)a,2},{(uintptr_t)b,8}};
    struct kernel_uaccess_iov_cursor cursor={iov,2,0,0};
    CHECK(!kernel_socket_read_user(&request,(void *)receiver,&cursor));
    CHECK(acquired==locks && !memcmp(a,"ab",2) && !memcmp(b,"cdefghij",8));
    kernel_socket_finish_read(&request,0);
    CHECK(acquired==locks && receiver->rx_bytes==2);
    CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,32,0, NULL)==2);
    struct kernel_open_file_description *other=(void *)receiver;
    struct kernel_socket_read_request second={0};
    CHECK(kernel_socket_reserve_read(receiver,NULL,&second,&other,32,1, NULL)==-KERNEL_EAGAIN && !second.socket);
    CHECK(write_buffer(sender,"late",4,0)==4);
    kernel_socket_destroy(sender);sender=NULL;
    char tail[8]={0};kernel_socket_copy_read(&request,0,tail,2);
    CHECK(!memcmp(tail,"kl",2));kernel_socket_finish_read(&request,0);
    CHECK(receiver->rx_bytes==4 && receiver->peer_closed);
    CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,32,0, NULL)==4);
    allow_ofd_release=1;kernel_socket_abort_read(&request);
    CHECK(!request.socket && !allow_ofd_release && receiver->rx_bytes==4 && !receiver->read_request);
    pin=(void *)receiver;
    CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,32,0, NULL)==4);
    kernel_socket_copy_read(&request,1,tail,3);CHECK(!memcmp(tail,"ate",3));
    kernel_socket_finish_read(&request,0);CHECK(!receiver->rx_bytes);
    kernel_socket_destroy(receiver);
    puts("PASS receive prefix: cross-packet readv uses reserve+finish owners, late append excluded, peer close, competing reader and abort replay");
}

static void receive_packet_chains(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    const char *contents[]={"abcd","efghi","jkl"};
    const unsigned lengths[]={4,5,3};
    for(unsigned i=0;i<3;i++) {
        unsigned first=lengths[i]/2;
        struct pbuf *head=pbuf_alloc(PBUF_RAW,(u16_t)first,PBUF_RAM);
        struct pbuf *tail=pbuf_alloc(PBUF_RAW,(u16_t)(lengths[i]-first),PBUF_RAM);
        CHECK(head && tail && pbuf_take(head,contents[i],(u16_t)first)==ERR_OK &&
            pbuf_take(tail,contents[i]+first,(u16_t)(lengths[i]-first))==ERR_OK);
        pbuf_cat(head,tail);
        /* raw接收边界前TCP已经扣除本packet的接收窗口。 */
        server->tcp->rcv_wnd-=lengths[i];
        CHECK(tcp_data_received(server,server->tcp,head,ERR_OK)==ERR_OK);
    }
    kernel_socket_protocol_leave(&scope);
    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request request={0};
    char a[3]={0},b[9]={0};struct kernel_uaccess_iovec iov[]={{(uintptr_t)a,3},{(uintptr_t)b,9}};
    struct kernel_uaccess_iov_cursor cursor={iov,2,0,0};
    CHECK(kernel_socket_reserve_read(server,NULL,&request,&pin,12,0, NULL)==12);
    user_remaining=7;
    CHECK(kernel_socket_read_user(&request,(void *)server,&cursor)==-KERNEL_EFAULT);
    CHECK(request.completed_bytes==4 && kernel_socket_finish_read(&request,1)==4 && server->rx_bytes==8);
    user_remaining=SIZE_MAX;
    char remaining[8]={0};struct kernel_uaccess_iovec tail_iov={(uintptr_t)remaining,8};
    cursor=(struct kernel_uaccess_iov_cursor){&tail_iov,1,0,0};
    CHECK(kernel_socket_reserve_read(server,NULL,&request,&pin,8,0, NULL)==8);
    CHECK(!kernel_socket_read_user(&request,(void *)server,&cursor));
    CHECK(kernel_socket_finish_read(&request,0)==8 && !memcmp(remaining,"efghijkl",8) && !server->rx_bytes);
    kernel_socket_protocol_enter(&scope);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++) (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    puts("PASS chained packet prefix: readv spans pbuf chains, fault commits preceding whole packet and replays fault packet");
}

static unsigned retired_payloads;
static void retired_payload_free(struct pbuf *payload)
{
    CHECK(payload && protocol_owner == &test_context && protocol_depth && arch_interrupt_is_enabled());
    retired_payloads++;
}
static void *hold_tcp_receive_protocol(void *unused)
{
    (void)unused;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(!pthread_mutex_lock(&remote_gate));
    remote_work = 1;
    CHECK(!pthread_cond_broadcast(&remote_changed));
    while (!remote_done) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    kernel_socket_protocol_leave(&scope);
    return NULL;
}

struct serial_receive_input {
    struct kernel_socket *socket;
    struct kernel_socket_read_request *request;
    struct pbuf *payload;
    unsigned calls;
};

static unsigned serial_receive_inline(void *context)
{
    struct serial_receive_input *input=context;
    struct kernel_socket *socket=input->socket;
    CHECK(input->calls++==0 && input->payload && !kernel_cpu_current()->raw_locks);
    CHECK(protocol_current_owner()==&test_context && arch_interrupt_is_enabled());
    CHECK(socket->read_request==input->request && input->request->pin==(void *)socket);
    CHECK(retired_payloads==1 && !socket->rx_bytes && !socket->receive_credit &&
          !socket->packets_head && !socket->retired_head && !socket->peer_closed);
    CHECK(tcp_data_received(socket,socket->tcp,input->payload,ERR_OK)==ERR_OK);
    input->payload=NULL;
    CHECK(tcp_data_received(socket,socket->tcp,NULL,ERR_OK)==ERR_OK);
    return 1;
}

static void serial_loopback_window_storage(void)
{
    struct kernel_socket *listener=NULL, *sender=NULL, *receiver=NULL;
    connected_pair(&listener, &sender, &receiver);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb blocked=*sender->tcp, ready=*sender->tcp;
    const u16_t segment=BOAROS_LWIP_LOOPBACK_MSS;
    blocked.lastack=blocked.snd_lbb=UINT32_MAX-1024U;
    blocked.snd_wnd=0;
    blocked.cwnd=segment;
    ready.lastack=ready.snd_lbb=blocked.lastack;
    ready.snd_wnd=ready.cwnd=segment;
    void *pool[BOAROS_LWIP_LOOPBACK_BODY_SLOTS-1];
    for (unsigned i=0;i<LWIP_ARRAYSIZE(pool);i++) {
        pool[i]=memp_malloc(MEMP_TCP_LOOPBACK_BODY);
        CHECK(pool[i]);
    }
    unsigned before=heap_live;
    struct pbuf *waiting=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,segment,&blocked,0,segment);
    CHECK(waiting && MEMP_STATS_GET(used,MEMP_TCP_LOOPBACK_BODY)==LWIP_ARRAYSIZE(pool));
    struct pbuf *sending=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,segment,&ready,0,segment);
    CHECK(sending && MEMP_STATS_GET(used,MEMP_TCP_LOOPBACK_BODY)==BOAROS_LWIP_LOOPBACK_BODY_SLOTS);
    pbuf_free(waiting);
    pbuf_free(sending);

    /* Exhaust the ordinary heap and force the connection's private
     * allocation to fail. The last fixed buffer can still stage data. */
    void *filler=mem_malloc(MEM_SIZE-segment/2);
    CHECK(filler);
    heap_fail_after=1;
    waiting=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,segment,&blocked,0,segment);
    CHECK(waiting && !heap_fail_after && !blocked.boaros_progress_buffer && heap_live==before);
    CHECK(MEMP_STATS_GET(used,MEMP_TCP_LOOPBACK_BODY)==BOAROS_LWIP_LOOPBACK_BODY_SLOTS);
    pbuf_free(waiting);
    mem_free(filler);
    for (unsigned i=0;i<LWIP_ARRAYSIZE(pool);i++) memp_free(MEMP_TCP_LOOPBACK_BODY,pool[i]);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(sender);
    kernel_socket_destroy(receiver);
    kernel_socket_destroy(listener);
    tcp_more_service();
    kernel_socket_network_purge_orphans();
    puts("PASS loopback storage admits sending bodies to fixed buffers first and preserves the staging fallback");
}

static void loopback_small_read_ack(void)
{
    struct kernel_socket *listener=NULL,*writer=NULL,*reader=NULL;
    connected_pair(&listener,&writer,&reader);
    /* The first segment establishes the ACK clock. With Nagle enabled,
     * the third write cannot leave until the second is acknowledged. */
    CHECK(write_buffer(writer,"a",1,0)==1);
    tcp_more_service();
    CHECK(!writer->tcp->unacked && reader->rx_bytes==1);
    CHECK(write_buffer(writer,"b",1,0)==1);
    tcp_more_service();
    CHECK(write_buffer(writer,"c",1,0)==1);
    tcp_more_service();
    CHECK(reader->rx_bytes==2 && writer->tcp->unsent && (reader->tcp->flags & TF_ACK_DELAY));
    struct kernel_open_file_description *pin=(void *)reader;
    struct kernel_socket_read_request request={0};
    for (unsigned i=0;i<3;i++) {
        char byte;
        CHECK(kernel_socket_reserve_read(reader,NULL,&request,&pin,1,0,NULL)==1);
        kernel_socket_copy_read(&request,0,&byte,1);
        CHECK(byte=="abc"[i] && kernel_socket_finish_read(&request,0)==1);
        tcp_more_service();
        if (!i) CHECK(writer->tcp->unsent && (reader->tcp->flags & TF_ACK_DELAY));
        else CHECK(!writer->tcp->unsent && reader->rx_bytes==2-i);
    }
    CHECK(!writer->tcp->unacked && !(reader->tcp->flags & TF_ACK_DELAY));

    /* The peer now sends a response between reads. Its next response
     * should carry the ACK instead of generating a separate packet. */
    CHECK(write_buffer(reader,"r",1,0)==1);
    tcp_more_service();
    CHECK(write_buffer(writer,"d",1,0)==1);
    tcp_more_service();
    CHECK(reader->rx_bytes==1 && (reader->tcp->flags & TF_ACK_DELAY));
    uint32_t sent=reader->tcp->boaros_segs_out;
    CHECK(kernel_socket_reserve_read(reader,NULL,&request,&pin,1,0,NULL)==1);
    CHECK(kernel_socket_finish_read(&request,0)==1);
    tcp_more_service();
    CHECK(reader->tcp->boaros_segs_out==sent && (reader->tcp->flags & TF_ACK_DELAY));
    CHECK(write_buffer(reader,"s",1,0)==1);
    tcp_more_service();
    CHECK(!writer->tcp->unacked && reader->tcp->boaros_segs_out==sent+1);
    kernel_socket_destroy(writer);
    kernel_socket_destroy(reader);
    kernel_socket_destroy(listener);
    tcp_more_service();
    kernel_socket_network_purge_orphans();
    CHECK(!heap_live);
}

static void serial_loopback_receive_credit(void)
{
    kernel_socket_network_initialize();
    kernel_wait_queue_init(&model_work_queue);
    kernel_socket_network_hooks(&model_work_queue,NULL,NULL,NULL);
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&socket));
    socket->connected=1;
    socket->tcp_loopback=1;

    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=socket->tcp;
    uint32_t window=pcb->rcv_wnd;
    pcb->rcv_ann_right_edge=window;
    pcb->rcv_nxt=4;
    pcb->rcv_wnd-=4;
    struct pbuf_custom storage={.custom_free_function=retired_payload_free};
    unsigned char bytes[]="data",out[4];
    struct pbuf *payload=pbuf_alloced_custom(PBUF_RAW,4,PBUF_REF,&storage,bytes,4);
    CHECK(payload && tcp_data_received(socket,pcb,payload,ERR_OK)==ERR_OK);
    kernel_socket_protocol_leave(&scope);

    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request request={0};
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==4);
    kernel_socket_copy_read(&request,0,out,4);
    CHECK(kernel_socket_finish_read(&request,0)==4 && !memcmp(out,bytes,4));
    CHECK(retired_payloads==1 && !socket->receive_credit && !socket->retired_head &&
          pcb->rcv_wnd==window && !ready_work.head);
    unsigned allocations_before=heap_allocations;
    kernel_socket_protocol_enter(&scope);
    pcb->rcv_nxt+=4;
    pcb->rcv_wnd-=4;
    payload=pbuf_alloced_custom(PBUF_RAW,4,PBUF_REF,&storage,bytes,4);
    CHECK(payload && tcp_data_received(socket,pcb,payload,ERR_OK)==ERR_OK);
    CHECK(heap_allocations==allocations_before);
    kernel_socket_protocol_leave(&scope);
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==4);
    CHECK(kernel_socket_finish_read(&request,0)==4 && retired_payloads==2);
    kernel_socket_destroy(socket);
    CHECK(!heap_live);

    loopback_small_read_ack();
    struct kernel_socket *listener=NULL,*writer=NULL,*reader=NULL;
    connected_pair(&listener,&writer,&reader);
    CHECK(!kernel_socket_set_option(writer,KERNEL_SOCKET_NODELAY,1));
    static char segment[BOAROS_LWIP_LOOPBACK_MSS];
    const unsigned segments=BOAROS_LWIP_LOOPBACK_WINDOW/sizeof(segment);
    for (unsigned i=0;i<segments;i++) {
        CHECK(write_buffer(writer,segment,sizeof(segment),0)==sizeof(segment));
        kernel_socket_protocol_enter(&scope);
        tcp_ack_now(reader->tcp);
        CHECK(tcp_output(reader->tcp)==ERR_OK);
        kernel_socket_protocol_leave(&scope);
        tcp_more_service();
    }
    CHECK(!writer->tcp->snd_wnd && reader->rx_bytes==BOAROS_LWIP_LOOPBACK_WINDOW);
    for (unsigned i=0;i<segments;i++)
        CHECK(write_buffer(writer,segment,sizeof(segment),0)==sizeof(segment));
    CHECK(!ready_work.head && !writer->tx_budget && writer->tcp->unsent);
    CHECK(write_buffer(writer,segment,1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EAGAIN);
    CHECK(!ready_work.head && !loopback_pending);

    kernel_socket_protocol_enter(&scope);
    write_retry_arm(writer);
    socket_pool_wait(writer);
    kernel_socket_protocol_leave(&scope);
    CHECK(pool_wait.head==writer);
    /* Returning a full-window prefix can deliver its update and the first
     * resumed data and service a buffer waiter within the read's scope. */
    pin=(void *)reader;
    uint32_t before_send=writer->tcp->snd_nxt;
    CHECK(kernel_socket_reserve_read(reader,NULL,&request,&pin,2U*sizeof(segment),0,NULL)==2U*sizeof(segment));
    CHECK(kernel_socket_finish_read(&request,0)==2U*sizeof(segment));
    CHECK(writer->tcp->snd_nxt-before_send==2U*sizeof(segment));
    CHECK(!pool_wait.head && !writer->write_blocked);
    tcp_more_service();
    CHECK(!loopback_pending && reader->rx_bytes==BOAROS_LWIP_LOOPBACK_WINDOW);

    kernel_socket_protocol_enter(&scope);
    struct pbuf *returned=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);
    CHECK(returned);
    socket_pool_wait(writer);
    pbuf_free(returned);
    CHECK(capacity_ready(&pool_wait,pool_generation));
    kernel_socket_protocol_leave(&scope);
    CHECK(kernel_socket_reserve_read(reader,NULL,&request,&pin,sizeof(segment),0,NULL)==sizeof(segment));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(segment));
    kernel_socket_protocol_enter(&scope);
    CHECK(pool_wait.head==writer && capacity_ready(&pool_wait,pool_generation));
    CHECK(service_capacity(0));
    kernel_socket_protocol_leave(&scope);

    kernel_socket_destroy(writer);
    kernel_socket_destroy(reader);
    kernel_socket_destroy(listener);
    tcp_more_service();
    kernel_socket_network_purge_orphans();
    CHECK(!heap_live);
    puts("PASS serial TCP loopback returns read credit and buffers without queuing work");
}

static void serial_tcp_receive_credit(void)
{
#if BOAROS_USER_SMP
    model_boot_cpus = 1;
#endif
    kernel_socket_network_initialize();
    kernel_wait_queue_init(&model_work_queue);
    struct kernel_socket_read_request request={0};
    struct serial_receive_input input={.request=&request};
    kernel_socket_network_hooks(&model_work_queue,NULL,serial_receive_inline,&input);
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&socket));
    socket->connected=1;
    input.socket=socket;
    struct tcp_pcb *pcb=socket->tcp;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    uint32_t window=pcb->rcv_wnd;
    pcb->rcv_ann_right_edge=window;
    pcb->rcv_nxt=8;
    pcb->rcv_wnd-=8;
    struct pbuf_custom first={.custom_free_function=retired_payload_free};
    struct pbuf_custom second={.custom_free_function=retired_payload_free};
    unsigned char bytes[]="datafin!", out[4]={0};
    struct pbuf *payload=pbuf_alloced_custom(PBUF_RAW,4,PBUF_REF,&first,bytes,4);
    CHECK(payload && tcp_data_received(socket,pcb,payload,ERR_OK)==ERR_OK);
    input.payload=pbuf_alloced_custom(PBUF_RAW,4,PBUF_REF,&second,bytes+4,4);
    CHECK(input.payload && !socket->peer_closed);
    kernel_socket_protocol_leave(&scope);

    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_message peek={.flags=KERNEL_SOCKET_MSG_PEEK};
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,&peek)==4);
    kernel_socket_copy_read(&request,0,out,4);
    CHECK(kernel_socket_finish_read(&request,0)==4 && !memcmp(out,"data",4));
    CHECK(!retired_payloads && !socket->receive_credit && socket->rx_bytes==4 && !input.calls);

    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==4);
    CHECK(kernel_socket_finish_read(&request,1)==0);
    CHECK(!retired_payloads && !socket->receive_credit && socket->rx_bytes==4 && !input.calls);
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==4);
    CHECK(kernel_socket_finish_read(&request,0)==4);
    CHECK(retired_payloads==1 && !socket->receive_credit && !socket->retired_head &&
          pcb->rcv_wnd==window-4 && !ready_work.head);
    CHECK(input.calls==1 && !input.payload && socket->peer_closed && socket->rx_bytes==4);

    pthread_t holder;
    CHECK(!pthread_create(&holder,NULL,hold_tcp_receive_protocol,NULL));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while (!remote_work) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==4);
    kernel_socket_copy_read(&request,0,out,4);
    CHECK(kernel_socket_finish_read(&request,0)==4 && !memcmp(out,"fin!",4));
    CHECK(retired_payloads==1 && socket->receive_credit==4 && socket->retired_head &&
          socket->work_flags==SOCKET_WORK_REAP && ready_work.head==socket && input.calls==1);
    CHECK(!pthread_mutex_lock(&remote_gate));
    remote_done=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(holder,NULL));

    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(retired_payloads==2 && !socket->retired_head && !socket->receive_credit &&
          pcb->rcv_wnd==window && !ready_work.head);
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,4,0,NULL)==0 && !request.socket);
    kernel_socket_destroy(socket);
    CHECK(!heap_live);
    puts("PASS serial TCP read: immediate credit, follow-on input, PEEK, copy fault, busy owner fallback and FIN");
}

static void endpoint_ownership(void)
{
    kernel_socket_network_initialize();
    /* A consumed custom pbuf still owns its DMA-like payload until the core
     * worker, or final close, actually uses and returns it. */
    for (unsigned final_close = 0; final_close < 2; final_close++) {
        struct kernel_socket *socket = NULL;
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&socket));
        struct pbuf_custom custom = {.custom_free_function=retired_payload_free};
        unsigned char bytes[4] = {'l','o','a','n'}, out[4] = {0};
        struct pbuf *payload = pbuf_alloced_custom(PBUF_RAW,4,PBUF_REF,&custom,bytes,4);
        CHECK(payload);
        ip_addr_t peer;IP_ADDR4(&peer,127,0,0,1);
        struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
        udp_received(socket,socket->udp,payload,&peer,24001);
        kernel_socket_protocol_leave(&scope);
        /* A busy protocol owner makes the reader leave the buffer for
         * worker service or final close. */
        pthread_t holder;
        remote_work = remote_done = 0;
        CHECK(!pthread_create(&holder,NULL,hold_tcp_receive_protocol,NULL));
        CHECK(!pthread_mutex_lock(&remote_gate));
        while (!remote_work) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        CHECK(!pthread_mutex_unlock(&remote_gate));
        unsigned locks=acquired, returned=retired_payloads;
        struct kernel_open_file_description *pin=(void *)socket;
        struct kernel_socket_read_request read={0};
        CHECK(kernel_socket_receive_ready(socket) && (kernel_socket_poll(socket,NULL)&KERNEL_POLLIN));
        CHECK(kernel_socket_reserve_read(socket,NULL,&read,&pin,4,0, NULL)==4);
        kernel_socket_copy_read(&read,0,out,4);
        CHECK(kernel_socket_finish_read(&read,0)==4 && !memcmp(out,bytes,4));
        CHECK(acquired==locks && retired_payloads==returned && socket->retired_head && !socket->packets_head);
        CHECK(!pthread_mutex_lock(&remote_gate));
        remote_done=1;
        CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
        CHECK(!pthread_join(holder,NULL));
        if (!final_close) {
            (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
            CHECK(!socket->retired_head && retired_payloads==returned+1);
        }
        kernel_socket_destroy(socket);
        CHECK(retired_payloads==returned+1);
    }
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    /* The accepted side sends first: no incoming payload or timer may be
     * needed to create its transmit admission. Two writers share one ledger. */
    struct kernel_open_file_description *a=(void *)server,*b=(void *)server;
    struct kernel_socket_write_request first={0},second={0};
    kernel_socket_stream_begin(&first,&a);kernel_socket_stream_begin(&second,&b);
    unsigned locks=acquired;
    uint32_t available;{SOCKET_ENDPOINT(state,server);available=tcp_admission_capacity_locked(server);}
    CHECK(available && kernel_socket_stream_reserve(&first,available,0)==(int)available);
    CHECK(kernel_socket_stream_reserve(&second,1,0)==-KERNEL_EAGAIN);
    CHECK(!(kernel_socket_poll(server,NULL)&KERNEL_POLLOUT));
    kernel_socket_stream_cancel(&first);
    CHECK(kernel_socket_stream_reserve(&second,1,0)==1 && acquired==locks);
    CHECK(kernel_socket_stream_commit(&second,"g",1,0)==1 && acquired==locks+1);
    kernel_socket_stream_finish(&first);kernel_socket_stream_finish(&second);
    CHECK(server->tx_reserved==0 && kernel_socket_receive_ready(client));
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(client);kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++) (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    puts("PASS endpoint ownership: no core lock for RX/poll/admission, accepted writer sends first, reservations cannot oversell, payload retired once by worker or close");
}



static void tcp_quota_wakeup(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event; CHECK(reason==KERNEL_WAIT_WOKEN);(*(unsigned *)node->context)++; }

static void pool_release_owner(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct pbuf *payload=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);CHECK(payload && !pool_wait.head);
    unsigned before=state_acquires;uint64_t generation=pool_generation;
    pbuf_free(payload);
    CHECK(state_acquires==before && pool_generation>generation);
    kernel_socket_protocol_leave(&scope);

    struct kernel_socket *listener=NULL,*sender=NULL,*receiver=NULL;
    connected_pair(&listener,&sender,&receiver);
    unsigned wakes=0;
    struct kernel_wait_queue work;
    struct kernel_wait_node observer={0};
    kernel_wait_queue_init(&work);
    kernel_wait_node_init_callback(&observer,tcp_quota_wakeup,&wakes);
    kernel_wait_queue_add(&work,&observer);
    kernel_socket_network_hooks(&work,NULL,NULL,NULL);
    kernel_socket_protocol_enter(&scope);
    socket_pool_wait(sender);
    generation=pool_generation;
    protocol_capacity(-1);
    CHECK(!wakes && pool_generation==generation+1);
    before=state_acquires;
    protocol_capacity(-1);
    CHECK(!wakes && pool_generation==generation+2 && state_acquires==before);
    CHECK(service_capacity(1));
    CHECK(!kernel_socket_work_pending());
    kernel_socket_protocol_leave(&scope);
    CHECK(!wakes);

    kernel_socket_protocol_enter(&scope);
    socket_pool_wait(sender);
    protocol_capacity(-1);
    CHECK(!wakes && kernel_socket_work_pending());
    kernel_socket_protocol_leave(&scope);
    CHECK(wakes==1);
    CHECK(kernel_socket_service_pending((struct kernel_socket_service_budget){1, 0, 0}).sockets==1);
    CHECK(!kernel_wait_node_remove_sync(&observer));
    kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
    kernel_socket_destroy(sender);
    kernel_socket_destroy(receiver);
    kernel_socket_destroy(listener);
    kernel_socket_network_purge_orphans();
    puts("PASS protocol pool release advances capacity and only notifies a newly serviceable queue");
}

static unsigned async_reasons[7];
static void async_observer(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{(void)node;CHECK(reason==KERNEL_WAIT_WOKEN&&event>=1&&event<=6);async_reasons[event]++;}

static void tcp_readiness_direction(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    for (unsigned i=0;i<8;i++)
        kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    unsigned reads=0,writes=0;
    struct kernel_wait_node reader={0},writer={0};
    kernel_wait_node_init_callback(&reader,tcp_quota_wakeup,&reads);
    kernel_wait_node_init_callback(&writer,tcp_quota_wakeup,&writes);
    reader.readiness_mask=KERNEL_POLLIN;
    writer.readiness_mask=KERNEL_POLLOUT | KERNEL_POLLERR | KERNEL_POLLHUP;
    kernel_wait_queue_add(&server->wait,&reader);
    kernel_wait_queue_add(&server->wait,&writer);
    CHECK(write_buffer(client,"ab",2,0)==2);
    CHECK(server->rx_bytes==2 && reads==1 && !writes);
    CHECK(kernel_socket_poll_mask(server,KERNEL_POLLIN,NULL)==KERNEL_POLLIN);
    struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&a,&b));
    struct kernel_socket_poll_entry batch[] = {
        {a,KERNEL_POLLIN,0}, {b,KERNEL_POLLOUT,0},
        {server,KERNEL_POLLIN,0}, {client,KERNEL_POLLIN,0},
        {a,KERNEL_POLLOUT,0}, {a,KERNEL_POLLIN,0}
    };
    unsigned before_batch=state_acquires;
    kernel_socket_poll_batch(batch,sizeof(batch)/sizeof(batch[0]));
    CHECK(state_acquires==before_batch+2);
    for (unsigned i=0;i<sizeof(batch)/sizeof(batch[0]);++i)
        CHECK(batch[i].ready==kernel_socket_poll_mask(batch[i].socket,batch[i].mask,NULL));
    struct kernel_raw_guard state = {0};
    before_batch = state_acquires;
    for (unsigned i = 0; i < 2; ++i)
        CHECK(kernel_socket_unix_poll_snapshot(batch[i].socket, batch[i].mask, &state) ==
              batch[i].ready);
    CHECK(state_acquires == before_batch + 1);
    kernel_raw_lock_release(&state);

    /* Cross the batch limit with alternating directions on two UNIX
     * endpoints. Only b has data. */
    CHECK(write_buffer(a,"x",1,0) == 1);
    struct kernel_socket_poll_entry local[KERNEL_SOCKET_POLL_BATCH + 1];
    for (unsigned i = 0; i < sizeof(local)/sizeof(local[0]); i++)
        local[i] = (struct kernel_socket_poll_entry){
            i & 1 ? a : b,
            KERNEL_POLLIN | KERNEL_POLLHUP | KERNEL_POLLERR |
            (i & 2 ? KERNEL_POLLOUT : 0), UINT32_MAX
        };
    before_batch = state_acquires;
    kernel_socket_poll_batch(local, sizeof(local)/sizeof(local[0]));
    CHECK(state_acquires == before_batch + 2);
    for (unsigned i = 0; i < sizeof(local)/sizeof(local[0]); i++)
        CHECK(local[i].ready == ((i & 1 ? 0 : KERNEL_POLLIN) |
                                 (i & 2 ? KERNEL_POLLOUT : 0)));
    kernel_socket_destroy(a);
    kernel_socket_destroy(b);

    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    server->tx_budget=0; /* The previous endpoint snapshot was full. */
    CHECK(tcp_data_sent(server,server->tcp,1)==ERR_OK);
    kernel_socket_protocol_leave(&scope);
    CHECK(reads==1 && writes==1);

    /* An ACK can increase the byte budget without changing write readiness. */
    kernel_socket_protocol_enter(&scope);
    CHECK(server->tx_budget>1);
    server->tx_budget--;
    CHECK(tcp_data_sent(server,server->tcp,1)==ERR_OK);
    kernel_socket_protocol_leave(&scope);
    CHECK(reads==1 && writes==1 && (kernel_socket_poll(server,NULL)&KERNEL_POLLOUT));

    kernel_socket_protocol_enter(&scope);
    struct pbuf *returned=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);
    CHECK(returned);
    tcp_set_flags(server->tcp, TF_ACK_NOW);
    socket_pool_wait(server); /* tcp_output needs a retry, but no writer is blocked. */
    pbuf_free(returned);
    CHECK(service_capacity(0));
    CHECK(server->work_flags&SOCKET_WORK_OUTPUT);
    CHECK(reads==1 && writes==1);
    tcp_clear_flags(server->tcp, TF_ACK_NOW);
    {
        SOCKET_STATE(state);
        work_remove_locked(socket_ready_queue(server),server);
        server->work_flags=0;
    }
    returned=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);
    CHECK(returned);
    write_retry_arm(server);
    { SOCKET_ENDPOINT(state,server);tcp_publish_capacity_locked(server); }
    socket_pool_wait(server);
    pbuf_free(returned);
    CHECK(service_capacity(0));
    CHECK(!server->work_flags && !server->work_links[socket_ready_queue(server)->slot].queued);
    kernel_socket_protocol_leave(&scope);
    CHECK(reads==1 && writes==2);

    struct kernel_open_file_description *pin=(void *)server;
    struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(server,NULL,&read,&pin,1,0,NULL)==1);
    /* Data arriving behind a reservation is not yet readable. Releasing
     * the reservation publishes input once, without reporting an error. */
    struct kernel_wait_node async={0};
    kernel_wait_node_init_callback(&async,async_observer,NULL);
    kernel_wait_queue_add(&server->async_events,&async);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    CHECK(write_buffer(client,"c",1,0)==1);
    CHECK(server->rx_bytes==3 && reads==1 && writes==2);
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==1);
    CHECK(!kernel_socket_poll_mask(server,KERNEL_POLLIN,NULL));
    CHECK(kernel_socket_finish_read(&read,0)==1);
    CHECK(server->rx_bytes==2 && reads==2 && writes==2);
    CHECK(kernel_socket_reserve_read(server,NULL,&read,&pin,2,0,NULL)==2);
    CHECK(kernel_socket_finish_read(&read,0)==2);
    CHECK(!server->rx_bytes && reads==2 && writes==2);
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==1 && !kernel_wait_node_remove_sync(&async));
    CHECK(!kernel_wait_node_remove_sync(&reader) && !kernel_wait_node_remove_sync(&writer));
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=server->tcp;
    tcpwnd_size_t window=pcb->snd_wnd;
    pcb->snd_wnd=0;
    CHECK(tcp_write(pcb,"s",1,TCP_WRITE_FLAG_COPY)==ERR_OK);
    CHECK(tcp_output(pcb)==ERR_OK && pcb->unsent && pcb->persist_backoff);
    returned=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);
    CHECK(returned);
    socket_pool_wait(server);
    pbuf_free(returned);
    CHECK(service_capacity(0) && !server->work_flags);
    CHECK(pcb->unsent && pcb->persist_backoff);

    pcb->persist_backoff=0;
    returned=pbuf_alloc(PBUF_RAW,64,PBUF_RAM);
    CHECK(returned);
    socket_pool_wait(server);
    pbuf_free(returned);
    CHECK(service_capacity(0) && (server->work_flags&SOCKET_WORK_OUTPUT));
    CHECK(service_ready_socket(1,&ready_work,&scope)==1 && pcb->persist_backoff);
    pcb->snd_wnd=window;
    CHECK(tcp_output(pcb)==ERR_OK && !pcb->unsent);
    kernel_socket_protocol_leave(&scope);
    tcp_more_service();
    tcp_more_read(client,"s",1);
    kernel_socket_protocol_enter(&scope);
    if (client->tcp) tcp_abort(client->tcp);
    if (server->tcp) tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);
    kernel_socket_destroy(server);
    kernel_socket_destroy(listener);
    for (unsigned i=0;i<8;i++)
        kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_live);
    puts("PASS TCP receive publication and returned send credit wake only the matching direction");
}

static void tcp_adaptive_send(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=client->tcp;
    uint32_t initial=tcp_sndbuf_limit(pcb);
    pcb->snd_wnd=pcb->cwnd=initial;
    struct kernel_open_file_description *file=(void *)client;
    struct kernel_socket_write_request request={0};
    kernel_socket_stream_begin(&request,&file);
    for (unsigned sample=0;sample<2;sample++) {
        SOCKET_ENDPOINT(state,client);
        pcb->snd_buf=0;
        tcp_publish_capacity_locked(client);
        socket_state_release(&state);
        CHECK(kernel_socket_stream_reserve(&request,1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EAGAIN);
        kernel_socket_stream_finish(&request);
        pcb->snd_buf=1000;
        CHECK(tcp_data_sent(client,pcb,1000)==ERR_OK);
        CHECK((tcp_sndbuf_limit(pcb)>initial)==(sample!=0));
        kernel_socket_stream_begin(&request,&file);
    }
    uint32_t grown=tcp_sndbuf_limit(pcb);
    CHECK(pcb->snd_buf==1000+grown-initial && pcb->poll==tcp_send_idle);
    pcb->snd_buf=grown;
    CHECK(tcp_send_idle(client,pcb)==ERR_OK && tcp_sndbuf_limit(pcb)==grown);
    kernel_socket_stream_finish(&request);
    CHECK(tcp_send_idle(client,pcb)==ERR_OK && tcp_sndbuf_limit(pcb)==initial);
    CHECK(pcb->snd_buf==initial && !pcb->poll && !pcb->boaros_sndbuf_extra);
    kernel_socket_protocol_leave(&scope);

    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_SNDBUF,8192));
    int limit=0;
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_SNDBUF,&limit) && limit==16384);
    CHECK(pcb->snd_buf==(u32_t)limit && client->tx_budget==(u32_t)limit);
    kernel_socket_protocol_enter(&scope);
    kernel_socket_stream_begin(&request,&file);
    for (unsigned sample=0;sample<2;sample++) {
        SOCKET_ENDPOINT(state,client);
        pcb->snd_buf=0;
        tcp_publish_capacity_locked(client);
        socket_state_release(&state);
        CHECK(kernel_socket_stream_reserve(&request,1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EAGAIN);
        pcb->snd_buf=1000;
        CHECK(tcp_data_sent(client,pcb,1000)==ERR_OK && tcp_sndbuf_limit(pcb)==(u32_t)limit);
    }
    kernel_socket_stream_finish(&request);
    pcb->snd_buf=(u32_t)limit;

    struct tcp_pcb *one=tcp_new(), *two=tcp_new();
    CHECK(one && two);
    while (boaros_lwip_tcp_grow_send_buffer(one)) {}
    while (boaros_lwip_tcp_grow_send_buffer(two)) {}
    CHECK(one->boaros_sndbuf_extra && tcp_sndbuf_limit(one)<=BOAROS_LWIP_TCP_AUTO_SEND_MAX);
    tcp_abort(one);
    CHECK(boaros_lwip_tcp_grow_send_buffer(two));
    tcp_abort(two);
    tcp_abort(client->tcp);
    tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);
    kernel_socket_destroy(server);
    kernel_socket_destroy(listener);
    for (unsigned i=0;i<8;i++)
        kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_live);
    puts("PASS TCP grows on repeated credit stalls, recovers idle capacity, and preserves explicit limits");
}

static void tcp_buffer_limits(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    unsigned saved_max=kernel_socket_buffer_max(1);
    CHECK(kernel_set_socket_buffer_max(1,1)==-KERNEL_EINVAL);
    CHECK(!kernel_set_socket_buffer_max(1,8192));
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_SNDBUF,65536));
    int capped=0;
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_SNDBUF,&capped) && capped==16384);
    CHECK(!kernel_set_socket_buffer_max(1,saved_max));
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_SNDBUF,128*1024));
    /* Protocol credit follows getsockopt and admissions before the next ACK. */
    int limit=0;
    CHECK(!kernel_socket_get_option(client,KERNEL_SOCKET_SNDBUF,&limit));
    struct tcp_pcb *pcb=client->tcp;
    CHECK(pcb->snd_buf==(u32_t)limit && client->tx_budget==(u32_t)limit);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    pcb->snd_buf-=32768U;
    kernel_socket_protocol_leave(&scope);
    CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_SNDBUF,8192));
    CHECK(!pcb->snd_buf && tcp_sndbuf_limit(pcb)==32768U && !client->tx_budget);
    kernel_socket_protocol_enter(&scope);
    pcb->snd_buf += 24576U; /* Peer has acknowledged this many outstanding bytes. */
    boaros_lwip_tcp_set_send_limit(pcb,pcb->boaros_sndbuf_user);
    CHECK(tcp_sndbuf_limit(pcb)==16384U && pcb->snd_buf==8192U);
    pcb->snd_buf=16384U;
#ifdef BOAROS_LWIP_TCP_AUTO_RECV_MAX
    pcb=server->tcp;
    u32_t base=tcp_default_rcv_wnd_limit(pcb);
    CHECK(boaros_lwip_tcp_grow_receive_window(pcb));
    u32_t charge=pcb->boaros_rcvbuf_charge;
    u32_t capacity=pcb->boaros_rcv_capacity;
    CHECK(charge && capacity==base+charge);
    pcb->rcv_ann_right_edge=pcb->rcv_nxt+capacity;
    boaros_lwip_tcp_shrink_receive_window(pcb);
    CHECK(!pcb->boaros_rcvbuf_extra && pcb->boaros_rcvbuf_charge==charge &&
          pcb->boaros_rcv_capacity==capacity);
    pcb->rcv_nxt+=charge;
    pcb->rcv_wnd-=charge;
    tcp_recved(pcb,(u16_t)charge);
    CHECK(!pcb->boaros_rcvbuf_charge && pcb->boaros_rcv_capacity==base);
#endif
    tcp_abort(client->tcp);
    tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    for (unsigned i=0;i<8;i++)
        kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_live);
    puts("PASS explicit TCP send limit and delayed retirement of advertised receive credit");
}

static void tcp_quota_notifications(void)
{
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    struct kernel_open_file_description *a=(void *)client,*b=(void *)client;
    struct kernel_socket_write_request first={0},second={0};
    uint32_t capacity;{SOCKET_ENDPOINT(state,client);capacity=tcp_admission_capacity_locked(client);}
    CHECK(capacity && kernel_socket_stream_begin_reserve(&first,&a,client,capacity,0)==(int)capacity);
    CHECK(kernel_socket_stream_begin_reserve(&second,&b,client,1,0)==-KERNEL_EAGAIN);
    CHECK(!a && !b && client->active_writes==&second && second.active_next==&first);
    /* All protocol capacity is still held by a caller, rather than by TCP.
     * A competing admission cannot make progress by running the worker. */
    CHECK(!work_pending_snapshot());
    unsigned notifications=0, reads=0;
    struct kernel_wait_node observer={0}, reader={0};
    kernel_wait_node_init_callback(&observer,tcp_quota_wakeup,&notifications);
    kernel_wait_node_init_callback(&reader,tcp_quota_wakeup,&reads);
    reader.readiness_mask=KERNEL_POLLIN;
    kernel_wait_queue_add(&client->wait,&observer);
    kernel_wait_queue_add(&client->wait,&reader);
    kernel_socket_stream_cancel(&first);
    CHECK(notifications==1 && !reads && (kernel_socket_poll(client,NULL)&KERNEL_POLLOUT));
    CHECK(kernel_socket_stream_reserve(&second,capacity,0)==(int)capacity);
    notifications=0;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    /* Only one byte is prepared: the unused reservation becomes genuinely
     * admissible again, and must notify competing writers exactly once. */
    CHECK(kernel_socket_stream_commit(&second,"q",1,KERNEL_SOCKET_IO_MORE)==1);
    CHECK(notifications==1 && !reads);
    notifications=0;
    kernel_socket_stream_finish(&first);kernel_socket_stream_finish(&second);
    CHECK(!notifications && a==(void *)client && b==(void *)client);
    kernel_socket_protocol_leave(&scope);
    CHECK(kernel_wait_node_remove_sync(&observer)==KERNEL_SCHEDULER_STATUS_OK &&
          kernel_wait_node_remove_sync(&reader)==KERNEL_SCHEDULER_STATUS_OK);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(server->rx_bytes==1 && !client->tx_reserved && !client->active_writes);
    kernel_socket_protocol_enter(&scope);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    puts("PASS TCP quota: caller-held admission does not schedule CPU0; returned capacity notifies once, completed request removal does not notify");
}

static void minshall_send(void)
{
    for(unsigned wrap=0;wrap<2;wrap++) {
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    unsigned mss=tcp_mss(client->tcp);
    unsigned char bytes[mss];memset(bytes,'m',sizeof(bytes));
    client->tcp->cwnd=tcp_sndbuf_limit(client->tcp);
    if(wrap) {
        uint32_t sequence=UINT32_MAX-255U;
        CHECK(!client->tcp->unacked && !client->tcp->unsent);
        client->tcp->lastack=client->tcp->snd_nxt=client->tcp->snd_lbb=sequence;
        client->tcp->snd_sml=client->tcp->snd_wl2=sequence;
        server->tcp->rcv_nxt=sequence;
        server->tcp->rcv_ann_right_edge=sequence+server->tcp->rcv_ann_wnd;
        server->tcp->snd_wl1=sequence-1;
    }
    uint32_t start=client->tcp->snd_nxt;
    CHECK(write_buffer(client,bytes,sizeof(bytes),0)==(int)sizeof(bytes));
    CHECK(client->tcp->unacked && !client->tcp->unsent && client->tcp->snd_nxt==start+mss);
    CHECK(write_buffer(client,"x",1,0)==1);
    CHECK(!client->tcp->unsent && client->tcp->snd_nxt==start+mss+1);
    CHECK(write_buffer(client,"y",1,0)==1);
    CHECK(client->tcp->unsent && client->tcp->snd_nxt==start+mss+1);
    CHECK(write_buffer(client,bytes,mss-1,0)==(int)mss-1);
    CHECK(!client->tcp->unsent && client->tcp->snd_nxt==start+2*mss+1);
    CHECK(write_buffer(client,"z",1,0)==1 && client->tcp->unsent);
    netif_poll_all();
    CHECK(!client->tcp->unsent && server->rx_bytes==2*mss+2);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(client);kernel_socket_destroy(server);kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    }
    puts("PASS Minshall: full packet permits first small packet, another small waits for ACK, full packet does not erase small-packet debt, no timer");
}

static void remote_work_ready(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event;
    CHECK(reason==KERNEL_WAIT_WOKEN && node->context==&remote_work && !kernel_cpu_current()->raw_locks);
    CHECK(!pthread_mutex_lock(&remote_gate));remote_work=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
}
static struct tcp_pcb *close_retry_probe;
static unsigned close_retry_attempts, close_retry_blocked;

static err_t held_completion_tcp_output(struct tcp_pcb *pcb)
{
    if (pcb == close_retry_probe) {
        close_retry_attempts++;
        if (!close_retry_blocked) return ERR_OK;
        kernel_socket_network_blocked();
        return ERR_MEM;
    }
    if (completion_output.socket && pcb==completion_output.socket->tcp) {
        CHECK(caller_owns_protocol() && !kernel_cpu_current()->raw_locks);
        CHECK(!pthread_mutex_lock(&remote_gate));
        completion_output.entered=1;
        CHECK(!pthread_cond_broadcast(&remote_changed));
        while (!completion_output.release)
            CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        completion_output.socket=NULL;
        CHECK(!pthread_mutex_unlock(&remote_gate));
    }
    return tcp_output(pcb);
}

static void tcp_close_capacity_retry(int capacity_before_close)
{
    kernel_socket_network_initialize();
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&socket));
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct tcp_pcb *pcb=socket->tcp;
    pcb->state=ESTABLISHED;
    socket->connected=1;
    TCP_REG_ACTIVE(pcb);
    CHECK(tcp_write(pcb,"tail",4,TCP_WRITE_FLAG_COPY)==ERR_OK);
    /* The application has shut down its write side and the device could
     * not accept the last segment. Close has to transfer this retry. */
    pcb->state=FIN_WAIT_1;
    close_retry_probe=pcb;
    close_retry_attempts=0;
    close_retry_blocked=1;
    socket_tcp_output(pcb);
    CHECK(close_retry_attempts==1 && nic_wait.head==socket);
    kernel_socket_protocol_leave(&scope);
    if (capacity_before_close) kernel_socket_network_capacity();
    kernel_socket_destroy(socket);
    CHECK(!nic_wait.head && pcb->unsent && !pcb->callback_arg);
    const struct kernel_socket_service_budget budget={8,8,1};
    if (!capacity_before_close) {
        kernel_socket_service_pending(budget);
        CHECK(close_retry_attempts==1);
        kernel_socket_network_capacity();
    }
    kernel_socket_service_pending(budget);
    CHECK(close_retry_attempts==2);
    kernel_socket_service_pending(budget);
    CHECK(close_retry_attempts==2);
    close_retry_blocked=0;
    kernel_socket_network_capacity();
    kernel_socket_service_pending(budget);
    CHECK(close_retry_attempts==3);
    kernel_socket_network_capacity();
    kernel_socket_service_pending(budget);
    CHECK(close_retry_attempts==3);
    kernel_socket_protocol_enter(&scope);
    close_retry_probe=NULL;
    tcp_abandon(pcb,0);
    kernel_socket_protocol_leave(&scope);
    printf("PASS TCP close transfers the NIC retry with capacity %s close\n",
        capacity_before_close ? "before" : "after");
}

static void tcp_passive_capacity_retry(int cancel)
{
    struct virtio_net_device device = {0};
    struct kernel_network network = {.device = &device};
    ip4_addr_t local, mask, gateway = {0};
    IP4_ADDR(&local, 10, 77, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    kernel_socket_network_initialize();
    CHECK(netif_add(&network.interface, &local, &mask, &gateway, &network, physical_init, ip_input));
    netif_set_up(&network.interface);
    netif_set_link_up(&network.interface);
    struct kernel_socket *listener = NULL;
    struct kernel_socket_address address = {
        .family = KERNEL_SOCKET_AF_INET, .port = 22000, .bytes = {10, 77, 0, 2},
    };
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_STREAM, 0, &listener));
    CHECK(!kernel_socket_bind(listener, &address) && !kernel_socket_listen(listener, 2));
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct pbuf *packet = pbuf_alloc(PBUF_RAW, TCP_HLEN, PBUF_RAM);
    CHECK(packet);
    struct tcp_hdr *header = packet->payload;
    *header = (struct tcp_hdr){
        .src = lwip_htons(22001), .dest = lwip_htons(address.port),
        .seqno = lwip_htonl(100), .wnd = lwip_htons(TCP_WND),
    };
    TCPH_HDRLEN_FLAGS_SET(header, 5, TCP_SYN);
    struct ip_globals saved = ip_data;
    IP_ADDR4(&ip_data.current_iphdr_src, 10, 77, 0, 1);
    ip_addr_copy_from_ip4(ip_data.current_iphdr_dest, local);
    ip_data.current_netif = ip_data.current_input_netif = &network.interface;
    header->chksum = ip_chksum_pseudo(packet, IP_PROTO_TCP, TCP_HLEN,
        &ip_data.current_iphdr_src, &ip_data.current_iphdr_dest);
    unsigned attempts = copy_attempts, sent = copied_packets;
    uint64_t frozen = clock_ns;
    nic_full = 1;
    tcp_input(packet, &network.interface);
    ip_data = saved;
    struct tcp_pcb *half_open = tcp_active_pcbs;
    CHECK(half_open && half_open->state == SYN_RCVD && half_open->unsent);
    CHECK(copy_attempts == attempts + 1 && copied_packets == sent);
    if (cancel) tcp_abandon(half_open, 0);
    kernel_socket_protocol_leave(&scope);

    const struct kernel_socket_service_budget budget = {8, 8, 0};
    kernel_socket_service_pending(budget);
    CHECK(copy_attempts == attempts + 1);
    if (!cancel) {
        kernel_socket_network_capacity();
        kernel_socket_service_pending(budget);
        CHECK(copy_attempts == attempts + 2 && copied_packets == sent);
    }
    nic_full = 0;
    kernel_socket_network_capacity();
    kernel_socket_service_pending(budget);
    CHECK(copied_packets == sent + !cancel && clock_ns == frozen);
    if (!cancel) {
        kernel_socket_protocol_enter(&scope);
        CHECK(half_open->unacked && !half_open->unsent);
        tcp_abandon(half_open, 0);
        kernel_socket_protocol_leave(&scope);
    }
    kernel_socket_destroy(listener);
    netif_set_down(&network.interface);
    netif_remove(&network.interface);
    CHECK(!heap_live && !tcp_active_pcbs);
    puts("PASS passive TCP open retries on device capacity and preserves cancellation");
}
struct completed_output_write {
    struct kernel_socket *socket;
    struct kernel_open_file_description *pin;
};
static void *completed_output_writer(void *argument)
{
    struct completed_output_write *write=argument;
    kernel_cpu_current()->logical_id=1;remote_task=(void *)&test_context;
    struct kernel_socket_write_request request={0};
    kernel_socket_stream_begin(&request,&write->pin);
    CHECK(kernel_socket_stream_reserve(&request,3,0)==3);
    CHECK(kernel_socket_stream_commit(&request,"out",3,0)==3);
    kernel_socket_stream_finish(&request);
    CHECK(write->pin && kernel_open_file_socket(write->pin)==write->socket &&
        !request.pin && !remote_waiter.request);
    remote_task=NULL;
    CHECK(!pthread_mutex_lock(&remote_gate));remote_done=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    return NULL;
}
static void *completed_output_service(void *unused)
{
    (void)unused;
    struct kernel_socket_service_result result=kernel_socket_service_pending(
        (struct kernel_socket_service_budget){1,0,0});
    CHECK(result.sockets==1);
    return NULL;
}
static void *completed_output_close(void *argument)
{
    struct completed_output_write *write=argument;
    CHECK(kernel_open_file_release(&write->pin)==KERNEL_OPEN_FILE_STATUS_OK && !write->pin);
    return NULL;
}
static void queued_completion_before_output(void)
{
    remote_testing=1;remote_mode=11;
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    connected_pair(&listener,&client,&server);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    struct completed_output_write write={client,model_socket_file_create(client)};
    struct kernel_wait_node work_node={.callback=remote_work_ready,.context=&remote_work};
    kernel_wait_queue_init(&model_work_queue);model_work_queue.head=model_work_queue.tail=&work_node;
    kernel_socket_network_hooks(&model_work_queue,NULL, NULL,&remote_work);
    remote_socket=client;
    struct kernel_socket_protocol_scope held;kernel_socket_protocol_enter(&held);
    pthread_t writer,service,closer;
    CHECK(!pthread_create(&writer,NULL,completed_output_writer,&write));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while(!remote_work)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    {SOCKET_STATE(state);CHECK(client->writes_head && client->writes_head->pin &&
        kernel_open_file_socket(client->writes_head->pin)==client);}
    CHECK(!pthread_mutex_unlock(&remote_gate));
    kernel_socket_protocol_leave(&held);

    completion_output.socket=client;
    CHECK(!pthread_create(&service,NULL,completed_output_service,NULL));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while(!completion_output.entered)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    /* The real output call is stopped after COPY accepted the bytes. Its
     * caller must already be allowed to finish and retire the request stack. */
    CHECK(!pthread_cond_broadcast(&remote_changed));
    while(!remote_done)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate) && !pthread_join(writer,NULL));
    CHECK(!client->active_writes && !client->writes_head &&
        !client->tx_reserved && !server->rx_bytes);
    CHECK(client->tcp && client->tcp->unsent && write.pin);

    /* Last close is a different task. It reaches the actual protocol mutex
     * while output holds it, so the worker's socket borrow stays valid. */
    unsigned live=heap_live;
    competing=1;
    CHECK(!pthread_create(&closer,NULL,completed_output_close,&write));
    CHECK(!pthread_mutex_lock(&handshake));
    while(!waiter_registered)CHECK(!pthread_cond_wait(&handshake_changed,&handshake));
    CHECK(heap_live==live && protocol_current_owner() && client->tcp);
    CHECK(!pthread_mutex_unlock(&handshake));
    CHECK(!pthread_mutex_lock(&remote_gate));completion_output.release=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(service,NULL) && !pthread_join(closer,NULL));competing=0;
    CHECK(!write.pin);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(server->rx_bytes==3);
    char bytes[3];
    CHECK(pbuf_copy_partial(server->packets_head->payload,bytes,3,0)==3 && !memcmp(bytes,"out",3));
    kernel_socket_network_hooks(NULL,NULL, NULL,NULL);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(server);kernel_socket_destroy(listener);
    kernel_socket_network_purge_orphans();
    CHECK(!heap_live && !model_socket_files);
    puts("PASS queued TCP completion: caller and OFD pin return before blocked output; last close waits for protocol owner and delivered COPY remains intact");
}
struct remote_write_args { struct kernel_socket *socket; const char *data; unsigned size; };
static void *remote_writer(void *argument)
{
    const struct remote_write_args *args=argument;
    struct kernel_socket *socket=args->socket;kernel_cpu_current()->logical_id=1;
    struct kernel_open_file_description *pin=(void *)socket;
    remote_task=(void *)&test_context;
    if(!remote_mode || remote_mode>=4) {
        struct kernel_socket_write_request request={0};
        kernel_socket_stream_begin(&request,&pin);
        CHECK(kernel_socket_stream_reserve(&request,args->size,0)==(int)args->size);
        CHECK(kernel_socket_stream_commit(&request,args->data,args->size,
            (remote_mode==5 || remote_mode==7)?KERNEL_SOCKET_IO_MORE:0)==(remote_mode==4?-KERNEL_EIO:(int)args->size));
        if(remote_mode==5 || remote_mode==7) {
            CHECK(!pthread_mutex_lock(&remote_gate));batch_waiting=1;
            CHECK(!pthread_cond_broadcast(&remote_changed));
            while(!batch_release)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
            CHECK(!pthread_mutex_unlock(&remote_gate));
        }
        kernel_socket_stream_finish(&request);
    } else {
        const struct kernel_uaccess_iovec iov={(uintptr_t)"r",1};
        int result=kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,1,0,NULL, NULL);
        CHECK(result==(remote_mode==2?-KERNEL_EFAULT:remote_mode==3?-KERNEL_EIO:1));
    }
    CHECK(pin==(void *)socket && !remote_waiter.request);remote_task=NULL;
    CHECK(!pthread_mutex_lock(&remote_gate));remote_done++;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    return NULL;
}
static void *remote_stopper(void *unused)
{
    (void)unused;kernel_socket_network_hooks(NULL,NULL, NULL,NULL);
    CHECK(!pthread_mutex_lock(&remote_gate));stop_done=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));return NULL;
}
#if BOAROS_USER_SMP
struct udp_submit_call {
    struct kernel_open_file_description *pin;
    const struct kernel_socket_address *destination;
    char byte;
    int queued;
};

static void *udp_submit_writer(void *argument)
{
    struct udp_submit_call *call = argument;
    kernel_cpu_current()->logical_id = 1;
    remote_task = (void *)&test_context;
    struct kernel_open_file_description *pin = call->pin;
    const struct kernel_uaccess_iovec iov = {(uintptr_t)&call->byte, 1};
    CHECK(kernel_socket_write_datagram(&pin, (void *)call, &iov, 1, 1, 0,
                                      call->destination, NULL) == 1);
    CHECK(pin == call->pin && !remote_waiter.request && !test_context.locks &&
          !test_context.allocation_depth && arch_interrupt_is_enabled());
    CHECK((model_service_requests != 0) == call->queued);
    remote_task = NULL;
    return NULL;
}

static void udp_caller_submit(void)
{
    remote_testing = 1;
    remote_mode = 10;
    kernel_socket_network_initialize();
    CHECK(boaros_lwip_parallel_enabled());
    struct virtio_net_device device = {.mac = {2, 0, 0, 0, 0, 2}};
    struct kernel_network network = {.device = &device};
    struct netif *netif = &network.interface;
    ip4_addr_t local, mask, peer, gateway = {0};
    IP4_ADDR(&local, 10, 77, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&peer, 10, 77, 0, 1);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(netif_add(netif, &local, &mask, &gateway, &network, interface_init, ip_input));
    netif_set_up(netif);
    netif_set_link_up(netif);
    test_arp_reply(netif, &peer, 1);
    kernel_socket_protocol_leave(&scope);

    struct kernel_socket *receiver = NULL, *sender = NULL, *tap = NULL;
    struct kernel_socket_address address = {.family = KERNEL_SOCKET_AF_INET,
        .port = 24017, .bytes = {127, 0, 0, 1}};
    struct kernel_socket_address wire = {.family = KERNEL_SOCKET_AF_INET,
        .port = 24018, .bytes = {10, 77, 0, 1}};
    struct kernel_socket_address packet = {.family = KERNEL_SOCKET_AF_PACKET,
        .port = PACKET_ETH_ALL, .scope = netif_get_index(netif_get_loopif())};
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_DGRAM, 0, &receiver));
    CHECK(!kernel_socket_bind(receiver, &address));
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_DGRAM, 0, &sender));
    CHECK(!kernel_socket_connect(sender, &address, 0));
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_PACKET, SOCKET_RAW, 0, &tap));
    CHECK(!kernel_socket_bind(tap, &packet));
    struct kernel_open_file_description *pin = model_socket_file_create(sender);
    struct kernel_wait_node work_node = {.callback = remote_work_ready, .context = &remote_work};
    kernel_wait_queue_init(&model_work_queue);
    model_work_queue.head = model_work_queue.tail = &work_node;
    kernel_socket_network_hooks(&model_work_queue, NULL, NULL, &remote_work);

    struct udp_submit_call call = {.pin = pin, .byte = 'a'};
    pthread_t first, second;
    CHECK(!pthread_create(&first, NULL, udp_submit_writer, &call) && !pthread_join(first, NULL));
    CHECK(!remote_work && !sender->active_writes && receiver->rx_bytes == 1);
    CHECK(tap->packets_head && tap->packets_head->address.link_packet_type == PACKET_OUTGOING &&
          tap->packets_tail != tap->packets_head && tap->packets_tail->address.link_packet_type == PACKET_HOST);
    CHECK(tap->packets_head->data[tap->packets_head->length - 1] == 'a' &&
          tap->packets_tail->data[tap->packets_tail->length - 1] == 'a');

    struct kernel_socket *wire_sender = NULL;
    CHECK(!kernel_socket_create(&test_heap, KERNEL_SOCKET_AF_INET, SOCKET_DGRAM, 0, &wire_sender));
    struct kernel_open_file_description *wire_pin = model_socket_file_create(wire_sender);
    unsigned submitted = copied_packets;
    struct udp_submit_call wire_call = {.pin = wire_pin, .destination = &wire, .byte = 'w'};
    CHECK(!pthread_create(&first, NULL, udp_submit_writer, &wire_call) && !pthread_join(first, NULL));
    CHECK(copied_packets == submitted + 1 && captured[5] == 1 && captured[12] == 8 &&
          captured[23] == IP_PROTO_UDP && captured[captured_size - 1] == 'w');
    CHECK(!remote_work && !wire_sender->active_writes && wire_sender->udp->local_port);
    kernel_socket_protocol_enter(&scope);
    boaros_lwip_ip_unlock(&scope.ip_guard);
    wire_call.byte='z';
    CHECK(!pthread_create(&first,NULL,udp_submit_writer,&wire_call) && !pthread_join(first,NULL));
    CHECK(copied_packets==submitted+2 && captured[captured_size-1]=='z');
    CHECK(!remote_work && !wire_sender->active_writes);
    kernel_socket_protocol_leave(&scope);
    CHECK(!kernel_socket_set_option(wire_sender,KERNEL_SOCKET_IPV4_TTL,43));
    kernel_socket_protocol_enter(&scope);
    test_arp_reply(netif,&peer,7);
    kernel_socket_protocol_leave(&scope);
    wire_call.byte='y';
    CHECK(!pthread_create(&first,NULL,udp_submit_writer,&wire_call) && !pthread_join(first,NULL));
    CHECK(copied_packets==submitted+3 && captured[5]==7 && captured[22]==43);

    remote_mode=9;
    udp_wire_pause=1;
    wire_call.byte='q';
    struct udp_submit_call wire_later={.pin=wire_pin,.destination=&wire,.byte='r',.queued=1};
    CHECK(!pthread_create(&first,NULL,udp_submit_writer,&wire_call));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while (!udp_wire_entered) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_create(&second,NULL,udp_submit_writer,&wire_later));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while (remote_parked != 1) CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){2,2,0});
    CHECK(copied_packets==submitted+3);
    CHECK(!pthread_mutex_lock(&remote_gate));
    udp_wire_release=1;
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(first,NULL));
    udp_wire_pause=0;
    CHECK(copied_packets==submitted+4 && captured[captured_size-1]=='q');
    (void)kernel_socket_service_pending((struct kernel_socket_service_budget){2,2,0});
    CHECK(!pthread_mutex_lock(&remote_gate));
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(second,NULL));
    CHECK(copied_packets==submitted+5 && captured[captured_size-1]=='r');
    remote_parked=0;
    CHECK(kernel_open_file_release(&wire_pin) == KERNEL_OPEN_FILE_STATUS_OK && !wire_pin);

    remote_mode = 9;
    struct udp_submit_call earlier = {.pin = pin, .byte = 'b', .queued = 1};
    struct udp_submit_call later = {.pin = pin, .byte = 'c', .queued = 1};
    struct kernel_lock_guard ip = {0};
    boaros_lwip_ip_lock(&ip);
    CHECK(!pthread_create(&first, NULL, udp_submit_writer, &earlier));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while (remote_parked != 1) CHECK(!pthread_cond_wait(&remote_changed, &remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    boaros_lwip_ip_unlock(&ip);
    CHECK(!pthread_create(&second, NULL, udp_submit_writer, &later));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while (remote_parked != 2) CHECK(!pthread_cond_wait(&remote_changed, &remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    { SOCKET_STATE(state);
      CHECK(sender->writes_head && sender->writes_head->next == sender->writes_tail &&
            sender->writes_head->pin == pin && sender->writes_tail->pin == pin); }
    CHECK(receiver->rx_bytes == 1);
    struct kernel_socket_service_result service = kernel_socket_service_pending(
        (struct kernel_socket_service_budget){2, 2, 0});
    CHECK(service.sockets == 2 && service.packets == 2);
    CHECK(!pthread_mutex_lock(&remote_gate));
    CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(first, NULL) && !pthread_join(second, NULL));
    CHECK(receiver->rx_bytes == 3 && !sender->writes_head && !sender->active_writes);
    struct socket_packet *received = receiver->packets_head;
    for (char byte = 'a'; byte <= 'c'; byte++, received = received->next) {
        CHECK(received && received->payload->tot_len == 1 &&
              pbuf_get_at(received->payload, 0) == byte);
    }
    CHECK(!received);

    kernel_socket_destroy(tap);
    unsigned wakes=0;
    struct kernel_wait_node readable={0};
    kernel_wait_node_init_callback(&readable,tcp_quota_wakeup,&wakes);
    kernel_wait_queue_add(&receiver->wait,&readable);
    for (unsigned i=0;i<2;i++) {
        struct kernel_socket_write_request direct = {
            .socket=sender, .payload_size=1,
            .protocol_payload=pbuf_alloc(PBUF_TRANSPORT,1,PBUF_RAM),
        };
        CHECK(direct.protocol_payload);
        CHECK(udp4_try_loopback(&direct,NULL)==1 && !direct.protocol_payload);
        CHECK(wakes==i+1 && receiver->rx_bytes==4+i);
    }
    kernel_socket_protocol_enter(&scope);
    struct netif *lo=loopback_netif();
    kernel_socket_set_netif_up(lo,0);
    struct kernel_socket_write_request withdrawn = {
        .socket=sender, .payload_size=1,
        .protocol_payload=pbuf_alloc(PBUF_TRANSPORT,1,PBUF_RAM),
    };
    CHECK(withdrawn.protocol_payload);
    CHECK(udp4_try_loopback(&withdrawn,NULL)==DATAGRAM_REQUIRES_WORKER &&
          withdrawn.protocol_payload && wakes==2 && receiver->rx_bytes==5);
    pbuf_free(withdrawn.protocol_payload);
    kernel_socket_set_netif_up(lo,1);
    kernel_socket_protocol_leave(&scope);
    struct kernel_socket_write_request small={.socket=sender,.payload_size=1};
    const unsigned char byte='z';
    const struct udp4_inline_source data={.buffer=&byte};
    /* Inline datagrams must neither pass the active sender nor use the
     * initial namespace's loopback interface for another namespace. */
    sender->udp_output_active=1;
    CHECK(udp4_try_loopback(&small,&data)==DATAGRAM_REQUIRES_WORKER);
    sender->udp_output_active=0;
    sender->netns_tag=1;
    CHECK(udp4_try_loopback(&small,&data)==DATAGRAM_REQUIRES_WORKER);
    sender->netns_tag=0;
    CHECK(receiver->rx_bytes==5 && wakes==2);
    /* A full receive queue cannot turn an unchecked user buffer into a
     * successful send. The ordinary sender must resolve this user's bytes. */
    uint32_t old_limit=receiver->rx_limit;
    receiver->rx_limit=receiver->rx_bytes;
    const struct udp4_inline_source user={.address=1};
    CHECK(udp4_try_loopback(&small,&user)==DATAGRAM_REQUIRES_WORKER);
    CHECK(!small.udp_output_owned && !sender->udp_output_active &&
        receiver->rx_bytes==5 && wakes==2);
    receiver->rx_limit=old_limit;
    CHECK(udp4_try_loopback(&small,&data)==1 && !small.udp_output_owned);
    CHECK(receiver->rx_bytes==6 && wakes==3 && !receiver->packets_tail->payload &&
        receiver->packets_tail->length==1 && receiver->packets_tail->data[0]==byte);
    CHECK(kernel_wait_node_remove_sync(&readable)==KERNEL_SCHEDULER_STATUS_OK);
    kernel_socket_network_hooks(NULL, NULL, NULL, NULL);
    CHECK(kernel_open_file_release(&pin) == KERNEL_OPEN_FILE_STATUS_OK && !pin);
    kernel_socket_destroy(receiver);
    kernel_socket_protocol_enter(&scope);
    netif_remove(netif);
    kernel_socket_protocol_leave(&scope);
    CHECK(!heap_live && !model_socket_files && !protocol_current_owner());
    puts("PASS IPv4 UDP caller shares a resolved Ethernet path, refreshes TTL and ARP, and preserves FIFO");
}
#endif

static void remote_protocol_request(unsigned mode)
{
    remote_testing=1;remote_mode=mode;
    struct kernel_socket *listener=NULL,*client=NULL,*server=NULL;
    if(!mode || mode>=4)connected_pair(&listener,&client,&server);
    else {
        struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.port=24017,.bytes={127,0,0,1}};
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&server));
        CHECK(!kernel_socket_bind(server,&address));
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&client));
        CHECK(!kernel_socket_connect(client,&address,0));
        if(mode==2)user_remaining=0;
        if ((mode == 2 || mode == 3) && !boaros_lwip_parallel_enabled()) boaros_lwip_ip_init(2);
    }
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    struct kernel_wait_node work_node={.callback=remote_work_ready,.context=&remote_work};
    kernel_wait_queue_init(&model_work_queue);model_work_queue.head=model_work_queue.tail=&work_node;
    kernel_socket_network_hooks(&model_work_queue,NULL, NULL,&remote_work);
    remote_socket=client;
    struct kernel_open_file_description *quota_pin=(void *)client;
    struct kernel_socket_write_request quota={0};
    struct kernel_wait_node quota_observer={0};unsigned quota_notifications=0;
    if(mode==8 || mode==9) {
        kernel_socket_stream_begin(&quota,&quota_pin);
        uint32_t capacity;{SOCKET_ENDPOINT(state,client);capacity=tcp_admission_capacity_locked(client);}
        unsigned send_bytes=mode==9?3:1;
        CHECK(capacity>send_bytes && kernel_socket_stream_reserve(&quota,capacity-send_bytes,0)==(int)(capacity-send_bytes));
        kernel_wait_node_init_callback(&quota_observer,tcp_quota_wakeup,&quota_notifications);
        kernel_wait_queue_add(&client->wait,&quota_observer);
    }
    if(mode==9)CHECK(!kernel_socket_set_option(client,KERNEL_SOCKET_NODELAY,1));
    unsigned initial_xmit=lwip_stats.tcp.xmit;
    pthread_t thread,second,stopper;unsigned stop_started=0,turns=0;
    const struct remote_write_args first_args={client,"r",1}, second_args={client,"st",2};
    struct kernel_socket_protocol_scope held;
    int force_queue=!mode || (mode>=4 && mode<10);
    if(force_queue)kernel_socket_protocol_enter(&held);
    CHECK(!pthread_create(&thread,NULL,remote_writer,(void *)&first_args));
    if(force_queue || mode==10) {
        CHECK(!pthread_mutex_lock(&remote_gate));
        while(force_queue?!remote_work:!remote_done)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        if(mode==10)CHECK(client->tcp->unsent && !server->rx_bytes && remote_work);
        CHECK(!pthread_mutex_unlock(&remote_gate));
        if(force_queue)kernel_socket_protocol_leave(&held);
    }
    if(mode==10) {
        CHECK(write_buffer(client,"s",1,KERNEL_SOCKET_MSG_MORE)==1);
        CHECK(server->rx_bytes==1 && client->tcp->unsent);
    }
    if(mode==9) {
        CHECK(!pthread_mutex_lock(&remote_gate));
        while(remote_parked!=1)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        CHECK(!pthread_create(&second,NULL,remote_writer,(void *)&second_args));
        while(remote_parked!=2)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        CHECK(!remote_done && !pthread_mutex_unlock(&remote_gate));
        struct kernel_socket_service_result service=kernel_socket_service_pending((struct kernel_socket_service_budget){2,0,0});
        CHECK(service.sockets==2 && lwip_stats.tcp.xmit==initial_xmit+1);
        CHECK(!quota_notifications && !(kernel_socket_poll(client,NULL)&KERNEL_POLLOUT));
        CHECK(kernel_wait_node_remove_sync(&quota_observer)==KERNEL_SCHEDULER_STATUS_OK);
        kernel_socket_stream_finish(&quota);
        CHECK(!pthread_mutex_lock(&remote_gate));
        CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
        CHECK(!pthread_join(second,NULL));
    }
    for(;;) {
        CHECK(!pthread_mutex_lock(&remote_gate));
        while(!remote_work && remote_done<(mode==9?2U:1U) && !(mode==3 && copy_waiting && !stop_started) && !((mode==5 || mode==7) && batch_waiting && !batch_release))
            CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
        int done=remote_done==(mode==9?2U:1U);
        int inspect_batch=(mode==5 || mode==7) && batch_waiting && !batch_release;
        int start_stop=!stop_started && ((mode==3 && copy_waiting) || (mode==4 && remote_work));
        remote_work=0;CHECK(!pthread_mutex_unlock(&remote_gate));
        if(done)break;
        if(inspect_batch) {
            struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
            CHECK(client->tcp->unsent && lwip_stats.tcp.xmit==initial_xmit && !server->rx_bytes);
            kernel_socket_protocol_leave(&scope);
            CHECK(!pthread_mutex_lock(&remote_gate));batch_release=1;
            CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
        }
        if(start_stop) {
            stop_started=1;CHECK(!pthread_create(&stopper,NULL,remote_stopper,NULL));
            CHECK(!pthread_mutex_lock(&remote_gate));
            while(!stop_waiting)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
            CHECK(!stop_done && stop_borrows==1);
            {SOCKET_STATE(state);CHECK(client->active_writes && client->active_writes->pin==(void *)client);
             if(mode==3)CHECK(client->active_writes->protocol_payload && !client->active_writes->queued);
             else CHECK(client->active_writes->queued && client->active_writes->segments);}
            copy_release=1;CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
        }
        if(mode==7 && !turns) {
            /* A deferred OUTPUT preceding the queued COPY must not flush its
             * new IO_MORE prefix. Actual output work, not every input, does this. */
            socket_schedule(client,SOCKET_WORK_OUTPUT);
        }
        struct kernel_socket_service_result service=kernel_socket_service_pending(
            mode==8?(struct kernel_socket_service_budget){1,0,0}:
            mode==6?(struct kernel_socket_service_budget){1,8,0}:(struct kernel_socket_service_budget){8,8,1});
        if(mode==6 && !turns) CHECK(service.sockets==1 && service.packets && server->rx_bytes==1);
        turns++;
        CHECK(!pthread_mutex_lock(&remote_gate));
        CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    }
    CHECK(!pthread_join(thread,NULL));
    if(mode==8) {
        CHECK(!quota_notifications && !(kernel_socket_poll(client,NULL)&KERNEL_POLLOUT));
        kernel_socket_stream_cancel(&quota);
        CHECK(quota_notifications==1 && (kernel_socket_poll(client,NULL)&KERNEL_POLLOUT));
        kernel_socket_stream_finish(&quota);
        CHECK(quota_notifications==1);
        CHECK(kernel_wait_node_remove_sync(&quota_observer)==KERNEL_SCHEDULER_STATUS_OK);
    }
    if(stop_started) {CHECK(!pthread_join(stopper,NULL));CHECK(stop_done && !stop_borrows);}
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(server->rx_bytes==(mode==9?3U:(mode>=2 && mode<=4)?0U:1U) &&
          !client->tx_reserved && !client->writes_head && !client->active_writes);
    if(mode==9 || mode==10) {
        char received[3];
        unsigned size=mode==9?sizeof(received):1;
        CHECK(pbuf_copy_partial(server->packets_head->payload,received,size,0)==size &&
              !memcmp(received,"rst",size));
    }
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    if(client->tcp)tcp_abort(client->tcp);
    if(server->tcp)tcp_abort(server->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_network_hooks(NULL,NULL, NULL,NULL);
    kernel_socket_destroy(client);kernel_socket_destroy(server);if(listener)kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    if(mode==9)
        puts("PASS remote TCP batch: 2 waiting writers, 2 service units, 1 NODELAY packet, 3 FIFO bytes, quota and owners returned");
    else if(mode==10)
        puts("PASS remote TCP direct: CPU1 accepts COPY before worker runs; CPU0 outputs, receiver verifies and owners return");
    else
        printf("PASS remote protocol %u: CPU1 copies/waits, CPU0 executes, request/OFD/payload returned\n",mode);
}

static void held_work_notification(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event;
    CHECK(reason==KERNEL_WAIT_WOKEN && node->context==&notify_queue && !kernel_cpu_current()->raw_locks);
    CHECK(!pthread_mutex_lock(&remote_gate));notify_entered=1;
    CHECK(!pthread_cond_broadcast(&remote_changed));
    while(!notify_release)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
}
static void *late_work_producer(void *unused)
{(void)unused;kernel_cpu_current()->logical_id=1;protocol_work_ready();return NULL;}
static void notification_stop_lifetime(void)
{
    kernel_socket_network_initialize();kernel_wait_queue_init(&notify_queue);notify_testing=1;
    struct kernel_wait_node node={.callback=held_work_notification,.context=&notify_queue};
    notify_queue.head=notify_queue.tail=&node;
    kernel_socket_network_hooks(&notify_queue,NULL, NULL,NULL);
    pthread_t producer,stopper;CHECK(!pthread_create(&producer,NULL,late_work_producer,NULL));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while(!notify_entered)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(!pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_create(&stopper,NULL,remote_stopper,NULL));
    CHECK(!pthread_mutex_lock(&remote_gate));
    while(!notify_stopping && !stop_done)CHECK(!pthread_cond_wait(&remote_changed,&remote_gate));
    CHECK(notify_stopping && !stop_done);
    notify_release=1;CHECK(!pthread_cond_broadcast(&remote_changed) && !pthread_mutex_unlock(&remote_gate));
    CHECK(!pthread_join(producer,NULL) && !pthread_join(stopper,NULL));
    CHECK(stop_done && !notify_queue.borrows);notify_testing=0;
    puts("PASS captured worker notification retains its queue until stop drain completes");
}

static void stopped_wait_notification(void)
{
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM, 0,&socket));
    struct kernel_wait_node marker={0};stop_probe_queue=&socket->wait;
    socket->wait.head=socket->wait.tail=&marker;
    kernel_socket_network_hooks(NULL,NULL, NULL,NULL);
    CHECK(stop_probe_notified && !socket->wait.borrows && kernel_socket_receive_ready(socket));
    CHECK(kernel_socket_poll(socket,NULL)&KERNEL_POLLERR);
    socket->wait.head=socket->wait.tail=NULL;stop_probe_queue=NULL;
    kernel_socket_destroy(socket);
    puts("PASS service stop publishes error and wakes an empty receive waiter outside endpoint lock");
}

struct reservation_attempt {struct kernel_socket *socket;struct kernel_socket_read_request read;struct kernel_open_file_description *pin;int result;unsigned actor;};
static void *reserve_concurrently(void *argument)
{
    struct reservation_attempt *a=argument;reservation_actor=a->actor;
    a->pin=(void *)a->socket;
    a->result=kernel_socket_reserve_read(a->socket,(void *)a,&a->read,&a->pin,4,0, NULL);
    return NULL;
}
static void concurrent_reservation(void)
{
    struct kernel_socket socket={.heap=&test_heap,.type=SOCKET_STREAM,.domain=KERNEL_SOCKET_DOMAIN_UNIX,.connected=1,.rx_bytes=4};
    struct socket_packet packet={.length=4};socket.packets_head=socket.packets_tail=&packet;
    kernel_wait_queue_init(&socket.wait);
    struct reservation_attempt attempts[2]={{.socket=&socket,.actor=1},{.socket=&socket,.actor=2}};
    pthread_t threads[2];CHECK(!pthread_create(&threads[0],NULL,reserve_concurrently,&attempts[0]));
    CHECK(!pthread_mutex_lock(&reservation_gate));
    while(!reservation_first)CHECK(!pthread_cond_wait(&reservation_changed,&reservation_gate));
    CHECK(!pthread_mutex_unlock(&reservation_gate));
    CHECK(!pthread_create(&threads[1],NULL,reserve_concurrently,&attempts[1]));
    CHECK(!pthread_mutex_lock(&reservation_gate));
    while(!reservation_second)CHECK(!pthread_cond_wait(&reservation_changed,&reservation_gate));
    reservation_release=1;CHECK(!pthread_cond_broadcast(&reservation_changed));
    CHECK(!pthread_mutex_unlock(&reservation_gate));
    CHECK(!pthread_join(threads[0],NULL) && !pthread_join(threads[1],NULL));
    CHECK(attempts[0].result==4 && attempts[1].result==-KERNEL_EAGAIN);
    CHECK(socket.read_request==&attempts[0].read && !attempts[0].pin && attempts[1].pin==(void *)&socket);
    puts("PASS concurrent receive: one reservation, loser retains its OFD pin");
}

static struct kernel_socket *named_unix_socket(unsigned type,
    const unsigned char *bytes,unsigned length)
{
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,type, 0,&socket));
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_UNIX,
        .unix_path=bytes,.unix_length=length};
    CHECK(!kernel_socket_bind(socket,&address));return socket;
}
static struct kernel_socket_address abstract_address(const unsigned char *bytes,unsigned length)
{ return (struct kernel_socket_address){.family=KERNEL_SOCKET_AF_UNIX,.unix_path=bytes,.unix_length=length}; }
static void expect_unix_name(const struct kernel_socket_address *address,
    const unsigned char *bytes,unsigned length)
{ CHECK(address->family==KERNEL_SOCKET_AF_UNIX && address->unix_length==length &&
        (!length || !memcmp(address->unix_path,bytes,length))); }
static struct kernel_socket_address read_named_packet(struct kernel_socket *socket,const char *expected)
{
    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request read={0};
    unsigned length=(unsigned)strlen(expected);char bytes[16]={0};
    CHECK(length<=sizeof(bytes));
    CHECK(kernel_socket_reserve_read(socket,NULL,&read,&pin,sizeof(bytes),1, NULL)==(int)length && !pin);
    struct kernel_socket_address address={0};uint32_t actual=0;
    kernel_socket_read_info(&read,&address,&actual);CHECK(actual==length);
    kernel_socket_copy_read(&read,0,bytes,length);CHECK(!memcmp(bytes,expected,length));
    CHECK(kernel_socket_finish_read(&read,0)==length && pin==(void *)socket);
    return address;
}
static void unix_abstract_names(void)
{
    unsigned char full[108]={0};memset(full+1,'n',107);
    const unsigned char binary[]={0,'n',0,'x'};
    struct kernel_socket *a=named_unix_socket(SOCKET_DGRAM,binary,sizeof(binary));
    struct kernel_socket *b=named_unix_socket(SOCKET_DGRAM,binary,sizeof(binary)-1);
    struct kernel_socket *c=named_unix_socket(SOCKET_DGRAM,full,sizeof(full));
    struct kernel_socket *duplicate=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&duplicate));
    struct kernel_socket_address address=abstract_address(binary,sizeof(binary));
    CHECK(kernel_socket_bind(duplicate,&address)==-KERNEL_EADDRINUSE);
    address.unix_length=109;CHECK(kernel_socket_bind(duplicate,&address)==-KERNEL_EINVAL);
    address.unix_length=0;CHECK(!kernel_socket_bind(duplicate,&address));
    struct kernel_socket_address saved={0};CHECK(!kernel_socket_getname(a,&saved));
    expect_unix_name(&saved,binary,sizeof(binary));
    kernel_socket_destroy(a);expect_unix_name(&saved,binary,sizeof(binary));
    a=named_unix_socket(SOCKET_DGRAM,binary,sizeof(binary));
    CHECK(a->unix_name!=saved.unix_owner);
    kernel_socket_address_release(&saved);kernel_socket_destroy(a);
    kernel_socket_destroy(b);kernel_socket_destroy(c);kernel_socket_destroy(duplicate);
    CHECK(!heap_live);
    puts("PASS UNIX abstract names: binary length, full 108 bytes, collision, autobind, exported name retains its owner after close/rebind");
}
static void unix_named_stream(void)
{
    const unsigned char name[]={0,'s','t','r','e','a','m'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    struct kernel_socket *listener=named_unix_socket(SOCKET_STREAM,name,sizeof(name));
    struct kernel_socket *client=NULL,*accepted=NULL;
    CHECK(!kernel_socket_listen(listener,1));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&client));
    CHECK(!kernel_socket_connect(client,&address,1) && listener->pending_live==1);
    CHECK(kernel_socket_poll(listener,NULL)&KERNEL_POLLIN);
    CHECK(!kernel_socket_accept(listener,&accepted, NULL) && !listener->pending_live);
    CHECK(client->peer==accepted && accepted->peer==client && client->unix_references==2 && accepted->unix_references==2);
    struct kernel_socket_address peer={0};CHECK(!kernel_socket_getpeer(client,&peer));
    expect_unix_name(&peer,name,sizeof(name));kernel_socket_address_release(&peer);
    CHECK(write_buffer(client,"stream",6,0)==6);
    peer=read_named_packet(accepted,"stream");kernel_socket_address_release(&peer);
    kernel_socket_destroy(listener);
    CHECK(write_buffer(client,"live",4,0)==4);
    peer=read_named_packet(accepted,"live");kernel_socket_address_release(&peer);
    kernel_socket_destroy(client);CHECK(!accepted->peer && accepted->peer_closed && accepted->unix_references==1);
    kernel_socket_destroy(accepted);CHECK(!heap_live);

    listener=named_unix_socket(SOCKET_STREAM,name,sizeof(name));CHECK(!kernel_socket_listen(listener,0));
    client=NULL;accepted=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&client));
    CHECK(!kernel_socket_connect(client,&address,1));kernel_socket_destroy(client);
    CHECK(!kernel_socket_accept(listener,&accepted, NULL) && accepted->peer_closed && !accepted->peer);
    CHECK(kernel_socket_receive_ready(accepted));kernel_socket_destroy(accepted);
    client=NULL;CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&client));
    CHECK(!kernel_socket_connect(client,&address,1));kernel_socket_destroy(listener);
    CHECK(!client->peer && client->peer_closed && client->unix_references==1);
    CHECK(write_buffer(client,"x",1,KERNEL_SOCKET_MSG_NOSIGNAL)==-KERNEL_EPIPE);
    kernel_socket_destroy(client);CHECK(!heap_live);
    puts("PASS UNIX named stream: accept, transferred child/name ownership, accepted connection survives listener close, queued client/listener close");
}
static void unix_named_datagram(void)
{
    const unsigned char source[]={0,'s','o','u','r','c','e'},first[]={0,'d','s','t','1'},second[]={0,'d','s','t','2'};
    struct kernel_socket_address one=abstract_address(first,sizeof(first)),two=abstract_address(second,sizeof(second));
    struct kernel_socket *sender=named_unix_socket(SOCKET_DGRAM,source,sizeof(source));
    struct kernel_socket *a=named_unix_socket(SOCKET_DGRAM,first,sizeof(first));
    struct kernel_socket *b=named_unix_socket(SOCKET_DGRAM,second,sizeof(second));
    CHECK(!kernel_socket_connect(sender,&one,1));
    CHECK(sender->peer==a && !a->peer && sender->unix_references==1 && a->unix_references==2);
    CHECK(a->wait.registrations==1 && sender->unix_space.queue==&a->wait);
    CHECK(write_buffer(sender,"first",5,0)==5);
    CHECK(!kernel_socket_connect(sender,&two,1));
    CHECK(sender->peer==b && !a->wait.registrations && b->wait.registrations==1 && a->unix_references==1);
    struct kernel_socket_address saved=read_named_packet(a,"first");
    expect_unix_name(&saved,source,sizeof(source));kernel_socket_address_release(&saved);
    CHECK(!sender->unix_packets && !sender->unix_memory);
    CHECK(write_buffer(sender,"billed",6,0)==6 && sender->unix_packets==1);
    struct kernel_socket_name *original=sender->unix_name;
    kernel_socket_destroy(sender);
    CHECK(sender->destroying==2 && sender->unix_references==1 && sender->unix_packets==1 && sender->unix_memory);
    CHECK(!b->wait.registrations && b->unix_references==1);
    sender=named_unix_socket(SOCKET_DGRAM,source,sizeof(source));
    CHECK(sender->unix_name!=original);
    saved=read_named_packet(b,"billed");CHECK(saved.unix_owner==original);
    expect_unix_name(&saved,source,sizeof(source));kernel_socket_address_release(&saved);
    CHECK(!kernel_socket_connect(sender,&two,1));
    /* Fill the receiver using actual packets, then drain one to dispatch the
     * connected writer callback outside the endpoint lock. */
    for(unsigned i=0;i<11;i++)CHECK(write_buffer(sender,"q",1,KERNEL_SOCKET_MSG_DONTWAIT)==1);
    CHECK(!sender->unix_space_wait && !kernel_socket_poll_mask(sender,KERNEL_POLLIN,NULL) &&
        !sender->unix_space_wait);
    struct kernel_socket_poll_entry space[] = {
        {sender, KERNEL_POLLIN | KERNEL_POLLWRBAND, UINT32_MAX},
        {b, KERNEL_POLLIN, 0}
    };
    kernel_socket_poll_batch(space, 2);
    CHECK(!space[0].ready && space[1].ready == KERNEL_POLLIN && !sender->unix_space_wait);
    space[0].mask = KERNEL_POLLOUT;
    kernel_socket_poll_batch(space, 2);
    CHECK(!space[0].ready && sender->unix_space_wait);
    CHECK(write_buffer(sender,"q",1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EAGAIN);
    CHECK(!(kernel_socket_poll(sender,NULL)&KERNEL_POLLOUT) && sender->unix_space_wait);
    saved=read_named_packet(b,"q");kernel_socket_address_release(&saved);
    CHECK(!sender->unix_space_wait && (kernel_socket_poll(sender,NULL)&KERNEL_POLLOUT));
    for(unsigned i=0;i<10;i++) {saved=read_named_packet(b,"q");kernel_socket_address_release(&saved);}
    CHECK(!sender->unix_memory && !sender->unix_packets && !sender->tx_reserved);
    struct kernel_socket_address disconnect={0};CHECK(!kernel_socket_connect(sender,&disconnect,1));
    CHECK(!sender->peer && b->unix_references==1 && !b->wait.registrations);
    struct kernel_socket_address self=abstract_address(source,sizeof(source));
    CHECK(!kernel_socket_connect(sender,&self,1) && sender->peer==sender && sender->unix_references==2);
    CHECK(write_buffer(sender,"self",4,0)==4);saved=read_named_packet(sender,"self");
    expect_unix_name(&saved,source,sizeof(source));kernel_socket_address_release(&saved);
    CHECK(!kernel_socket_connect(sender,&two,1) && sender->unix_references==1 && b->unix_references==2);
    char bytes[]="held";struct kernel_uaccess_iovec iov={(uintptr_t)bytes,4};
    struct kernel_open_file_description *pin=(void *)sender;close_during_copy=b;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,4,KERNEL_SOCKET_MSG_DONTWAIT,NULL, NULL)==-KERNEL_ECONNREFUSED);
    CHECK(!close_during_copy && !sender->peer && sender->peer_closed && sender->unix_references==1 &&
        !sender->tx_reserved && !sender->unix_memory && !sender->unix_packets && !sender->unix_space.queue);
    b=named_unix_socket(SOCKET_DGRAM,second,sizeof(second));
    close_during_copy=b;pin=(void *)sender;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,4,KERNEL_SOCKET_MSG_DONTWAIT,&two, NULL)==-KERNEL_ECONNREFUSED);
    CHECK(!close_during_copy && pin==(void *)sender && !sender->tx_reserved && !sender->unix_memory && !sender->unix_packets);
    kernel_socket_destroy(a);kernel_socket_destroy(sender);CHECK(!heap_live);
    puts("PASS UNIX named datagram: one-way and self connections, reconnect, queue-space callback, sender-close packet billing/name retention, connected/sendto destination close during user copy");
}
static void unix_stream_peer_after_close(unsigned queued)
{
    kernel_socket_network_initialize();
    const unsigned char name[]={0,'p','e','e','r','s'},client_name[]={0,'c','l','i','e','n','t'};
    struct kernel_socket_address destination=abstract_address(name,sizeof(name)),peer={0};
    struct kernel_socket *listener=named_unix_socket(SOCKET_STREAM,name,sizeof(name));
    struct kernel_socket *client=named_unix_socket(SOCKET_STREAM,client_name,sizeof(client_name)),*child=NULL;
    CHECK(!kernel_socket_listen(listener,1));CHECK(!kernel_socket_connect(client,&destination,1));
    if(!queued)CHECK(!kernel_socket_accept(listener,&child, NULL));
    unix_close_name_probe.target=client;unix_close_name_probe.peer=client->peer;
    unix_close_name_probe.bytes=client_name;unix_close_name_probe.length=sizeof(client_name);
    unix_close_name_probe.observed=0;
    kernel_socket_destroy(client);
    CHECK(unix_close_name_probe.observed==1 && !unix_close_name_probe.target);
    unix_close_name_probe.peer=NULL;unix_close_name_probe.bytes=NULL;
    if(queued)CHECK(!kernel_socket_accept(listener,&child, NULL));
    CHECK(!kernel_socket_getpeer(child,&peer));expect_unix_name(&peer,client_name,sizeof(client_name));
    kernel_socket_address_release(&peer);kernel_socket_destroy(child);kernel_socket_destroy(listener);CHECK(!heap_live);
    printf("PASS UNIX %s stream preserves bound peer name during and after peer close\n",queued?"queued":"accepted");
}
static void unix_autobind_collision(void)
{
    kernel_socket_network_initialize();
    const unsigned char collision[]={0,'0','0','0','0','1'};
    struct kernel_socket *reserved=named_unix_socket(SOCKET_DGRAM,collision,sizeof(collision));
    struct kernel_socket *automatic=NULL;CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&automatic));
    struct kernel_socket_address bind={.family=KERNEL_SOCKET_AF_UNIX},actual={0};
    CHECK(!kernel_socket_bind(automatic,&bind));CHECK(!kernel_socket_getname(automatic,&actual));
    CHECK(actual.unix_length==6 && actual.unix_path[0]==0 && memcmp(actual.unix_path,collision,sizeof(collision)));
    kernel_socket_address_release(&actual);kernel_socket_destroy(automatic);kernel_socket_destroy(reserved);CHECK(!heap_live);
    puts("PASS UNIX autobind skips explicitly reserved generated name");
}
static void unix_listener_lookup_close(void)
{
    kernel_socket_network_initialize();
    const unsigned char name[]={0,'l','o','o','k','u','p'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    struct kernel_socket *listener=named_unix_socket(SOCKET_STREAM,name,sizeof(name)),*client=NULL;
    CHECK(!kernel_socket_listen(listener,1));CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&client));
    lookup_close_target=listener;
    CHECK(kernel_socket_connect(client,&address,1)==-KERNEL_ECONNREFUSED);
    CHECK(lookup_close_done==1 && !lookup_close_target && !client->peer && !client->connected && client->unix_references==1);
    kernel_socket_destroy(client);CHECK(!heap_live);
    puts("PASS UNIX stream listener close after lookup reference prevents connection and releases child, queue entry and target");
}
static void unix_shutdown_states(void)
{
    kernel_socket_network_initialize();
    const int types[]={SOCKET_STREAM,SOCKET_DGRAM,SOCKET_SEQPACKET};
    const unsigned char name[]={0,'s','h','u','t','-','s','t','a','t','e'};
    const uint32_t mask=KERNEL_POLLIN|KERNEL_POLLRDNORM|KERNEL_POLLRDHUP|
        KERNEL_POLLHUP|KERNEL_POLLOUT|KERNEL_POLLERR;
    for(unsigned t=0;t<3;t++)for(unsigned listener=0;listener<2;listener++) {
        if(listener && types[t]==SOCKET_DGRAM)continue;
        for(int how=-1;how<=3;how++) {
            struct kernel_socket *socket=NULL;
            CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,types[t], 0,&socket));
            if(listener) {
                struct kernel_socket_address address=abstract_address(name,sizeof(name));
                CHECK(!kernel_socket_bind(socket,&address) && !kernel_socket_listen(socket,1));
            }
            uint32_t initial=listener?0:KERNEL_POLLOUT;
            if(!listener && types[t]!=SOCKET_DGRAM)initial|=KERNEL_POLLHUP;
            CHECK((kernel_socket_poll(socket,NULL)&mask)==initial);
            int valid=how>=0 && how<=2;
            CHECK(kernel_socket_shutdown(socket,how)==(valid?0:-KERNEL_EINVAL));
            unsigned read_closed=valid && how!=1,write_closed=valid && how!=0;
            CHECK(socket->read_closed==read_closed && socket->write_closed==write_closed);
            CHECK(!socket->connected && socket->listening==listener && !socket->peer && !socket->pending_error);
            uint32_t expected=initial;
            if(read_closed)expected|=KERNEL_POLLIN|KERNEL_POLLRDNORM|KERNEL_POLLRDHUP;
            if(read_closed && write_closed)expected|=KERNEL_POLLHUP;
            CHECK((kernel_socket_poll(socket,NULL)&mask)==expected);
            /* Valid shutdown is idempotent; invalid how cannot alter state. */
            CHECK(kernel_socket_shutdown(socket,how)==(valid?0:-KERNEL_EINVAL));
            CHECK(socket->read_closed==read_closed && socket->write_closed==write_closed);
            CHECK((kernel_socket_poll(socket,NULL)&mask)==expected);
            kernel_socket_destroy(socket);CHECK(!heap_live);
        }
    }
    puts("PASS UNIX shutdown states: STREAM/DGRAM/SEQ new and STREAM/SEQ listeners, 15 valid and 10 invalid how cases, idempotence, state and poll, complete storage return");
}
static void unix_datagram_read_shutdown(void)
{
    kernel_socket_network_initialize();
    const unsigned char name[]={0,'s','h','u','t'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    struct kernel_socket *target=NULL,*sender=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&target));
    CHECK(!kernel_socket_shutdown(target,0) && target->read_closed);
    CHECK(!kernel_socket_bind(target,&address));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&sender));
    CHECK(!kernel_socket_connect(sender,&address,1));
    CHECK(write_buffer(sender,"x",1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EPIPE);
    struct kernel_open_file_description *pin=(void *)sender;char bytes[]="x";
    struct kernel_uaccess_iovec iov={(uintptr_t)bytes,1};
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,1,KERNEL_SOCKET_MSG_DONTWAIT,&address, NULL)==-KERNEL_EPIPE);
    CHECK(!target->rx_bytes && !target->unix_reserved && !sender->unix_packets && !sender->tx_reserved);
    kernel_socket_destroy(target);kernel_socket_destroy(sender);CHECK(!heap_live);
    target=named_unix_socket(SOCKET_DGRAM,name,sizeof(name));sender=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&sender));
    CHECK(!kernel_socket_connect(sender,&address,1));pin=(void *)sender;read_shutdown_during_copy=target;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,1,KERNEL_SOCKET_MSG_DONTWAIT,NULL, NULL)==-KERNEL_EPIPE);
    CHECK(!read_shutdown_during_copy && pin==(void *)sender && !sender->tx_reserved && !sender->unix_packets &&
        !target->unix_reserved && !target->rx_bytes);
    kernel_socket_destroy(target);kernel_socket_destroy(sender);CHECK(!heap_live);
    puts("PASS UNIX DGRAM SHUT_RD: bind and connect succeed; send/sendto and shutdown during copy return EPIPE with reservations returned");
}
static void unix_datagram_reconnect_receive(void)
{
    kernel_socket_network_initialize();
    const unsigned char an[]={0,'r','x'},bn[]={0,'o','l','d'},cn[]={0,'n','e','w'};
    struct kernel_socket_address aa=abstract_address(an,sizeof(an)),ba=abstract_address(bn,sizeof(bn)),ca=abstract_address(cn,sizeof(cn));
    struct kernel_socket *a=named_unix_socket(SOCKET_DGRAM,an,sizeof(an)),*b=named_unix_socket(SOCKET_DGRAM,bn,sizeof(bn)),
        *c=named_unix_socket(SOCKET_DGRAM,cn,sizeof(cn));
    CHECK(!kernel_socket_connect(a,&ba,1) && !kernel_socket_connect(b,&aa,1));
    CHECK(write_buffer(b,"old",3,0)==3 && write_buffer(b,"tail",4,0)==4);
    CHECK(a->unix_queued==2 && b->unix_packets==2);
    CHECK(!kernel_socket_connect(a,&ca,1));
    CHECK(!a->packets_head && !a->rx_bytes && !a->unix_queued && !b->unix_packets && !b->unix_memory);
    CHECK(kernel_socket_unix_wait_error(b)==-KERNEL_ECONNRESET);
    CHECK(!kernel_socket_connect(a,&ba,1));
    CHECK(write_buffer(b,"head",4,0)==4 && write_buffer(b,"tail",4,0)==4);
    struct kernel_open_file_description *pin=(void *)a;struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,2,1, NULL)==2 && !pin);
    CHECK(!kernel_socket_connect(a,&ca,1));
    CHECK(a->packets_head==read.packet && a->packets_tail==read.packet && !a->packets_head->next &&
        a->unix_queued==1 && a->rx_bytes==4 && b->unix_packets==1 && b->unix_memory==packet_charge(4));
    char bytes[2];kernel_socket_copy_read(&read,0,bytes,2);CHECK(!memcmp(bytes,"he",2));
    CHECK(kernel_socket_finish_read(&read,0)==2 && pin==(void *)a);
    CHECK(!a->rx_bytes && !a->unix_queued && !b->unix_packets && !b->unix_memory);
    CHECK(kernel_socket_unix_wait_error(b)==-KERNEL_ECONNRESET);
    CHECK(write_buffer(b,"x",1,KERNEL_SOCKET_MSG_DONTWAIT)==-KERNEL_EPERM);
    kernel_socket_destroy(a);kernel_socket_destroy(b);kernel_socket_destroy(c);CHECK(!heap_live);
    puts("PASS UNIX DGRAM reconnect: discard unreserved messages, preserve active head/prefix, return old sender packet billing once");
}
static void unix_named_endpoints(void)
{
    kernel_socket_network_initialize();
    unix_abstract_names();unix_named_stream();unix_named_datagram();
}

static void unix_stream_receive_state(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&socket));
    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request request={0};
    for(int nonblocking=0;nonblocking<2;nonblocking++) {
        CHECK(kernel_socket_receive_ready(socket));
        CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,1,nonblocking, NULL)==-KERNEL_EINVAL);
        CHECK(!request.socket && pin==(void *)socket);
    }
    const unsigned char name[]={0,'r','e','c','v','-','s','t','a','t','e'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    CHECK(!kernel_socket_bind(socket,&address) && !kernel_socket_listen(socket,1));
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,1,1, NULL)==-KERNEL_EINVAL);
    kernel_socket_destroy(socket);
    struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&a,&b));
    kernel_socket_destroy(b);pin=(void *)a;
    CHECK(kernel_socket_receive_ready(a));
    CHECK(!kernel_socket_reserve_read(a,NULL,&request,&pin,1,0, NULL));
    kernel_socket_destroy(a);CHECK(!heap_live);
    puts("PASS UNIX stream receive state: unconnected/listener EINVAL before waiting, established peer close remains EOF");
}

static void count_space_wakeup(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event; CHECK(reason==KERNEL_WAIT_WOKEN);(*(unsigned *)node->context)++; }

static void unix_space_topology(void)
{
    kernel_socket_network_initialize();
    const unsigned char an[]={0,'n','o','t','i','f','y','-','a'},bn[]={0,'n','o','t','i','f','y','-','b'};
    struct kernel_socket_address aa=abstract_address(an,sizeof(an)),ba=abstract_address(bn,sizeof(bn)),disconnect={0};
    struct kernel_socket *a=named_unix_socket(SOCKET_DGRAM,an,sizeof(an)),*b=named_unix_socket(SOCKET_DGRAM,bn,sizeof(bn)),*c=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_DGRAM, 0,&c));
    CHECK(!kernel_socket_connect(a,&ba,1) && !kernel_socket_connect(b,&aa,1));
    unsigned before=space_callbacks;
    CHECK(write_buffer(a,"pair",4,0)==4);
    struct kernel_socket_address source=read_named_packet(b,"pair");kernel_socket_address_release(&source);
    CHECK(space_callbacks==before);
    CHECK(!kernel_socket_connect(b,&disconnect,1));
    char byte='q';struct kernel_uaccess_iovec iov={(uintptr_t)&byte,1};
    for(unsigned i=0;i<11;i++) {
        struct kernel_open_file_description *pin=(void *)c;
        CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,1,KERNEL_SOCKET_MSG_DONTWAIT,&ba, NULL)==1);
    }
    CHECK(!(kernel_socket_poll(a,NULL)&KERNEL_POLLOUT));
    unsigned notifications=0;struct kernel_wait_node watcher={0};
    kernel_wait_node_init_callback(&watcher,count_space_wakeup,&notifications);kernel_wait_queue_add(&a->wait,&watcher);
    source=read_named_packet(b,"q");kernel_socket_address_release(&source);
    CHECK(notifications && (kernel_socket_poll(a,NULL)&KERNEL_POLLOUT));
    struct kernel_open_file_description *pin=(void *)c;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,1,KERNEL_SOCKET_MSG_DONTWAIT,&ba, NULL)==1);
    CHECK(!(kernel_socket_poll(a,NULL)&KERNEL_POLLOUT));
    before=notifications;
    CHECK(!kernel_socket_connect(b,&aa,1));
    CHECK(notifications>before && (kernel_socket_poll(a,NULL)&KERNEL_POLLOUT));
    CHECK(kernel_wait_node_remove_sync(&watcher)==KERNEL_SCHEDULER_STATUS_OK);
    before=space_callbacks;
    for(unsigned i=0;i<11;i++) {source=read_named_packet(b,"q");kernel_socket_address_release(&source);}
    CHECK(space_callbacks==before);
    kernel_socket_destroy(a);kernel_socket_destroy(b);kernel_socket_destroy(c);CHECK(!heap_live);
    puts("PASS UNIX space notification: reciprocal traffic skips callbacks; disconnect restores queue-space wake, reciprocal reconnect wakes existing writer");
}

static void unix_write_completion_notifications(void)
{
    kernel_socket_network_initialize();
    const int types[]={SOCKET_STREAM,SOCKET_DGRAM,SOCKET_SEQPACKET};
    for(unsigned t=0;t<sizeof(types)/sizeof(types[0]);t++) {
        int type=types[t];
        struct kernel_socket *sender=NULL,*receiver=NULL;
        CHECK(!kernel_socket_pair(&test_heap,type,&sender,&receiver));
        unsigned notifications=0;
        struct kernel_wait_node observer={0};
        kernel_wait_node_init_callback(&observer,count_space_wakeup,&notifications);
        kernel_wait_queue_add(&sender->wait,&observer);
        unsigned readable=0;
        struct kernel_wait_node reader={0};
        if (type==SOCKET_STREAM) {
            kernel_wait_node_init_callback(&reader,count_space_wakeup,&readable);
            reader.readiness_mask=KERNEL_POLLIN|KERNEL_POLLERR|KERNEL_POLLHUP;
            kernel_wait_queue_add(&sender->wait,&reader);
        }
        CHECK(write_buffer(sender,"credit",6,0)==6);
        CHECK(!notifications);
        struct kernel_socket_address source=read_named_packet(receiver,"credit");
        kernel_socket_address_release(&source);
        CHECK(notifications && !sender->unix_memory && !sender->unix_packets);
        if (type==SOCKET_STREAM) {
            unsigned allocations=heap_allocations;
            unsigned locks=state_acquires;
            CHECK(write_buffer(sender,"fresh",5,0)==5 && heap_allocations==allocations);
            CHECK(state_acquires==locks+1 && !sender->active_writes && !sender->tx_reserved);
            struct kernel_open_file_description *peek_pin=(void *)receiver;
            struct kernel_socket_message message={.flags=KERNEL_SOCKET_MSG_PEEK};
            struct kernel_socket_read_request peek={0};
            char prefix[5];
            CHECK(kernel_socket_reserve_read(receiver,NULL,&peek,&peek_pin,5,1,&message)==5);
            kernel_socket_copy_read(&peek,0,prefix,5);
            CHECK(!memcmp(prefix,"fresh",5) && kernel_socket_finish_read(&peek,0)==5);
            CHECK(sender->unix_packets==1);
            source=read_named_packet(receiver,"fresh");
            kernel_socket_address_release(&source);
            CHECK(!readable);
            CHECK(write_buffer(receiver,"reply",5,0)==5 && readable==1);
            source=read_named_packet(sender,"reply");
            kernel_socket_address_release(&source);
            CHECK(readable==1 && kernel_wait_node_remove_sync(&reader)==KERNEL_SCHEDULER_STATUS_OK);
            CHECK(write_buffer(sender,"ab",2,0)==2 && write_buffer(sender,"cd",2,0)==2);
            uint64_t before_charge=sender->unix_memory;
            unsigned before=notifications;
            struct kernel_open_file_description *pin=(void *)receiver;
            struct kernel_socket_read_request request={0};
            char bytes[4];
            CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,3,1,NULL)==3);
            kernel_socket_copy_read(&request,0,bytes,3);
            CHECK(!memcmp(bytes,"abc",3) && kernel_socket_finish_read(&request,0)==3);
            CHECK(sender->unix_packets==1 && sender->unix_memory==before_charge/2 && notifications==before+1);
            CHECK(write_buffer(sender,"ef",2,0)==2);
            CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,3,1,NULL)==3);
            kernel_socket_copy_read(&request,0,bytes,3);
            CHECK(!memcmp(bytes,"def",3) && kernel_socket_finish_read(&request,0)==3);
            CHECK(!sender->unix_packets && !sender->unix_memory && notifications==before+2);

            unsigned async_writes=0;
            struct kernel_wait_node subscriber={0};
            kernel_wait_node_init_callback(&subscriber,count_space_wakeup,&async_writes);
            kernel_wait_queue_add(&sender->async_events,&subscriber);
            CHECK(write_buffer(sender,"gh",2,0)==2 && write_buffer(sender,"ij",2,0)==2);
            CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,4,1,NULL)==4);
            kernel_socket_copy_read(&request,0,bytes,4);
            CHECK(!memcmp(bytes,"ghij",4) && kernel_socket_finish_read(&request,0)==4);
            CHECK(!sender->unix_packets && !sender->unix_memory && async_writes==2);
            CHECK(kernel_wait_node_remove_sync(&subscriber)==KERNEL_SCHEDULER_STATUS_OK);

            char medium[128];
            memset(medium,'m',sizeof(medium));
            CHECK(write_buffer(sender,medium,80,0)==80);
            char medium_read[128];
            CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,80,1,NULL)==80);
            kernel_socket_copy_read(&request,0,medium_read,80);
            CHECK(!memcmp(medium_read,medium,80) && kernel_socket_finish_read(&request,0)==80);
            allocations=heap_allocations;
            CHECK(write_buffer(sender,medium,128,0)==128 && heap_allocations==allocations);
            CHECK(kernel_socket_reserve_read(receiver,NULL,&request,&pin,128,1,NULL)==128);
            kernel_socket_copy_read(&request,0,medium_read,128);
            CHECK(!memcmp(medium_read,medium,128) && kernel_socket_finish_read(&request,0)==128);
        }
        CHECK(!kernel_socket_set_option(sender,KERNEL_SOCKET_SNDBUF,4096));
        char bytes[3000]={0};const unsigned sizes[]={sizeof(bytes),5};
        for(unsigned i=0;i<sizeof(sizes)/sizeof(sizes[0]);i++) {
            CHECK(kernel_socket_poll(sender,NULL)&KERNEL_POLLOUT);
            unsigned before=notifications;
            const struct kernel_uaccess_iovec iov={(uintptr_t)bytes,sizes[i]};
            struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
            struct kernel_open_file_description *pin=(void *)sender;
            unix_credit_copy_probe=i?NULL:sender;unix_credit_copy_observed=0;user_remaining=0;
            int fault=0;
            int result=type==SOCKET_DGRAM
                ?kernel_socket_write_datagram(&pin,NULL,&iov,1,sizes[i],0,NULL,NULL)
                :kernel_socket_write_unix(&pin,NULL,&cursor,sizes[i],0,&fault,NULL);
            unix_credit_copy_probe=NULL;user_remaining=SIZE_MAX;
            CHECK(result==-KERNEL_EFAULT && pin==(void *)sender);
            CHECK(i || unix_credit_copy_observed);
            CHECK(notifications>before && (kernel_socket_poll(sender,NULL)&KERNEL_POLLOUT));
            CHECK(!sender->tx_reserved && !sender->unix_memory && !receiver->rx_bytes && !receiver->unix_reserved);
        }
        CHECK(kernel_wait_node_remove_sync(&observer)==KERNEL_SCHEDULER_STATUS_OK);
        kernel_socket_destroy(sender);kernel_socket_destroy(receiver);CHECK(!heap_live);
    }
    puts("PASS UNIX write completion: no unchanged-state notification, packet credit and failed-copy cancellation still wake sender");
}

/* These OFD boundary objects have real reference counts and final socket puts;
 * the graph walk, queue ownership, PID snapshots and packet disposal are production. */
static void model_send_right(struct kernel_open_file_description *sender,
    struct kernel_open_file_description *right)
{
    struct kernel_socket_message message={0};
    CHECK(!kernel_socket_control_allocate(&test_heap,1,&message.control));
    CHECK(kernel_open_file_acquire(right)==KERNEL_OPEN_FILE_STATUS_OK);
    message.control->files[0]=right;message.control->count=1;
    char byte='G';struct kernel_uaccess_iovec iov={(uintptr_t)&byte,1};
    struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
    struct kernel_open_file_description *pin=sender;
    CHECK(kernel_socket_write_unix(&pin,NULL,&cursor,1,KERNEL_SOCKET_MSG_DONTWAIT,NULL,&message)==1 && pin==sender && !message.control);
    kernel_socket_control_release(&message.credentials);
}
static void model_owned_pair(struct kernel_open_file_description *files[2],struct kernel_socket *sockets[2])
{
    sockets[0]=sockets[1]=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_DGRAM,&sockets[0],&sockets[1]));
    for(unsigned side=0;side<2;side++)files[side]=model_socket_file_create(sockets[side]);
    CHECK(!kernel_socket_set_option(sockets[1],KERNEL_SOCKET_PASSCRED,1));
}
static void model_put(struct kernel_open_file_description **file)
{ CHECK(kernel_open_file_release(file)==KERNEL_OPEN_FILE_STATUS_OK && !*file); }
static void model_no_control_owners(void)
{
    CHECK(!heap_live && !model_socket_files && !unix_sockets && !rights_retired && !rights_releasing && !rights_unix_inflight && !rights_queued &&
        !model_uid_account.unix_inflight && model_uid_account.references==1 && model_pid.references==1);
}
struct root_cycle_gate {
    pthread_mutex_t lock;pthread_cond_t changed;unsigned phase;
    struct kernel_open_file_description *owner;
};
static void *root_cycle_releaser(void *argument)
{
    struct root_cycle_gate *gate=argument;CHECK(!pthread_mutex_lock(&gate->lock));
    gate->phase=1;CHECK(!pthread_cond_broadcast(&gate->changed));
    while(gate->phase!=2)CHECK(!pthread_cond_wait(&gate->changed,&gate->lock));
    CHECK(!pthread_mutex_unlock(&gate->lock));model_put(&gate->owner);
    CHECK(!pthread_mutex_lock(&gate->lock));gate->phase=3;
    CHECK(!pthread_cond_broadcast(&gate->changed) && !pthread_mutex_unlock(&gate->lock));return NULL;
}
static void *control_owner_releaser(void *argument)
{
    kernel_socket_control_release(argument);return NULL;
}
static void unix_regular_right_owners(void)
{
    struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];
    model_owned_pair(file,socket);
    /* A NULL socket is an ordinary OFD boundary object, with the same actual
     * reference and cleanup ownership as the socket-backed model objects. */
    struct kernel_open_file_description *regular=model_socket_file_create(NULL);
    struct model_socket_file *held=model_socket_file(regular);
    ordinary_control_no_graph=1;
    model_send_right(file[0],regular);model_put(&regular);
    struct kernel_socket_control *control=socket[1]->packets_head->control;
    unsigned retained=heap_live;
    CHECK(control && !socket[1]->rights_head && !control->receiver && rights_queued==1 &&
        !rights_unix_inflight && !rights_active && !rights_dirty && held->references==1 &&
        model_uid_account.unix_inflight==1 && model_uid_account.references==2 && model_pid.references==2);
    regular_rights_no_graph=1;
    kernel_socket_rights_service();
    CHECK(kernel_socket_rights_drain()==-KERNEL_EBUSY);
    regular_rights_no_graph=0;
    CHECK(heap_live==retained && held->references==1 && socket[1]->packets_head->control==control &&
        socket[1]->packets_head->data[0]=='G' && !rights_unix_inflight && !rights_dirty);
    ordinary_control_no_graph=0;
    model_put(&file[0]);model_put(&file[1]);
    CHECK(!kernel_socket_rights_drain());model_no_control_owners();

    model_owned_pair(file,socket);regular=model_socket_file_create(NULL);
    held=model_socket_file(regular);ordinary_control_no_graph=1;
    model_send_right(file[0],regular);model_put(&regular);
    control_release_probe.target=held;control_release_probe.fail=1;control_release_probe.attempts=0;
    struct kernel_open_file_description *pin=file[1];struct kernel_socket_read_request read={0};
    CHECK(kernel_socket_reserve_read(socket[1],NULL,&read,&pin,1,0,NULL)==1);
    char byte=0;kernel_socket_copy_read(&read,0,&byte,1);CHECK(byte=='G');
    CHECK(kernel_socket_finish_read(&read,0)==1 && pin==file[1]);
    CHECK(rights_retired && !rights_queued && !rights_unix_inflight && rights_active &&
        held->references==1 && model_uid_account.references==2 && model_pid.references==2 &&
        !model_uid_account.unix_inflight && control_release_probe.attempts==1);
    retained=heap_live;regular_rights_no_graph=1;
    CHECK(kernel_socket_rights_drain()==-KERNEL_EBUSY);
    CHECK(heap_live==retained && held->references==1 && control_release_probe.attempts==2);
    control_release_probe.fail=0;
    CHECK(!kernel_socket_rights_drain() && control_release_probe.attempts==3);
    regular_rights_no_graph=0;control_release_probe.target=NULL;
    CHECK(!rights_retired && !rights_releasing && !rights_active &&
        model_uid_account.references==1 && model_pid.references==1);
    ordinary_control_no_graph=0;
    model_put(&file[0]);model_put(&file[1]);model_no_control_owners();
    model_owned_pair(file,socket);regular=model_socket_file_create(NULL);
    held=model_socket_file(regular);model_send_right(file[0],regular);model_put(&regular);
    struct kernel_socket_message received={0};pin=file[1];read=(struct kernel_socket_read_request){0};
    CHECK(kernel_socket_reserve_read(socket[1],NULL,&read,&pin,1,0,&received)==1);
    CHECK(kernel_socket_finish_read(&read,0)==1 && received.control && !rights_queued);
    model_put(&file[0]);model_put(&file[1]);
    control_release_probe.target=held;control_release_probe.attempts=0;
    control_release_probe.pause=1;control_release_probe.entered=control_release_probe.resume=0;
    ordinary_control_no_graph=1;
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,control_owner_releaser,&received.control));
    CHECK(!pthread_mutex_lock(&control_release_probe.lock));
    while(!control_release_probe.entered)
        CHECK(!pthread_cond_wait(&control_release_probe.changed,&control_release_probe.lock));
    CHECK(!received.control && !rights_queued && !rights_retired && rights_releasing &&
        control_release_probe.attempts==1 && held->references==1);
    CHECK(kernel_socket_rights_drain()==-KERNEL_EBUSY);
    control_release_probe.resume=1;CHECK(!pthread_cond_broadcast(&control_release_probe.changed));
    CHECK(!pthread_mutex_unlock(&control_release_probe.lock) && !pthread_join(thread,NULL));
    control_release_probe.target=NULL;control_release_probe.pause=0;ordinary_control_no_graph=0;
    CHECK(!kernel_socket_rights_drain());model_no_control_owners();
    puts("PASS UNIX ordinary FD rights: publish/reserve/consume/release/retry never acquire graph mutex; UID and queued owners keep drain busy; close and failed final put return all owners");
}
static void unix_right_quota(void)
{
    struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];model_owned_pair(file,socket);
    struct kernel_open_file_description *regular=model_socket_file_create(NULL);
    model_nofile_limit=1;model_credentials.effective=0;ordinary_control_no_graph=1;
    model_send_right(file[0],regular);model_send_right(file[0],regular);
    CHECK(model_uid_account.unix_inflight==2 && rights_queued==2);
    struct kernel_socket_message rejected={0};
    CHECK(!kernel_socket_control_allocate(&test_heap,1,&rejected.control));
    CHECK(kernel_open_file_acquire(regular)==KERNEL_OPEN_FILE_STATUS_OK);
    rejected.control->files[0]=regular;rejected.control->count=1;
    char byte='Q';struct kernel_uaccess_iovec iov={(uintptr_t)&byte,1};
    struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};struct kernel_open_file_description *pin=file[0];
    CHECK(kernel_socket_write_unix(&pin,NULL,&cursor,1,KERNEL_SOCKET_MSG_DONTWAIT,NULL,&rejected)==-KERNEL_ETOOMANYREFS);
    CHECK(rejected.control && !rejected.control->inflight && rights_queued==2 &&
        model_uid_account.unix_inflight==2 && !socket[0]->tx_reserved && !socket[0]->active_writes);
    kernel_socket_control_release(&rejected.control);kernel_socket_control_release(&rejected.credentials);
    CHECK(kernel_open_file_references(regular)==3);
    ordinary_control_no_graph=0;model_nofile_limit=KERNEL_RLIMIT_NOFILE_CAP;model_credentials.effective=KERNEL_CAP_VALID_MASK;
    model_put(&regular);model_put(&file[0]);model_put(&file[1]);model_no_control_owners();
    puts("PASS UNIX ordinary rights quota: count equal to limit accepts one more descriptor; strictly greater returns ETOOMANYREFS, retains rejected control and releases reservation without changing queued charge");
}
static void unix_mixed_right_owners(void)
{
    for(unsigned cycle=0;cycle<2;cycle++) {
        struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];
        model_owned_pair(file,socket);
        struct kernel_open_file_description *regular=model_socket_file_create(NULL);
        struct kernel_socket_message sent={0};
        CHECK(!kernel_socket_control_allocate(&test_heap,2,&sent.control));
        CHECK(kernel_open_file_acquire(regular)==KERNEL_OPEN_FILE_STATUS_OK);
        CHECK(kernel_open_file_acquire(file[1])==KERNEL_OPEN_FILE_STATUS_OK);
        sent.control->files[0]=regular;sent.control->files[1]=file[1];sent.control->count=2;
        char byte='M';struct kernel_uaccess_iovec iov={(uintptr_t)&byte,1};
        struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
        struct kernel_open_file_description *pin=file[0];
        unsigned before=graph_acquisitions;
        CHECK(kernel_socket_write_unix(&pin,NULL,&cursor,1,KERNEL_SOCKET_MSG_DONTWAIT,NULL,&sent)==1);
        CHECK(graph_acquisitions>before && !sent.control);
        kernel_socket_control_release(&sent.credentials);
        CHECK(rights_queued==1 && rights_unix_inflight==1 && model_uid_account.unix_inflight==2 &&
            socket[1]->rights_head && socket[1]->rights_head->unix_count==1);
        if(cycle) {
            /* A second ordinary packet is retained by the same unreachable
             * receiver, although only the mixed control is on the graph. */
            ordinary_control_no_graph=1;model_send_right(file[0],regular);ordinary_control_no_graph=0;
            CHECK(rights_queued==2 && model_uid_account.unix_inflight==3);
        } else for(unsigned peek=0;peek<2;peek++) {
            struct kernel_socket_message received={.flags=peek?0:KERNEL_SOCKET_MSG_PEEK};
            struct kernel_socket_read_request read={0};pin=file[1];before=graph_acquisitions;
            CHECK(kernel_socket_reserve_read(socket[1],NULL,&read,&pin,1,0,&received)==1);
            CHECK(read.rights && graph_acquisitions>before);before=graph_acquisitions;
            CHECK(kernel_socket_finish_read(&read,0)==1 && graph_acquisitions>before);
            CHECK(received.control && received.control->count==2 &&
                received.control->files[0]==regular && received.control->files[1]==file[1]);
            CHECK(model_uid_account.unix_inflight==(peek?0:2));
            kernel_socket_control_release(&received.control);
        }
        model_put(&regular);model_put(&file[0]);model_put(&file[1]);
        kernel_socket_rights_service();model_no_control_owners();
    }
    puts("PASS UNIX mixed rights: publication and PEEK/consume acquire graph mutex, both OFDs survive; unreachable mixed cycle also destroys ordinary-only packet and returns every owner");
}
static void unix_control_owners(void)
{
    kernel_socket_network_initialize();
    unix_regular_right_owners();
    unix_right_quota();
    unix_mixed_right_owners();
    for(unsigned round=0;round<16;round++) {
        struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];model_owned_pair(file,socket);
        model_send_right(file[0],file[1]);CHECK(model_uid_account.unix_inflight==1 && model_pid.references==2);
        model_put(&file[0]);model_put(&file[1]);CHECK(heap_live && model_socket_files && rights_queued);
        kernel_socket_rights_service();model_no_control_owners();
    }
    puts("PASS UNIX SCM self cycles: 16 queued rights/credential snapshots collected, socket/OFD/PID/UID/heap owners restored");
    for(unsigned round=0;round<16;round++) {
        struct kernel_open_file_description *a[2],*b[2];struct kernel_socket *sa[2],*sb[2];model_owned_pair(a,sa);model_owned_pair(b,sb);
        model_send_right(a[0],b[1]);model_send_right(b[0],a[1]);CHECK(model_uid_account.unix_inflight==2);
        model_put(&a[0]);model_put(&a[1]);model_put(&b[0]);model_put(&b[1]);
        kernel_socket_rights_service();model_no_control_owners();
    }
    puts("PASS UNIX SCM mutual cycles: 16 reciprocal graphs collected, all queue and final owners restored");
    struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];model_owned_pair(file,socket);
    model_send_right(file[0],file[1]);model_put(&file[0]);
    struct root_cycle_gate gate={.lock=PTHREAD_MUTEX_INITIALIZER,.changed=PTHREAD_COND_INITIALIZER,.owner=file[1]};file[1]=NULL;
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,root_cycle_releaser,&gate));
    CHECK(!pthread_mutex_lock(&gate.lock));while(gate.phase!=1)CHECK(!pthread_cond_wait(&gate.changed,&gate.lock));
    unsigned retained=heap_live;kernel_socket_rights_service();
    CHECK(heap_live==retained && model_uid_account.unix_inflight==1 && socket[1]->packets_head &&
        socket[1]->packets_head->data[0]=='G' && kernel_open_file_references(gate.owner)==2);
    gate.phase=2;CHECK(!pthread_cond_broadcast(&gate.changed));
    while(gate.phase!=3)CHECK(!pthread_cond_wait(&gate.changed,&gate.lock));
    CHECK(!gate.owner);
    CHECK(!pthread_mutex_unlock(&gate.lock) && !pthread_join(thread,NULL));
    kernel_socket_rights_service();model_no_control_owners();
    CHECK(!pthread_cond_destroy(&gate.changed) && !pthread_mutex_destroy(&gate.lock));
    puts("PASS UNIX SCM external root: handshake retains queued content during collection, remote final external put enables collection");
    const unsigned char name[]={0,'g','c','-','p','e','n','d','i','n','g'};
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_UNIX,.unix_path=name,.unix_length=sizeof(name)};
    struct kernel_socket *listener=NULL,*client=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&listener) &&
        !kernel_socket_bind(listener,&address) && !kernel_socket_listen(listener,1));
    struct kernel_open_file_description *listener_file=model_socket_file_create(listener);
    CHECK(!kernel_socket_set_option(listener,KERNEL_SOCKET_PASSCRED,1));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_STREAM, 0,&client) && !kernel_socket_connect(client,&address,1));
    struct kernel_open_file_description *client_file=model_socket_file_create(client);
    model_send_right(client_file,client_file);model_put(&client_file);retained=heap_live;
    kernel_socket_rights_service();CHECK(heap_live==retained && listener->pending_head && listener->pending_head->child->rights_head && model_uid_account.unix_inflight==1);
    model_put(&listener_file);kernel_socket_rights_service();model_no_control_owners();
    puts("PASS UNIX SCM unaccepted child: listener root retains queued child rights, closing listener returns all socket/OFD/PID/UID/heap owners");
}

static struct kernel_socket_control *model_unreachable_self_right(void)
{
    struct kernel_open_file_description *file[2];struct kernel_socket *socket[2];
    model_owned_pair(file,socket);model_send_right(file[0],file[1]);
    struct kernel_socket_control *control=socket[1]->rights_head;
    CHECK(control && control->count==1 && control->files[0]==file[1] &&
        control->pid==&model_pid && control->account==&model_uid_account);
    struct model_socket_file *target=model_socket_file(file[1]);CHECK(target);
    model_put(&file[0]);model_put(&file[1]);
    CHECK(kernel_open_file_references(control->files[0])==1 &&
        model_uid_account.unix_inflight==1 && model_uid_account.references==2 && model_pid.references==2);
    control_release_probe.target=target;
    return control;
}
static void *control_gc_releaser(void *unused)
{
    (void)unused;kernel_socket_rights_service();return NULL;
}
static void unix_control_cleanup_failure(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket_control *control=model_unreachable_self_right();
    struct kernel_open_file_description *file=control->files[0];
    unsigned retained=heap_live;
    control_release_probe.fail=1;
    kernel_socket_rights_service();
    CHECK(control_release_probe.attempts==1 && rights_retired==control && !rights_queued &&
        !rights_releasing && !control->inflight && !control->receiver_previous &&
        control->files[0]==file && kernel_open_file_references(file)==1 && heap_live==retained &&
        !model_uid_account.unix_inflight && model_uid_account.references==2 && model_pid.references==2);
    CHECK(kernel_socket_rights_drain()==-KERNEL_EBUSY);
    CHECK(control_release_probe.attempts==2 && rights_retired==control && !rights_queued &&
        !rights_releasing && control->files[0]==file && kernel_open_file_references(file)==1 &&
        heap_live==retained && model_uid_account.references==2 && model_pid.references==2);
    control_release_probe.fail=0;
    CHECK(!kernel_socket_rights_drain() && control_release_probe.attempts==3);
    control_release_probe.target=NULL;
    model_no_control_owners();
    CHECK(!rights_retry_pending && !rights_active);
    puts("PASS UNIX SCM cleanup failure: two injected last-put failures retain exact OFD/control/PID/UID/heap owners; immediate drain retry returns EBUSY, recovery returns every owner");

    control_release_probe.attempts=0;control_release_probe.pause=1;
    control=model_unreachable_self_right();file=control->files[0];retained=heap_live;
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,control_gc_releaser,NULL));
    CHECK(!pthread_mutex_lock(&control_release_probe.lock));
    while(!control_release_probe.entered)
        CHECK(!pthread_cond_wait(&control_release_probe.changed,&control_release_probe.lock));
    /* The worker has detached the graph and is stopped at the actual last
     * put. Empty linked lists alone are insufficient to permit shutdown. */
    CHECK(!rights_queued && !rights_retired && rights_releasing &&
        control_release_probe.attempts==1 && heap_live==retained && control->files[0]==file &&
        kernel_open_file_references(file)==1 && model_uid_account.references==2 && model_pid.references==2 &&
        !model_uid_account.unix_inflight);
    CHECK(kernel_socket_rights_drain()==-KERNEL_EBUSY);
    CHECK(!rights_queued && !rights_retired && rights_releasing &&
        control_release_probe.attempts==1 && heap_live==retained);
    control_release_probe.resume=1;
    CHECK(!pthread_cond_broadcast(&control_release_probe.changed));
    CHECK(!pthread_mutex_unlock(&control_release_probe.lock) && !pthread_join(thread,NULL));
    control_release_probe.target=NULL;control_release_probe.pause=0;
    CHECK(!kernel_socket_rights_drain() && control_release_probe.attempts==1);
    model_no_control_owners();
    CHECK(!rights_retry_pending && !rights_active);
    puts("PASS UNIX SCM cleanup interleave: condition-variable handshake pauses lock-free last put, concurrent drain rejects empty-list false success, completed put returns all owners");
}

static void unix_seqpacket_records(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_SEQPACKET, 0,&a));
    CHECK(kernel_socket_prepare_send(a)==-KERNEL_ENOTCONN);
    struct kernel_open_file_description *pin=(void *)a;struct kernel_socket_read_request read={0};
    struct kernel_socket_message message={0};
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,4,1,&message)==-KERNEL_ENOTCONN);
    CHECK((kernel_socket_poll(a,NULL)&(KERNEL_POLLHUP|KERNEL_POLLOUT|KERNEL_POLLERR))==(KERNEL_POLLHUP|KERNEL_POLLOUT));
    const unsigned char listener_name[]={0,'s','e','q','-','s','t','a','t','e'};
    struct kernel_socket_address listen_address=abstract_address(listener_name,sizeof(listener_name));
    CHECK(!kernel_socket_bind(a,&listen_address) && !kernel_socket_listen(a,1));
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,4,1,&message)==-KERNEL_ENOTCONN);
    CHECK(!(kernel_socket_poll(a,NULL)&(KERNEL_POLLHUP|KERNEL_POLLOUT|KERNEL_POLLERR)));
    kernel_socket_destroy(a);a=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_SEQPACKET,&a,&b));
    CHECK(write_buffer(a,"first",5,0)==5 && write_buffer(a,"tail",4,0)==4 && write_buffer(a,"",0,0)==0);
    uint64_t billed=a->unix_memory;unsigned live=heap_live;
    for(unsigned repeat=0;repeat<2;repeat++) {
        pin=(void *)b;message=(struct kernel_socket_message){.flags=KERNEL_SOCKET_MSG_PEEK};
        CHECK(kernel_socket_reserve_read(b,NULL,&read,&pin,2,1,&message)==2);
        uint32_t size=0;kernel_socket_read_info(&read,NULL,&size);CHECK(size==5);
        char bytes[2];kernel_socket_copy_read(&read,0,bytes,2);CHECK(!memcmp(bytes,"fi",2));
        CHECK(kernel_socket_finish_read(&read,0)==2 && message.receive_state==KERNEL_SOCKET_RECEIVE_RECORD);
        CHECK(a->unix_memory==billed && heap_live==live && b->unix_queued==3);
    }
    message=(struct kernel_socket_message){0};pin=(void *)b;
    CHECK(kernel_socket_reserve_read(b,NULL,&read,&pin,2,1,&message)==2);
    CHECK(kernel_socket_finish_read(&read,0)==2 && b->unix_queued==2);
    struct kernel_socket_address source=read_named_packet(b,"tail");kernel_socket_address_release(&source);
    pin=(void *)b;message=(struct kernel_socket_message){0};
    CHECK(!kernel_socket_reserve_read(b,NULL,&read,&pin,8,1,&message) && read.socket==b);
    CHECK(message.receive_state==KERNEL_SOCKET_RECEIVE_RECORD && !kernel_socket_finish_read(&read,0));
    CHECK(!b->rx_bytes && !a->unix_packets && !a->unix_memory);
    char bytes[]="fault";struct kernel_uaccess_iovec iov={(uintptr_t)bytes,5};
    pin=(void *)a;user_remaining=2;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,5,0,NULL,NULL)==-KERNEL_EFAULT);
    user_remaining=SIZE_MAX;CHECK(!a->active_writes && !a->tx_reserved && !b->unix_reserved && !b->packets_head);
    CHECK(write_buffer(a,"fault",5,0)==5);pin=(void *)b;message=(struct kernel_socket_message){0};
    CHECK(kernel_socket_reserve_read(b,NULL,&read,&pin,5,1,&message)==5);
    user_remaining=2;struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
    CHECK(kernel_socket_read_user(&read,NULL,&cursor)==-KERNEL_EFAULT);
    CHECK(!kernel_socket_finish_read(&read,1));user_remaining=SIZE_MAX;
    CHECK(!b->rx_bytes && !a->unix_packets && !a->unix_memory);
    heap_fail_after=1;CHECK(write_buffer(a,"x",1,0)==-KERNEL_ENOMEM);CHECK(!heap_fail_after);
    CHECK(!a->active_writes && !a->tx_reserved && !b->unix_reserved && !b->packets_head);
    kernel_socket_destroy(a);pin=(void *)b;message=(struct kernel_socket_message){0};
    CHECK(!kernel_socket_reserve_read(b,NULL,&read,&pin,8,1,&message) && !read.socket);
    CHECK(message.receive_state==KERNEL_SOCKET_RECEIVE_EOF);
    CHECK((kernel_socket_poll(b,NULL)&(KERNEL_POLLHUP|KERNEL_POLLRDHUP|KERNEL_POLLERR))==(KERNEL_POLLHUP|KERNEL_POLLRDHUP));
    CHECK(write_buffer(b,"x",1,0)==-KERNEL_EPIPE);
    kernel_socket_destroy(b);CHECK(!heap_live);
    a=b=NULL;CHECK(!kernel_socket_pair(&test_heap,SOCKET_SEQPACKET,&a,&b));
    CHECK(!kernel_socket_shutdown(a,1));
    CHECK((kernel_socket_poll(b,NULL)&(KERNEL_POLLIN|KERNEL_POLLRDHUP|KERNEL_POLLHUP))==(KERNEL_POLLIN|KERNEL_POLLRDHUP));
    pin=(void *)b;message=(struct kernel_socket_message){0};
    CHECK(!kernel_socket_reserve_read(b,NULL,&read,&pin,1,1,&message) && message.receive_state==KERNEL_SOCKET_RECEIVE_EOF);
    CHECK(write_buffer(b,"reply",5,0)==5);
    source=read_named_packet(a,"reply");kernel_socket_address_release(&source);
    CHECK(!kernel_socket_shutdown(a,0) && write_buffer(b,"x",1,0)==-KERNEL_EPIPE);
    CHECK(kernel_socket_poll(b,NULL)&KERNEL_POLLHUP);
    kernel_socket_destroy(a);kernel_socket_destroy(b);CHECK(!heap_live);
    puts("PASS UNIX SEQ record: initial ENOTCONN/poll, two PEEKs, truncation, zero record/EOF, send/receive fault and allocation failure return request/credit/storage");
}
static void unix_late_source(void)
{
    kernel_socket_network_initialize();
    const unsigned char name[]={0,'l','a','t','e'};
    const int types[]={SOCKET_DGRAM,SOCKET_SEQPACKET,SOCKET_STREAM};
    for(unsigned t=0;t<3;t++) {
        struct kernel_socket *a=NULL,*b=NULL;CHECK(!kernel_socket_pair(&test_heap,types[t],&a,&b));
        CHECK(write_buffer(a,"early",5,0)==5);
        struct kernel_socket_address address=abstract_address(name,sizeof(name));
        CHECK(!kernel_socket_bind(a,&address));kernel_socket_destroy(a);
        struct kernel_socket *replacement=named_unix_socket(types[t],name,sizeof(name));
        struct kernel_socket_address source=read_named_packet(b,"early");
        expect_unix_name(&source,name,sizeof(name));CHECK(source.unix_owner!=replacement->unix_name);
        kernel_socket_address_release(&source);kernel_socket_destroy(b);kernel_socket_destroy(replacement);CHECK(!heap_live);
    }
    puts("PASS UNIX source name: send before bind, close and rebind before receive retain original current name for DGRAM/SEQ/STREAM");
}
static void unix_pending_reset(void)
{
    kernel_socket_network_initialize();
    const int types[]={SOCKET_STREAM,SOCKET_SEQPACKET};
    const unsigned char name[]={0,'p','e','n','d','i','n','g'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    for(unsigned t=0;t<2;t++) {
        struct kernel_socket *listener=named_unix_socket(types[t],name,sizeof(name)),*client=NULL;
        CHECK(!kernel_socket_listen(listener,0));
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,types[t], 0,&client));
        CHECK(!kernel_socket_connect(client,&address,1));
        CHECK(listener->pending_head->child->type==types[t]);
        CHECK(!listener->pending_head->child->packets_head);
        kernel_socket_destroy(listener);
        CHECK(kernel_socket_poll(client,NULL)&KERNEL_POLLERR);
        CHECK(kernel_socket_unix_wait_error(client)==-KERNEL_ECONNRESET);
        CHECK(!kernel_socket_unix_wait_error(client));
        CHECK(write_buffer(client,"x",1,0)==-KERNEL_EPIPE);
        kernel_socket_destroy(client);CHECK(!heap_live);
    }
    puts("PASS UNIX empty pending child: listener close resets STREAM/SEQ client without needing queued payload, all objects returned");
}
static void unix_seqpacket_control(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *socket[2]={0};struct kernel_open_file_description *file[2];
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_SEQPACKET,&socket[0],&socket[1]));
    for(unsigned i=0;i<2;i++)file[i]=model_socket_file_create(socket[i]);
    CHECK(!kernel_socket_set_option(socket[1],KERNEL_SOCKET_PASSCRED,1));
    struct kernel_open_file_description *regular=model_socket_file_create(NULL);
    ordinary_control_no_graph=1;
    model_send_right(file[0],regular);
    unsigned references=kernel_open_file_references(regular);
    struct kernel_socket_message failed={.flags=KERNEL_SOCKET_MSG_PEEK};
    struct kernel_socket_read_request failed_read={0};struct kernel_open_file_description *failed_pin=file[1];
    heap_fail_after=1;
    CHECK(kernel_socket_reserve_read(socket[1],NULL,&failed_read,&failed_pin,1,1,&failed)==-KERNEL_ENOMEM);
    CHECK(!heap_fail_after && !failed_read.socket && failed_pin==file[1] && !socket[1]->read_request);
    CHECK(kernel_open_file_references(regular)==references && model_uid_account.unix_inflight==1);
    for(unsigned peek=0;peek<3;peek++) {
        struct kernel_socket_message message={.flags=peek<2?KERNEL_SOCKET_MSG_PEEK:0};
        struct kernel_socket_read_request read={0};struct kernel_open_file_description *pin=file[1];
        CHECK(kernel_socket_reserve_read(socket[1],NULL,&read,&pin,1,1,&message)==1);
        CHECK(kernel_socket_finish_read(&read,0)==1 && message.control && message.control->count==1);
        CHECK(message.control->files[0]==regular && message.control->has_credentials);
        CHECK(kernel_open_file_references(regular)==references+(peek<2));
        kernel_socket_control_release(&message.control);
    }
    CHECK(kernel_open_file_references(regular)==1 && !model_uid_account.unix_inflight);
    ordinary_control_no_graph=0;
    model_put(&regular);model_put(&file[0]);model_put(&file[1]);model_no_control_owners();
    for(unsigned round=0;round<4;round++) {
        socket[0]=socket[1]=NULL;CHECK(!kernel_socket_pair(&test_heap,SOCKET_SEQPACKET,&socket[0],&socket[1]));
        for(unsigned i=0;i<2;i++)file[i]=model_socket_file_create(socket[i]);
        CHECK(!kernel_socket_set_option(socket[1],KERNEL_SOCKET_PASSCRED,1));
        model_send_right(file[0],file[1]);model_put(&file[0]);
        struct root_cycle_gate gate={.lock=PTHREAD_MUTEX_INITIALIZER,.changed=PTHREAD_COND_INITIALIZER,.owner=file[1]};file[1]=NULL;
        pthread_t thread;CHECK(!pthread_create(&thread,NULL,root_cycle_releaser,&gate));
        CHECK(!pthread_mutex_lock(&gate.lock));while(gate.phase!=1)CHECK(!pthread_cond_wait(&gate.changed,&gate.lock));
        unsigned live=heap_live;kernel_socket_rights_service();CHECK(heap_live==live && socket[1]->rights_head);
        gate.phase=2;CHECK(!pthread_cond_broadcast(&gate.changed));
        while(gate.phase!=3)CHECK(!pthread_cond_wait(&gate.changed,&gate.lock));
        CHECK(!pthread_mutex_unlock(&gate.lock) && !pthread_join(thread,NULL));
        kernel_socket_rights_service();model_no_control_owners();
        CHECK(!pthread_cond_destroy(&gate.changed) && !pthread_mutex_destroy(&gate.lock));
    }
    puts("PASS UNIX SEQ SCM: repeated PEEK duplicates real OFD references, consume returns UID/PID owners; remote final-root handshake enables GC in four rounds");
}
static void unix_seqpacket_reservation(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *sender=NULL,*receiver=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_SEQPACKET,&sender,&receiver));
    CHECK(write_buffer(sender,"head",4,0)==4 && write_buffer(sender,"tail",4,0)==4);
    struct reservation_attempt attempts[2]={{.socket=receiver,.actor=1},{.socket=receiver,.actor=2}};
    pthread_t threads[2];CHECK(!pthread_create(&threads[0],NULL,reserve_concurrently,&attempts[0]));
    CHECK(!pthread_mutex_lock(&reservation_gate));
    while(!reservation_first)CHECK(!pthread_cond_wait(&reservation_changed,&reservation_gate));
    CHECK(!pthread_mutex_unlock(&reservation_gate));
    CHECK(!pthread_create(&threads[1],NULL,reserve_concurrently,&attempts[1]));
    CHECK(!pthread_mutex_lock(&reservation_gate));
    while(!reservation_second)CHECK(!pthread_cond_wait(&reservation_changed,&reservation_gate));
    reservation_release=1;CHECK(!pthread_cond_broadcast(&reservation_changed));
    CHECK(!pthread_mutex_unlock(&reservation_gate));
    CHECK(!pthread_join(threads[0],NULL) && !pthread_join(threads[1],NULL));
    CHECK(attempts[0].result==4 && attempts[1].result==-KERNEL_EAGAIN);
    CHECK(!attempts[0].pin && attempts[1].pin==(void *)receiver);
    kernel_socket_destroy(sender);
    CHECK(sender->destroying==2 && sender->unix_packets==2);
    char bytes[4];kernel_socket_copy_read(&attempts[0].read,0,bytes,4);CHECK(!memcmp(bytes,"head",4));
    CHECK(kernel_socket_finish_read(&attempts[0].read,0)==4 && attempts[0].pin==(void *)receiver);
    CHECK(sender->unix_packets==1 && !receiver->read_request && receiver->unix_queued==1);
    struct kernel_socket_address source=read_named_packet(receiver,"tail");kernel_socket_address_release(&source);
    kernel_socket_destroy(receiver);CHECK(!heap_live);
    puts("PASS UNIX SEQ concurrent receive: handshake selects one head owner, loser retains pin, sender close preserves reserved and trailing records until exact credit/storage return");
}
static void unix_seqpacket_pending_control(void)
{
    kernel_socket_network_initialize();
    const unsigned char name[]={0,'s','e','q','-','g','c'};
    struct kernel_socket_address address=abstract_address(name,sizeof(name));
    for(unsigned accept=0;accept<2;accept++) {
        struct kernel_socket *listener=named_unix_socket(SOCKET_SEQPACKET,name,sizeof(name)),*client=NULL,*child=NULL;
        struct kernel_open_file_description *listener_file=model_socket_file_create(listener);
        CHECK(!kernel_socket_listen(listener,1) && !kernel_socket_set_option(listener,KERNEL_SOCKET_PASSCRED,1));
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_UNIX,SOCKET_SEQPACKET, 0,&client));
        CHECK(!kernel_socket_connect(client,&address,1));
        struct kernel_open_file_description *client_file=model_socket_file_create(client);
        model_send_right(client_file,client_file);model_put(&client_file);
        unsigned live=heap_live;kernel_socket_rights_service();
        CHECK(heap_live==live && listener->pending_head->child->rights_head && model_uid_account.unix_inflight==1);
        if(accept) {
            struct kernel_open_file_description *accepted=model_socket_file_create(NULL);
            CHECK(!kernel_socket_accept(listener,&child,accepted));model_socket_file(accepted)->socket=child;
            CHECK(child->gc_file==accepted && !child->listener);
            model_put(&listener_file);live=heap_live;kernel_socket_rights_service();
            CHECK(heap_live==live && child->rights_head && model_uid_account.unix_inflight==1);
            model_put(&accepted);
        } else model_put(&listener_file);
        kernel_socket_rights_service();model_no_control_owners();
    }
    puts("PASS UNIX SEQ pending SCM: listener roots unaccepted rights, accept transfers root to OFD, final close returns socket/OFD/PID/UID/heap owners");
}

static void async_events(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *sender=NULL,*receiver=NULL;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_DGRAM,&sender,&receiver));
    struct kernel_wait_node observer={0};kernel_wait_node_init_callback(&observer,async_observer,NULL);
    kernel_wait_queue_add(&receiver->async_events,&observer);
    CHECK(write_buffer(sender,"a",1,0)==1&&write_buffer(sender,"b",1,0)==1);
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==2);
    struct kernel_socket_address source=read_named_packet(receiver,"a");kernel_socket_address_release(&source);
    source=read_named_packet(receiver,"b");kernel_socket_address_release(&source);
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==2);
    {
        SOCKET_STATE(state);
        socket_state_notify(state.owner,&receiver->wait);socket_state_notify(state.owner,&receiver->wait);
        socket_async(receiver,KERNEL_ASYNC_POLL_IN);socket_async(receiver,KERNEL_ASYNC_POLL_IN);
    }
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==4);
    CHECK(!kernel_socket_shutdown(sender,0)&&!kernel_socket_shutdown(sender,1)&&!kernel_socket_shutdown(sender,2));
    CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==4&&!async_reasons[KERNEL_ASYNC_POLL_OUT]&&!async_reasons[KERNEL_ASYNC_POLL_HUP]);
    kernel_socket_destroy(sender);CHECK(!async_reasons[KERNEL_ASYNC_POLL_HUP]);
    CHECK(!kernel_wait_node_remove_sync(&observer));kernel_socket_destroy(receiver);CHECK(!heap_live);
    const int types[]={SOCKET_STREAM,SOCKET_SEQPACKET};
    for(unsigned i=0;i<2;i++) {
        memset(async_reasons,0,sizeof(async_reasons));observer=(struct kernel_wait_node){0};sender=receiver=NULL;
        CHECK(!kernel_socket_pair(&test_heap,types[i],&sender,&receiver));
        kernel_wait_node_init_callback(&observer,async_observer,NULL);kernel_wait_queue_add(&receiver->async_events,&observer);
        CHECK(!kernel_socket_shutdown(sender,0));CHECK(!async_reasons[KERNEL_ASYNC_POLL_IN]&&!async_reasons[KERNEL_ASYNC_POLL_HUP]);
        CHECK(!kernel_socket_shutdown(sender,1));CHECK(async_reasons[KERNEL_ASYNC_POLL_IN]==1&&!async_reasons[KERNEL_ASYNC_POLL_HUP]);
        CHECK(!kernel_socket_shutdown(sender,2));CHECK(async_reasons[KERNEL_ASYNC_POLL_HUP]==1);
        kernel_socket_destroy(sender);CHECK(async_reasons[KERNEL_ASYNC_POLL_HUP]==2);
        CHECK(!kernel_wait_node_remove_sync(&observer));kernel_socket_destroy(receiver);CHECK(!heap_live);
    }
    puts("PASS socket async events: accepted datagrams, independent cursors, and Linux UNIX shutdown/close cadence");
}

static void raw_echo_bytes(unsigned char bytes[64])
{
    memset(bytes,0,64);bytes[0]=8;bytes[4]=0x12;bytes[5]=0x34;bytes[7]=1;
    for(unsigned i=8;i<64;i++)bytes[i]=(unsigned char)i;
    uint16_t checksum=inet_chksum(bytes,64);memcpy(bytes+2,&checksum,2);
}
static void raw_drain(struct kernel_socket *socket)
{
    while(socket->packets_head) {
        struct kernel_open_file_description *pin=(void *)socket;
        struct kernel_socket_read_request read={0};
        CHECK(kernel_socket_reserve_read(socket,NULL,&read,&pin,65535,1,NULL)>0);
        kernel_socket_finish_read(&read,0);CHECK(pin==(void *)socket);
    }
}
static void veth_ipv4_fragments(void)
{
    kernel_socket_network_initialize();
    struct veth_end *left, *right;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    CHECK(!reserve_end(&test_heap,&left) && !reserve_end(&test_heap,&right));
    left->peer=right;
    right->peer=left;
    const unsigned char left_mac[6]={2,0,0,0,0,1}, right_mac[6]={2,0,0,0,0,2};
    memcpy(left->mac,left_mac,6);
    memcpy(right->mac,right_mac,6);
    CHECK(attach_veth(left,0) && attach_veth(right,0));

    ip4_addr_t source, destination, mask, gateway;
    IP4_ADDR(&source,10,90,0,1);
    IP4_ADDR(&destination,10,90,0,2);
    IP4_ADDR(&mask,255,255,255,0);
    ip4_addr_set_zero(&gateway);
    netif_set_addr(&left->interface,&source,&mask,&gateway);
    netif_set_addr(&right->interface,&destination,&mask,&gateway);
    left->interface.mtu=right->interface.mtu=552;
    netif_set_up(&left->interface);
    netif_set_up(&right->interface);
    kernel_veth_carrier_changed(&left->interface);
    kernel_veth_poll(16);
    etharp_cleanup_netif(&left->interface);
    etharp_cleanup_netif(&right->interface);
    kernel_socket_protocol_leave(&scope);

    struct kernel_socket *raw=NULL;
    struct kernel_socket_address local={.family=KERNEL_SOCKET_AF_INET,.bytes={10,90,0,1}};
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&raw));
    CHECK(!kernel_socket_bind(raw,&local));

    kernel_socket_protocol_enter(&scope);
    struct pbuf *request=pbuf_alloc(PBUF_IP,65515,PBUF_RAM);
    CHECK(request);
    unsigned char *data=request->payload;
    memset(data,0,8);
    data[0]=8;
    for (unsigned i=8;i<request->len;i++) data[i]=(unsigned char)i;
    uint16_t checksum=inet_chksum(data,request->len);
    memcpy(data+2,&checksum,2);
    CHECK(!ip4_output_if(request,&source,&destination,64,0,IP_PROTO_ICMP,&left->interface));
    pbuf_free(request);
    CHECK(MEMP_STATS_GET(used,MEMP_ARP_QUEUE)==125);
    for (unsigned i=0;i<32 && kernel_veth_pending();i++) kernel_veth_poll(16);
    CHECK(!kernel_veth_pending());
    CHECK(!MEMP_STATS_GET(used,MEMP_ARP_QUEUE) && !MEMP_STATS_GET(used,MEMP_REASSDATA));
    CHECK(raw->rx_bytes==65535 && raw->packets_head==raw->packets_tail);
    struct pbuf *reply=raw->packets_head->payload;
    CHECK(reply->tot_len==65535 && pbuf_get_at(reply,20)==0);
    CHECK(!pbuf_remove_header(reply,20));
    CHECK(!inet_chksum_pbuf(reply));
    CHECK(!pbuf_add_header(reply,20));
    CHECK(pbuf_get_at(reply,65534)==(unsigned char)(65514));

    /* A failed ring growth preserves the occupied inline slots. */
    netif_set_down(&left->interface);
    kernel_veth_carrier_changed(&left->interface);
    CHECK(left->frames==left->inline_frames && right->frames==right->inline_frames);
    netif_set_up(&left->interface);
    kernel_veth_carrier_changed(&left->interface);
    kernel_veth_poll(16);
    unsigned char frame[15]={2,0,0,0,0,2,2,0,0,0,0,1,0x88,0xb5,0};
    for (unsigned i=0;i<VETH_INLINE_QUEUE;i++) {
        frame[14]=(unsigned char)i;
        CHECK(!kernel_veth_raw_frame(&left->interface,frame,sizeof(frame)));
    }
    heap_fail_after=1;
    CHECK(kernel_veth_raw_frame(&left->interface,frame,sizeof(frame))==-KERNEL_EAGAIN);
    CHECK(!heap_fail_after && right->count==VETH_INLINE_QUEUE);
    CHECK(right->frames==right->inline_frames);
    CHECK(!kernel_veth_raw_frame(&left->interface,frame,sizeof(frame)));
    CHECK(right->count==VETH_INLINE_QUEUE+1U);
    for (unsigned i=0;i<VETH_INLINE_QUEUE;i++)
        CHECK(pbuf_get_at(right->frames[i],14)==i);
    remove_pair(left);
    kernel_socket_protocol_leave(&scope);

    raw_drain(raw);
    kernel_socket_destroy(raw);
    CHECK(!heap_live && !lwip_stats.mem.used && !kernel_veth_pending());
    puts("PASS cold-neighbor 125-fragment echo, veth ring pressure and teardown");
}

static void raw_icmp_owner(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&a));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&b));
    raw_filter_test.references=1;raw_filter_test.keep=0;
    CHECK(!kernel_socket_filter_set(b,(void *)&raw_filter_test));
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.port=1,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_connect(a,&address,0));
    unsigned char echo[64];raw_echo_bytes(echo);
    CHECK(write_buffer(a,echo,sizeof(echo),0)==64);
    for(unsigned i=0;i<4;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(raw_filter_test.calls==2 && raw_filter_test.references==1 && !b->rx_bytes);
    CHECK(a->packets_head && a->packets_tail!=a->packets_head && a->rx_bytes==168);
    unsigned char request[84],reply[84];
    CHECK(pbuf_copy_partial(a->packets_head->payload,request,84,0)==84);
    CHECK(pbuf_copy_partial(a->packets_tail->payload,reply,84,0)==84);
    CHECK(request[20]==8 && reply[20]==0 && !memcmp(request+20,echo,64));
    CHECK(request[6]==0x40 && request[7]==0 && request[8]==64 && reply[8]==64);
    CHECK(!inet_chksum(request,20) && !inet_chksum(reply,20) && !inet_chksum(reply+20,64));
    struct kernel_open_file_description *pin=(void *)a;
    struct kernel_socket_read_request read={0};
    struct kernel_socket_message message={.flags=KERNEL_SOCKET_MSG_PEEK};
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,4,1,&message)==4);
    uint32_t length=0;struct kernel_socket_address peer={0};
    kernel_socket_read_info(&read,&peer,&length);CHECK(length==84 && !peer.port && peer.family==KERNEL_SOCKET_AF_INET);
    kernel_socket_finish_read(&read,0);CHECK(a->rx_bytes==168 && pin==(void *)a);
    unsigned char output[84];struct kernel_uaccess_iovec iov={(uintptr_t)output,sizeof(output)};
    struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,84,1,NULL)==84);
    user_remaining=7;CHECK(kernel_socket_read_user(&read,(void *)a,&cursor)==-KERNEL_EFAULT);
    kernel_socket_finish_read(&read,1);user_remaining=SIZE_MAX;
    CHECK(a->rx_bytes==84 && pin==(void *)a);raw_drain(a);
    heap_fail_after=1;
    CHECK(write_buffer(a,echo,sizeof(echo),0)==64);
    for(unsigned i=0;i<4;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_fail_after && a->rx_bytes==84 && !b->rx_bytes);raw_drain(a);
    /* A queue with no room drops its own version without preventing the
     * other raw endpoint or ICMP's automatic Echo Reply. */
    raw_filter_test.keep=UINT32_MAX;a->rx_limit=1;
    CHECK(write_buffer(a,echo,sizeof(echo),0)==64);
    for(unsigned i=0;i<4;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!a->rx_bytes && b->rx_bytes==168);raw_drain(b);
    kernel_socket_destroy(a);kernel_socket_destroy(b);
    CHECK(!raw_filter_test.references && !lwip_stats.memp[MEMP_RAW_PCB]->used);
    puts("PASS raw ICMP: immutable IPv4 snapshots, independent BPF/queue/OOM drops, PEEK, fault consumption, responder and owners");
}
static void *raw_sender_thread(void *argument)
{
    unsigned char echo[64];raw_echo_bytes(echo);
    CHECK(write_buffer(argument,echo,sizeof(echo),0)==64);return NULL;
}
static void *raw_closer_thread(void *argument)
{raw_closing_actor=1;kernel_socket_destroy(argument);return NULL;}
static void raw_icmp_close(void)
{
    kernel_socket_network_initialize();struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&a));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&b));
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_INET,.port=1,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_connect(a,&address,0));
    raw_filter_test.references=1;raw_filter_test.keep=UINT32_MAX;
    CHECK(!kernel_socket_filter_set(b,(void *)&raw_filter_test));raw_pause=1;
    pthread_t sender,closer;CHECK(!pthread_create(&sender,NULL,raw_sender_thread,a));
    CHECK(!pthread_mutex_lock(&raw_gate));
    while(!raw_filter_entered)CHECK(!pthread_cond_wait(&raw_changed,&raw_gate));
    CHECK(!pthread_mutex_unlock(&raw_gate));
    CHECK(!pthread_create(&closer,NULL,raw_closer_thread,b));
    CHECK(!pthread_mutex_lock(&raw_gate));
    while(!raw_close_waiting)CHECK(!pthread_cond_wait(&raw_changed,&raw_gate));
    CHECK(raw_filter_test.references==1 && !b->destroying);
    raw_resume=1;CHECK(!pthread_cond_broadcast(&raw_changed) && !pthread_mutex_unlock(&raw_gate));
    CHECK(!pthread_join(sender,NULL) && !pthread_join(closer,NULL));
    CHECK(!raw_filter_test.references);kernel_socket_destroy(a);
    puts("PASS raw close: stopped in real filter callback, last close waits for protocol and returns packet/program owners");
}
static void ipv4_options(void)
{
    kernel_socket_network_initialize();struct netif interface={0};
    route_validate_packets=1;
    ip4_addr_t local,mask,empty;IP4_ADDR(&local,10,77,0,2);IP4_ADDR(&mask,255,255,255,0);ip4_addr_set_zero(&empty);
    CHECK(netif_add(&interface,&local,&mask,&empty,NULL,route_interface_init,ip_input));
    netif_set_up(&interface);netif_set_link_up(&interface);
    struct kernel_socket *socket=NULL;CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&socket));
    struct kernel_open_file_description *pin=(void *)socket;
    char bytes[]="broadcast";struct kernel_uaccess_iovec iov={(uintptr_t)bytes,sizeof(bytes)};
    struct kernel_socket_address broadcast={.family=KERNEL_SOCKET_AF_INET,.port=23000,.bytes={255,255,255,255}};
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&broadcast,NULL)==-KERNEL_EACCES);
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_BROADCAST,1));
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_IPV4_TTL,37));
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&broadcast,NULL)==sizeof(bytes));
    CHECK(route_frame_size>=42 && route_frame[22]==37 && !memcmp(route_frame,"\xff\xff\xff\xff\xff\xff",6));
    CHECK(route_frame[20]==0x40 && !route_frame[21] && route_df_packets==1);
    char name[16]={0};uint32_t length=sizeof(name);
    CHECK(!kernel_socket_set_bound_device(socket,"eth0") && !kernel_socket_get_bound_device(socket,name,&length));
    CHECK(length==5 && !strcmp(name,"eth0"));length=5;
    CHECK(kernel_socket_get_bound_device(socket,name,&length)==-KERNEL_EINVAL);
    model_credentials.effective=0;
    CHECK(kernel_socket_set_bound_device(socket,"lo")==-KERNEL_EPERM);
    CHECK(kernel_socket_set_bound_device(socket,"")==-KERNEL_EPERM);
    model_credentials.effective=KERNEL_CAP_VALID_MASK;
    CHECK(!kernel_socket_set_multicast_interface(socket,netif_get_index(&interface),local.addr));
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_MULTICAST_TTL,7));
    struct kernel_socket_address multicast={.family=KERNEL_SOCKET_AF_INET,.port=23000,.bytes={239,1,2,3}};
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&multicast,NULL)==sizeof(bytes));
    CHECK(route_frame[22]==7 && !memcmp(route_frame+26,&local.addr,4));
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_MULTICAST_TTL,0));
    route_frame_size=0;
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&multicast,NULL)==sizeof(bytes));
    CHECK(!route_frame_size);
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_MULTICAST_TTL,7));
    ip4_addr_t nonlocal;IP4_ADDR(&nonlocal,192,0,2,123);
    CHECK(!kernel_socket_set_multicast_interface(socket,netif_get_index(&interface),nonlocal.addr));
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&multicast,NULL)==-KERNEL_ENETUNREACH);
    CHECK(!kernel_socket_set_multicast_interface(socket,netif_get_index(&interface),local.addr));
    struct kernel_socket *raw=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_RAW,1,&raw));
    CHECK(!kernel_socket_set_bound_device(raw,"eth0") && !kernel_socket_set_option(raw,KERNEL_SOCKET_BROADCAST,1));
    CHECK(!kernel_socket_connect(raw,&broadcast,0));
    unsigned char large[4096]={8};large[4]=1;
    uint16_t checksum=inet_chksum(large,sizeof(large));memcpy(large+2,&checksum,2);
    CHECK(write_buffer(raw,large,sizeof(large),0)==sizeof(large));
    CHECK(route_fragments==3 && route_fragment_bytes==sizeof(large));
    kernel_socket_destroy(raw);
    CHECK(!kernel_socket_set_bound_device(socket,"lo"));
    CHECK(kernel_socket_set_multicast_interface(socket,netif_get_index(&interface),local.addr)==-KERNEL_EINVAL);
    /* Per-message selection must reach Ethernet even though the socket's
     * default output interface is loopback. Check the emitted IP source. */
    struct kernel_socket_message info={
        .ipv4_flags=KERNEL_SOCKET_IPV4_CONTROL_PKTINFO,
        .ipv4={.ifindex=netif_get_index(&interface),.local=local.addr},
    };
    struct kernel_socket_write_request request;
    route_frame_size=0;
    CHECK(!kernel_socket_packet_prepare(&request,&pin,sizeof(bytes),0,&broadcast,1,&info));
    CHECK(kernel_socket_packet_write(&request,NULL,NULL,bytes,NULL,&info)==sizeof(bytes));
    CHECK(route_frame_size>=42 && !memcmp(route_frame+26,&local.addr,4));
    CHECK(socket->udp->netif_idx==netif_get_index(netif_get_loopif()));
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_BROADCAST,0));
    broadcast.bytes[0]=127;broadcast.bytes[1]=broadcast.bytes[2]=broadcast.bytes[3]=255;
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&broadcast,NULL)==-KERNEL_EACCES);
    struct kernel_socket *broadcast_receiver=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&broadcast_receiver));
    struct kernel_socket_address any={.family=KERNEL_SOCKET_AF_INET,.port=23000};
    CHECK(!kernel_socket_set_bound_device(broadcast_receiver,"lo") && !kernel_socket_bind(broadcast_receiver,&any));
    CHECK(!kernel_socket_set_option(socket,KERNEL_SOCKET_BROADCAST,1));
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&broadcast,NULL)==sizeof(bytes));
    for(unsigned i=0;i<4;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(broadcast_receiver->rx_bytes==sizeof(bytes));kernel_socket_destroy(broadcast_receiver);
    /* A selected 127/8 alias is a real source choice, not just a successful
     * option query. The source stays owned while the packet is emitted. */
    ip4_addr_t alias;IP4_ADDR(&alias,127,0,0,2);
    CHECK(!kernel_socket_set_multicast_interface(socket,0,alias.addr));
    CHECK(kernel_socket_write_datagram(&pin,(void *)socket,&iov,1,sizeof(bytes),0,&multicast,NULL)==sizeof(bytes));
    for(unsigned i=0;i<4;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!kernel_socket_set_bound_device(socket,""));
    model_credentials.effective=0;CHECK(!kernel_socket_set_bound_device(socket,"eth0"));
    model_credentials.effective=KERNEL_CAP_VALID_MASK;
    for(int type=SOCKET_STREAM;type<=SOCKET_DGRAM;type++) {
        struct kernel_socket *a=NULL,*b=NULL,*c=NULL;
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,type,0,&a));
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,type,0,&b));
        CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,type,0,&c));
        any.port=(uint16_t)(24000+type);
        CHECK(!kernel_socket_set_bound_device(a,"lo") && !kernel_socket_set_bound_device(b,"eth0"));
        CHECK(!kernel_socket_bind(a,&any) && !kernel_socket_bind(b,&any));
        CHECK(kernel_socket_bind(c,&any)==-KERNEL_EADDRINUSE);
        CHECK(!kernel_socket_set_bound_device(c,"eth0") && kernel_socket_bind(c,&any)==-KERNEL_EADDRINUSE);
        if(type==SOCKET_STREAM)CHECK(!kernel_socket_listen(a,1) && !kernel_socket_listen(b,1));
        kernel_socket_destroy(c);kernel_socket_destroy(b);kernel_socket_destroy(a);
    }
    struct kernel_socket *listener=NULL,*client=NULL,*accepted=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&listener));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_STREAM,0,&client));
    any=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_INET,.port=24100,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_set_bound_device(listener,"lo") && !kernel_socket_bind(listener,&any) && !kernel_socket_listen(listener,1));
    accept_binding_probe=listener;
    int connected=kernel_socket_connect(client,&any,0);
    CHECK(!connected || connected==-KERNEL_EINPROGRESS);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(accept_binding_changed==1 && !accept_binding_probe && !kernel_socket_accept(listener,&accepted,NULL));
    length=16;CHECK(!kernel_socket_get_bound_device(accepted,name,&length) && !strcmp(name,"lo"));
    CHECK(accepted->bound_device==accepted->tcp->netif_idx && listener->bound_device!=accepted->bound_device);
    {struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
      if(client->tcp)tcp_abort(client->tcp);
      if(accepted->tcp)tcp_abort(accepted->tcp);
      kernel_socket_protocol_leave(&scope);}
    kernel_socket_destroy(client);kernel_socket_destroy(accepted);kernel_socket_destroy(listener);
    for(unsigned i=0;i<8;i++)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    kernel_socket_destroy(socket);etharp_cleanup_netif(&interface);netif_remove(&interface);
    puts("PASS IPv4 options: physical and lo broadcast permission, TTL on wire, multicast source, stable binding and capability changes");
}

static struct pbuf *last_ipv6_ingress;
static void ipv6_inject_protocol(struct netif *n,const ip6_addr_t *src,const ip6_addr_t *dst,
                        const unsigned char *body,unsigned length,unsigned protocol,unsigned checksum)
{
    static const unsigned char mac[6]={0x52,0x55,0,0,0,2};
    struct pbuf *p=pbuf_alloc(PBUF_RAW,(u16_t)(54+length),PBUF_RAM);CHECK(p);
    unsigned char *bytes=p->payload;memset(bytes,0,54+length);
    memcpy(bytes,n->hwaddr,6);if(ip6_addr_ismulticast(dst)){bytes[0]=bytes[1]=0x33;memcpy(bytes+2,(const unsigned char *)dst->addr+12,4);}
    memcpy(bytes+6,mac,6);bytes[12]=0x86;bytes[13]=0xdd;
    bytes[14]=0x60;bytes[18]=length>>8;bytes[19]=length;bytes[20]=protocol;bytes[21]=255;
    memcpy(bytes+22,src->addr,16);memcpy(bytes+38,dst->addr,16);memcpy(bytes+54,body,length);
    CHECK(!pbuf_remove_header(p,54));
    uint16_t sum=checksum?ip6_chksum_pseudo(p,(u8_t)protocol,(u16_t)length,src,dst):0;
    if(checksum==1)sum^=0x1234;
    if(checksum==2 && protocol==17 && !sum)sum=0xffff;
    memcpy(bytes+54+(protocol==17?6:2),&sum,2);
    CHECK(!pbuf_add_header(p,54));last_ipv6_ingress=p;CHECK(ethernet_input(p,n)==ERR_OK);
}
static void ipv6_inject(struct netif *n,const ip6_addr_t *src,const ip6_addr_t *dst,
                        const unsigned char *body,unsigned length)
{ ipv6_inject_protocol(n,src,dst,body,length,58,2); }
/* Every RA below enters through Ethernet and the IPv6/ICMPv6 checksum path.
 * Fragment and chained-pbuf cases deliberately keep the wire headers intact. */
static void ra_wire(struct netif *n,const ip6_addr_t *src,const ip6_addr_t *dst,
    const unsigned char *body,unsigned length,unsigned hop,unsigned bad,unsigned fragment,unsigned chained)
{
    unsigned ext=fragment==2?16:fragment?8:0,total=54+ext+length;
    unsigned char bytes[1024]={0};CHECK(total<=sizeof(bytes));
    memcpy(bytes,n->hwaddr,6);if(ip6_addr_ismulticast(dst)){bytes[0]=bytes[1]=0x33;memcpy(bytes+2,(const unsigned char *)dst->addr+12,4);}
    memcpy(bytes+6,(unsigned char[]){0x52,0x55,0,0,0,2},6);
    bytes[12]=0x86;bytes[13]=0xdd;bytes[14]=0x60;
    bytes[18]=(ext+length)>>8;bytes[19]=ext+length;bytes[20]=fragment?44:58;bytes[21]=hop;
    memcpy(bytes+22,src->addr,16);memcpy(bytes+38,dst->addr,16);
    if(fragment)bytes[54]=fragment==2?60:58;
    if(fragment==2)bytes[62]=58;
    memcpy(bytes+54+ext,body,length);
    struct pbuf *check=pbuf_alloc(PBUF_RAW,(u16_t)length,PBUF_RAM);CHECK(check);
    memcpy(check->payload,body,length);
    uint16_t sum=ip6_chksum_pseudo(check,58,(u16_t)length,src,dst);pbuf_free(check);
    if(bad)sum^=0x1234;
    memcpy(bytes+56+ext,&sum,2);
    unsigned first=chained?75:total;CHECK(first<=total);
    struct pbuf *p=pbuf_alloc(PBUF_RAW,(u16_t)first,PBUF_RAM);CHECK(p);memcpy(p->payload,bytes,first);
    if(first<total){struct pbuf *tail=pbuf_alloc(PBUF_RAW,(u16_t)(total-first),PBUF_RAM);CHECK(tail);
      memcpy(tail->payload,bytes+first,total-first);pbuf_cat(p,tail);}
    CHECK(ethernet_input(p,n)==ERR_OK);
}
static void ra_put32(unsigned char *p,uint32_t value)
{p[0]=value>>24;p[1]=value>>16;p[2]=value>>8;p[3]=value;}
static void ra_pio(unsigned char *p,const char *prefix,unsigned bits,unsigned flags,uint32_t valid,uint32_t preferred)
{
    memset(p,0,32);p[0]=3;p[1]=4;p[2]=bits;p[3]=flags;
    ra_put32(p+4,valid);ra_put32(p+8,preferred);
    ip6_addr_t address;CHECK(ip6addr_aton(prefix,&address));memcpy(p+16,address.addr,16);
}
struct ra_state {
    struct nd6_router_list_entry routers[LWIP_ND6_NUM_ROUTERS];
    struct nd6_prefix_list_entry prefixes[LWIP_ND6_NUM_PREFIXES];
    struct nd6_neighbor_cache_entry neighbors[LWIP_ND6_NUM_NEIGHBORS];
    struct nd6_destination_cache_entry destinations[LWIP_ND6_NUM_DESTINATIONS];
    ip_addr_t addresses[LWIP_IPV6_NUM_ADDRESSES];
    uint32_t valid[LWIP_IPV6_NUM_ADDRESSES],preferred[LWIP_IPV6_NUM_ADDRESSES];
    uint8_t states[LWIP_IPV6_NUM_ADDRESSES];uint16_t mtu;uint8_t solicit;
};
static void ra_snapshot(struct netif *n,struct ra_state *s)
{
    memset(s,0,sizeof(*s));memcpy(s->routers,default_router_list,sizeof(s->routers));
    memcpy(s->prefixes,prefix_list,sizeof(s->prefixes));memcpy(s->neighbors,neighbor_cache,sizeof(s->neighbors));
    memcpy(s->destinations,destination_cache,sizeof(s->destinations));
    memcpy(s->addresses,n->ip6_addr,sizeof(s->addresses));memcpy(s->states,n->ip6_addr_state,sizeof(s->states));
    memcpy(s->valid,n->ip6_addr_valid_life,sizeof(s->valid));memcpy(s->preferred,n->ip6_addr_pref_life,sizeof(s->preferred));
    s->mtu=netif_mtu6(n);s->solicit=n->rs_count;
}
static void ra_rejected(struct netif *n,const ip6_addr_t *source,const ip6_addr_t *dest,
    const unsigned char *ra,unsigned length,unsigned hop,unsigned bad,unsigned fragment)
{
    struct ra_state before,after;ra_snapshot(n,&before);uint32_t memory=lwip_stats.mem.used;
    ra_wire(n,source,dest,ra,length,hop,bad,fragment,0);ra_snapshot(n,&after);
    CHECK(!memcmp(&before,&after,sizeof(before)));CHECK(lwip_stats.mem.used==memory);
}
static void ipv6_ra(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};struct netif *n=&network.interface;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    CHECK(netif_add(n,&local,&mask,&zero,&network,interface_init,ethernet_input));
    netif_create_ip6_linklocal_address(n,1);netif_set_up(n);netif_set_link_up(n);
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_addr_ispreferred(netif_ip6_addr_state(n,0)));
    ip6_addr_t peer,dst,global,a,b;CHECK(ip6addr_aton("fe80::2",&peer));ip6_addr_assign_zone(&peer,IP6_UNICAST,n);
    CHECK(ip6addr_aton("ff02::1",&dst));ip6_addr_assign_zone(&dst,IP6_MULTICAST,n);
    CHECK(ip6addr_aton("2001:db8:99::2",&global));
    unsigned char ra[256]={134,0,0,0,64,0,0,60};
    ra_pio(ra+16,"2001:db8:1::",64,0xc0,10000,9000);
    ra[48]=5;ra[49]=1;ra_put32(ra+52,1300);
    ra_rejected(n,&peer,&dst,ra,56,254,0,0);
    ra_rejected(n,&global,&dst,ra,56,255,0,0);
    ra_rejected(n,&peer,&dst,ra,56,255,1,0);
    ra[1]=1;ra_rejected(n,&peer,&dst,ra,56,255,0,0);ra[1]=0;
    ra_rejected(n,&peer,&dst,ra,15,255,0,0);
    ra[56]=254;ra_rejected(n,&peer,&dst,ra,57,255,0,0);
    ra[57]=0;ra_rejected(n,&peer,&dst,ra,58,255,0,0);
    ra[57]=2;ra_rejected(n,&peer,&dst,ra,64,255,0,0);
    ra_rejected(n,&peer,&dst,ra,56,255,0,1);
    ra_rejected(n,&peer,&dst,ra,56,255,0,2);
    ra_rejected(n,netif_ip6_addr(n,0),&dst,ra,56,255,0,0);
    ra[49]=2;ra_rejected(n,&peer,&dst,ra,64,255,0,0);ra[49]=1;
    ra[17]=3;ra_rejected(n,&peer,&dst,ra,56,255,0,0);ra[17]=4;
    ra[56]=1;ra[57]=1;memset(ra+58,0,6);ra[58]=0x33;
    ra_rejected(n,&peer,&dst,ra,64,255,0,0);
    /* A new zero-lifetime prefix must not allocate a SLAAC slot. */
    unsigned char empty[48]={134};ra_pio(empty+16,"2001:db8:8::",64,0x40,0,0);
    ra_wire(n,&peer,&dst,empty,sizeof(empty),255,0,0,0);
    CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,3)));
    /* Valid unknown option > the old RA scratch buffer, split across pbufs. */
    memset(ra+56,0,128);ra[56]=254;ra[57]=16;
    ra_wire(n,&peer,&dst,ra,184,255,0,0,1);
    CHECK(netif_mtu6(n)==1300 && nd6_default_gateway(n));
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,3)) && netif_ip6_addr_valid_life(n,3)==10000);
    CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,1)) && ip6_addr_isinvalid(netif_ip6_addr_state(n,2)));
    CHECK(ip6addr_aton("2001:db8:1::777",&a));CHECK(nd6_onlink_prefix_length(n,&a)==64);
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_addr_ispreferred(netif_ip6_addr_state(n,3)));
    /* MTU restoration is not restricted to monotonically decreasing values. */
    ra_put32(ra+52,1500);ra_wire(n,&peer,&dst,ra,56,255,0,0,0);CHECK(netif_mtu6(n)==1500);
    /* A-only creates an address, not a connected /64 route. */
    ra_pio(ra+16,"2001:db8:2::",64,0x40,9000,8000);
    ra_wire(n,&peer,&dst,ra,48,255,0,0,0);CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,4)));
    CHECK(ip6addr_aton("2001:db8:2::777",&b));CHECK(nd6_onlink_prefix_length(n,&b)==-1);
    /* L-only arbitrary prefix and neither-flag update do not create addresses. */
    ra_pio(ra+16,"2001:db8:3:abcd::",80,0x80,40,30);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(ip6addr_aton("2001:db8:3:abcd::77",&b));CHECK(nd6_onlink_prefix_length(n,&b)==80);
    ra_pio(ra+16,"2001:db8:3:abcd::",80,0,0,0);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(nd6_onlink_prefix_length(n,&b)==80);
    /* preferred > valid invalidates the whole PIO, even L-only. The RA
     * router lifetime may refresh, but address and prefix lifetimes cannot. */
    for(unsigned flags=0x80;flags<=0xc0;flags+=0x40) {
        struct nd6_prefix_list_entry saved[LWIP_ND6_NUM_PREFIXES];
        memcpy(saved,prefix_list,sizeof(saved));
        uint32_t valid=netif_ip6_addr_valid_life(n,3),preferred=netif_ip6_addr_pref_life(n,3);
        ra_pio(ra+16,"2001:db8:1::",64,flags,10,11);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
        CHECK(!memcmp(saved,prefix_list,sizeof(saved)) && netif_ip6_addr_valid_life(n,3)==valid &&
          netif_ip6_addr_pref_life(n,3)==preferred);
    }
    /* Router and L route lifetimes have NO address two-hour floor. */
    ra[6]=ra[7]=0;ra_pio(ra+16,"2001:db8:1::",64,0xc0,0,0);
    ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(!nd6_default_gateway(n) && nd6_onlink_prefix_length(n,&a)==-1);
    CHECK(netif_ip6_addr_valid_life(n,3)==7200 && ip6_addr_isdeprecated(netif_ip6_addr_state(n,3)));
    ra_wire(n,&peer,&dst,ra,48,255,0,0,0);CHECK(netif_ip6_addr_valid_life(n,3)==7200);
    nd6_tmr();ra_wire(n,&peer,&dst,ra,48,255,0,0,0);CHECK(netif_ip6_addr_valid_life(n,3)==7199);
    /* Invalid preferred lifetime ignored; infinite values never decrement. */
    ra_pio(ra+16,"2001:db8:1::",64,0x40,10,11);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(netif_ip6_addr_valid_life(n,3)==7199);
    ra_pio(ra+16,"2001:db8:1::",64,0xc0,UINT32_MAX,UINT32_MAX);ra[7]=1;
    ra_wire(n,&peer,&dst,ra,48,255,0,0,0);nd6_tmr();
    CHECK(!nd6_default_gateway(n) && netif_ip6_addr_valid_life(n,3)==UINT32_MAX &&
      netif_ip6_addr_pref_life(n,3)==UINT32_MAX && nd6_onlink_prefix_length(n,&a)==64);
    /* Same-router RA completes a previously unresolved next hop and must
     * release the old queued datagram exactly once, not discard it. */
    {
        unsigned char advertise[24]={134,0,0,0,64,0,0,60,0,0,0,0,0,0,0,0,1,1,0x52,0x55,0,0,0,2};
        ra_wire(n,&peer,&dst,advertise,16,255,0,0,0);
        struct kernel_socket *sender=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&sender));
        struct kernel_socket_address source={.family=10},target={.family=10,.port=19225};
        memcpy(source.bytes,netif_ip6_addr(n,3)->addr,16);memcpy(target.bytes,global.addr,16);
        CHECK(!kernel_socket_bind(sender,&source));
        struct kernel_open_file_description *pin=(void *)sender;
        struct kernel_uaccess_iovec iov={(uintptr_t)"queued-ra",9};
        netif_poll_all();uint32_t memory=lwip_stats.mem.used;unsigned live=heap_live;
        CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,9,0,&target,NULL)==9);
        CHECK(lwip_stats.memp[MEMP_ND6_QUEUE]->used==1 && !sender->tx_reserved);
        unsigned packets=copied_packets;
        ra_wire(n,&peer,&dst,advertise,sizeof(advertise),255,0,0,0);
        CHECK(copied_packets==packets+1 && captured_size==71 && captured[20]==17 &&
          !memcmp(captured+62,"queued-ra",9) && !memcmp(captured,advertise+18,6));
        CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used && lwip_stats.mem.used==memory && heap_live==live);
        packets=copied_packets;ra_wire(n,&peer,&dst,advertise,sizeof(advertise),255,0,0,0);
        CHECK(copied_packets==packets && !lwip_stats.memp[MEMP_ND6_QUEUE]->used);
        advertise[7]=0;ra_wire(n,&peer,&dst,advertise,sizeof(advertise),255,0,0,0);
        kernel_socket_destroy(sender);
    }
    /* A real output packet selects static default first, then RA after delete;
     * withdrawing the RA clears the cached gateway for this same destination. */
    unsigned char router[24]={134,0,0,0,64,0,0,60,0,0,0,0,0,0,0,0,1,1,0x52,0x55,0,0,0,2};
    ra_wire(n,&peer,&dst,router,sizeof(router),255,0,0,0);
    ip6_addr_t manual;CHECK(ip6addr_aton("fe80::10",&manual));ip6_addr_assign_zone(&manual,IP6_UNICAST,n);
    CHECK(!kernel_socket_ipv6_gateway(NULL, netif_get_index(n),(void *)manual.addr,0));
    struct kernel_socket *routed=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&routed));
    struct kernel_socket_address route_source={.family=10},route_dest={.family=10,.port=19224};
    memcpy(route_source.bytes,netif_ip6_addr(n,3)->addr,16);memcpy(route_dest.bytes,global.addr,16);
    CHECK(!kernel_socket_bind(routed,&route_source));
    struct kernel_open_file_description *route_pin=(void *)routed;
    struct kernel_uaccess_iovec route_iov={(uintptr_t)"route",5};
    CHECK(kernel_socket_write_datagram(&route_pin,NULL,&route_iov,1,5,0,&route_dest,NULL)==5);
    unsigned found=0;
    for(unsigned i=0;i<LWIP_ND6_NUM_DESTINATIONS;i++)if(ip6_addr_zoneless_eq(&destination_cache[i].destination_addr,&global)) {
        CHECK(ip6_addr_zoneless_eq(&destination_cache[i].next_hop_addr,&manual));found++;
    }
    CHECK(found==1 && lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    CHECK(!kernel_socket_ipv6_gateway(NULL, netif_get_index(n),(void *)manual.addr,2));
    CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    CHECK(kernel_socket_write_datagram(&route_pin,NULL,&route_iov,1,5,0,&route_dest,NULL)==5);
    CHECK(captured_size==67 && captured[20]==17 && !memcmp(captured+62,"route",5) &&
      !memcmp(captured,(unsigned char[]){0x52,0x55,0,0,0,2},6));
    found=0;for(unsigned i=0;i<LWIP_ND6_NUM_DESTINATIONS;i++)
      if(ip6_addr_zoneless_eq(&destination_cache[i].destination_addr,&global)) {
        CHECK(ip6_addr_zoneless_eq(&destination_cache[i].next_hop_addr,&peer));found++;
      }
    CHECK(found==1);
    /* A high-preference router that exhausts real NUD probes cannot keep a
     * destination cache pinned while a lower-preference reachable peer exists. */
    ip6_addr_t lower;CHECK(ip6addr_aton("fe80::3",&lower));ip6_addr_assign_zone(&lower,IP6_UNICAST,n);
    unsigned char low_router[24];memcpy(low_router,router,sizeof(router));low_router[5]=0x18;low_router[23]=3;
    router[5]=0x08;ra_wire(n,&peer,&dst,router,sizeof(router),255,0,0,0);
    ra_wire(n,&lower,&dst,low_router,sizeof(low_router),255,0,0,0);
    CHECK(kernel_socket_write_datagram(&route_pin,NULL,&route_iov,1,5,0,&route_dest,NULL)==5);
    CHECK(captured_size==67 && !memcmp(captured,router+18,6));
    struct nd6_neighbor_cache_entry *high=NULL;
    for(unsigned i=0;i<LWIP_ND6_NUM_NEIGHBORS;i++)
      if(neighbor_cache[i].netif==n && ip6_addr_zoneless_eq(&neighbor_cache[i].next_hop_address,&peer))high=&neighbor_cache[i];
    CHECK(high && high->isrouter);high->state=ND6_PROBE;high->counter.probes_sent=LWIP_ND6_MAX_MULTICAST_SOLICIT-1;
    unsigned probes=captured_router_probes;nd6_tmr();CHECK(captured_router_probes==probes+1);
    nd6_tmr();CHECK(high->state==ND6_INCOMPLETE && high->counter.probes_sent>LWIP_ND6_MAX_MULTICAST_SOLICIT);
    uint32_t exhausted=high->counter.probes_sent;probes=captured_router_probes;
    CHECK(kernel_socket_write_datagram(&route_pin,NULL,&route_iov,1,5,0,&route_dest,NULL)==5);
    CHECK(captured_size==67 && captured[20]==17 && !memcmp(captured,low_router+18,6) && !memcmp(captured+62,"route",5));
    for(unsigned tick=0;tick<10;tick++)nd6_tmr();
    CHECK(high->counter.probes_sent==exhausted && captured_router_probes==probes);
    low_router[7]=0;ra_wire(n,&lower,&dst,low_router,sizeof(low_router),255,0,0,0);
    router[7]=0;ra_wire(n,&peer,&dst,router,sizeof(router),255,0,0,0);
    CHECK(kernel_socket_write_datagram(&route_pin,NULL,&route_iov,1,5,0,&route_dest,NULL)==-KERNEL_ENETUNREACH);
    kernel_socket_destroy(routed);
    /* Exhausted SLAAC slots must leave both manual slots available. */
    ra_pio(ra+16,"2001:db8:4::",64,0x40,500,400);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,1)) && ip6_addr_isinvalid(netif_ip6_addr_state(n,2)));
    CHECK(ip6addr_aton("2001:db8:4::5054:ff:fe12:3456",&b));
    CHECK(!kernel_socket_ipv6_address(NULL, netif_get_index(n),(const uint8_t *)b.addr,64,0));
    ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(n->ip6_configured[1] && netif_ip6_addr_isstatic(n,1));
    /* Existing address natural expiry preserves bound PCB, clears queued ND. */
    for(unsigned i=0;i<3;i++)nd6_tmr();
    struct kernel_socket *socket=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&socket));
    struct kernel_socket_address bound={.family=10,.port=19222};memcpy(bound.bytes,netif_ip6_addr(n,4)->addr,16);
    CHECK(!kernel_socket_bind(socket,&bound));struct udp_pcb *pcb=socket->udp;
    struct kernel_socket_address remote={.family=10,.port=19223,.scope=netif_get_index(n)};
    CHECK(ip6addr_aton("fe80::dead",&b));memcpy(remote.bytes,b.addr,16);
    struct kernel_open_file_description *pin=(void *)socket;struct kernel_uaccess_iovec iov={(uintptr_t)"expire",6};
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,6,0,&remote,NULL)==6);
    CHECK(lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    netif_ip6_addr_set_valid_life(n,4,1);nd6_tmr();
    CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,6,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,4)) && socket->udp==pcb && !socket->pending_error);
    kernel_socket_destroy(socket);
    ra_pio(ra+16,"2001:db8:2::",64,0x40,100,90);ra_wire(n,&peer,&dst,ra,48,255,0,0,0);
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,4)));
    unsigned char duplicate[24]={136};memcpy(duplicate+8,netif_ip6_addr(n,4)->addr,16);
    ipv6_inject(n,&peer,&dst,duplicate,sizeof(duplicate));
    CHECK(ip6_addr_isduplicated(netif_ip6_addr_state(n,4)));
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},0));
    CHECK(!nd6_default_gateway(n) && nd6_onlink_prefix_length(n,&a)==-1);
    for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,i)));
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},1));
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,0)));
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1200));ra_rejected(n,&peer,&dst,ra,48,255,0,0);
    netif_poll_all();nd6_cleanup_netif(n);netif_remove(n);CHECK(!heap_live);
    puts("PASS RA full-wire preflight/checksum/fragments, L/A, DAD, lifetimes, bounded coexistence, MTU and teardown");
}

static void inject_ipv4_group(struct netif *n,const ip4_addr_t *group,u16_t port,int corrupt_checksum)
{
    unsigned char frame[46]={
        1,0,0x5e,1,2,3, 0x52,0x54,0,0x12,0x34,0x57, 0x08,0x00,
        0x45,0,0,32,0,1,0,0,1,17,0,0, 10,77,0,3, 0,0,0,0,
        0x4b,0x65,0x4b,0x64,0,12,0,0, 'b','o','a','r'
    };
    memcpy(frame+30,&group->addr,4);
    frame[36]=(unsigned char)(port>>8);
    frame[37]=(unsigned char)port;
    uint16_t checksum=inet_chksum(frame+14,20);
    memcpy(frame+24,&checksum,2);
    struct pbuf *p=pbuf_alloc(PBUF_RAW,sizeof(frame),PBUF_RAM);
    CHECK(p && !pbuf_take(p,frame,sizeof(frame)));
    if(corrupt_checksum) {
        ip4_addr_t peer={lwip_htonl(0x0a4d0003)};
        CHECK(!pbuf_remove_header(p,34));
        checksum=inet_chksum_pseudo(p,17,p->tot_len,&peer,group)==1?2:1;
        memcpy((unsigned char *)p->payload+6,&checksum,2);
        CHECK(!pbuf_add_header(p,34));
    }
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    CHECK(!ethernet_input(p,n));
    kernel_socket_protocol_leave(&scope);
}

static void ipv4_igmp(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};
    struct netif *n=&network.interface;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    CHECK(netif_add(n,&local,&mask,&zero,&network,interface_init,ethernet_input));
    netif_set_up(n);netif_set_link_up(n);
    unsigned index=netif_get_index(n);
    struct kernel_socket *a=NULL,*b=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&a));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&b));
    CHECK(!kernel_socket_set_option(a,KERNEL_SOCKET_REUSEADDR,1));
    CHECK(!kernel_socket_set_option(b,KERNEL_SOCKET_REUSEADDR,1));
    struct kernel_socket_address any={.family=KERNEL_SOCKET_AF_INET,.port=19300};
    CHECK(!kernel_socket_bind(a,&any) && !kernel_socket_bind(b,&any));
    CHECK(!kernel_socket_set_option(b,KERNEL_SOCKET_IPV4_MULTICAST_ALL,0));
    ip4_addr_t group={lwip_htonl(0xef010203)};
    inject_ipv4_group(n,&group,19300,0);
    CHECK(!a->rx_bytes && !b->rx_bytes);
    heap_fail_after=1;
    CHECK(kernel_socket_ipv4_membership(a,group.addr,0,index,0)==-KERNEL_ENOBUFS);
    CHECK(!a->ipv4_members && !igmp_lookfor_group(n,&group));
    CHECK(!kernel_socket_ipv4_membership(a,group.addr,0,index,0));
    CHECK(captured_size>=46 && captured[12]==8 && captured[13]==0 && captured[23]==2);
    unsigned message=14+(captured[14]&15)*4U;
    CHECK(captured_size>=message+8 && captured[message]==0x16 &&
        !memcmp(captured+message+4,&group.addr,4));
    CHECK(igmp_lookfor_group(n,&group)->use==1);
    struct kernel_ipv4_filter_address source={.family=KERNEL_SOCKET_AF_INET,.address=lwip_htonl(0x0a4d0063)};
    CHECK(!kernel_socket_ipv4_source_filter(a,group.addr,index,true,1,1,NULL,(uintptr_t)&source));
    inject_ipv4_group(n,&group,19300,0);
    CHECK(!a->rx_bytes && !b->rx_bytes);
    source.family=KERNEL_SOCKET_AF_INET6;
    CHECK(kernel_socket_ipv4_source_filter(a,group.addr,index,true,1,1,NULL,(uintptr_t)&source)==-KERNEL_EADDRNOTAVAIL);
    CHECK(!kernel_socket_ipv4_source_filter(a,group.addr,index,true,0,0,NULL,0));
    unsigned checksum_errors=STATS_GET(udp.chkerr);
    inject_ipv4_group(n,&group,19316,1); /* Same bucket, no matching local port. */
    CHECK(STATS_GET(udp.chkerr)==checksum_errors && !a->rx_bytes && !b->rx_bytes);
    inject_ipv4_group(n,&group,19300,1);
    CHECK(STATS_GET(udp.chkerr)==checksum_errors+1 && !a->rx_bytes && !b->rx_bytes);
    inject_ipv4_group(n,&group,19300,0);
    CHECK(a->rx_bytes==4 && !b->rx_bytes);
    raw_drain(a);
    CHECK(!kernel_socket_ipv4_membership(b,group.addr,local.addr,0,0));
    inject_ipv4_group(n,&group,19300,0);
    CHECK(a->rx_bytes==4 && b->rx_bytes==4 &&
        a->packets_head->payload==b->packets_head->payload &&
        a->packets_head->payload->ref==2);
    kernel_socket_destroy(a);
    CHECK(igmp_lookfor_group(n,&group)->use==1 && b->packets_head->payload->ref==1);
    raw_drain(b);
    CHECK(!kernel_socket_ipv4_membership(b,group.addr,0,index,1));
    CHECK(!igmp_lookfor_group(n,&group));
    CHECK(captured[23]==2 && captured[14+(captured[14]&15)*4U]==0x17);
    CHECK(!kernel_socket_ipv4_membership(b,group.addr,0,0,0)); /* Default multicast interface. */
    netif_remove(n);
    CHECK(!b->ipv4_members);
    kernel_socket_destroy(b);
    CHECK(!heap_live);
    puts("PASS IPv4 IGMP: Ethernet reports, joined input, independent queues, failure and release");
}

static void *packet_test_page(uint64_t address)
{ return (void *)(uintptr_t)address; }

static void packet_ring_contract(void)
{
    static _Alignas(BOAROS_PAGE_SIZE) unsigned char backing[32 * BOAROS_PAGE_SIZE];
    struct physical_page_allocator allocator={0};
    struct boot_memory_layout layout={.usable_count=1,.usable={{(uintptr_t)backing,sizeof(backing)}}};
    CHECK(!physical_page_allocator_init(&allocator,&layout));
    CHECK(!physical_page_allocator_bind_access(&allocator,packet_test_page));
    CHECK(!physical_page_allocator_finalize(&allocator));
    uint64_t free_pages=physical_page_available(&allocator);
    test_heap.page_allocator=&allocator;
    kernel_socket_network_initialize();
    struct netif *interface=loopback_netif();
    CHECK(interface);
    struct kernel_socket *socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_PACKET,SOCKET_RAW,0,&socket));
    packet_test_configuration_lock=&socket->packet_options->configuration.lock;
    CHECK(!kernel_socket_packet_option_set(socket,KERNEL_PACKET_VERSION,PACKET_VERSION_V3));
    struct kernel_socket_packet_ring_request req={
        .block_size=BOAROS_PAGE_SIZE*2,.block_count=1,
        .frame_size=BOAROS_PAGE_SIZE*2,.frame_count=1,.timeout_ms=8,.private_bytes=32
    };
    CHECK(!kernel_socket_packet_ring_configure(socket,&req));
    CHECK(physical_page_available(&allocator)+2==free_pages);
    struct kernel_lock_guard mapping={0};
    uint64_t physical,*mapped_bytes;
    CHECK(!kernel_socket_packet_ring_mmap_begin(socket,0,req.block_size,&mapping,&mapped_bytes));
    CHECK(!kernel_socket_packet_ring_mmap_page(socket,0,&physical));
    kernel_lock_release(&mapping);
    uint32_t *block=packet_test_page(physical);
    unsigned char frame[1400]={0};
    frame[12]=0x88;frame[13]=0xb5;frame[14]=0xab;
    struct kernel_socket_address bind={.family=KERNEL_SOCKET_AF_PACKET,.port=0x88b5,
        .scope=netif_get_index(interface)};
    CHECK(!kernel_socket_bind(socket,&bind));
    for (unsigned i=0;i<BOAROS_PAGE_SIZE/sizeof(frame)+2;i++)
        kernel_socket_packet_ethernet(interface,NULL,frame,sizeof(frame),0);
    if (!(kernel_socket_poll(socket,NULL)&KERNEL_POLLIN)) {
        clock_ns+=UINT64_C(8000000);
        CHECK(kernel_socket_service_pending((struct kernel_socket_service_budget){0,0,1}).timers==1);
    }
    CHECK((kernel_socket_poll(socket,NULL)&KERNEL_POLLIN) && block[0]==PACKET_VERSION_V3);
    CHECK(block[3]>=2 && block[4]==80 && block[5]>BOAROS_PAGE_SIZE);
    unsigned char *record=(unsigned char *)block+block[4];
    CHECK(record[82+14]==0xab);
    kernel_socket_packet_ethernet(interface,NULL,frame,sizeof(frame),0);
    uint32_t counters[3]; unsigned count;
    CHECK(!kernel_socket_packet_option_get(socket,KERNEL_PACKET_STATISTICS,0,counters,&count));
    CHECK(count==3 && counters[0]>=block[3]+1 && counters[1]>=1 && counters[2]==1);
    __atomic_store_n(&block[2],0,__ATOMIC_RELEASE);
    CHECK(!(kernel_socket_poll(socket,NULL)&KERNEL_POLLIN));
    kernel_socket_packet_ethernet(interface,NULL,frame,sizeof(frame),0);
    CHECK(packet_timer_head==socket);
    kernel_socket_destroy(socket);
    packet_test_configuration_lock=NULL;
    CHECK(!packet_timer_head && !packet_taps_active() && !heap_live);
    CHECK(physical_page_available(&allocator)+1==free_pages);
    CHECK(!physical_page_release(&allocator,physical));
    CHECK(physical_page_available(&allocator)==free_pages);
    puts("PASS AF_PACKET V3: timeout, full ring, cross-page copy and teardown owners");
}

static void packet_tap_contract(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};
    struct netif *n=&network.interface;
    ip4_addr_t zero={0};
    CHECK(netif_add(n,&zero,&zero,&zero,&network,interface_init,ethernet_input));
    netif_set_up(n);
    struct kernel_socket *raw=NULL,*cooked=NULL,*other=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_PACKET,SOCKET_RAW,0,&raw));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_PACKET,SOCKET_DGRAM,0,&cooked));
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_PACKET,SOCKET_RAW,0,&other));
    struct kernel_socket_address addr={.family=KERNEL_SOCKET_AF_PACKET,
        .port=0x88b5,.scope=netif_get_index(n)};
    CHECK(!kernel_socket_bind(raw,&addr) && !kernel_socket_bind(cooked,&addr));
    addr.scope=netif_get_index(loopback_netif());
    CHECK(!kernel_socket_bind(other,&addr));
    unsigned char frame[32]={0};
    memcpy(frame,device.mac,6);
    frame[6]=0xaa;frame[12]=0x88;frame[13]=0xb5;frame[14]=0xab;
    cooked->rx_limit=packet_charge(sizeof(frame)-PACKET_ETH_HEADER);
    kernel_socket_packet_ethernet(n,NULL,frame,sizeof(frame),0);
    CHECK(raw->rx_bytes==sizeof(frame) && cooked->rx_bytes==sizeof(frame)-PACKET_ETH_HEADER);
    CHECK(!other->packets_head);
    CHECK(raw->packets_head->address.link_packet_type==PACKET_HOST &&
        raw->packets_head->address.link_address[0]==0xaa);
    kernel_socket_packet_ethernet(n,NULL,frame,sizeof(frame),0);
    CHECK(raw->packets_head->next && !cooked->packets_head->next);
    frame[14]=0xff;
    CHECK(raw->packets_head->data[14]==0xab && cooked->packets_head->data[0]==0xab);
    /* A chained receive buffer can split the destination address itself. */
    memset(frame,0xff,6);
    struct pbuf *head=pbuf_alloc(PBUF_RAW,3,PBUF_RAM);
    struct pbuf *tail=pbuf_alloc(PBUF_RAW,sizeof(frame)-3,PBUF_RAM);
    CHECK(head && tail);
    CHECK(pbuf_take(head,frame,3)==ERR_OK && pbuf_take(tail,frame+3,sizeof(frame)-3)==ERR_OK);
    pbuf_cat(head,tail);
    kernel_socket_packet_ethernet(n,head,NULL,head->tot_len,0);
    pbuf_free(head);
    CHECK(raw->packets_tail->address.link_packet_type==PACKET_BROADCAST &&
        raw->packets_tail->address.port==0x88b5 &&
        !memcmp(raw->packets_tail->data,frame,sizeof(frame)));
    struct kernel_socket_protocol_scope protocol;kernel_socket_protocol_enter(&protocol);
    kernel_socket_packet_detach(n);
    netif_remove(n);
    kernel_socket_protocol_leave(&protocol);
    CHECK(raw->pending_error==-KERNEL_ENODEV && raw->packet_index==UINT32_MAX);
    kernel_socket_destroy(raw);kernel_socket_destroy(cooked);kernel_socket_destroy(other);
    CHECK(!packet_taps_active() && !heap_live);
    puts("PASS AF_PACKET Ethernet tap: filters, independent frame ownership, quota and detach");
}

static struct kernel_socket *mld_socket(unsigned port)
{
    struct kernel_socket *s=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&s));
    CHECK(!kernel_socket_set_option(s,KERNEL_SOCKET_REUSEADDR,1));
    struct kernel_socket_address any={.family=10,.port=port};CHECK(!kernel_socket_bind(s,&any));return s;
}
static void ipv6_mld(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};struct netif *n=&network.interface;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    CHECK(netif_add(n,&local,&mask,&zero,&network,interface_init,ethernet_input));
    netif_create_ip6_linklocal_address(n,1);netif_set_up(n);netif_set_link_up(n);
    for(unsigned tick=0;tick<3;tick++)nd6_tmr();
    ip6_addr_t peer,group;CHECK(ip6addr_aton("fe80::2",&peer) && ip6addr_aton("ff02::1234",&group));
    ip6_addr_assign_zone(&peer,IP6_UNICAST,n);ip6_addr_assign_zone(&group,IP6_MULTICAST,n);
    unsigned index=netif_get_index(n);
    struct kernel_socket *a=mld_socket(19300),*b=mld_socket(19300);
    CHECK(!kernel_socket_ipv6_membership(a,(void *)group.addr,index,0));
    CHECK(kernel_socket_ipv6_membership(a,(void *)group.addr,index,0)==-KERNEL_EADDRINUSE);
    CHECK(mld6_lookfor_group(n,&group));
    unsigned char body[24]={0x4b,0x65,0x4b,0x64,0,24};
    for(unsigned i=8;i<sizeof(body);i++)body[i]=(unsigned char)(i*13);
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(a->rx_bytes==16 && b->rx_bytes==16);
    CHECK(a->packets_head->payload==last_ipv6_ingress && a->packets_head->payload==b->packets_head->payload && a->packets_head->payload->ref==2 &&
      a->packets_head->consumed==8 && b->packets_head->consumed==8 && a->packets_head->payload->tot_len==24);
    struct pbuf *shared=a->packets_head->payload;
    unsigned char output[16]={0};struct kernel_open_file_description *pin=(void *)a;
    struct kernel_socket_read_request read={0};struct kernel_socket_message peek={.flags=KERNEL_SOCKET_MSG_PEEK};
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,4,0,&peek)==4);
    uint32_t actual;struct kernel_socket_address source;
    kernel_socket_read_info(&read,&source,&actual);CHECK(actual==16 && source.port==19301 && source.scope==index);
    kernel_socket_copy_read(&read,0,output,4);CHECK(!memcmp(output,body+8,4));kernel_socket_finish_read(&read,0);
    CHECK(a->rx_bytes==16 && shared->ref==2);
    CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,4,0,NULL)==4);
    kernel_socket_copy_read(&read,0,output,4);CHECK(!memcmp(output,body+8,4));kernel_socket_finish_read(&read,0);
    CHECK(!a->rx_bytes && b->rx_bytes==16);tcp_more_service();CHECK(shared->ref==1);
    raw_drain(b);tcp_more_service();
    CHECK(!kernel_socket_set_option(b,KERNEL_SOCKET_IPV6_MULTICAST_ALL,0));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(a->rx_bytes==16 && !b->rx_bytes);raw_drain(a);tcp_more_service();
    CHECK(!kernel_socket_ipv6_membership(b,(void *)group.addr,index,0));
    CHECK(!kernel_socket_ipv6_membership(a,(void *)group.addr,index,1));
    CHECK(!kernel_socket_set_option(a,KERNEL_SOCKET_IPV6_MULTICAST_ALL,0));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(!a->rx_bytes && b->rx_bytes==16);raw_drain(b);tcp_more_service();
    CHECK(!kernel_socket_ipv6_membership(b,(void *)group.addr,index,1));CHECK(!mld6_lookfor_group(n,&group));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(!a->rx_bytes && !b->rx_bytes);
    CHECK(!kernel_socket_ipv6_membership(a,(void *)group.addr,index,0));
    CHECK(!kernel_socket_ipv6_membership(b,(void *)group.addr,index,0));
    /* Per-recipient BPF lengths are metadata; one immutable UDP pbuf survives. */
    for(unsigned i=0;i<2;i++)mld_filter_test[i].references=1;
    mld_filter_test[0].keep=11;mld_filter_test[1].keep=15;
    CHECK(!kernel_socket_filter_set(a,(void *)&mld_filter_test[0]));CHECK(!kernel_socket_filter_set(b,(void *)&mld_filter_test[1]));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(a->rx_bytes==3 && b->rx_bytes==7 && a->packets_head->payload==last_ipv6_ingress && a->packets_head->payload==b->packets_head->payload);
    CHECK(a->packets_head->length==11 && b->packets_head->length==15 && a->packets_head->payload->tot_len==24);
    pin=(void *)b;CHECK(kernel_socket_reserve_read(b,NULL,&read,&pin,16,0,NULL)==7);
    kernel_socket_copy_read(&read,0,output,7);CHECK(!memcmp(output,body+8,7));kernel_socket_finish_read(&read,0);raw_drain(a);tcp_more_service();
    mld_filter_test[0].keep=1;mld_filter_test[1].keep=UINT32_MAX;
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(a->rx_bytes==1 && b->rx_bytes==16 && a->packets_head->length==8 && a->packets_head->consumed==8);
    pin=(void *)a;CHECK(kernel_socket_reserve_read(a,NULL,&read,&pin,16,0,NULL)==0);
    kernel_socket_read_info(&read,&source,&actual);CHECK(!actual);kernel_socket_finish_read(&read,0);raw_drain(b);tcp_more_service();
    mld_filter_test[0].keep=0;mld_filter_test[1].keep=UINT32_MAX;
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(!a->rx_bytes && b->rx_bytes==16);raw_drain(b);tcp_more_service();
    mld_filter_test[0].keep=UINT32_MAX;a->rx_limit=1;
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(!a->rx_bytes && b->rx_bytes==16);raw_drain(b);tcp_more_service();a->rx_limit=65536;
    /* Connected source and bound-interface selection still precede fanout. */
    struct kernel_socket *c=NULL,*d=mld_socket(19300);
    CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&c));CHECK(!kernel_socket_set_option(c,KERNEL_SOCKET_REUSEADDR,1));
    struct kernel_socket_address group_bind={.family=10,.port=19300,.scope=index};memcpy(group_bind.bytes,group.addr,16);
    CHECK(!kernel_socket_bind(c,&group_bind));
    struct kernel_socket_address remote={.family=10,.scope=index,.port=19302};memcpy(remote.bytes,peer.addr,16);
    CHECK(!kernel_socket_connect(c,&remote,0));CHECK(!kernel_socket_set_bound_device(d,"lo"));
    uint32_t multicast_index;
    CHECK(kernel_socket_set_ipv6_multicast_interface(d,257)==-KERNEL_ENODEV);
    CHECK(kernel_socket_set_ipv6_multicast_interface(d,index)==-KERNEL_EINVAL);
    CHECK(!kernel_socket_get_ipv6_multicast_interface(d,&multicast_index) && !multicast_index);
    CHECK(!kernel_socket_set_ipv6_multicast_interface(d,d->bound_device));
    CHECK(!kernel_socket_set_ipv6_multicast_interface(d,0));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);CHECK(!c->rx_bytes && !d->rx_bytes);raw_drain(a);raw_drain(b);tcp_more_service();
    /* A port collision leaves the connected target behind another PCB.
     * Multicast delivery does not promote it in the unicast lookup order. */
    struct udp_pcb *other_port=udp_new_ip_type(IPADDR_TYPE_V6);
    CHECK(other_port && udp_bind(other_port,IP6_ADDR_ANY,19316)==ERR_OK);
    CHECK(other_port->next==c->udp);
    unsigned checksum_errors=STATS_GET(udp.chkerr);
    body[1]++;ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,1);
    CHECK(STATS_GET(udp.chkerr)==checksum_errors+1 && !c->rx_bytes && other_port->next==c->udp);
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(c->rx_bytes==16 && !d->rx_bytes && other_port->next==c->udp);
    udp_remove(other_port);
    raw_drain(a);raw_drain(b);raw_drain(c);tcp_more_service();kernel_socket_destroy(c);kernel_socket_destroy(d);
    /* Closing one member with a queued shared payload neither drops the other
     * member's data nor leaves the interface subscribed after the last close. */
    body[1]--;ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    shared=b->packets_head->payload;CHECK(shared==a->packets_head->payload && shared->ref==2);
    pin=(void *)b;CHECK(kernel_socket_reserve_read(b,NULL,&read,&pin,16,0,NULL)==16);
    /* Deterministic interleaving: B owns an active read request while A's
     * queue and subscription are destroyed, then B performs the real copy. */
    kernel_socket_destroy(a);CHECK(shared->ref==1 && mld6_lookfor_group(n,&group));
    kernel_socket_copy_read(&read,0,output,16);CHECK(!memcmp(output,body+8,16));kernel_socket_finish_read(&read,0);
    kernel_socket_destroy(b);CHECK(!mld6_lookfor_group(n,&group));
    CHECK(!mld_filter_test[0].references && !mld_filter_test[1].references);
    /* MTU below the IPv6 minimum destroys device aggregate memberships,
     * but keeps socket records. Old owners cannot release a new generation. */
    a=mld_socket(19300);b=mld_socket(19300);
    CHECK(!kernel_socket_ipv6_membership(a,(void *)group.addr,index,0));
    CHECK(!kernel_socket_ipv6_membership(b,(void *)group.addr,index,0));
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1200));
    CHECK(!netif_mld6_data(n) && a->ipv6_members && !a->ipv6_members->active &&
      b->ipv6_members && !b->ipv6_members->active);
    CHECK(kernel_socket_ipv6_membership(a,(void *)group.addr,index,0)==-KERNEL_EADDRINUSE);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1500));
    for(unsigned tick=0;tick<4;tick++)nd6_tmr();
    CHECK(!mld6_lookfor_group(n,&group));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(!a->rx_bytes && !b->rx_bytes);
    c=mld_socket(19300);
    CHECK(!kernel_socket_ipv6_membership(c,(void *)group.addr,index,0));
    CHECK(mld6_lookfor_group(n,&group)->use==1);
    CHECK(!kernel_socket_set_option(a,KERNEL_SOCKET_IPV6_MULTICAST_ALL,0));
    CHECK(!kernel_socket_set_option(b,KERNEL_SOCKET_IPV6_MULTICAST_ALL,0));
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(!a->rx_bytes && !b->rx_bytes && c->rx_bytes==16);
    raw_drain(c);tcp_more_service();
    CHECK(!kernel_socket_ipv6_membership(a,(void *)group.addr,index,1));
    kernel_socket_destroy(b);
    CHECK(mld6_lookfor_group(n,&group)->use==1);
    ipv6_inject_protocol(n,&peer,&group,body,sizeof(body),17,2);
    CHECK(!a->rx_bytes && c->rx_bytes==16);raw_drain(c);tcp_more_service();
    kernel_socket_destroy(a);kernel_socket_destroy(c);
    CHECK(!mld6_lookfor_group(n,&group));
    /* DAD cannot advance until its solicited-node membership is actually
     * admitted. Exhaust the fixed pool, then return it and observe recovery. */
    void *held[MEMP_NUM_MLD6_GROUP];unsigned used=0;
    while(used<MEMP_NUM_MLD6_GROUP && (held[used]=memp_malloc(MEMP_MLD6_GROUP)))used++;
    CHECK(used && used<MEMP_NUM_MLD6_GROUP);
    ip6_addr_t pending;CHECK(ip6addr_aton("2001:db8:55::55",&pending));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)pending.addr,64,0));
    unsigned dad=captured_dad_packets;
    for(unsigned tick=0;tick<3;tick++)nd6_tmr();
    CHECK(netif_ip6_addr_state(n,1)==IP6_ADDR_TENTATIVE && !n->ip6_mld_joined[1] && captured_dad_packets==dad);
    for(unsigned i=0;i<used;i++)memp_free(MEMP_MLD6_GROUP,held[i]);
    nd6_tmr();CHECK(n->ip6_mld_joined[1] && captured_dad_packets==dad+1 &&
      !memcmp(captured_dad_target,pending.addr,16));
    for(unsigned tick=0;tick<3;tick++)nd6_tmr();
    CHECK(ip6_addr_ispreferred(netif_ip6_addr_state(n,1)));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)pending.addr,64,1));
    netif_poll_all();nd6_cleanup_netif(n);netif_remove(n);CHECK(!heap_live);
    puts("PASS MLD Ethernet multicast join/leave, ALL, immutable fanout, BPF lengths, peer/device selection, PEEK/truncation and close owners");
}

static void ipv6_prepare_withdraw(void)
{
    kernel_socket_network_initialize();boaros_lwip_ip_init(2);
    CHECK(boaros_lwip_parallel_enabled() && !protocol_current_owner());
    struct kernel_network *network=calloc(1,sizeof(*network));CHECK(network);
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    network->device=&device;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    CHECK(netif_add(&network->interface,&local,&mask,&zero,network,interface_init,ethernet_input));
    netif_set_up(&network->interface);netif_set_link_up(&network->interface);
    unsigned index=netif_get_index(&network->interface);
    kernel_socket_protocol_leave(&scope);
    struct kernel_socket *socket=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&socket));
    struct kernel_socket_address remote={.family=10,.port=19460,.scope=index,.bytes={0xfe,0x80}};
    remote.bytes[15]=2;
    uint32_t memory=lwip_stats.mem.used;unsigned live=heap_live;
#if BOAROS_LWIP_WIRE_BODY_SLOTS
    unsigned wire_used=MEMP_STATS_GET(used,MEMP_TCP_WIRE_BODY);
#endif
    scoped_lookup_contract=1;
    for(unsigned removed=0;removed<2;removed++) {
        struct kernel_open_file_description *pin=(void *)socket;
        struct kernel_socket_write_request request={0};
        /* The actual parallel prepare API must only capture numeric scope,
         * even if an interface with that index has already disappeared. */
        CHECK(!protocol_current_owner());
        CHECK(!kernel_socket_packet_prepare(&request,&pin,4,0,&remote,1,NULL));
        CHECK(!pin && request.protocol_payload && request.active_previous &&
            request.inet_destination.scope==index &&
            (lwip_stats.mem.used>memory
#if BOAROS_LWIP_WIRE_BODY_SLOTS
             || MEMP_STATS_GET(used,MEMP_TCP_WIRE_BODY)>wire_used
#endif
            ));
        if(!removed) {
            /* Deterministic prepare -> withdraw -> commit interleaving. The
             * modeled interface owner withdraws under protocol protection;
             * freeing it catches retained pointers with ASan. Real NIC stop
             * additionally drains active caller pins before netif removal. */
            kernel_socket_protocol_enter(&scope);
            netif_remove(&network->interface);free(network);network=NULL;
            kernel_socket_protocol_leave(&scope);
        }
        CHECK(kernel_socket_packet_write(&request,NULL,NULL,"wire",NULL,NULL)==-KERNEL_ENETUNREACH);
        CHECK(pin==(void *)socket && !request.protocol_payload && !request.active_previous &&
            !socket->tx_reserved && lwip_stats.mem.used==memory && heap_live==live
#if BOAROS_LWIP_WIRE_BODY_SLOTS
            && MEMP_STATS_GET(used,MEMP_TCP_WIRE_BODY)==wire_used
#endif
            );
    }
    scoped_lookup_contract=0;kernel_socket_destroy(socket);CHECK(!heap_live);
    puts("PASS parallel IPv6 prepare captures scope without netif lookup; withdrawal before commit returns owners and payload");
}
static void ipv6_linklocal(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};struct netif *n=&network.interface;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    CHECK(netif_add(n,&local,&mask,&zero,&network,interface_init,ethernet_input));
    netif_create_ip6_linklocal_address(n,1);netif_set_up(n);netif_set_link_up(n);
    struct kernel_socket_interface view;CHECK(!kernel_socket_interface_index(NULL, netif_get_index(n),&view));
    CHECK(view.ipv6_present && view.ipv6_flags==(128|64));
    const unsigned char expected[16]={0xfe,0x80,0,0,0,0,0,0,0x50,0x54,0,0xff,0xfe,0x12,0x34,0x56};
    CHECK(!memcmp(view.ipv6_address,expected,16));
    struct kernel_socket *socket=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&socket));
    struct kernel_socket_address address={.family=10};memcpy(address.bytes,expected,16);
    CHECK(kernel_socket_bind(socket,&address)==-KERNEL_EINVAL);
    address.scope=254;CHECK(kernel_socket_bind(socket,&address)==-KERNEL_ENODEV);
    address.scope=netif_get_index(n);CHECK(kernel_socket_bind(socket,&address)==-KERNEL_EADDRNOTAVAIL);
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_addr_ispreferred(netif_ip6_addr_state(n,0)));
    CHECK(captured_dad_packets);
    CHECK(!memcmp(captured_dad_target,expected,16)); /* DAD target is actual eth0 address. */
    CHECK(!kernel_socket_bind(socket,&address));
    char bound[16]={0};uint32_t bound_length=sizeof(bound);
    CHECK(!kernel_socket_get_bound_device(socket,bound,&bound_length) && !strcmp(bound,"eth0"));
    struct kernel_socket *scoped=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&scoped));
    struct kernel_socket_address remote_scope=address;remote_scope.bytes[15]^=1;
    remote_scope.scope=0;CHECK(kernel_socket_connect(scoped,&remote_scope,0)==-KERNEL_EINVAL);
    remote_scope.scope=254;CHECK(kernel_socket_connect(scoped,&remote_scope,0)==-KERNEL_ENETUNREACH);
    CHECK(!kernel_socket_set_bound_device(scoped,"lo"));
    remote_scope.scope=netif_get_index(n);CHECK(kernel_socket_connect(scoped,&remote_scope,0)==-KERNEL_EINVAL);
    struct kernel_open_file_description *scope_pin=(void *)scoped;
    struct kernel_uaccess_iovec scope_iov={(uintptr_t)"x",1};
    remote_scope.port=18000; /* Exercise scope routing with a valid UDP destination port. */
    CHECK(kernel_socket_write_datagram(&scope_pin,NULL,&scope_iov,1,1,0,&remote_scope,NULL)==-KERNEL_ENETUNREACH);
    CHECK(!kernel_socket_bind(scoped,&address));
    bound_length=sizeof(bound);CHECK(!kernel_socket_get_bound_device(scoped,bound,&bound_length) && !strcmp(bound,"eth0"));
    kernel_socket_destroy(scoped);
    ip6_addr_t peer,dst;IP6_ADDR(&peer,lwip_htonl(0xfe800000),0,0,lwip_htonl(2));
    ip6_addr_assign_zone(&peer,IP6_UNICAST,n);ip6_addr_copy(dst,*netif_ip6_addr(n,0));
    unsigned char ns[32]={135,0,0,0};memcpy(ns+8,expected,16);
    ns[24]=1;ns[25]=1;memcpy(ns+26,(unsigned char[]){0x52,0x55,0,0,0,2},6);
    ipv6_inject(n,&peer,&dst,ns,sizeof(ns));
    CHECK(captured_size>=86 && captured[54]==136 && !memcmp(captured+38,peer.addr,16));
    unsigned char echo[40]={128,0,0,0,0x12,0x34,0,1};
    for(unsigned i=8;i<sizeof(echo);i++)echo[i]=(unsigned char)(i*19);
    ipv6_inject(n,&peer,&dst,echo,sizeof(echo));
    CHECK(captured_size==94 && captured[54]==129 && !memcmp(captured+58,echo+4,36));
    CHECK(!memcmp(captured+22,expected,16) && !memcmp(captured+38,peer.addr,16));
    CHECK(!kernel_socket_interface_index(NULL, netif_get_index(n),&view) && view.ipv6_flags==128);
    unsigned char datagram[16]={0x4c,0x04,0,0,0,16,0,0,1,2,3,4,5,6,7,8};
    datagram[2]=local_port(socket)>>8;datagram[3]=local_port(socket);
    ipv6_inject_protocol(n,&peer,&dst,datagram,sizeof(datagram),17,0);CHECK(!socket->rx_bytes);
    ipv6_inject_protocol(n,&peer,&dst,datagram,sizeof(datagram),17,1);CHECK(!socket->rx_bytes);
    ipv6_inject_protocol(n,&peer,&dst,datagram,sizeof(datagram),17,2);CHECK(socket->rx_bytes==8);
    raw_drain(socket);CHECK(!socket->rx_bytes);
    /* Malformed unsolicited RA cannot introduce routes or hidden MTU state. */
    unsigned char ra[25]={134,0,0,0,64,0,0,60};
    ra[16]=5;ra[17]=1;ra[22]=5;ra[23]=20; /* advertised MTU 1300 */
    ipv6_inject(n,&peer,&dst,ra,sizeof(ra));
    CHECK(nd6_find_route(&peer)==NULL && netif_mtu6(n)==1500);
    struct kernel_socket_address remote={.family=10,.port=19460,.scope=netif_get_index(n)};
    memcpy(remote.bytes,peer.addr,16);remote.bytes[15]^=4; /* Unknown neighbor exercises ND queue withdrawal. */
    struct kernel_open_file_description *pin=(void *)socket;
    unsigned char content[1400]={1};struct kernel_uaccess_iovec iov={(uintptr_t)content,sizeof(content)};
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1300));
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,sizeof(content),0,&remote,NULL)==-KERNEL_EMSGSIZE);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1500));
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,sizeof(content),0,&remote,NULL)==sizeof(content));
    CHECK(lwip_stats.memp[MEMP_ND6_QUEUE]->used==1);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1200));
    CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    iov.length=64;
    CHECK(!kernel_socket_interface_index(NULL, netif_get_index(n),&view) && !view.ipv6_present);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1500));
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,0)));
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    /* An NA for a tentative address must fail DAD, not make it bindable. */
    unsigned char na[32]={136,0,0,0,0x60,0,0,0};memcpy(na+8,expected,16);
    na[24]=2;na[25]=1;memcpy(na+26,ns+26,6);
    IP6_ADDR(&dst,lwip_htonl(0xff020000),0,0,lwip_htonl(1));
    ip6_addr_assign_zone(&dst,IP6_MULTICAST,n);
    ipv6_inject(n,&peer,&dst,na,sizeof(na));
    CHECK(ip6_addr_isduplicated(netif_ip6_addr_state(n,0)));
    CHECK(!kernel_socket_interface_index(NULL, netif_get_index(n),&view) && (view.ipv6_flags==(128|64|8)));
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    kernel_socket_network_failed(local.addr);CHECK(socket->pending_error==-KERNEL_EIO);
    kernel_socket_destroy(socket);
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},0));
    CHECK(ip6_addr_isinvalid(netif_ip6_addr_state(n,0)));
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},1));
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,0)));
    ip6_addr_t any;ip6_addr_set_zero(&any);
    ip6_addr_set_solicitednode(&dst,netif_ip6_addr(n,0)->addr[3]);
    ip6_addr_assign_zone(&dst,IP6_MULTICAST,n);
    unsigned sent=captured_non_mld_packets;
    ipv6_inject(n,&any,&dst,ns,24);
    CHECK(ip6_addr_isduplicated(netif_ip6_addr_state(n,0)) && captured_non_mld_packets==sent);
    netif_poll_all();nd6_cleanup_netif(n);netif_remove(n);
    CHECK(!heap_live);
    puts("PASS Ethernet IPv6 DAD, duplicate rejection, scoped bind, ND/echo contents, MTU and device failure");
}

static void ipv6_no_loopback_egress(struct netif *n)
{
    struct kernel_socket_address target={.family=10,.port=19460};target.bytes[15]=1;
    unsigned sent=copied_packets,queued=lwip_stats.memp[MEMP_ND6_QUEUE]->used;
    for(int type=SOCKET_STREAM;type<=SOCKET_DGRAM;type++) {
        struct kernel_socket *s=NULL;CHECK(!kernel_socket_create(&test_heap,10,type,0,&s));
        CHECK(!kernel_socket_set_bound_device(s,"eth0"));
        if(type==SOCKET_STREAM)CHECK(kernel_socket_connect(s,&target,1)==-KERNEL_ENETUNREACH);
        else {
            struct kernel_open_file_description *pin=(void *)s;struct kernel_uaccess_iovec iov={(uintptr_t)"x",1};
            CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,1,0,&target,NULL)==-KERNEL_ENETUNREACH);
        }
        kernel_socket_destroy(s);
    }
    struct pbuf *p=pbuf_alloc(PBUF_RAW,48,PBUF_RAM);CHECK(p);memset(p->payload,0,48);
    struct ip6_hdr *header=p->payload;ip6_addr_t loop;CHECK(ip6addr_aton("::1",&loop));
    memcpy(&header->src,netif_ip6_addr(n,1)->addr,16);
    CHECK(ipv6_output(n,p,&loop)==ERR_RTE);
    memcpy(&header->src,loop.addr,16);CHECK(ipv6_output(n,p,netif_ip6_addr(n,1))==ERR_RTE);pbuf_free(p);
    CHECK(copied_packets==sent && lwip_stats.memp[MEMP_ND6_QUEUE]->used==queued);
}
static void ipv6_source_prefix(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};struct netif *n=&network.interface;
    ip4_addr_t zero={0};CHECK(netif_add(n,&zero,&zero,&zero,&network,interface_init,ethernet_input));
    netif_set_up(n);netif_set_link_up(n);
    ip6_addr_t a,b,destination;
    CHECK(ip6addr_aton("2001:db8:1::123",&a) && ip6addr_aton("2001:db8:2::456",&b) &&
          ip6addr_aton("2001:db8:2::123",&destination));
    CHECK(!kernel_socket_ipv6_address(NULL, netif_get_index(n),(void *)a.addr,64,0));
    CHECK(!kernel_socket_ipv6_address(NULL, netif_get_index(n),(void *)b.addr,64,0));
    for(unsigned tick=0;tick<3;tick++)nd6_tmr();
    CHECK(ip6_addr_eq(ip_2_ip6(ip6_select_source_address(n,&destination)),&b));
    netif_poll_all();nd6_cleanup_netif(n);netif_remove(n);CHECK(!heap_live);
    puts("PASS IPv6 source selection: same IID in a different prefix is not an exact address match");
}
static void ipv6_global(void)
{
    kernel_socket_network_initialize();
    struct virtio_net_device device={.mac={0x52,0x54,0,0x12,0x34,0x56}};
    struct kernel_network network={.device=&device};struct netif *n=&network.interface;
    ip4_addr_t local={lwip_htonl(0x0a4d0002)},mask={lwip_htonl(0xffffff00)},zero={0};
    CHECK(netif_add(n,&local,&mask,&zero,&network,interface_init,ethernet_input));
    netif_create_ip6_linklocal_address(n,1);netif_set_up(n);netif_set_link_up(n);
    unsigned index=netif_get_index(n);for(unsigned i=0;i<3;i++)nd6_tmr();
    struct kernel_socket *wildcard=NULL,*lo_only=NULL;
    CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&wildcard));
    CHECK(!kernel_socket_set_option(wildcard,KERNEL_SOCKET_V6ONLY,1));
    CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&lo_only));
    struct kernel_socket_address wildcard_address={.family=10};
    CHECK(!kernel_socket_bind(wildcard,&wildcard_address));
    wildcard_address.bytes[15]=1;CHECK(!kernel_socket_bind(lo_only,&wildcard_address));
    kernel_socket_network_failed(local.addr);
    CHECK(!wildcard->error && !wildcard->pending_error && !lo_only->error && !lo_only->pending_error);
    kernel_socket_destroy(wildcard);kernel_socket_destroy(lo_only);
    ip6_addr_t a,b,peer,off,gateway,any;ip6_addr_set_zero(&any);
    CHECK(ip6addr_aton("2001:db8:1:2:1000::1",&a));
    CHECK(ip6addr_aton("2001:db8:1:2:2000::1",&b));
    CHECK(ip6addr_aton("2001:db8:1:2:2000::2",&peer));
    CHECK(ip6addr_aton("2001:db8:99::2",&off));
    CHECK(ip6addr_aton("fe80::2",&gateway));ip6_addr_assign_zone(&gateway,IP6_UNICAST,n);
    const uint32_t bad_indices[]={0,255,256,257,UINT32_MAX};
    for(unsigned i=0;i<sizeof(bad_indices)/sizeof(bad_indices[0]);i++) {
        CHECK(kernel_socket_ipv6_address(NULL, bad_indices[i],(void *)a.addr,80,0)==-KERNEL_ENODEV);
        if(bad_indices[i])CHECK(kernel_socket_ipv6_gateway(NULL, bad_indices[i],(void *)gateway.addr,0)==-KERNEL_ENODEV);
    }
    CHECK(kernel_socket_ipv6_address(NULL, index,(void *)a.addr,129,0)==-KERNEL_EINVAL);
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,80,0));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,80,0));
    CHECK(kernel_socket_ipv6_address(NULL, index,(void *)a.addr,80,0)==-KERNEL_EEXIST);
    CHECK(kernel_socket_ipv6_address(NULL, index,(void *)peer.addr,80,0)==-KERNEL_ENOBUFS);
    struct kernel_socket *socket=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&socket));
    struct kernel_socket_address bindaddr={.family=10,.port=19461};memcpy(bindaddr.bytes,b.addr,16);
    CHECK(kernel_socket_bind(socket,&bindaddr)==-KERNEL_EADDRNOTAVAIL);
    CHECK(ip6_route(&any,&peer)==NULL);
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_route(&any,&peer)==n && ip6_route(&any,&off)==NULL);
    /* Route choice is longest-prefix, not netif insertion order or IPv4's
     * default interface. The second real netif advertises a shorter /64. */
    struct kernel_network other={.device=&device};struct netif *n2=&other.interface;
    CHECK(netif_add(n2,&local,&mask,&zero,&other,interface_init,ethernet_input));
    netif_set_up(n2);netif_set_link_up(n2);
    CHECK(!kernel_socket_ipv6_address(NULL, netif_get_index(n2),(void *)a.addr,64,0));
    for(unsigned i=0;i<3;i++)nd6_tmr();
    netif_set_default(n2);
    CHECK(ip6_route(&any,&peer)==n && ip6_route(&any,&off)==NULL);
    nd6_cleanup_netif(n2);netif_set_default(NULL);netif_remove(n2);
    CHECK(ip6_addr_eq(ip_2_ip6(ip6_select_source_address(n,&peer)),&b));
    CHECK(!kernel_socket_bind(socket,&bindaddr));
    struct kernel_socket_interface view;CHECK(!kernel_socket_interface_index(NULL, index,&view));
    CHECK(view.ipv6_static[0].flags==128 && view.ipv6_static[1].flags==128);
    unsigned char dump[4096];struct route_output encoded={.data=dump,.capacity=sizeof(dump)};
    struct {struct route_header h;unsigned char family;} request={{17,26,0x301,99,0},10};
    struct route_workspace snapshot={.interfaces={view},.count=1};
    CHECK(!route_request(&encoded,&request.h,&request.family,1,&snapshot));
    unsigned routes=0,globals=0;
    for(size_t at=0;at<encoded.used;) {
        struct route_header *h=(void *)(dump+at);CHECK(h->sequence==99 && h->length>=16);
        if(h->type==24) {unsigned char *info=(void *)(h+1);CHECK(info[0]==10);routes++;if(info[1]==80)globals++;}
        at+=route_align(h->length);
    }
    CHECK(routes==6 && globals==2);
    struct kernel_open_file_description *pin=(void *)socket;
    unsigned char content[64];for(unsigned i=0;i<64;i++)content[i]=(unsigned char)(i*11);
    struct kernel_uaccess_iovec iov={(uintptr_t)content,64};
    struct kernel_socket_address remote={.family=10,.port=19460};memcpy(remote.bytes,peer.addr,16);
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==64);
    CHECK(lwip_stats.memp[MEMP_ND6_QUEUE]->used==1);
    CHECK(captured[54]==135 && !memcmp(captured+62,peer.addr,16));
    unsigned char na[32]={136,0,0,0,0x60};memcpy(na+8,peer.addr,16);
    na[24]=2;na[25]=1;memcpy(na+26,(unsigned char[]){0x52,0x55,0,0,0,2},6);
    ipv6_inject(n,&peer,&b,na,sizeof(na));
    CHECK(captured_size==126 && captured[20]==17 && !memcmp(captured+22,b.addr,16) &&
          !memcmp(captured+38,peer.addr,16) && !memcmp(captured+62,content,64));
    CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used);
    CHECK(kernel_socket_ipv6_gateway(NULL, index+256,(void *)gateway.addr,0)==-KERNEL_ENODEV);
    /* Explicit GUA source may reach a scoped link-local peer on this NIC. */
    memcpy(remote.bytes,gateway.addr,16);remote.scope=index;
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==64);
    CHECK(captured[54]==135 && !memcmp(captured+62,gateway.addr,16));
    memcpy(na+8,gateway.addr,16);ipv6_inject(n,&gateway,&b,na,sizeof(na));
    CHECK(captured_size==126 && captured[20]==17 && !memcmp(captured+22,b.addr,16) &&
          !memcmp(captured+38,gateway.addr,16) && !memcmp(captured+62,content,64));
    struct kernel_socket *ll_source=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&ll_source));
    struct kernel_socket_address ll_bind={.family=10,.scope=index};memcpy(ll_bind.bytes,netif_ip6_addr(n,0)->addr,16);
    CHECK(!kernel_socket_bind(ll_source,&ll_bind));struct kernel_open_file_description *ll_pin=(void *)ll_source;
    memcpy(remote.bytes,peer.addr,16);remote.scope=0;
    CHECK(kernel_socket_write_datagram(&ll_pin,NULL,&iov,1,64,0,&remote,NULL)==64);
    /* The existing ND neighbor can be reused; the wire source stays explicit. */
    CHECK(captured_size==126 && captured[20]==17 && !memcmp(captured+22,ll_bind.bytes,16) &&
          !memcmp(captured+38,peer.addr,16) && !memcmp(captured+62,content,64));
    kernel_socket_destroy(ll_source);
    remote.scope=0;
    gateway.addr[3]^=lwip_htonl(4); /* Unresolved gateway verifies queue invalidation on removal. */
    CHECK(kernel_socket_ipv6_gateway(NULL, 0,(void *)gateway.addr,0)==-KERNEL_EINVAL);
    CHECK(!kernel_socket_ipv6_gateway(NULL, index,(void *)gateway.addr,0));
    CHECK(ip6_route(&any,&off)==n);ipv6_no_loopback_egress(n);
    memcpy(remote.bytes,off.addr,16);
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==64);
    CHECK(captured[54]==135 && !memcmp(captured+62,gateway.addr,16));
    CHECK(!kernel_socket_ipv6_gateway(NULL, index,(void *)gateway.addr,2));
    CHECK(!lwip_stats.memp[MEMP_ND6_QUEUE]->used && ip6_route(&any,&off)==NULL);
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    CHECK(!kernel_socket_ipv6_gateway(NULL, index,(void *)gateway.addr,0));
    struct kernel_socket *bound_tcp=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_STREAM,0,&bound_tcp));
    struct kernel_socket_address tcp_address=bindaddr;tcp_address.port++;
    CHECK(!kernel_socket_bind(bound_tcp,&tcp_address));struct tcp_pcb *saved_tcp=bound_tcp->tcp;
    CHECK(kernel_socket_ipv6_address(NULL, index,(void *)b.addr,64,1)==-KERNEL_EADDRNOTAVAIL);
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,80,1));
    CHECK(!ip6_addr_isany(&n->ip6_gateway));
    CHECK(bound_tcp->tcp==saved_tcp && !bound_tcp->error && ip6_addr_eq(ip_2_ip6(&saved_tcp->local_ip),&b));
    kernel_socket_destroy(bound_tcp);
    CHECK(kernel_socket_write_datagram(&pin,NULL,&iov,1,64,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,80,0));
    /* Simultaneous DAD NS must fail a global address as well as link-local. */
    ip6_addr_t solicited;ip6_addr_set_solicitednode(&solicited,b.addr[3]);ip6_addr_assign_zone(&solicited,IP6_MULTICAST,n);
    unsigned char ns[24]={135};memcpy(ns+8,b.addr,16);
    ipv6_inject(n,&any,&solicited,ns,sizeof(ns));
    CHECK(ip6_addr_isduplicated(netif_ip6_addr_state(n,2)));
    CHECK(!kernel_socket_interface_index(NULL, index,&view) && view.ipv6_static[1].flags==(128|64|8));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,80,1));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,80,0));for(unsigned i=0;i<3;i++)nd6_tmr();
    kernel_socket_network_failed(local.addr);CHECK(socket->pending_error==-KERNEL_EIO);kernel_socket_destroy(socket);
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},0));
    CHECK(!n->ip6_configured[1] && !n->ip6_configured[2] && ip6_addr_isany(&n->ip6_gateway));
    CHECK(kernel_socket_ipv6_gateway(NULL, index,(void *)gateway.addr,0)==-KERNEL_ENETDOWN);
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,128,0));
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_addr_istentative(netif_ip6_addr_state(n,1)) && !netif_is_up(n));
    CHECK(!kernel_socket_interface_set_flags(NULL, (char[16]){"eth0"},1));
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(ip6_addr_ispreferred(netif_ip6_addr_state(n,1)));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,128,1));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,64,0));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)b.addr,64,0));
    for(unsigned i=0;i<3;i++)nd6_tmr();
    CHECK(!kernel_socket_interface_index(NULL, index,&view));encoded.used=0;
    snapshot.interfaces[0]=view;
    CHECK(!route_request(&encoded,&request.h,&request.family,1,&snapshot));routes=0;
    for(size_t at=0;at<encoded.used;) {struct route_header *h=(void *)(dump+at);if(h->type==24)routes++;at+=route_align(h->length);}
    CHECK(routes==5); /* one shared connected /64, two local /128s */
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,64,1));CHECK(ip6_route(&any,&peer)==n);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1200));
    CHECK(!n->ip6_configured[1]);
    CHECK(kernel_socket_ipv6_address(NULL, index,(void *)a.addr,80,0)==-KERNEL_EINVAL);
    CHECK(!kernel_socket_interface_set_mtu(NULL, (char[16]){"eth0"},1500));
    CHECK(!n->ip6_configured[1]);
    const unsigned prefixes[]={0,63,64,65,127,128};
    for(unsigned k=0;k<sizeof(prefixes)/sizeof(prefixes[0]);k++) {
        unsigned prefix=prefixes[k];
        CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,prefix,0));
        for(unsigned tick=0;tick<3;tick++)nd6_tmr();
        if(!prefix)ipv6_no_loopback_egress(n);
        ip6_addr_t target;ip6_addr_copy(target,a);
        ((unsigned char *)target.addr)[15]^=1;
        CHECK((ip6_route(&any,&target)==n)==(prefix<128));
        if(prefix) {
            ip6_addr_copy(target,a);unsigned bit=prefix-1;
            ((unsigned char *)target.addr)[bit/8]^=(unsigned char)(128U>>(bit%8));
            CHECK(ip6_route(&any,&target)==NULL);
        }
        CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,prefix,1));
    }
    ip6_addr_t ula;CHECK(ip6addr_aton("fd00:1234::1",&ula));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)ula.addr,64,0));
    CHECK(!kernel_socket_ipv6_address(NULL, index,(void *)a.addr,80,0));
    for(unsigned tick=0;tick<3;tick++)nd6_tmr();
    CHECK(ip6_addr_eq(ip_2_ip6(ip6_select_source_address(n,&peer)),&a));
    CHECK(ip6_addr_eq(ip_2_ip6(ip6_select_source_address(n,&ula)),&ula));
    struct kernel_socket *wrong=NULL;CHECK(!kernel_socket_create(&test_heap,10,SOCKET_DGRAM,0,&wrong));
    CHECK(!kernel_socket_set_bound_device(wrong,"lo"));struct kernel_open_file_description *wrong_pin=(void *)wrong;
    memcpy(remote.bytes,a.addr,16);
    CHECK(kernel_socket_write_datagram(&wrong_pin,NULL,&iov,1,64,0,&remote,NULL)==-KERNEL_ENETUNREACH);
    kernel_socket_destroy(wrong);
    nd6_cleanup_netif(n);netif_remove(n);CHECK(!heap_live);
    puts("PASS static global IPv6 arbitrary prefix, DAD, source selection, ND contents, default/withdrawal, DOWN/MTU and failure");
}

/* This fixture's single process view checks ownership, not namespace
 * translation (covered by socket_accept_allocation's real identity tree). */
static void unix_peer_identity(void)
{
    kernel_socket_network_initialize();
    struct kernel_socket *a=NULL,*b=NULL;
    struct kernel_socket_peercred cred={0};
    CHECK(!remote_task && model_pid.references==1);
    remote_task=(void *)&test_context;
    CHECK(!kernel_socket_pair(&test_heap,SOCKET_STREAM,&a,&b));
    remote_task=NULL;
    CHECK(model_pid.references==3 && a->peercred.pid==&model_pid && b->peercred.pid==&model_pid);
    CHECK(!kernel_socket_peercred(a,&cred) && cred.pid==(int32_t)model_pid.number &&
        cred.uid==model_credentials.euid && cred.gid==model_credentials.egid);
    kernel_socket_destroy(a);
    CHECK(model_pid.references==2 && !kernel_socket_peercred(b,&cred) && cred.pid==(int32_t)model_pid.number);
    kernel_socket_destroy(b);
    CHECK(model_pid.references==1 && !heap_live);
    puts("PASS UNIX peer identity: two snapshot references survive creator context and independent closes return both owners");
}

#if BOAROS_USER_SMP
static struct kernel_socket *retirement_socket;
static struct kernel_socket_read_request *retirement_request;

static void parallel_receive_payload_free(struct pbuf *payload)
{
    CHECK(payload && !protocol_current_owner() && !current_tcp_owner());
    CHECK(arch_interrupt_is_enabled() && retirement_socket->read_request==retirement_request);
    CHECK(retirement_request->pin==(void *)retirement_socket && !retirement_socket->retired_head);
    retired_payloads++;
}

static void parallel_receive_retirement(void)
{
    model_boot_cpus=2;
    kernel_socket_network_initialize();
    CHECK(boaros_lwip_parallel_enabled());
    unsigned work_locks=state_acquires;
    receive_capacity();
    CHECK(state_acquires==work_locks);
    struct kernel_socket *listener=NULL,*client=NULL,*socket=NULL;
    connected_pair(&listener,&client,&socket);
    unsigned saves=network_host_irq_saves;
    CHECK(!kernel_socket_filter_get(socket) && network_host_irq_saves==saves);
    raw_filter_test.references=1;
    CHECK(!kernel_socket_filter_set(socket,(void *)&raw_filter_test));
    struct kernel_bpf_program *program=kernel_socket_filter_get(socket);
    CHECK(program==(void *)&raw_filter_test && raw_filter_test.references==2);
    CHECK(!kernel_socket_filter_set(socket,NULL) && raw_filter_test.references==1);
    kernel_bpf_program_put(program);
    CHECK(!raw_filter_test.references);
    struct kernel_open_file_description *pin=(void *)socket;
    struct kernel_socket_read_request request={0};
    struct pbuf_custom custom={.custom_free_function=parallel_receive_payload_free};
    unsigned char input[]={'l','o','a','n'},output[sizeof(input)];
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct pbuf *payload=pbuf_alloced_custom(PBUF_RAW,sizeof(input),PBUF_REF,&custom,input,sizeof(input));
    CHECK(payload);
    socket->tcp->rcv_wnd-=sizeof(input);
    heap_fail_after=1;
    CHECK(tcp_data_received(socket,socket->tcp,payload,ERR_OK)==ERR_OK);
    CHECK(!heap_fail_after && !socket->receive_retry && !receive_wait.head);
    kernel_socket_protocol_leave(&scope);

    struct kernel_socket_message peek={.flags=KERNEL_SOCKET_MSG_PEEK};
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(input),0,&peek)==sizeof(input));
    kernel_socket_copy_read(&request,0,output,sizeof(output));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(output));
    CHECK(!retired_payloads && socket->packets_head && !memcmp(output,input,sizeof(input)));

    retirement_socket=socket;
    retirement_request=&request;
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(input),0,NULL)==sizeof(input));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(input));
    CHECK(retired_payloads==1 && !socket->retired_head && !socket->packets_head &&
        !socket->read_request && pin==(void *)socket);
    CHECK(socket->receive_credit==sizeof(input));
    kernel_socket_protocol_enter(&scope);
    retire_received(socket);
    CHECK(!socket->receive_credit);
    tcp_abort(client->tcp);
    if (socket->tcp) tcp_abort(socket->tcp);
    kernel_socket_protocol_leave(&scope);
    kernel_socket_destroy(socket);
    kernel_socket_destroy(client);
    kernel_socket_destroy(listener);
    for (unsigned i=0;i<8 && loopback_pending;i++)
        (void)kernel_socket_service_pending((struct kernel_socket_service_budget){8,8,1});
    CHECK(!heap_live);

    socket=NULL;
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&socket));
    struct kernel_socket_address local={.family=KERNEL_SOCKET_AF_INET,.bytes={127,0,0,1}};
    CHECK(!kernel_socket_bind(socket,&local) && !kernel_socket_getname(socket,&local));
    CHECK(!kernel_socket_connect(socket,&local,0));
    CHECK(write_buffer(socket,input,sizeof(input),0)==sizeof(input));
    CHECK(socket->packets_head && socket->packets_head->loopback);
    pin=(void *)socket;
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(input),0,NULL)==sizeof(input));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(input) && !socket->retired_head);

    ip_addr_t source; IP_ADDR4(&source,10,77,0,1);
    for (unsigned mode = 0; mode < 3; mode++) {
        unsigned shared = mode == 2;
        struct virtio_net_device device = {.loaned=1, .rx_count=mode == 0};
        struct network_rx loan = {.custom.custom_free_function=rx_free, .device=&device, .buffer=1};
        kernel_socket_protocol_enter(&scope);
        payload = pbuf_alloced_custom(PBUF_RAW, sizeof(input), PBUF_REF, &loan.custom, input, sizeof(input));
        CHECK(payload);
        if (shared) pbuf_ref(payload);
        udp_received(socket,socket->udp,payload,&source,18000);
        kernel_socket_protocol_leave(&scope);
        CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(input),0,NULL)==sizeof(input));
        kernel_socket_copy_read(&request,0,output,sizeof(output));
        CHECK(kernel_socket_finish_read(&request,0)==sizeof(input) && !memcmp(input,output,sizeof(input)));
        CHECK(device.loaned==shared && !!socket->retired_head==(int)shared);
        if (shared) {
            kernel_socket_protocol_enter(&scope);
            retire_received(socket);
            kernel_socket_protocol_leave(&scope);
            CHECK(device.loaned==1 && pbuf_free(payload)==1);
        }
        CHECK(!device.loaned && !socket->retired_head);
        if (mode == 0) CHECK(device.rx_count == 2);
    }
    struct pbuf_custom last={.custom_free_function=retired_payload_free};
    unsigned char last_input[]={'t','a','i','l'};
    kernel_socket_protocol_enter(&scope);
    payload=pbuf_alloced_custom(PBUF_RAW,sizeof(input),PBUF_REF,&custom,input,sizeof(input));
    CHECK(payload);
    udp_received(socket,socket->udp,payload,&source,18000);
    payload=pbuf_alloced_custom(PBUF_RAW,sizeof(last_input),PBUF_REF,&last,last_input,sizeof(last_input));
    CHECK(payload);
    udp_received(socket,socket->udp,payload,&source,18000);
    kernel_socket_protocol_leave(&scope);
    CHECK(socket->packets_head && !socket->packets_head->loopback);
    retirement_socket=socket;
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(input),0,NULL)==sizeof(input));
    kernel_socket_copy_read(&request,0,output,sizeof(output));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(input) && !socket->retired_head);
    CHECK(retired_payloads==2 && !memcmp(output,input,sizeof(input)));
    CHECK(kernel_socket_reserve_read(socket,NULL,&request,&pin,sizeof(last_input),0,NULL)==sizeof(last_input));
    kernel_socket_copy_read(&request,0,output,sizeof(output));
    CHECK(kernel_socket_finish_read(&request,0)==sizeof(last_input) && socket->retired_head);
    CHECK(retired_payloads==2 && !memcmp(output,last_input,sizeof(last_input)));
    kernel_socket_destroy(socket);
    CHECK(retired_payloads==3 && !heap_live);
    puts("PASS TCP and queued UDP return buffers locally; the final external datagram retires once");
}

static struct kernel_socket *wire_endpoint;
static struct kernel_wait_node wire_stop_waiter;
static unsigned wire_stop_wakes;
static jmp_buf wire_cancelled;
static struct kernel_open_file_description *wire_cancel_pin;

static void wire_cancel_copy(void)
{
    CHECK(wire_read_pin && wire_read_pin->packet && udp_wire_reads_pending());
    kernel_socket_abort_read(wire_read_pin);
    longjmp(wire_cancelled,1);
}

static int udp_wire_peer(void *context, const struct kernel_socket_address *peer)
{
    CHECK(wire_read_pin && !wire_read_pin->packet && !wire_endpoint->read_request);
    CHECK(peer->family == KERNEL_SOCKET_AF_INET && peer->port == 18001);
    ++*(unsigned *)context;
    return 0;
}

static void wire_check_peer(void)
{
    wire_copy_check = NULL;
    struct kernel_socket_read_request *first = wire_read_pin;
    CHECK(first && first->packet && !wire_endpoint->read_request && udp_wire_reads_pending());
    CHECK(wire_endpoint->rx_bytes == 4);
    wire_read_pin = NULL;
    struct kernel_open_file_description *second = (void *)wire_endpoint;
    char byte = 0;
    int64_t result = 0;
    unsigned peers = 0;
    CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&second,(void *)wire_endpoint,
        (uintptr_t)&byte,1,KERNEL_SOCKET_MSG_TRUNC,udp_wire_peer,&peers,&result));
    CHECK(second == (void *)wire_endpoint && result == 4 && byte == 'b' && peers == 1);
    CHECK(!wire_read_pin && !wire_endpoint->rx_bytes && udp_wire_reads_pending());
    wire_read_pin = first;
    /* The stop consumer can observe the first read only through its real
     * payload borrow. Returning it must notify even with an empty endpoint. */
    __atomic_fetch_or(&udp_wire_copies[first->udp_wire_cpu-1].state,UDP_WIRE_DRAINING,
                      __ATOMIC_ACQ_REL);
}

static void parallel_udp_wire_read(void)
{
    kernel_socket_network_initialize();
    struct kernel_wait_queue work;
    kernel_wait_queue_init(&work);
    kernel_wait_node_init_callback(&wire_stop_waiter,tcp_quota_wakeup,&wire_stop_wakes);
    kernel_wait_queue_add(&work,&wire_stop_waiter);
    kernel_socket_network_hooks(&work,NULL,NULL,NULL);
    CHECK(!kernel_socket_create(&test_heap,KERNEL_SOCKET_AF_INET,SOCKET_DGRAM,0,&wire_endpoint));
    static struct virtio_net_device devices[2] = {{.loaned=1},{.loaned=1}};
    struct network_rx loans[2] = {
        {.custom.custom_free_function=rx_free,.device=&devices[0],.buffer=1},
        {.custom.custom_free_function=rx_free,.device=&devices[1],.buffer=1},
    };
    char body[2][4] = {{'a','r','s','t'},{'b','r','s','t'}};
    ip_addr_t source;
    IP_ADDR4(&source,10,77,0,1);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    for (unsigned i = 0; i < 2; i++) {
        struct pbuf *payload = pbuf_alloced_custom(PBUF_RAW,sizeof(body[i]),PBUF_REF,
            &loans[i].custom,body[i],sizeof(body[i]));
        CHECK(payload);
        udp_received(wire_endpoint,wire_endpoint->udp,payload,&source,(u16_t)(18000+i));
    }
    kernel_socket_protocol_leave(&scope);
    remote_task = (void *)&test_context;
    wire_copy_check = wire_check_peer;
    struct kernel_open_file_description *pin = (void *)wire_endpoint;
    char output[4];
    int64_t result = 0;
    CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&pin,(void *)wire_endpoint,
        (uintptr_t)output,sizeof(output),0,NULL,NULL,&result));
    CHECK(pin == (void *)wire_endpoint && result == 4 && !memcmp(output,body[0],4));
    CHECK(!wire_read_pin && !udp_wire_reads_pending() && wire_stop_wakes == 1);
    CHECK(!devices[0].loaned && !devices[1].loaned);

    kernel_socket_network_hooks(&work,NULL,NULL,NULL);
    kernel_socket_protocol_enter(&scope);
    devices[0].loaned = 1;
    struct pbuf *payload = pbuf_alloced_custom(PBUF_RAW,sizeof(body[0]),PBUF_REF,
        &loans[0].custom,body[0],sizeof(body[0]));
    CHECK(payload);
    udp_received(wire_endpoint,wire_endpoint->udp,payload,&source,18000);
    kernel_socket_protocol_leave(&scope);
    user_remaining = 2;
    unsigned peers = 0;
    CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&pin,(void *)wire_endpoint,
        (uintptr_t)output,sizeof(output),0,udp_wire_peer,&peers,&result));
    user_remaining = SIZE_MAX;
    CHECK(result == -KERNEL_EFAULT && !peers && !wire_read_pin &&
        !devices[0].loaned && !wire_endpoint->rx_bytes);
    CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&pin,(void *)wire_endpoint,
        (uintptr_t)output,sizeof(output),KERNEL_SOCKET_MSG_DONTWAIT,NULL,NULL,&result));
    CHECK(result == -KERNEL_EAGAIN && !model_flag_reads);
    struct kernel_open_file_description *file = model_socket_file_create(wire_endpoint);
    for (unsigned closed = 0; closed < 2; closed++) {
        wire_endpoint->read_closed = closed;
        model_socket_file(file)->flags = 0;
        CHECK(!kernel_socket_try_recv_udp_wire(wire_endpoint,&file,(void *)wire_endpoint,
            (uintptr_t)output,sizeof(output),0,NULL,NULL,&result));
        model_socket_file(file)->flags = KERNEL_FILES_O_NONBLOCK;
        CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&file,(void *)wire_endpoint,
            (uintptr_t)output,sizeof(output),0,NULL,NULL,&result) && result == -KERNEL_EAGAIN);
    }
    wire_endpoint->read_closed = 0;
    CHECK(model_flag_reads == 4);
    kernel_socket_protocol_enter(&scope);
    devices[0].loaned = 1;
    payload = pbuf_alloced_custom(PBUF_RAW,sizeof(body[0]),PBUF_REF,
        &loans[0].custom,body[0],sizeof(body[0]));
    CHECK(payload);
    udp_received(wire_endpoint,wire_endpoint->udp,payload,&source,18000);
    kernel_socket_protocol_leave(&scope);
    struct kernel_socket_read_request active = {0};
    wire_endpoint->read_request = &active;
    CHECK(kernel_socket_try_recv_udp_wire(wire_endpoint,&file,(void *)wire_endpoint,
        (uintptr_t)output,sizeof(output),0,NULL,NULL,&result) && result == -KERNEL_EAGAIN &&
        wire_endpoint->rx_bytes == sizeof(body[0]));
    model_socket_file(file)->flags = 0;
    CHECK(!kernel_socket_try_recv_udp_wire(wire_endpoint,&file,(void *)wire_endpoint,
        (uintptr_t)output,sizeof(output),0,NULL,NULL,&result));
    wire_endpoint->read_request = NULL;
    CHECK(!kernel_open_file_acquire(file));
    wire_cancel_pin = file;
    wire_copy_check = wire_cancel_copy;
    if (!setjmp(wire_cancelled)) {
        kernel_socket_try_recv_udp_wire(wire_endpoint,&wire_cancel_pin,(void *)wire_endpoint,
            (uintptr_t)output,sizeof(output),0,NULL,NULL,&result);
        abort();
    }
    wire_copy_check = NULL;
    CHECK(!wire_cancel_pin && !wire_read_pin && !devices[0].loaned &&
        !udp_wire_reads_pending() && kernel_open_file_references(file) == 1 &&
        model_flag_reads == 6);
    remote_task = NULL;
    CHECK(!kernel_wait_node_remove_sync(&wire_stop_waiter));
    kernel_socket_network_hooks(NULL,NULL,NULL,NULL);
    CHECK(!kernel_open_file_release(&file));
    CHECK(!heap_live);
    puts("PASS wire UDP: independent reads, truncation, copy fault, cancellation, and final loan notification");
}

static void tcp_single_cpu_service(void)
{
    model_boot_cpus = 1;
    kernel_socket_network_initialize();
    struct kernel_socket_protocol_scope outer, nested;
    kernel_socket_protocol_enter(&outer);
    kernel_socket_protocol_enter(&nested);
    CHECK(outer.outer && !nested.outer && protocol_depth == 2);
    uint64_t route_generation = boaros_lwip_ipv4_path_generation();
    boaros_lwip_ipv4_path_changed();
    CHECK(boaros_lwip_ipv4_path_generation() != route_generation);
    kernel_socket_protocol_leave(&nested);
    kernel_socket_protocol_leave(&outer);
    CHECK(!protocol_depth && !protocol_current_owner() && !model_service_requests);
    puts("PASS single active CPU needs no socket service migration");
}
#endif

int main(int argc, char **argv)
{
    CHECK(argc == 2);
#if BOAROS_USER_SMP
    for (unsigned i=0;i<BOAROS_MAX_CPUS-1;i++) CHECK(!pthread_mutex_init(&model_tcp_mutex[i],NULL));
#endif
    CHECK(kernel_pid_allocator_init(&model_pid_numbers,model_pid_bitmap,1024)==KERNEL_PID_STATUS_OK);
    CHECK(kernel_pid_publish(&model_pid_registry,&model_pid)==KERNEL_PID_STATUS_OK);
    if (!strcmp(argv[1], "unix-peer-identity")) unix_peer_identity();
    else if (!strcmp(argv[1], "raw-icmp-owner")) raw_icmp_owner();
    else if (!strcmp(argv[1], "raw-icmp-close")) raw_icmp_close();
    else if (!strcmp(argv[1], "ipv6-prepare-withdraw")) ipv6_prepare_withdraw();
    else if (!strcmp(argv[1], "ipv6-global")) ipv6_global();
    else if (!strcmp(argv[1], "ipv6-source-prefix")) ipv6_source_prefix();
    else if (!strcmp(argv[1], "ipv6-linklocal")) ipv6_linklocal();
    else if (!strcmp(argv[1], "ipv6-ra")) ipv6_ra();
    else if (!strcmp(argv[1], "ipv6-mld")) ipv6_mld();
    else if (!strcmp(argv[1], "ipv4-options")) ipv4_options();
    else if (!strcmp(argv[1], "ipv4-igmp")) ipv4_igmp();
    else if (!strcmp(argv[1], "packet-tap")) packet_tap_contract();
    else if (!strcmp(argv[1], "packet-ring")) packet_ring_contract();
    else if (!strcmp(argv[1], "async-events")) async_events();
    else if (!strcmp(argv[1], "unix-seq-records")) unix_seqpacket_records();
    else if (!strcmp(argv[1], "veth-ipv4-fragments")) veth_ipv4_fragments();
    else if (!strcmp(argv[1], "ipv4-route")) ipv4_route_output();
    else if (!strcmp(argv[1], "ipv4-redirect")) ipv4_redirect_output();
    else if (!strcmp(argv[1], "internet-checksum")) internet_checksum();
    else if (!strcmp(argv[1], "tcp-close-capacity-retry")) {
        tcp_close_capacity_retry(0);
        tcp_close_capacity_retry(1);
    }
    else if (!strcmp(argv[1], "tcp-passive-capacity-retry")) {
        tcp_passive_capacity_retry(0);
        tcp_passive_capacity_retry(1);
    }
    else if (!strcmp(argv[1], "tcp-loopback-checksum")) tcp_loopback_checksum();
    else if (!strcmp(argv[1], "tcp-nonblocking-connect")) tcp_nonblocking_connect();
    else if (!strcmp(argv[1], "serial-loopback-credit")) serial_loopback_receive_credit();
    else if (!strcmp(argv[1], "serial-loopback-window-storage")) serial_loopback_window_storage();
    else if (!strcmp(argv[1], "serial-tcp-credit")) serial_tcp_receive_credit();
    else if (!strcmp(argv[1], "tcp-ack-batch")) tcp_ack_receive_batch();
    else if (!strcmp(argv[1], "tcp-loopback-ack-batch")) tcp_loopback_ack_receive_batch();
    else if (!strcmp(argv[1], "tcp-serial-train")) tcp_receive_train_contract(0);
    else if (!strcmp(argv[1], "tcp-loopback-train")) tcp_loopback_train_contract();
#if BOAROS_USER_SMP
    else if (!strcmp(argv[1], "tcp-single-cpu-service")) tcp_single_cpu_service();
    else if (!strcmp(argv[1], "tcp-shard-receive-before-wait")) tcp_shard_receive_before_wait();
    else if (!strcmp(argv[1], "tcp-shard-local-send")) tcp_shard_local_send();
    else if (!strcmp(argv[1], "tcp-shard-wire")) tcp_shard_wire(1);
    else if (!strcmp(argv[1], "tcp-syn-clock-wrap")) tcp_shard_wire(0);
    else if (!strcmp(argv[1], "tcp-shard-caller")) tcp_shard_caller();
    else if (!strcmp(argv[1], "tcp-timewait-order")) tcp_timewait_order();
    else if (!strcmp(argv[1], "tcp-timewait-reopen")) tcp_timewait_reopen();
    else if (!strcmp(argv[1], "tcp-owner-lookup")) tcp_owner_lookup();
    else if (!strcmp(argv[1], "tcp-owner-train")) tcp_receive_train_contract(1);
    else if (!strcmp(argv[1], "tcp-owner-placement")) tcp_owner_placement();
    else if (!strcmp(argv[1], "tcp-physical-submit")) tcp_physical_submit_contract();
    else if (!strcmp(argv[1], "tcp-resolved-output")) tcp_resolved_output_contract(0);
    else if (!strcmp(argv[1], "tcp-serial-resolved-output")) tcp_resolved_output_contract(1);
    else if (!strcmp(argv[1], "udp-caller-submit")) udp_caller_submit();
    else if (!strcmp(argv[1], "udp-caller-stop")) remote_protocol_request(3);
    else if (!strcmp(argv[1], "parallel-receive-reset")) tcp_reset_receive_retry();
#endif
    else if (!strcmp(argv[1], "tcp-cork")) tcp_cork_contract();
    else if (!strcmp(argv[1], "tcp-receive-before-wait")) tcp_receive_before_wait_contract();
    else if (!strcmp(argv[1], "tcp-more")) tcp_more_contract();
    else if (!strcmp(argv[1], "tcp-detached")) tcp_detached_copy();
    else if (!strcmp(argv[1], "tcp-reset-receive-retry")) tcp_reset_receive_retry();
    else if (!strcmp(argv[1], "ipv4-address-shutdown")) ipv4_address_shutdown();
    else if (!strcmp(argv[1], "unix-seq-control")) unix_seqpacket_control();
    else if (!strcmp(argv[1], "unix-seq-reservation")) unix_seqpacket_reservation();
    else if (!strcmp(argv[1], "unix-seq-pending-control")) unix_seqpacket_pending_control();
    else if (!strcmp(argv[1], "unix-late-source")) unix_late_source();
    else if (!strcmp(argv[1], "unix-pending-reset")) unix_pending_reset();
    else if (!strcmp(argv[1], "unix-control-cleanup")) unix_control_cleanup_failure();
    else if (!strcmp(argv[1], "unix-control-owner")) unix_control_owners();
    else if (!strcmp(argv[1], "unix-write-notify")) unix_write_completion_notifications();
    else if (!strcmp(argv[1], "unix-stream-state")) unix_stream_receive_state();
    else if (!strcmp(argv[1], "unix-space-topology")) unix_space_topology();
    else if (!strcmp(argv[1], "unix-shutdown-state")) unix_shutdown_states();
    else if (!strcmp(argv[1], "unix-dgram-shutdown")) unix_datagram_read_shutdown();
    else if (!strcmp(argv[1], "unix-dgram-reconnect")) unix_datagram_reconnect_receive();
    else if (!strcmp(argv[1], "unix-listener-lookup-close")) unix_listener_lookup_close();
    else if (!strcmp(argv[1], "unix-peer-queued")) unix_stream_peer_after_close(1);
    else if (!strcmp(argv[1], "unix-peer-accepted")) unix_stream_peer_after_close(0);
    else if (!strcmp(argv[1], "unix-autobind-collision")) unix_autobind_collision();
    else if (!strcmp(argv[1], "unix-names")) unix_named_endpoints();
    else if (!strcmp(argv[1], "notify-stop")) notification_stop_lifetime();
    else if (!strcmp(argv[1], "stop-wait")) stopped_wait_notification();
    else if (!strcmp(argv[1], "remote-protocol")) remote_protocol_request(0);
    else if (!strcmp(argv[1], "queued-completion")) queued_completion_before_output();
    else if (!strcmp(argv[1], "remote-direct")) remote_protocol_request(10);
    else if (!strcmp(argv[1], "remote-batch")) remote_protocol_request(5);
    else if (!strcmp(argv[1], "remote-batch-ack")) remote_protocol_request(7);
    else if (!strcmp(argv[1], "remote-batch-writers")) remote_protocol_request(9);
    else if (!strcmp(argv[1], "remote-turn")) remote_protocol_request(6);
    else if (!strcmp(argv[1], "remote-quota-notify")) remote_protocol_request(8);
    else if (!strcmp(argv[1], "remote-udp")) remote_protocol_request(1);
    else if (!strcmp(argv[1], "remote-udp-fault")) remote_protocol_request(2);
    else if (!strcmp(argv[1], "remote-udp-stop")) remote_protocol_request(3);
    else if (!strcmp(argv[1], "remote-copy-stop")) remote_protocol_request(4);
    else if (!strcmp(argv[1], "concurrent-reservation")) {concurrent_reservation();return 0;}
    else if (!strcmp(argv[1], "protocol-owner")) { protocol_ownership(); return 0; }
    else if (!strcmp(argv[1], "endpoint-owner")) endpoint_ownership();
#if BOAROS_USER_SMP
    else if (!strcmp(argv[1], "parallel-receive-retire")) parallel_receive_retirement();
    else if (!strcmp(argv[1], "parallel-udp-wire-read")) parallel_udp_wire_read();
#endif
    else if (!strcmp(argv[1], "receive-chains")) receive_packet_chains();
    else if (!strcmp(argv[1], "receive-prefix")) receive_prefix();
    else if (!strcmp(argv[1], "protocol-transaction")) protocol_transaction();
    else if (!strcmp(argv[1], "nodelay")) nodelay_pending(0);
    else if (!strcmp(argv[1], "minshall")) minshall_send();
    else if (!strcmp(argv[1], "nodelay-capacity")) nodelay_pending(1);
    else if (!strcmp(argv[1], "tcp-input-output")) nodelay_pending(2);
    else if (!strcmp(argv[1], "unix-payload")) unix_final_payload();
    else if (!strcmp(argv[1], "unix-packet-boundary")) unix_stream_packet_boundary();
    else if (!strcmp(argv[1], "receive-payload")) receive_payload();
    else if (!strcmp(argv[1], "udp-payload")) udp_final_payload();
    else if (!strcmp(argv[1], "loopback-work")) loopback_work();
    else if (!strcmp(argv[1], "raw-tcp-ingress")) raw_tcp_ingress();
    else if (!strcmp(argv[1], "unix-sender")) unix_sender_owner();
    else if (!strcmp(argv[1], "tcp-batch")) copy_capacity(0,1);
    else if (!strcmp(argv[1], "tcp-quota-notify")) tcp_quota_notifications();
    else if (!strcmp(argv[1], "tcp-adaptive-send")) tcp_adaptive_send();
    else if (!strcmp(argv[1], "tcp-buffer-limits")) tcp_buffer_limits();
    else if (!strcmp(argv[1], "tcp-readiness-direction")) tcp_readiness_direction();
    else if (!strcmp(argv[1], "pool-release-owner")) pool_release_owner();
    else if (!strcmp(argv[1], "tcp-batch-last")) copy_capacity(0,2);
    else if (!strcmp(argv[1], "tcp-batch-abort")) copy_capacity(0,3);
    else if (!strcmp(argv[1], "tcp-batch-error")) copy_capacity(0,4);
    else if (!strcmp(argv[1], "copy-indirect")) copy_capacity(1,0);
    else if (!strcmp(argv[1], "copy-ineligible")) copy_capacity(0,0);
    else if (!strcmp(argv[1], "timewait-capacity")) timewait_owner(0);
    else if (!strcmp(argv[1], "timewait-timer")) timewait_owner(1);
    else if (!strcmp(argv[1], "controls")) { tcp_ephemeral_ports(); timewait_owner(2); raw_owner_control(); }
    else return 2;
    CHECK(!test_context.allocation_depth && !protocol_depth);
    CHECK(!heap_live && !tcp_active_pcbs && !tcp_tw_pcbs && !tcp_listen_pcbs.pcbs);
    CHECK(!lwip_stats.memp[MEMP_TCP_PCB]->used && !lwip_stats.memp[MEMP_TCP_PCB_LISTEN]->used &&
          !lwip_stats.memp[MEMP_TCP_SEG]->used && !lwip_stats.mem.used);
    CHECK(model_pid.references==1 && model_uid_account.references==1 && !model_uid_account.unix_inflight);
    kernel_pid_put(&model_pid);CHECK(kernel_pid_take_retired(&model_pid_registry)==&model_pid && !model_pid_numbers.allocated);
    return 0;
}
