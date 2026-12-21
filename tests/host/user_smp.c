/* 实际换栈由客户机验证；本测试直接使用生产资格索引及执行owner交接。 */
#define main controlled_smp_main
#define SMP_TEST_USE_LIFETIME
#include "smp_sched.c"
#undef main
#include <arch/timer.h>
#include <kernel/posix_timer.h>
#include <kernel/time.h>
#include <string.h>
/* This scheduler/standard-signal model has no active timerfd. */
uint64_t kernel_timer_fd_next;
static uint64_t wall_deadline;
uint64_t kernel_posix_timer_deadline(void) { return wall_deadline; }

struct seccomp_listener;
void seccomp_listener_drop_filter(struct seccomp_listener *listener)
{
    (void)listener;
    __builtin_trap();
}

#ifdef SOCKET_PROTOCOL_CASES
#include "../../net/socket.c"
unsigned boaros_lwip_parallel;
struct kernel_raw_rwlock boaros_lwip_udp_index_lock = {
    .writer = { .rank = KERNEL_RAW_RANK_CACHE_INDEX, .initialized = KERNEL_RAW_INITIALIZED }
};
void boaros_lwip_ip_init(unsigned cpus) { assert(cpus==2); }
void boaros_lwip_ip_lock_shared(struct kernel_lock_guard *guard)
{ (void)guard; assert(!"COPY must not acquire IP qualification"); }
void boaros_lwip_ip_unlock(struct kernel_lock_guard *guard)
{ (void)guard; assert(!"unexpected IP qualification"); }
/* Unrelated protocol branches are linked through the same dispatcher. */
#define UNUSED_SOCKET_API(result, name, ...) result name(__VA_ARGS__) { __builtin_trap(); }
UNUSED_SOCKET_API(struct kernel_vfs_mount *, kernel_vfs_path_mount, const struct kernel_vfs_path *)
UNUSED_SOCKET_API(uint64_t, kernel_vfs_path_inode, const struct kernel_vfs_path *)
UNUSED_SOCKET_API(int, kernel_vfs_path_release, struct kernel_vfs_path **)
UNUSED_SOCKET_API(struct kernel_socket *, kernel_open_file_socket, struct kernel_open_file_description *)
UNUSED_SOCKET_API(enum kernel_open_file_status, kernel_open_file_release, struct kernel_open_file_description **)
UNUSED_SOCKET_API(void, tcp_recved, struct tcp_pcb *, u16_t)
UNUSED_SOCKET_API(void, tcp_set_receive_limit, struct tcp_pcb *, u32_t)
UNUSED_SOCKET_API(void, boaros_lwip_tcp_set_send_limit, struct tcp_pcb *, u32_t)
UNUSED_SOCKET_API(err_t, boaros_lwip_tcp_writev32, struct tcp_pcb *,
    const struct kernel_socket_write_segment *, unsigned, u32_t, u8_t, u32_t *)
UNUSED_SOCKET_API(err_t, boaros_lwip_tcp_preparev, const struct kernel_socket_write_segment *,
    unsigned, u16_t, u16_t, struct tcp_seg **)
UNUSED_SOCKET_API(err_t, boaros_lwip_tcp_preparev_flags, const struct kernel_socket_write_segment *,
    unsigned, u32_t, u16_t, int, struct tcp_seg **)
UNUSED_SOCKET_API(err_t, boaros_lwip_tcp_publishv, struct tcp_pcb *, struct tcp_seg **,
    u16_t, u8_t, u16_t *)
UNUSED_SOCKET_API(err_t, boaros_lwip_tcp_publishv32, struct tcp_pcb *, struct tcp_seg **,
    u32_t, u8_t, u32_t *)
UNUSED_SOCKET_API(void, tcp_segs_free, struct tcp_seg *)
UNUSED_SOCKET_API(err_t, tcp_process_refused_data, struct tcp_pcb *)
UNUSED_SOCKET_API(void, tcp_abort, struct tcp_pcb *)
UNUSED_SOCKET_API(err_t, tcp_close, struct tcp_pcb *)
UNUSED_SOCKET_API(void, tcp_arg, struct tcp_pcb *, void *)
UNUSED_SOCKET_API(void, tcp_accept, struct tcp_pcb *, tcp_accept_fn)
UNUSED_SOCKET_API(void, tcp_err, struct tcp_pcb *, tcp_err_fn)
UNUSED_SOCKET_API(void, tcp_recv, struct tcp_pcb *, tcp_recv_fn)
UNUSED_SOCKET_API(void, tcp_sent, struct tcp_pcb *, tcp_sent_fn)
UNUSED_SOCKET_API(void, tcp_poll, struct tcp_pcb *, tcp_poll_fn, u8_t)
UNUSED_SOCKET_API(void, udp_remove, struct udp_pcb *)
UNUSED_SOCKET_API(struct udp_pcb *, boaros_lwip_udp4_local_target_ro, struct netif *,
    const struct ip_addr *, const struct ip_addr *, uint16_t, uint16_t)
UNUSED_SOCKET_API(err_t, udp_send, struct udp_pcb *, struct pbuf *)
UNUSED_SOCKET_API(err_t, udp_sendto, struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t)
UNUSED_SOCKET_API(struct pbuf *, pbuf_alloc, pbuf_layer, u16_t, pbuf_type)
UNUSED_SOCKET_API(void, pbuf_realloc, struct pbuf *, u16_t)
UNUSED_SOCKET_API(u16_t, pbuf_copy_partial, const struct pbuf *, void *, u16_t, u16_t)
UNUSED_SOCKET_API(void, kernel_bpf_program_get, struct kernel_bpf_program *)
UNUSED_SOCKET_API(void, kernel_bpf_program_put, struct kernel_bpf_program *)
UNUSED_SOCKET_API(uint32_t, kernel_bpf_filter, struct kernel_bpf_program *, const struct kernel_bpf_packet *)
UNUSED_SOCKET_API(u32_t, sys_now, void)
UNUSED_SOCKET_API(u32_t, sys_timeouts_sleeptime, void)
UNUSED_SOCKET_API(unsigned, sys_check_timeouts_budget, unsigned)
UNUSED_SOCKET_API(unsigned, netif_poll_budget, struct netif *, unsigned)
UNUSED_SOCKET_API(u16_t, boaros_ipv4_cached_mtu, struct netif *, const ip4_addr_t *, int *)
UNUSED_SOCKET_API(void, boaros_ipv4_path_resolve, struct boaros_ipv4_path *, struct netif *, const ip4_addr_t *, const ip4_addr_t *, u8_t, u8_t, u8_t)
UNUSED_SOCKET_API(int, boaros_lwip_ip4_raw_header_output, struct pbuf *, const struct ip4_addr *, const struct ip4_addr *, struct netif *, int)
UNUSED_SOCKET_API(int, boaros_lwip_ip6_onlink, struct netif *,const struct ip6_addr *)
UNUSED_SOCKET_API(int, boaros_lwip_ip_try_lock, struct kernel_lock_guard *)
UNUSED_SOCKET_API(uint64_t, boaros_lwip_ipv4_path_generation, void)
UNUSED_SOCKET_API(int, boaros_lwip_raw_input_idle, void)
UNUSED_SOCKET_API(struct boaros_lwip_tcp_context *, boaros_lwip_tcp_context_lookup, void)
UNUSED_SOCKET_API(unsigned, boaros_lwip_tcp_cork_due, unsigned)
UNUSED_SOCKET_API(int, boaros_lwip_tcp_grow_receive_window, struct tcp_pcb *)
UNUSED_SOCKET_API(void, boaros_lwip_tcp_input_packet, struct pbuf *, struct netif *, const ip_addr_t *, const ip_addr_t *, const void *, u16_t , struct tcp_pcb **)
UNUSED_SOCKET_API(int, boaros_lwip_tcp_pool_output_pending, const struct tcp_pcb *)
UNUSED_SOCKET_API(void, boaros_lwip_tcp_push, struct tcp_pcb *)
UNUSED_SOCKET_API(unsigned, boaros_lwip_tcp_receive_train, struct pbuf *const *, unsigned, struct netif *, const ip_addr_t *, const ip_addr_t *, struct tcp_pcb **)
UNUSED_SOCKET_API(struct udp_pcb *, boaros_lwip_udp4_local_target, struct netif *, const struct ip_addr *, const struct ip_addr *, uint16_t, uint16_t)
UNUSED_SOCKET_API(void, boaros_lwip_udp_loopback_input, struct netif *, struct pbuf *)
UNUSED_SOCKET_API(struct netif *, boaros_netns_ip4_onlink, uint64_t,const ip4_addr_t *)
UNUSED_SOCKET_API(struct netif *, boaros_netns_ip4_route, uint64_t, const ip4_addr_t *)
UNUSED_SOCKET_API(struct netif *, boaros_netns_ip_route, uint64_t, const ip_addr_t *, const ip_addr_t *)
UNUSED_SOCKET_API(err_t, boaros_udp4_output_resolved, const struct boaros_udp4_path *, struct pbuf *, int)
UNUSED_SOCKET_API(err_t, etharp_output, struct netif *, struct pbuf *, const ip4_addr_t *)
UNUSED_SOCKET_API(err_t, igmp_leavegroup_netif, struct netif *, const ip4_addr_t *)
UNUSED_SOCKET_API(u8_t, ip4_addr_isbroadcast_u32, u32_t, const struct netif *)
UNUSED_SOCKET_API(const ip_addr_t *, ip6_select_source_address, struct netif *, const ip6_addr_t *)
UNUSED_SOCKET_API(enum kernel_heap_status, kernel_heap_allocate_nosleep, struct kernel_heap *,size_t,void **)
UNUSED_SOCKET_API(struct kernel_net_namespace *, kernel_netns_get, struct kernel_net_namespace *)
UNUSED_SOCKET_API(uint64_t, kernel_netns_id, const struct kernel_net_namespace *)
UNUSED_SOCKET_API(struct kernel_net_namespace *, kernel_netns_initial, void)
UNUSED_SOCKET_API(struct netif *, kernel_netns_interface, uint64_t, unsigned)
UNUSED_SOCKET_API(void, kernel_netns_put, struct kernel_net_namespace *)
UNUSED_SOCKET_API(int, kernel_veth_pending, void)
UNUSED_SOCKET_API(unsigned, kernel_veth_poll, unsigned)
UNUSED_SOCKET_API(err_t, mld6_leavegroup_netif_force, struct netif *, const ip6_addr_t *)
UNUSED_SOCKET_API(const ip6_addr_t *, nd6_default_gateway, struct netif *)
UNUSED_SOCKET_API(u16_t, nd6_get_destination_mtu, const ip6_addr_t *, struct netif *)
UNUSED_SOCKET_API(struct netif*, netif_get_by_index, u8_t)
UNUSED_SOCKET_API(struct netif*, netif_get_loopif, void)
UNUSED_SOCKET_API(void, packet_ring_destroy, struct packet_ring *)
UNUSED_SOCKET_API(void, raw_recv, struct raw_pcb *, raw_recv_fn, void *)
UNUSED_SOCKET_API(void, raw_remove, struct raw_pcb *)
UNUSED_SOCKET_API(err_t, raw_sendto_if_src, struct raw_pcb *, struct pbuf *, const ip_addr_t *, struct netif *, const ip_addr_t *)
UNUSED_SOCKET_API(err_t, udp_bind, struct udp_pcb *, const ip_addr_t *, u16_t)
UNUSED_SOCKET_API(err_t, udp_sendto_if_src, struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t, struct netif *, const ip_addr_t *)
#undef UNUSED_SOCKET_API
struct boaros_lwip_tcp_context boaros_lwip_tcp_default_context;
struct netif *netif_list;
void kernel_assert_service_context(void)
{ assert(!active->logical_id && (!active->current || !active->current->controlled)); }
static struct kernel_socket_protocol_scope shard_worker_scope;
static struct kernel_socket_write_request *shard_queued_writer;
static unsigned shard_copy_cpu, shard_copies, shard_drains, shard_outputs;
static char shard_order[4];
static struct tcp_seg shard_unsent;
static struct pbuf *shard_loop_source;
static struct pbuf shard_loop_clone;
static unsigned shard_forbid_route, shard_revoke_loop, shard_clone_freed;
u16_t boaros_lwip_tcp_detached_mss(const struct tcp_pcb *pcb) { return pcb->mss; }
u16_t lwip_htons(u16_t x) { return (u16_t)((x<<8)|(x>>8)); }
u8_t pbuf_free(struct pbuf *p)
{
    assert(p==&shard_loop_clone && shard_revoke_loop && !active->raw_locks);
    shard_clone_freed++;
    return 1;
}
struct pbuf *pbuf_clone_shared(pbuf_layer layer, struct pbuf *p, u16_t head)
{
    assert(layer==PBUF_RAW && p==shard_loop_source && head==TCP_HLEN && !active->raw_locks);
    if (shard_revoke_loop) {
        struct kernel_cpu *source=active;
        active=&cpus[0];
        fast_loopback_revoke(fast_loopback);
        active=source;
    }
    return &shard_loop_clone;
}

err_t boaros_lwip_tcp_writev(struct tcp_pcb *pcb, const struct kernel_socket_write_segment *segments,
    unsigned count, u16_t length, u8_t flags, u16_t *accepted)
{
    assert(active->logical_id==shard_copy_cpu && current_tcp_owner()==tcp_owner_at(1));
    assert(!protocol_current_owner() && !active->raw_locks && !tasks[0].user_service);
    assert(count==1 && segments[0].size==1 && length==1 && (flags&TCP_WRITE_FLAG_COPY));
    assert(shard_copies<sizeof(shard_order) && pcb->snd_buf);
    shard_order[shard_copies++]=*(const char *)segments[0].data;
    pcb->snd_buf--; pcb->unsent=&shard_unsent; *accepted=length;
    return ERR_OK;
}
err_t tcp_output(struct tcp_pcb *pcb)
{
    assert(active==&cpus[shard_copy_cpu] && current_tcp_owner()==tcp_owner_at(1));
    assert(!active->raw_locks && pcb->unsent==&shard_unsent);
    pcb->unsent=0; shard_outputs++;
    return ERR_OK;
}

static void shard_drain_queued_writer(void)
{
    struct kernel_socket_write_request *writer=shard_queued_writer;
    struct socket_tcp_owner *owner=tcp_owner_at(1);
    int held=shard_worker_scope.outer;
    uintptr_t irq=sync_test_irq;
    shard_queued_writer=0;
    assert(active==&cpus[0] && active->current==&tasks[0]);
    assert(!active->raw_locks && !current_tcp_owner() && !tasks[0].io_context.locks);
    assert(kernel_wait_record_phase(&tasks[0].wait)==KERNEL_WAIT_PREPARED);
    /* Release the endpoint guard before letting the delayed shard owner run. */
    active=&cpus[1]; sync_test_irq=1; shard_copy_cpu=1;
    if (!held) assert(tcp_owner_lock(&shard_worker_scope,owner,1));
    assert(service_ready_socket(2,&owner->ready,&shard_worker_scope)==(held?1U:2U));
    assert(!writer->queued);
    kernel_socket_protocol_leave(&shard_worker_scope);
    shard_worker_scope.outer=0;
    assert(!current_tcp_owner() && !active->raw_locks);
    active=&cpus[0]; sync_test_irq=irq;
    shard_drains++;
}

static void socket_shard_copy_cases(void)
{
    tasks[0].cpu_mask=1;
    assert(!kernel_scheduler_yield_current() && active==&cpus[0]);
    assert(cpus[1].current==&idles[1]);
    scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
    struct socket_tcp_owner *owner=tcp_owner_at(1);
    owner->index=1;
    kernel_raw_lock_init(&owner->ingress,KERNEL_RAW_RANK_OBJECT+1);
    kernel_mutex_init(&owner->mutex,26,(uintptr_t)&owner->mutex);
    kernel_wait_queue_init(&owner->work);
    tcp_owner_count=1; boaros_lwip_parallel=1;
    struct kernel_wait_queue work;
    kernel_wait_queue_init(&work); network_work_queue=&work;
    struct tcp_pcb pcb={.state=ESTABLISHED,.snd_buf=TCP_SND_BUF};
    struct kernel_socket socket={.tcp=&pcb,.domain=KERNEL_SOCKET_DOMAIN_INET,.type=SOCKET_STREAM,
        .connected=1,.tx_limit=TCP_SND_BUF,.tx_budget=TCP_SND_BUF,.tcp_cpu=1};
    kernel_raw_lock_init(&socket.endpoint_lock,KERNEL_RAW_RANK_OBJECT-1);
    kernel_wait_queue_init(&socket.wait);
    struct kernel_open_file_description *pin=(void *)&socket;
    for (unsigned mode=0; mode<3; mode++) {
        struct kernel_socket_write_request writer={.socket=&socket,.pin=pin,.reserved=1};
        struct kernel_socket_write_segment segment={"c",1};
        struct kernel_socket_write_request older={.socket=&socket,.pin=pin,.reserved=1,
            .segments=&segment,.segment_count=1,.operation=SOCKET_PROTOCOL_STREAM,.queued=1};
        socket.tx_reserved=1;
        if (mode) {
            uintptr_t irq=sync_test_irq;
            active=&cpus[1]; sync_test_irq=1;
            if (mode==1) assert(tcp_owner_lock(&shard_worker_scope,owner,1));
            else {
                tasks[1]=(struct kernel_task){.cpu=active,.state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
                active->current=&tasks[1];
                assert(!kernel_wait_prepare(0,0,0,&older.completion));
                active->current=&idles[1];
            }
            active=&cpus[0]; sync_test_irq=irq;
            if (mode==2) {
                SOCKET_STATE(state);
                socket.tx_reserved++;
                socket.writes_head=socket.writes_tail=&older;
                work_add_locked(&owner->ready,&socket,0);
            }
            shard_queued_writer=&writer;
        }
        shard_copy_cpu=0;
        assert(kernel_socket_stream_commit(&writer,"abd"+mode,1,0)==1);
        assert(shard_drains==mode && !shard_queued_writer && !writer.queued && !writer.segments &&
            !writer.reserved && !writer.completion.task && !socket.tx_reserved && !socket.writes_head &&
            !socket.writes_tail && !current_tcp_owner() && !tasks[0].io_context.locks);
        /* The active shard owner flushes before dropping the protocol lock. */
        assert(shard_outputs==mode+1 && !owner->ready.head && !socket.work_flags);
        if (mode==2) {
            uintptr_t irq=sync_test_irq;
            active=&cpus[1]; sync_test_irq=1; active->current=&tasks[1];
            assert(!older.queued && !older.reserved && !older.segments && older.result==1);
            assert(!kernel_wait_finish(&older.completion));
            active->current=&idles[1]; active=&cpus[0]; sync_test_irq=irq;
        }
    }
    assert(shard_copies==sizeof(shard_order));
    for (unsigned i=0;i<shard_copies;i++) assert(shard_order[i]=="abcd"[i]);
    assert(socket.tx_budget==TCP_SND_BUF-4 && pcb.snd_buf==TCP_SND_BUF-4);
    network_work_queue=0;
    puts("PASS TCP shard COPY: CPU0 copies and flushes under CPU1 owner; busy and FIFO fallback complete on CPU1");
}

static void socket_shard_loopback_case(void)
{
    struct socket_tcp_owner *owner=tcp_owner_at(1);
    struct kernel_socket_protocol_scope scope;
    assert(tcp_owner_lock(&scope,owner,1));
    struct tcp_pcb tx={.boaros_loopback=1,.boaros_owner=1,.local_port=11,.remote_port=22};
    struct tcp_pcb rx={.boaros_loopback=1,.boaros_owner=1,.local_port=22,.remote_port=11};
    ip_addr_set_ip4_u32(&tx.local_ip,PP_HTONL(UINT32_C(0x7f000001)));
    ip_addr_copy(tx.remote_ip,tx.local_ip);
    ip_addr_copy(rx.remote_ip,tx.local_ip);
    ip_addr_copy(rx.local_ip,tx.remote_ip);
    unsigned bucket=tcp_pcb_hash(&tx)%TCP_ROUTE_BUCKETS;
    tx.boaros_route_bucket=rx.boaros_route_bucket=bucket;
    owner->input_buckets[bucket]=&tx;
    tx.boaros_input_next=&rx;
    tcp_owner_active[1]=2;
    { KERNEL_RAW_SCOPE(route,&tcp_route_lock);
      tcp_routes[bucket]=&rx;
      tcp_link_loopback_peer(&tx,bucket);
      tx.boaros_route_next=&rx;
      tcp_routes[bucket]=&tx; }
    assert(tx.boaros_loopback_peer==&rx && rx.boaros_loopback_peer==&tx);
    struct netif loop={0};fast_loopback=&loop;fast_loopback_state=LOOPBACK_AVAILABLE;
    struct tcp_hdr header={.src=lwip_htons(11),.dest=lwip_htons(22)};
    TCPH_HDRLEN_FLAGS_SET(&header,5,TCP_ACK);
    struct pbuf packet={.payload=&header,.len=TCP_HLEN};
    shard_loop_source=&packet;shard_forbid_route=1;
    int result;
    assert(tcp_local_output(&tx,&packet,&loop,&tx.local_ip,&tx.remote_ip,&result) && result==ERR_OK);
    struct socket_tcp_input queued;
    assert(tcp_owner_take_input(owner,&queued,1) && queued.packet==&shard_loop_clone && queued.interface==&loop);
    shard_revoke_loop=1;
    assert(tcp_local_output(&tx,&packet,&loop,&tx.local_ip,&tx.remote_ip,&result) && result==ERR_RTE);
    assert(!owner->local_prefix && shard_clone_freed==1 && !tcp_owner_take_input(owner,&queued,1));
    shard_revoke_loop=0;
    fast_loopback_state|=LOOPBACK_AVAILABLE;
    shard_forbid_route=0;
    tcp_pcb_forget(&rx);
    assert(!tx.boaros_loopback_peer && !rx.boaros_loopback_peer && !rx.boaros_owner);
    assert(!tcp_local_output(&tx,&packet,&loop,&tx.local_ip,&tx.remote_ip,&result));
    tcp_pcb_forget(&tx);
    assert(!tcp_routes[bucket] && !owner->input_buckets[bucket] && !tcp_owner_active[1]);
    fast_loopback=0;fast_loopback_state=0;shard_loop_source=0;
    kernel_socket_protocol_leave(&scope);
    puts("PASS TCP paired loopback: independent ingress, shared view released after interface revoke, peer retirement");
}

static int protocol_preempt,protocol_try_failure;
int __real_kernel_rwlock_try_write(struct kernel_rwlock *,struct kernel_lock_guard *);
int __wrap_kernel_rwlock_try_write(struct kernel_rwlock *lock,struct kernel_lock_guard *guard)
{
    if (protocol_try_failure && lock==&protocol_mutex.lock) {
        protocol_try_failure=0;
        assert(tasks[0].user_service && active==&cpus[0]);
        return 0;
    }
    return __real_kernel_rwlock_try_write(lock,guard);
}
void __real_kernel_rwlock_write(struct kernel_rwlock *,struct kernel_lock_guard *);
void __wrap_kernel_rwlock_write(struct kernel_rwlock *lock,struct kernel_lock_guard *guard)
{
    if (protocol_preempt && lock==&protocol_mutex.lock) {
        protocol_preempt=0;
        /* mutex取得前的定时器交错；资格必须已发布，不能迁往用户CPU1。 */
        assert(!kernel_scheduler_yield_current());
        assert(active==&cpus[0] && active->current==&tasks[0] && tasks[0].user_service);
    }
    __real_kernel_rwlock_write(lock,guard);
}
static void socket_protocol_cases(void)
{
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      setup_task(0,1,0);tasks[0].arch.user_mode=1;
      assert(scheduler_select_next_locked(active,active->current,1)==&tasks[0]);
      kernel_wait_switch_finish_locked(&idles[0]);active->switch_previous=0; }
    tasks[0].cpu_mask=2;
    protocol_preempt=1;
    struct kernel_socket_protocol_scope outer,nested;
    kernel_socket_protocol_enter(&outer);
    assert(!protocol_preempt && tasks[0].user_service && protocol_depth==1);
    assert(!kernel_scheduler_yield_current() && active==&cpus[0] && tasks[0].user_service);
    kernel_socket_protocol_enter(&nested);
    assert(protocol_depth==2 && !nested.outer && tasks[0].user_service);
    kernel_socket_protocol_leave(&nested);
    assert(protocol_depth==1 && tasks[0].user_service);
    kernel_socket_protocol_leave(&outer);
    assert(!protocol_depth && !protocol_owner && !tasks[0].io_context.locks &&
        !tasks[0].io_context.allocation_depth && !tasks[0].user_service && active==&cpus[1]);
    puts("PASS socket protocol: qualification survives deterministic preemption and nested borrow; mutex/allocation/service owners returned");
    struct kernel_socket_protocol_scope missed;
    assert(!protocol_enter(&missed,1,1) && !tasks[0].user_service && !protocol_depth && !protocol_owner);
    tasks[0].cpu_mask=1;
    assert(!kernel_scheduler_yield_current() && active==&cpus[0]);
    int previously_local=!active->logical_id;
    tasks[0].cpu_mask=2;
    assert(!kernel_scheduler_yield_current() && active==&cpus[1]);
    /* 模拟旧local判断后抢占迁移：实际进入必须重查，不在CPU1运行协议。 */
    assert(previously_local && !protocol_enter(&missed,1,1) && !tasks[0].user_service);
    puts("PASS socket protocol: migration after local observation rejects inline entry without acquiring owners");
    tasks[0].cpu_mask=1;
    assert(!kernel_scheduler_yield_current() && active==&cpus[0]);
    tasks[0].cpu_mask=2;
    struct kernel_mm_user_pin pin={0};
    tasks[0].io_context.user_pins=&pin;
    protocol_try_failure=1;
    uintptr_t interrupts=sync_test_irq;
    assert(!protocol_enter(&missed,1,1) && !protocol_try_failure);
    assert(active==&cpus[1] && !tasks[0].user_service && !protocol_owner &&
        !protocol_depth && !tasks[0].io_context.locks && !tasks[0].io_context.allocation_depth &&
        tasks[0].io_context.user_pins==&pin && sync_test_irq==interrupts);
    tasks[0].cpu_mask=1;
    assert(!kernel_scheduler_yield_current() && active==&cpus[0]);
    tasks[0].cpu_mask=2;
    assert(protocol_enter(&outer,1,1) && tasks[0].user_service && active==&cpus[0]);
    kernel_socket_protocol_leave(&outer);
    assert(active==&cpus[1] && tasks[0].io_context.user_pins==&pin && !tasks[0].user_service &&
        !tasks[0].io_context.locks && !tasks[0].io_context.allocation_depth);
    tasks[0].io_context.user_pins=0;
    puts("PASS socket protocol: CPU0 local pin debt keeps inline execution; try failure and leave restore service/IRQ without consuming pin");
    /* 既有外层业务服务范围由原owner结束，协议嵌套不能消费它。 */
    kernel_scheduler_enter_user_service();
    kernel_socket_protocol_enter(&outer);kernel_socket_protocol_leave(&outer);
    assert(tasks[0].user_service && active==&cpus[0]);
    kernel_scheduler_leave_user_service();
    assert(active==&cpus[1] && !tasks[0].user_service);
    puts("PASS socket protocol: borrowed pre-existing service qualification remains with its original owner");

}
#endif

extern void scheduler_user_service_set_locked(struct kernel_task *, int);
extern void scheduler_user_request_locked(struct kernel_task *);
static int cancel_stop_on_handoff, local_rotation_active, local_run_required, forbid_cpu0_run;
static _Thread_local unsigned accounting_cpu1_locks;
static int return_to_peer;
static const struct kernel_wait_token *local_park_token;
static unsigned local_park_case, local_park_switched, local_park_run_locks;
enum kernel_scheduler_status __real_kernel_scheduler_wake_signal(struct kernel_task *);
uint32_t kernel_vfs_reap_pending;

static void local_park_wake(void)
{
    struct kernel_cpu *saved=active;
    active=&cpus[0];
    if (local_park_case==5) {
        {
            KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
            local_park_token->task->signal_pending=UINT64_C(1)<<9;
        }
        assert(!__real_kernel_scheduler_wake_signal(local_park_token->task));
    } else if (local_park_case==4) {
        KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
        assert(kernel_wait_notify_locked(local_park_token,KERNEL_WAIT_WOKEN));
    } else assert(!kernel_wait_notify(local_park_token,KERNEL_WAIT_WOKEN));
    active=saved;
}

void user_signal_cancel_stop(struct kernel_task *);
void user_signal_retarget_case(struct kernel_task *,struct kernel_task *);
void user_signal_take_retargeted(struct kernel_task *);
void user_signal_stop_selection(struct kernel_task *);
struct kernel_task *process_find_identity(kernel_pid_t pid, enum kernel_pid_role role)
{ (void)role; for (unsigned i=0; i<4; i++) if (tasks[i].tid==pid) return &tasks[i]; return 0; }
void kernel_cgroup_put(struct kernel_cgroup *group)
{assert(!group);}
void kernel_cgroup_task_release_locked(struct kernel_cgroup *group)
{assert(!group);}
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *heap, size_t size, void **out)
{ (void)heap; (void)size; (void)out; assert(!"host scheduler model allocates no deadline tasks"); return KERNEL_HEAP_STATUS_EMPTY; }

struct kernel_pid_registry *process_pid_active(const struct kernel_task *task)
{(void)task;return &scheduler.identities;}
struct kernel_task *process_find_identity_in(kernel_pid_t pid,enum kernel_pid_role role,
    struct kernel_pid_registry *view)
{assert(view==&scheduler.identities);return process_find_identity(pid,role);}

struct kernel_task *kernel_task_current(void) { return active->current; }
void process_identity_commit_locked(struct kernel_task *task)
{ (void)task;assert(!"host actors already own published identities"); }
struct kernel_cpu *riscv_smp_cpu(unsigned id) { assert(id<2);return &cpus[id]; }
enum kernel_scheduler_status scheduler_switch_current_away(struct kernel_task *task)
{ (void)task;assert(!"unexpected wait in the host signal transition");return KERNEL_SCHEDULER_STATUS_INVALID_STATE; }
enum kernel_scheduler_status scheduler_switch_current_away_locked(struct kernel_task *task,
    struct kernel_raw_guard *handoff)
{
    assert(handoff && handoff->lock==&kernel_wait_domain);
    kernel_raw_lock_release(handoff);
    return scheduler_switch_current_away(task);
}
static uint32_t deadline_clock;
static uint64_t sleep_now;
uint32_t kernel_time_is_initialized(void) { return deadline_clock; }
enum kernel_time_status kernel_time_deadline_from_raw(uint64_t ns,uint64_t *ticks)
{ assert(deadline_clock); *ticks=ns; return KERNEL_TIME_STATUS_OK; }
uint64_t kernel_time_ticks_to_ns(uint64_t ticks) { return ticks; }
uint64_t riscv_time_read(void) { return 1; }
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns,uint64_t *ticks)
{
    assert(deadline_clock);
    if (sleep_now && ns<=sleep_now) return KERNEL_TIME_STATUS_DEADLINE_PASSED;
    *ticks=ns;
    return KERNEL_TIME_STATUS_OK;
}
enum kernel_time_status kernel_time_set_realtime(uint64_t ns)
{ assert(deadline_clock && ns==777); return KERNEL_TIME_STATUS_OK; }
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *ticks)
{ return kernel_time_deadline_from_monotonic(ns,ticks); }

enum riscv_timer_status riscv_timer_set_scheduler_deadline(uint64_t deadline)
{ (void)deadline; return RISCV_TIMER_STATUS_NOT_STARTED; }
enum kernel_scheduler_status validate_queues_locked(void) { __builtin_trap(); }
static int scheduler_finish_local(struct kernel_cpu *cpu)
{
    KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
    return scheduler_finish_local_locked(cpu);
}
/* 唯一模拟的是机器换栈：生产select/finish决定owner及两侧资格。 */
enum kernel_scheduler_status scheduler_switch_claimed(struct kernel_task *old,struct kernel_task *next)
{
    if (return_to_peer) {
        assert(active==&cpus[0] && old==&tasks[0] && next==&tasks[1]);
        assert(old->wait.on_cpu && !old->ready_node.queued);
        assert(scheduler_finish_local(active));
        active=&cpus[1];
        assert(kernel_cpu_schedule_requested(active));
        uint64_t deadline;
        struct kernel_task *picked;
        assert(scheduler_select_local(0,0,0,&picked,&deadline) && picked==old);
        assert(scheduler_finish_local(active));
        return_to_peer=0;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (local_park_token) {
        int queued_peer=local_park_case==7;
        assert(active==&cpus[1] && next==(queued_peer?&tasks[1]:active->idle) && old==local_park_token->task);
        assert(old->state==KERNEL_THREAD_STATE_BLOCKED && old->wait.on_cpu &&
            !old->ready_node.queued);
        assert(local_park_run_locks==1);
        local_park_switched++;
        if (local_park_case>=8) {
            unsigned bank=io_deadline_index(1);
            assert(scheduler.deadlines[bank].first==1000 && !scheduler.deadlines[0].first);
            scheduler_expire_io_waiters(active,999);
            assert(old->state==KERNEL_THREAD_STATE_BLOCKED);
            if (local_park_case==8) local_park_wake();
            else scheduler_expire_io_waiters(active,1000);
            assert(!old->deadline_indexed && !scheduler.deadlines[bank].first &&
                !scheduler.deadlines[bank].root && old->wait.ready_pending);
        }
        if (local_park_case==3 || local_park_case==5 || queued_peer) {
            local_park_wake();
            assert(old->wait.ready_pending && !old->ready_node.queued);
        }
        assert(scheduler_finish_local(active));
        if (local_park_case==4) local_park_wake();
        assert_ready_owner(old,active);
        struct kernel_task *resumed;
        uint64_t deadline;
        if (queued_peer) next->state=KERNEL_THREAD_STATE_BLOCKED;
        assert(scheduler_select_local(queued_peer,0,0,&resumed,&deadline) && resumed==old);
        assert(scheduler_finish_local(active));
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (local_rotation_active) {
        assert(next!=active->idle && old->wait.on_cpu && !old->ready_node.queued && !old->ready_cpu);
        if (!old->idle && local_rotation_active==1) assert(old->wait.ready_flags==SCHED_READY_LOCAL);
        if (!old->idle && local_rotation_active==2)
            assert(old->wait.ready_flags==(SCHED_READY_HEAD|SCHED_READY_LOCAL));
        if (local_run_required) {
            assert(scheduler_finish_local(active));
            local_run_required=0;
        } else {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            kernel_wait_switch_finish_locked(old);active->switch_previous=0;
        }
        if (!old->idle) assert_ready_owner(old,active);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    assert(next==active->idle && old->wait.on_cpu && !old->ready_node.queued);
    /* 普通服务强制迁移也排在目标核已有工作之后，不能反复插队。 */
    if (old->scheduling.policy==KERNEL_SCHED_OTHER) assert(!old->wait.ready_flags);
    unsigned other=active->logical_id^1;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        kernel_wait_switch_finish_locked(old); active->switch_previous=0;
    }
    active=&cpus[other];
    if(cancel_stop_on_handoff && !active->logical_id){
        cancel_stop_on_handoff=0;
        user_signal_cancel_stop(old);
    }
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_task *previous=active->current;
        assert(scheduler_select_next_locked(active,previous,1)==old);
        kernel_wait_switch_finish_locked(previous); active->switch_previous=0;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}
/* 本模型省略存储/canary校验，实际切换仍由生产调度决策及机器seam交接。 */
enum kernel_scheduler_status kernel_scheduler_yield_current(void)
{ return scheduler_reschedule(0,1,0); }
static unsigned borrow_quiescing, borrow_ended, quiesce_calls;
void __real_kernel_wait_backend_quiesce(void);
void __wrap_kernel_wait_backend_quiesce(void)
{
    assert(active==&cpus[0] && active->current->user_service);
    quiesce_calls++;
    __atomic_store_n(&borrow_quiescing,1,__ATOMIC_RELEASE);
    __real_kernel_wait_backend_quiesce();
    while (!__atomic_load_n(&borrow_ended,__ATOMIC_ACQUIRE)) {}
}
static void *end_service_borrow(void *unused)
{
    (void)unused; active=&cpus[1]; sync_test_irq=1;
    while (!__atomic_load_n(&borrow_quiescing,__ATOMIC_ACQUIRE)) {}
    kernel_wait_task_unpin(&tasks[0]);
    __atomic_store_n(&borrow_ended,1,__ATOMIC_RELEASE);
    return 0;
}
static unsigned stop_armed, stop_guard_left, stop_claimed;
static struct kernel_task *fair_affinity_at_unlock;
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *,struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock,struct kernel_raw_guard *guard)
{
#ifdef SOCKET_PROTOCOL_CASES
    /* The paired PCB avoids the route index. Filter attachment still needs
     * its endpoint snapshot, independently of that stable peer identity. */
    assert(!shard_forbid_route || lock!=&tcp_route_lock);
#endif
    assert(!local_run_required || lock!=&kernel_wait_domain);
    if (local_park_token && active==&cpus[1]) {
        assert(local_park_case==6 || lock!=&kernel_wait_domain);
        if (lock==kernel_run_lock(active)) local_park_run_locks++;
        if (local_park_case==1 && lock==kernel_run_lock(active) &&
            kernel_wait_record_phase(&local_park_token->task->wait)==KERNEL_WAIT_PREPARED)
            local_park_wake();
    }
    assert(!forbid_cpu0_run || lock!=kernel_run_lock(&cpus[0]));
    if (lock==kernel_run_lock(&cpus[1])) accounting_cpu1_locks++;
    __real_kernel_raw_lock_acquire(lock,guard);
}
void __real_kernel_raw_lock_release(struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_release(struct kernel_raw_guard *guard)
{
    int pause=stop_armed && guard->lock==&kernel_wait_domain;
#ifdef SOCKET_PROTOCOL_CASES
    int drain=shard_queued_writer && guard->lock==&socket_state_lock &&
        shard_queued_writer->completion.task;
#endif
    if (pause) stop_armed=0;
    int early=local_park_token && local_park_case==2 && active==&cpus[1] &&
        guard->lock==kernel_run_lock(active) &&
        kernel_wait_record_phase(&local_park_token->task->wait)==KERNEL_WAIT_COMMITTED;
    struct kernel_task *change=fair_affinity_at_unlock;
    if (change && guard->lock==kernel_run_lock(&cpus[0]))
        fair_affinity_at_unlock=0;
    else change=0;
    __real_kernel_raw_lock_release(guard);
    if (change) {
        unsigned required=local_run_required;
        local_run_required=0;
        assert(!kernel_task_affinity_set(change,0,1));
        local_run_required=required;
    }
    if (early) local_park_wake();
#ifdef SOCKET_PROTOCOL_CASES
    if (drain) shard_drain_queued_writer();
#endif
    if (pause) {
        __atomic_store_n(&stop_guard_left,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&stop_claimed,__ATOMIC_ACQUIRE)) {}
    }
}
extern void user_stop_case(struct kernel_task *);
static void *claim_during_stop(void *unused)
{
    (void)unused; active=&cpus[1]; sync_test_irq=1;
    while (!__atomic_load_n(&stop_guard_left,__ATOMIC_ACQUIRE)) {}
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(scheduler_select_next_locked(active,active->current,1)==&tasks[3]);
      kernel_wait_switch_finish_locked(&idles[1]); active->switch_previous=0; }
    __atomic_store_n(&stop_claimed,1,__ATOMIC_RELEASE);
    return 0;
}
static void *late_service_notice(void *unused)
{
    (void)unused; active=&publishers[0]; sync_test_irq=1;
    int result=pthread_barrier_wait(&gate);
    assert(!result || result==PTHREAD_BARRIER_SERIAL_THREAD);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain); scheduler_user_request_locked(&tasks[0]); }
    return 0;
}

static void reservation_placement_cases(void)
{
    reset_two_queues();active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      tasks[2]=(struct kernel_task){.accounted=1,.arch.user_mode=1,.cpu_mask=2,
          .cpu=&cpus[1],.state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
      tasks[2].scheduling.priority=60;
      cpus[1].current=&tasks[2];idles[1].wait.on_cpu=0;
      scheduler_user_service_set_locked(&tasks[2],1);
      tasks[2].state=KERNEL_THREAD_STATE_READY;tasks[2].wait.ready_pending=1;
      assert(scheduler_select_next_locked(active,&tasks[2],1)==&idles[1]);
      kernel_wait_switch_finish_locked(&tasks[2]);active->switch_previous=0;
      assert(tasks[2].reservation_cpu==&cpus[1] && tasks[2].ready_cpu==&cpus[0]); }
    active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      tasks[3]=(struct kernel_task){.accounted=1,.cpu=&cpus[0],
          .state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
      cpus[0].current=&tasks[3];idles[0].wait.on_cpu=0;
      kernel_cpu_consume_schedule(&cpus[0]);kernel_cpu_consume_schedule(&cpus[1]);
      tasks[0]=(struct kernel_task){.accounted=1,.arch.user_mode=1,.cpu_mask=3,
          .state=KERNEL_THREAD_STATE_READY};
      tasks[0].scheduling.priority=40;
      /* CPU1虽idle，其RT60保留阻止RT40执行。 */
      ready_enqueue_locked(&tasks[0],0);
      assert_ready_owner(&tasks[0],&cpus[0]);
      assert(kernel_cpu_schedule_requested(&cpus[0]) && !kernel_cpu_schedule_requested(&cpus[1]));
      tasks[1]=(struct kernel_task){.accounted=1,.arch.user_mode=1,.cpu_mask=2,
          .state=KERNEL_THREAD_STATE_READY};
      tasks[1].scheduling.priority=40;ready_enqueue_locked(&tasks[1],0);
      assert_ready_owner(&tasks[1],&cpus[1]); }
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(!ready_best_locked());
      kernel_cpu_consume_schedule(&cpus[1]);
      scheduler_user_reservation_release_locked(&tasks[2]);
      assert(kernel_cpu_schedule_requested(&cpus[1]) && ready_best_locked()==&tasks[1]);
      assert(scheduler_select_next_locked(active,active->current,1)==&tasks[1]);
      kernel_wait_switch_finish_locked(&idles[1]);active->switch_previous=0;
      assert(tasks[1].wait.on_cpu && !tasks[1].ready_cpu);
      ready_remove_locked(&tasks[0]);ready_remove_locked(&tasks[2]); }
    puts("PASS reservation placement: prefer legal executor; fully blocked affinity queues until real reservation release");
}

static void local_fifo_cases(void)
{
    for (unsigned policy=KERNEL_SCHED_FIFO;policy<=KERNEL_SCHED_RR;policy++) {
        reset_two_queues();active=&cpus[0];
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          setup_task(0,1,40);setup_task(1,1,40);
          assert(scheduler_select_next_locked(active,active->current,1)==&tasks[0]);
          kernel_wait_switch_finish_locked(&idles[0]);active->switch_previous=0; }
        /* 片尾时另一核完全空闲；旧路径重新放置会把被轮转者移走。 */
        tasks[0].cpu_mask=3;
        tasks[0].scheduling.policy=policy;
        if (policy==KERNEL_SCHED_RR) tasks[0].scheduling.rr_remaining_ns=0;
        local_rotation_active=1;
        assert(!scheduler_reschedule(0,policy==KERNEL_SCHED_FIFO,0));
        local_rotation_active=0;
        assert(active==&cpus[0] && active->current==&tasks[1] && !cpus[1].runqueue.count);
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          assert_ready_owner(&tasks[0],&cpus[0]);
          assert(ready_best_locked()==&tasks[0]); }
        if (policy==KERNEL_SCHED_RR)
            assert(tasks[0].scheduling.rr_remaining_ns==KERNEL_SCHED_RR_NS);
    }
    puts("PASS FIFO yield and RR expiration: real decision/finish retain local FIFO despite an idle peer");
}

static void ordinary_local_claim(void)
{
    reset_two_queues();active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      setup_task(0,2,0);setup_task(1,2,0);
      assert(scheduler_select_next_locked(active,active->current,1)==&tasks[0]);
      kernel_wait_switch_finish_locked(&idles[1]);active->switch_previous=0; }
    local_rotation_active=local_run_required=1;
    assert(!scheduler_reschedule(0,1,0));
    local_rotation_active=0;
    assert(!local_run_required && active->current==&tasks[1]);
    assert_ready_owner(&tasks[0],active);
}

static void ordinary_local_park(void)
{
    for (local_park_case=1;local_park_case<=9;local_park_case++) {
        reset_two_queues();active=&cpus[1];
        scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
        {
            KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
            setup_task(0,2,0);
            if (local_park_case==5 || local_park_case==6) tasks[0].arch.user_mode=1;
            if (local_park_case==6) tasks[0].signal_pending=UINT64_C(1)<<9;
            assert(scheduler_select_next_locked(active,active->idle,1)==&tasks[0]);
            kernel_wait_switch_finish_locked(&idles[1]);active->switch_previous=0;
            /* Force the ordered pull path. The notification races the
             * handoff between the local commit and the two-queue claim. */
            if (local_park_case==2) {
                setup_task(1,3,0);
                assert_ready_owner(&tasks[1],&cpus[0]);
            }
            if (local_park_case==7) setup_task(1,2,0);
        }
        struct kernel_wait_queue queue;
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason;
        kernel_wait_queue_init(&queue);
        int io=local_park_case>=8;
        assert(!kernel_wait_prepare(&queue,io?1000:0,io?KERNEL_WAIT_BLOCK_IO:local_park_case>=5,&token));
        local_park_switched=local_park_run_locks=0;local_park_token=&token;
        assert(!kernel_wait_park(&token,&reason));
        local_park_token=NULL;
        assert(local_park_switched==(local_park_case>=7 || (local_park_case>=3 && local_park_case<=5)));
        assert(reason==(local_park_case==9 ? KERNEL_WAIT_TIMEOUT :
            (local_park_case==5 || local_park_case==6)?KERNEL_WAIT_SIGNALLED:KERNEL_WAIT_WOKEN) && active->current==&tasks[0] &&
            tasks[0].state==KERNEL_THREAD_STATE_RUNNING && tasks[0].wait.on_cpu);
        assert(!tasks[0].wait.ready_pending && !tasks[0].ready_node.queued && !active->switch_previous);
        assert(!kernel_wait_finish(&token));
        assert(!kernel_wait_queue_close(&queue) && !kernel_wait_queue_destroy(&queue));
    }
    puts("PASS local park: early notification, old stack, locked notifier, interruptible waits and one-lock local successor");
}

/* Exercise the real wake path. The old CPU is busy when the owner
 * wakes. A pinned waiter must stay local even if a peer is idle. */
static void ordinary_idle_wake(void)
{
    for (unsigned scenario = 0; scenario < 4; scenario++) {
        unsigned movable = scenario & 1U;
        reset_two_queues();
        active = &cpus[0];
        scheduler.initialized = KERNEL_SCHEDULER_INITIALIZED;
        if (scenario < 2) {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            setup_task(0, 1, 0);
            assert(scheduler_select_next_locked(active, active->idle, 1) == &tasks[0]);
            kernel_wait_switch_finish_locked(&idles[0]);
            active->switch_previous = NULL;
        }
        struct kernel_task *waiter = &tasks[1];
        *waiter = (struct kernel_task){.accounted=1, .cpu=active,
            .state=KERNEL_THREAD_STATE_BLOCKED, .cpu_mask=movable ? 3 : 1};
        waiter->arch.user_mode = 1;
        /* After a temporary service visit, use the idle origin even
         * when CPU0 is idle too, unless affinity has since narrowed. */
        waiter->service_origin = scenario >= 2 ? 1 : 0;
        assert(!kernel_sched_policy_set(&waiter->scheduling,KERNEL_SCHED_OTHER,0,0));
        kernel_wait_record_store(&waiter->wait, 7, KERNEL_WAIT_COMMITTED, KERNEL_WAIT_WOKEN);
        struct kernel_wait_token token = {waiter, 7};
        assert(!kernel_wait_notify(&token, KERNEL_WAIT_WOKEN));
        assert(kernel_wait_record_phase(&waiter->wait) == KERNEL_WAIT_NOTIFIED);
        assert_ready_owner(waiter, &cpus[movable]);
        assert(!kernel_wait_notify(&token, KERNEL_WAIT_SIGNALLED));
        assert(kernel_wait_record_reason(&waiter->wait) == KERNEL_WAIT_WOKEN);
        assert_ready_owner(waiter, &cpus[movable]);
    }
    puts("PASS busy wake source: single idle destination, affinity and duplicate notification");
}

#if BOAROS_MAX_CPUS >= 4
static void interrupt_cpu_handoff(void)
{
    for (unsigned i=0;i<3;i++) {
        reset_two_queues();
        active=&cpus[2];
        kernel_cpu_initialize(active,55,0);
        active->logical_id=2;
        active->state=KERNEL_CPU_ONLINE;
        idles[2]=(struct kernel_task){.state=KERNEL_THREAD_STATE_IDLE,.wait.on_cpu=1};
        active->current=&idles[2];
        scheduler_cpu_initialize(active,&idles[2],1);
        struct kernel_task *reader=&tasks[0];
        *reader=(struct kernel_task){.accounted=1,.cpu=active,.cpu_mask=i==1?4:6,
            .state=KERNEL_THREAD_STATE_BLOCKED};
        reader->arch.user_mode=1;
        reader->wait.interruptible=i==2?0:KERNEL_WAIT_BLOCK_IO;
        assert(!kernel_sched_policy_set(&reader->scheduling,KERNEL_SCHED_OTHER,0,0));
        kernel_wait_record_store(&reader->wait,11,KERNEL_WAIT_COMMITTED,KERNEL_WAIT_WOKEN);
        struct kernel_wait_token token={reader,11};
        active=&cpus[1];
        local_run_required=1;
        assert(!kernel_wait_notify(&token,KERNEL_WAIT_WOKEN));
        assert_ready_owner(reader,&cpus[i==0?1:2]);
        assert(!kernel_wait_notify(&token,KERNEL_WAIT_TIMEOUT));
        assert(kernel_wait_record_reason(&reader->wait)==KERNEL_WAIT_WOKEN);
        local_run_required=0;
    }
    puts("PASS idle interrupt CPU takes movable I/O waiters only");
}
#endif

static void ordinary_local_wake(void)
{
    for (unsigned scenario=0;scenario<8;scenario++) {
        unsigned timed=scenario>=2, after=scenario%2;
        int local = scenario>=4;
        uint64_t deadline=timed?1000:0;
        reset_two_queues();active=&cpus[1];
        scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
        struct kernel_wait_token token;
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          setup_task(0,2,0);
          assert(scheduler_select_next_locked(active,active->idle,1)==&tasks[0]);
          kernel_wait_switch_finish_locked(&idles[1]);active->switch_previous=0; }
        assert(!kernel_wait_prepare(0,deadline,1,&token));
        if (local) tasks[0].wait.convert_deadline=kernel_time_deadline_from_monotonic;
        if (scenario==5) {
            deadline_clock=1;
            tasks[0].wait.sleep_earliest_ns=deadline-50;
            tasks[0].wait.clock_deadline=deadline;
        }
        cpus[1].load_delta = 1;
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          kernel_wait_record_transition(&tasks[0].wait,token.generation,KERNEL_WAIT_COMMITTED,KERNEL_WAIT_WOKEN);
          kernel_wait_backend_commit(&tasks[0],deadline,1);
          assert(!cpus[1].load_delta);
          assert(scheduler_select_next_locked(active,&tasks[0],1)==active->idle); }
        local_run_required=!timed;
        if (after) assert(scheduler_finish_local(active));
        if (local) {
            assert(scheduler.deadlines[1].first==deadline && !scheduler.deadlines[0].first);
            assert(!(cpus[0].events & RISCV_IPI_DEADLINE));
            if (scenario==5) sleep_now=deadline-51;
            scheduler_expire_waiters(1,sleep_now ? sleep_now : deadline-1);
            assert(tasks[0].deadline_indexed==2);
        }
        active=&cpus[0];
        unsigned locks_before_wake = accounting_cpu1_locks;
        forbid_cpu0_run=1;
        unsigned reason = scenario>=6 ? KERNEL_WAIT_SIGNALLED :
            timed ? KERNEL_WAIT_TIMEOUT : KERNEL_WAIT_WOKEN;
        if (local && reason == KERNEL_WAIT_TIMEOUT) {
            active=&cpus[1];
            if (scenario==5) sleep_now=deadline-50;
            scheduler_expire_waiters(1, sleep_now ? sleep_now : deadline);
            sleep_now=0;
            deadline_clock=0;
        } else assert(!kernel_wait_notify(&token,reason));
        forbid_cpu0_run=0;
        assert(accounting_cpu1_locks == locks_before_wake + 1);
        assert(!kernel_wait_notify(&token,KERNEL_WAIT_SIGNALLED));
        assert(active->load_delta == 1 && !cpus[1-active->logical_id].load_delta);
        assert(!scheduler.deadlines[1].first && !scheduler.deadlines[1].root);
        assert(kernel_wait_record_reason(&tasks[0].wait)==reason);
        assert(!tasks[0].deadline_indexed && !scheduler.deadlines[0].root);
        active=&cpus[1];
        if (!after) {
            assert(tasks[0].wait.on_cpu && tasks[0].wait.ready_pending && !tasks[0].ready_node.queued);
            assert(scheduler_finish_local(active));
        }
        local_run_required=0;
        assert_ready_owner(&tasks[0],active);
    }
    puts("PASS ordinary wakes (including timeout) and old-stack release use only the destination queue");
}

static void posix_deadline_owner(void)
{
    reset_two_queues();
    deadline_clock=1;
    wall_deadline=100;
    for (unsigned i=0;i<2;i++) {
        active=&cpus[i];
        KERNEL_RAW_SCOPE(run,kernel_run_lock(active));
        assert(scheduler_deadline_locked(active)==(i?0:100));
        /* A local round-robin expiry still applies on either CPU. */
        tasks[i]=(struct kernel_task){.state=KERNEL_THREAD_STATE_RUNNING,.cpu=active};
        assert(!kernel_sched_policy_set(&tasks[i].scheduling,KERNEL_SCHED_RR,1,0));
        active->current=&tasks[i];
        active->rt_bandwidth.last_account_ns=1;
        tasks[i].scheduling.rr_remaining_ns=200;
        assert(scheduler_deadline_locked(active)==(i?201:100));
        tasks[i].scheduling.rr_remaining_ns=50;
        assert(scheduler_deadline_locked(active)==51);
        active->current=active->idle;
    }
    wall_deadline=0;
    deadline_clock=0;
    puts("PASS CPU0 owns the POSIX wall deadline; each CPU keeps its own RR expiry");
}

static void remote_deadline_notification(void)
{
    reset_two_queues();
    active=&cpus[1];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        const uint64_t deadlines[]={200,300,200,100};
        struct kernel_task waiters[4]={0};
        for (unsigned i=0;i<4;i++) {
            waiters[i].wait.deadline=deadlines[i];
            kernel_wait_backend_commit(&waiters[i],deadlines[i],0);
            assert((cpus[0].events&RISCV_IPI_DEADLINE)==
                   ((i==0 || i==3)?RISCV_IPI_DEADLINE:0));
            cpus[0].events=0;
        }
        assert(scheduler.deadlines[0].first==100);
        for (unsigned i=0;i<4;i++) deadline_index_remove(&waiters[i]);
        assert(!scheduler.deadlines[0].first && !scheduler.deadlines[0].root);
    }
    puts("PASS remote timed waits notify CPU0 only when the first deadline advances");
}

static void monotonic_deadline_reindex(void)
{
    reset_two_queues();
    active=&cpus[1];
    deadline_clock=1;
    struct kernel_task task={0};
    task.wait.convert_deadline=kernel_time_deadline_from_monotonic;
    task.wait.clock_deadline=task.wait.deadline=900;
    scheduler.all_tasks=&task;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        kernel_wait_backend_commit(&task,900,0);
    }
    assert(scheduler_deadline_locked(active)==900 && !scheduler.deadlines[0].root);
    active=&cpus[0];
    assert(!kernel_scheduler_set_realtime(777));
    assert(scheduler_deadline_locked(active)==900 && scheduler.deadlines[0].root==&task);
    assert(!scheduler.deadlines[1].root && !scheduler.deadlines[1].first);
    scheduler_expire_waiters(1,900);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(task.deadline_indexed==1 && task.wait.deadline==900);
        deadline_index_remove(&task);
        scheduler.all_tasks=NULL;
    }
    deadline_clock=0;
    puts("PASS clock reindex transfers the local wait once and preserves its monotonic deadline");
}

static void ordinary_wake_after_affinity_change(void)
{
    for (unsigned after=0;after<2;after++) {
        reset_two_queues();active=&cpus[1];
        scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
        struct kernel_wait_token token;
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          setup_task(0,2,0);tasks[0].tid=99;tasks[0].tid_owned=1;tasks[0].arch.user_mode=1;
          assert(scheduler_select_next_locked(active,active->idle,1)==&tasks[0]);
          kernel_wait_switch_finish_locked(&idles[1]);active->switch_previous=0; }
        assert(!kernel_wait_prepare(0,0,1,&token));
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          kernel_wait_record_transition(&tasks[0].wait,token.generation,KERNEL_WAIT_COMMITTED,KERNEL_WAIT_WOKEN);
          kernel_wait_backend_commit(&tasks[0],0,1);
          assert(scheduler_select_next_locked(active,&tasks[0],1)==active->idle); }
        if (after) assert(scheduler_finish_local(active));
        active=&cpus[0];
        assert(!kernel_task_affinity_set(active->current,99,1));
        assert(!kernel_wait_notify(&token,KERNEL_WAIT_WOKEN));
        if (!after) {
            assert(tasks[0].wait.on_cpu && tasks[0].wait.ready_pending && !tasks[0].ready_node.queued);
            active=&cpus[1];
            assert(!scheduler_finish_local(active));
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            KERNEL_RUN_SET(runs);
            kernel_wait_switch_finish_locked(&tasks[0]);active->switch_previous=0;
        }
        assert(!cpus[1].runqueue.count);
        assert_ready_owner(&tasks[0],&cpus[0]);
    }
    puts("PASS ordinary wake after affinity change uses the new queue and respects the old stack");
}

static void ordinary_pull(void)
{
    for (unsigned id=0;id<2;id++) {
        reset_two_queues();active=&cpus[id];
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            setup_task(0,3,0);
            kernel_wait_record_store(&tasks[0].wait,7,KERNEL_WAIT_NOTIFIED,KERNEL_WAIT_WOKEN);
        }
        active=&cpus[1-id];
        struct kernel_task *next;
        uint64_t deadline;
        assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
        assert_ready_owner(&tasks[0],&cpus[id]);
        /* With a pinned peer joining the queue, the extra work can move. */
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            setup_task(1,1U<<id,0);
        }
        assert(scheduler_select_local(0,0,0,&next,&deadline) && next==&tasks[0]);
        assert_ready_owner(&tasks[1],&cpus[id]);
    }
    for (unsigned timed=0;timed<3;timed++) {
        reset_two_queues();active=&cpus[0];
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            setup_task(0,3,0);
            tasks[0].wait.deadline=timed==1?42:0;
            kernel_wait_record_store(&tasks[0].wait,8,KERNEL_WAIT_NOTIFIED,KERNEL_WAIT_WOKEN);
        }
        active=&cpus[1];
        tasks[1]=(struct kernel_task){.accounted=1,.cpu_mask=2,.cpu=active,
            .state=KERNEL_THREAD_STATE_BLOCKED,.wait.on_cpu=1,.wait.deadline=timed==2?42:0};
        tasks[0].mm.record=tasks[1].mm.record=(void *)&tasks[1];
        active->current=&tasks[1];idles[1].wait.on_cpu=0;
        struct kernel_task *next;
        uint64_t deadline;
        assert(scheduler_select_local(1,0,0,&next,&deadline));
        assert(next==(timed?active->idle:&tasks[0]));
        if (timed) assert_ready_owner(&tasks[0],&cpus[0]);
    }
    for (unsigned history=0;history<2;history++) {
        reset_two_queues();active=&cpus[0];
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          setup_task(0,3,0);tasks[0].rttime_ticks=history;
          assert_ready_owner(&tasks[0],&cpus[0]); }
        active=&cpus[1];
        local_rotation_active=1;local_run_required=!history;
        assert(!scheduler_reschedule(0,0,0));
        local_rotation_active=0;
        assert(!local_run_required && !cpus[0].runqueue.count && !tasks[0].ready_cpu &&
               tasks[0].cpu==active && tasks[0].wait.on_cpu && active->current==&tasks[0]);
    }
    reset_two_queues();active=&cpus[1];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        setup_task(0,3,0);
        assert_ready_owner(&tasks[0],&cpus[1]);
    }
    active=&cpus[0];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        setup_task(1,1,0);
    }
    unsigned remote_locks=accounting_cpu1_locks;
    struct kernel_task *next;
    uint64_t deadline;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && next==&tasks[1]);
    assert(accounting_cpu1_locks==remote_locks);
    assert_ready_owner(&tasks[0],&cpus[1]);
    puts("PASS ordinary steal transfers execution directly under source/destination runqueue locks");
}

static void remote_rt_precedence(void)
{
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      for (unsigned i=0;i<2;i++) {
          tasks[i]=(struct kernel_task){.accounted=1,.cpu_mask=3,.cpu=&cpus[0],
              .state=KERNEL_THREAD_STATE_READY};
          tasks[i].scheduling.priority=40;
          ready_enqueue_locked(&tasks[i],SCHED_READY_LOCAL);
      } }
    active=&cpus[1];
    struct kernel_task *selected=0;
    uint64_t deadline=0;
    assert(!scheduler_select_local(0,0,0,&selected,&deadline));
    for (unsigned i=0;i<2;i++) {
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);ready_remove_locked(&tasks[i]); }
        assert(scheduler_select_local(0,0,0,&selected,&deadline)==(i==1));
        assert(!selected);
    }
    puts("PASS remote RT work defers ordinary selection until the last eligible task leaves");
}

static void remote_rt_affinity(void)
{
#if BOAROS_MAX_CPUS > 2
    reset_two_queues();active=&cpus[2];
    kernel_cpu_initialize(active,55,0);active->logical_id=2;active->state=KERNEL_CPU_ONLINE;
    idles[2]=(struct kernel_task){.state=KERNEL_THREAD_STATE_IDLE,.wait.on_cpu=1};
    active->current=&idles[2];scheduler_cpu_initialize(active,&idles[2],1);
    active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(0,0,99);balance_running(1,1,0);balance_running(2,2,0);
      balance_queued(3,5,80);balance_queued(4,5,80); }
    struct kernel_task *next=0;uint64_t deadline;
    /* CPU1 has no legal RT competitor. It must retain the ordinary local
     * path without taking common control, even while both RT tasks wait. */
    active=&cpus[1];local_run_required=1;forbid_cpu0_run=1;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
    local_run_required=forbid_cpu0_run=0;
    active=&cpus[2];
    assert(!scheduler_select_local(0,0,0,&next,&deadline));
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);ready_remove_locked(&tasks[3]); }
    assert(!scheduler_select_local(0,0,0,&next,&deadline));
    /* A real affinity change removes the old target hint and publishes the
     * new queue/target set, without leaving CPU2 in common arbitration. */
    tasks[4].arch.user_mode=1;tasks[4].tid_owned=1;
    assert(!kernel_task_affinity_set(&tasks[4],0,3));
    local_run_required=1;forbid_cpu0_run=1;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
    local_run_required=forbid_cpu0_run=0;
    active=&cpus[1];
    assert(!scheduler_select_local(0,0,0,&next,&deadline));
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);ready_remove_locked(&tasks[4]); }
    assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
    puts("PASS remote RT affinity: unrelated busy CPU stays local; overlapping hints and affinity replacement retain legal preemption");
#endif
}

static void busy_rt_reschedule_cases(void)
{
    for (unsigned priority=0;priority<=10;priority+=10) {
        reset_two_queues();active=&cpus[0];
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          balance_running(2,0,99);balance_running(3,1,priority);
          if (priority) tasks[3].scheduling.policy=KERNEL_SCHED_RR;
          tasks[3].scheduling.rr_remaining_ns=11000000;
          setup_task(1,2,priority);
          balance_queued(0,3,80);tasks[0].scheduling.policy=KERNEL_SCHED_RR;
          tasks[0].scheduling.rr_remaining_ns=37000000; }
        active=&cpus[1];
        struct kernel_task *next=0;uint64_t deadline;
        /* In particular, a busy OTHER CPU must not consume the request in
         * its local-only fast path while the remote RT task remains queued. */
        assert(!scheduler_select_local(0,0,0,&next,&deadline) && !next);
        local_rotation_active=2;
        assert(!scheduler_reschedule(0,0,0));
        local_rotation_active=0;
        assert(active->current==&tasks[0] && tasks[0].wait.on_cpu && !tasks[0].ready_cpu &&
            tasks[0].scheduling.rr_remaining_ns==37000000 &&
            tasks[3].scheduling.rr_remaining_ns==11000000);
        assert_ready_owner(&tasks[3],active);assert_ready_owner(&tasks[1],active);
        if (priority) assert(active->runqueue.heads[priority]==&tasks[3].ready_node &&
            tasks[3].ready_node.next==&tasks[1].ready_node);
    }
    puts("PASS busy RT reschedule: ordinary fast-path defers; real preemption/finish preserves local FIFO and both RR slices");

    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(0,0,80);balance_running(3,1,10);
      tasks[0].cpu_mask=3;tasks[0].arch.user_mode=1;
      scheduler_user_service_set_locked(&tasks[0],1);
      scheduler_user_service_set_locked(&tasks[0],0);
      assert(tasks[0].reservation_cpu==&cpus[0]);
      kernel_cpu_consume_schedule(&cpus[1]);setup_task(2,1,99); }
    local_rotation_active=2;
    assert(!scheduler_reschedule(0,0,0));
    local_rotation_active=0;
    assert_ready_owner(&tasks[0],&cpus[0]);
    assert(!kernel_cpu_schedule_requested(&cpus[1]));
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(!ready_best_locked());
      scheduler_user_reservation_release_locked(&tasks[0]);
      assert(kernel_cpu_schedule_requested(active) && ready_best_locked()==&tasks[0]); }
    puts("PASS busy RT reservation: preserve source qualification, then notify a legal busy peer on actual release");

    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(2,0,10);balance_running(3,1,10);
      tasks[2].arch.user_mode=1;
      balance_queued(0,3,80);
      assert(!kernel_cpu_schedule_requested(&cpus[1]));
      /* CPU0's service class now outranks the queued RT80 independently
       * of its numerical priority; the peer must be notified immediately. */
      scheduler_user_service_set_locked(&tasks[2],1);
      assert(kernel_cpu_schedule_requested(&cpus[1])); }
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);assert(ready_best_locked()==&tasks[0]); }
    puts("PASS busy RT service: running CPU0 service qualification redirects blocked RT work to a legal peer");
}

static void remote_fair_timer(void)
{
    /* Wake the first nonpreempting peer on an otherwise busy remote CPU.
     * The controlled clock has one nanosecond per tick. */
    const uint64_t now = scheduler_test_now;
    const unsigned interval = KERNEL_SCHED_WAKE_NS;
    for (unsigned mode=0;mode<6;mode++) {
        reset_two_queues();
        active=&cpus[0];
        struct kernel_cpu *target=&cpus[1];
        tasks[0]=(struct kernel_task){.accounted=1,.cpu_mask=2,.cpu=target,
            .arch.user_mode=1,.state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
        tasks[1]=(struct kernel_task){.accounted=1,.cpu_mask=2,.cpu=target,
            .arch.user_mode=1,.state=KERNEL_THREAD_STATE_READY};
        target->current=&tasks[0];
        idles[1].wait.on_cpu=0;
        target->rt_bandwidth.last_account_ns=now;
        uint64_t timer=now+interval;
        if (mode==1) timer=now+2*interval;
        if (mode==2) timer=0;
        if (mode==3) timer=now;
        if (mode==4) timer=now+2*interval+1;
        if (mode==5) tasks[0].scheduling.fair_slice_ns=interval/2;
        kernel_cpu_publish_timer(target,timer);
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        ready_enqueue_locked(&tasks[1],SCHED_READY_LOCAL);
        assert_ready_owner(&tasks[1],target);
        assert(!!target->need_resched==(mode>=2));
        assert(!!(active->outbound&2U)==(mode>=2));
        ready_remove_locked(&tasks[1]);
    }
    puts("PASS remote fair wake observes armed timer, expiry and shorter custom slice");
}

static void ordinary_local_slice(void)
{
    const uint32_t slices[]={100000,30000000,100000000};
    for(unsigned i=0;i<sizeof(slices)/sizeof(*slices);i++) {
        reset_two_queues();active=&cpus[1];
        tasks[0]=(struct kernel_task){.accounted=1,.cpu_mask=2,.cpu=active,
            .state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
        tasks[0].scheduling.fair_slice_ns=slices[i];tasks[0].scheduling.fair_slice_used=slices[i]-1;
        active->current=&tasks[0];idles[1].wait.on_cpu=0;
        {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);setup_task(1,2,0);}
        struct kernel_task *next=0;uint64_t deadline;
        assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
        assert(tasks[0].scheduling.fair_slice_used==slices[i]-1);
        tasks[0].scheduling.fair_slice_used++;
        assert(scheduler_select_local(0,0,0,&next,&deadline) && next==&tasks[1]);
        assert(!tasks[0].scheduling.fair_slice_used && tasks[0].wait.ready_pending);
        assert(scheduler_finish_local(active));assert_ready_owner(&tasks[0],active);
    }
    reset_two_queues();active=&cpus[1];
    tasks[0]=(struct kernel_task){.accounted=1,.arch.user_mode=1,.cpu_mask=2,.cpu=active,
        .state=KERNEL_THREAD_STATE_RUNNING,.wait.on_cpu=1};
    tasks[0].ready_node.fair.key=2*KERNEL_SCHED_WAKE_NS;
    active->current=&tasks[0];idles[1].wait.on_cpu=0;
    tasks[1]=(struct kernel_task){.accounted=1,.arch.user_mode=1,.cpu_mask=2,.cpu=active,
        .state=KERNEL_THREAD_STATE_READY};
    { KERNEL_RAW_SCOPE(g,&kernel_wait_domain);ready_enqueue_locked(&tasks[1],SCHED_READY_LOCAL); }
    struct kernel_task *next=0;uint64_t deadline;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
    tasks[0].scheduling.fair_slice_used=KERNEL_SCHED_WAKE_NS;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && next==&tasks[1]);
    assert(scheduler_finish_local(active));assert_ready_owner(&tasks[0],active);
    puts("PASS ordinary local selection honors short/long fair slices and equal-weight minimum execution");
}

static void fair_enqueue(struct kernel_task *task,unsigned mask,int nice,uint64_t lag)
{
    *task=(struct kernel_task){.accounted=1,.cpu_mask=mask,.cpu=active,
        .state=KERNEL_THREAD_STATE_READY,.fair_queue=&active->runqueue};
    task->scheduling.nice=nice;
    task->ready_node.fair.key=active->runqueue.min_vruntime+lag;
    ready_enqueue_locked(task,SCHED_READY_LOCAL);
}
static void fair_queued(unsigned index,unsigned mask,int nice,uint64_t lag)
{
    fair_enqueue(&tasks[index],mask,nice,lag);
}

static void ordinary_pull_affinity(void)
{
    static struct kernel_task pinned[256];
    reset_two_queues();active=&cpus[0];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        for (unsigned i=0;i<256;i++) fair_enqueue(&pinned[i],1,0,i);
        fair_queued(0,3,0,256);
        fair_queued(1,3,0,257);
    }
    tasks[0].arch.user_mode=1;tasks[0].tid_owned=1;
    assert(!kernel_task_affinity_set(&tasks[0],0,1));
    assert_ready_owner(&tasks[0],&cpus[0]);
    active=&cpus[1];
    struct kernel_task *next;
    uint64_t deadline;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && next==&tasks[1]);
    assert(scheduler_finish_local(active) && cpus[0].runqueue.count==257);
    assert_ready_owner(&tasks[0],&cpus[0]);
    assert(tasks[1].wait.on_cpu && !tasks[1].ready_cpu);
    puts("PASS ordinary pull: skip a long pinned prefix and honor affinity changed while queued");
}

static void fair_select_unchanged(void)
{
    struct kernel_task *next=0;uint64_t deadline;
    local_run_required=1;
    assert(scheduler_select_local(0,0,0,&next,&deadline) && !next);
    local_run_required=0;
}
static void *fair_parallel_select(void *argument)
{
    unsigned id=(uintptr_t)argument;
    active=&cpus[id];sync_test_irq=0;
    int result=pthread_barrier_wait(&gate);
    assert(!result || result==PTHREAD_BARRIER_SERIAL_THREAD);
    uint64_t deadline;
    assert(scheduler_select_local(0,0,id==1,&selected[id],&deadline));
    return 0;
}
static void fair_parallel_handoff(void)
{
    for (unsigned round=0;round<32;round++) {
        scheduler_test_now=1;reset_two_queues();active=&cpus[0];
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          balance_running(3,0,0);balance_running(4,1,0);
          fair_queued(0,3,0,2000000);fair_queued(1,3,0,3000000); }
        pthread_t actors[2];
        assert(!pthread_barrier_init(&gate,0,2));
        local_run_required=1;
        for (unsigned i=0;i<2;i++)assert(!pthread_create(&actors[i],0,fair_parallel_select,(void *)(uintptr_t)i));
        for (unsigned i=0;i<2;i++)assert(!pthread_join(actors[i],0));
        local_run_required=0;assert(!pthread_barrier_destroy(&gate));
        active=&cpus[1];
        if (!selected[1]) {
            uint64_t deadline;
            assert(scheduler_select_local(0,0,1,&selected[1],&deadline));
        }
        assert(selected[1]==&tasks[0] && tasks[0].wait.on_cpu && !tasks[0].ready_node.queued &&
            !tasks[0].ready_cpu && tasks[0].cpu==active && active->current==&tasks[0]);
        assert(!selected[0] && tasks[3].wait.on_cpu && cpus[0].current==&tasks[3]);
        /* The old destination stack stays owned until the real finish path;
         * it must not be made stealable by the balancing publication. */
        assert(tasks[4].wait.on_cpu && tasks[4].wait.ready_pending && !tasks[4].ready_node.queued);
        assert(scheduler_finish_local(active));assert_ready_owner(&tasks[4],active);
        assert_ready_owner(&tasks[1],&cpus[0]);
    }
    puts("PASS fair pair transfer races destination selection: one execution owner and delayed old-stack release");
}

static void ready_wait_migration(void)
{
    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    balance_running(3,0,0);balance_running(4,1,0);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      fair_queued(0,1,0,2000000);ready_remove_locked(&tasks[0]);
      tasks[0].arch.user_mode=1;tasks[0].tid_owned=1;
      ready_enqueue_locked(&tasks[0],SCHED_READY_LOCAL); }
    unsigned zero=0-KERNEL_SCHED_NICE_MIN, low=5-KERNEL_SCHED_NICE_MIN;
    assert(cpus[0].runqueue.ready_wait_first[zero]==&tasks[0]);
    scheduler_test_now++;
    assert(!kernel_task_affinity_set(&tasks[0],0,2));
    assert_ready_owner(&tasks[0],&cpus[1]);
    assert(!cpus[0].runqueue.ready_wait_first[zero] &&
        cpus[1].runqueue.ready_wait_first[zero]==&tasks[0] &&
        tasks[0].ready_wait_deadline==2000002);

    struct kernel_sched_attr attr={.size=56,.policy=KERNEL_SCHED_OTHER,.nice=5};
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(!cpus[1].runqueue.ready_wait_first[zero] &&
        cpus[1].runqueue.ready_wait_first[low]==&tasks[0]);
    attr.policy=KERNEL_SCHED_BATCH;
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(!cpus[1].runqueue.ready_wait_first[low] && !tasks[0].ready_wait_next);
    attr.policy=KERNEL_SCHED_OTHER;
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    active=&cpus[1];
    struct kernel_task *next;
    uint64_t deadline;
    assert(scheduler_select_local(0,0,1,&next,&deadline) && next==&tasks[0]);
    assert(!cpus[1].runqueue.ready_wait_first[low] && !tasks[0].ready_wait_next);
    assert(scheduler_finish_local(active));
    puts("PASS ready wait: affinity migration, nice/policy changes and local claim update the owning index");
}

static void ordinary_busy_balance(void)
{
    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);
      cpus[0].runqueue.min_vruntime=100000000;cpus[1].runqueue.min_vruntime=500000000;
      fair_queued(0,3,0,2000000);fair_queued(1,3,0,3000000);
      tasks[0].scheduling.fair_slice_used=123; }
    fair_select_unchanged();
    assert_ready_owner(&tasks[0],&cpus[1]);assert_ready_owner(&tasks[1],&cpus[0]);
    assert(tasks[0].ready_node.fair.key==502000000 && tasks[0].scheduling.fair_slice_used==123);
    assert(tasks[3].wait.on_cpu && tasks[3].cpu==&cpus[0] && tasks[4].wait.on_cpu &&
        tasks[4].cpu==&cpus[1] && kernel_cpu_schedule_requested(&cpus[1]));
    puts("PASS fair busy balance: 3:1 becomes 2:2 without moving either running stack; lag and partial slice survive");

    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);tasks[4].scheduling.nice=19;
      fair_queued(0,3,0,2000000); }
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);fair_queued(1,3,19,3000000); }
    active=&cpus[0];fair_select_unchanged();
    assert_ready_owner(&tasks[0],&cpus[1]);assert_ready_owner(&tasks[1],&cpus[1]);
    puts("PASS fair busy balance: equal task counts but unequal nice weights rebalance");

    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);tasks[4].scheduling.nice=19;
      for (unsigned i=0;i<3;i++)fair_queued(i,3,0,2000000+i); }
    fair_select_unchanged();
    assert(cpus[0].runqueue.count==2 && cpus[1].runqueue.count==1);
    fair_select_unchanged();scheduler_test_now+=19999999;fair_select_unchanged();
    assert(cpus[0].runqueue.count==2 && cpus[1].runqueue.count==1);
    scheduler_test_now++;fair_select_unchanged();
    assert(cpus[0].runqueue.count==1 && cpus[1].runqueue.count==2);
    puts("PASS fair busy balance: at most one transfer per 20 ms, then continued convergence");

    reset_two_queues();active=&cpus[1];
    balance_running(3,1,0);balance_running(4,0,0);
    forbid_cpu0_run=1;
    fair_select_unchanged();
    forbid_cpu0_run=0;
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);fair_queued(0,2,0,2000000); }
    forbid_cpu0_run=1;
    fair_select_unchanged();
    forbid_cpu0_run=0;
    assert_ready_owner(&tasks[0],&cpus[1]);
    puts("PASS running alone or with a pinned peer does not acquire a destination lock");

    for (unsigned mode=0;mode<4;mode++) {
        scheduler_test_now=1;reset_two_queues();active=&cpus[0];
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          balance_running(3,0,0);balance_running(4,1,mode==2?40:0);
          if(mode==3){tasks[4].arch.user_mode=1;tasks[4].user_service=1;}
          fair_queued(0,mode==1?1:3,0,2000000);
          if(mode)fair_queued(1,mode==1?1:3,0,3000000); }
        fair_select_unchanged();scheduler_test_now+=20000000;fair_select_unchanged();
        assert_ready_owner(&tasks[0],&cpus[0]);
        if(mode)assert_ready_owner(&tasks[1],&cpus[0]);
        assert(!cpus[1].runqueue.count);
    }
    puts("PASS fair busy balance: indivisible 2:1, affinity, RT and service qualification prevent invalid transfers");
    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);
      fair_queued(0,3,0,2000000); }
    tasks[0].arch.user_mode=1;tasks[0].tid_owned=1;
    uint64_t key=tasks[0].ready_node.fair.key;
    struct kernel_sched_attr attr={.size=56,.policy=KERNEL_SCHED_OTHER,.nice=19};
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(cpus[0].runqueue.fair_weight==15 && tasks[0].ready_node.fair.key==key);
    attr.policy=KERNEL_SCHED_IDLE;
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(cpus[0].runqueue.fair_weight==3 && tasks[0].ready_node.fair.key==key);
    attr.policy=KERNEL_SCHED_FIFO;attr.priority=40;
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(!cpus[0].runqueue.fair_weight && tasks[0].ready_node.priority==40);
    attr.policy=KERNEL_SCHED_OTHER;attr.priority=0;attr.nice=0;
    assert(!kernel_task_sched_setattr(&tasks[0],0,&attr));
    assert(cpus[0].runqueue.fair_weight==1024 && !tasks[0].ready_node.priority);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);ready_remove_locked(&tasks[0]); }
    assert(!cpus[0].runqueue.fair_weight);
    puts("PASS fair queued load follows actual nice/IDLE/RT policy changes without corrupting the virtual-runtime tree");
}

static void fair_long_queue(void)
{
    static struct kernel_task pinned[128], light[24], arrivals[32];
    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);
      for (unsigned i=0;i<sizeof(pinned)/sizeof(*pinned);i++)
          fair_enqueue(&pinned[i],1,19,2000000+i);
      fair_queued(0,3,0,3000000); }
    fair_select_unchanged();
    assert_ready_owner(&tasks[0],&cpus[1]);
    for (unsigned i=0;i<sizeof(pinned)/sizeof(*pinned);i++)
        assert_ready_owner(&pinned[i],&cpus[0]);

    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);
      for (unsigned i=0;i<sizeof(light)/sizeof(*light);i++)
          fair_enqueue(&light[i],3,19,2000000+i);
      fair_queued(0,3,0,3000000); }
    /* Only the heavier candidate can reduce the weight gap enough. More
     * light arrivals must not stop a continuously queued task being found. */
    for (unsigned round=0;round<sizeof(arrivals)/sizeof(*arrivals) &&
         tasks[0].ready_cpu==&cpus[0];round++) {
        fair_select_unchanged();
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          fair_enqueue(&arrivals[round],3,19,2000000-round); }
        scheduler_test_now+=20000000;
    }
    assert_ready_owner(&tasks[0],&cpus[1]);
    assert(cpus[1].runqueue.count==1);
    puts("PASS fair busy balance: long pinned queue and useful work behind unsuitable migratable tasks");
}

static void fair_affinity_during_balance(void)
{
    scheduler_test_now=1;
    reset_two_queues();active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      balance_running(3,0,0);balance_running(4,1,0);
      fair_queued(0,3,0,2000000);fair_queued(1,3,0,3000000);
      tasks[0].arch.user_mode=1;tasks[0].tid_owned=1; }
    fair_affinity_at_unlock=&tasks[0];
    fair_select_unchanged();
    assert(!fair_affinity_at_unlock && tasks[0].cpu_mask==1);
    assert_ready_owner(&tasks[0],&cpus[0]);assert_ready_owner(&tasks[1],&cpus[1]);
    puts("PASS fair busy balance: narrowing a READY task's affinity before transfer preserves the source owner");
}

static void busy_rt_long_queue(void)
{
    static struct kernel_task queued[128];
    reset_two_queues();active=&cpus[0];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        balance_running(2,0,99);balance_running(3,1,10);
        for (unsigned i=0;i<sizeof(queued)/sizeof(*queued);i++) {
            queued[i]=(struct kernel_task){.accounted=1,.cpu_mask=i%2?1:5,.cpu=&cpus[0],
                .state=KERNEL_THREAD_STATE_READY};
            assert(!kernel_sched_policy_set(&queued[i].scheduling,KERNEL_SCHED_FIFO,90,0));
            ready_enqueue_locked(&queued[i],SCHED_READY_LOCAL);
        }
        balance_queued(0,3,80);
        tasks[1]=(struct kernel_task){.accounted=1,.cpu_mask=3,.cpu=&cpus[0],
            .state=KERNEL_THREAD_STATE_READY};
        assert(!kernel_sched_policy_set(&tasks[1].scheduling,KERNEL_SCHED_FIFO,80,0));
        ready_enqueue_locked(&tasks[1],SCHED_READY_HEAD|SCHED_READY_LOCAL);
    }
    /* Target claims the newest explicit head of priority 80 even though
     * the source has a long prefix of ineligible priority-90 tasks. */
    active=&cpus[1];
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    assert(ready_best_locked()==&tasks[1]);
    ready_remove_locked(&tasks[1]);
    assert(ready_best_locked()==&tasks[0]);
    puts("PASS busy RT pull: a long ineligible prefix preserves explicit head insertion and same-priority FIFO");
}

static void current_service_locks(void)
{
    reset_two_queues();
    active=&cpus[0];
    scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
    unsigned before_enqueue=accounting_cpu1_locks;
    {
        KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
        tasks[0]=(struct kernel_task){.accounted=1,.cpu_mask=1,.state=KERNEL_THREAD_STATE_READY};
        tasks[0].arch.user_mode=1;
        assert(!kernel_sched_policy_set(&tasks[0].scheduling,KERNEL_SCHED_OTHER,0,0));
        ready_enqueue_locked(&tasks[0],0);
        assert(tasks[0].ready_cpu==active && accounting_cpu1_locks==before_enqueue);
        assert(scheduler_select_next_locked(active,active->idle,1)==&tasks[0]);
        kernel_wait_switch_finish_locked(&idles[0]);
        active->switch_previous=0;
    }
    unsigned before=accounting_cpu1_locks;
    kernel_scheduler_enter_user_service();
    assert(tasks[0].user_service && accounting_cpu1_locks==before);
    kernel_scheduler_leave_user_service();
    assert(!tasks[0].user_service && active->current==&tasks[0] && accounting_cpu1_locks==before);
    puts("PASS local service entry and return leave unrelated runqueues unlocked");
    tasks[0].cpu_mask=3;
    kernel_scheduler_enter_user_service();
    {
        KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
        setup_task(1,1,0);
    }
    kernel_cpu_consume_schedule(&cpus[1]);
    return_to_peer=1;
    kernel_scheduler_leave_user_service();
    assert(!return_to_peer && active==&cpus[1] && cpus[0].current==&tasks[1]);
    puts("PASS service return frees CPU0 for its pinned peer after old-stack handoff");
}

static void user_return_and_accounting(void)
{
    reset_two_queues();
    active=&cpus[0];
    struct kernel_files_retire_queue cleanup={0};
    struct kernel_mm_retired_sources sources={0};
    struct kernel_task *task=&tasks[0];
    *task=(struct kernel_task){.cpu=&cpus[0],.arch.user_mode=1,
        .files={.state=KERNEL_FILES_LIVE,.record=(void *)&cleanup},
        .mm={.state=KERNEL_MM_LIVE,.record=(void *)&sources},
        .usage={.user_ns=100,.kernel_ns=200}};
    active->current=task;
    kernel_cpu_consume_schedule(active);
    assert(!kernel_task_user_return_has_work(active));
    cleanup.first=(void *)task;
    assert(kernel_task_user_return_has_work(active));
    cleanup.first=0;
    sources.elf=(void *)task;
    assert(kernel_task_user_return_has_work(active));
    sources.elf=0;
    task->user_return_pending=KERNEL_USER_RETURN_SIGNAL;
    assert(kernel_task_user_return_has_work(active));
    task->user_return_pending=0;
    kernel_vfs_reap_pending=1;
    assert(kernel_task_user_return_has_work(active));
    kernel_vfs_reap_pending=0;
    assert(!kernel_task_user_return_has_work(active));
    struct kernel_task_usage usage;
    {
        KERNEL_RAW_SCOPE(domain,&kernel_wait_domain);
        unsigned before=accounting_cpu1_locks;
        forbid_cpu0_run=1;
        scheduler_usage_thread_locked(task,&usage);
        assert(usage.user_ns==100 && usage.kernel_ns==200 && accounting_cpu1_locks==before);
        task->cpu=&cpus[1];
        scheduler_usage_thread_locked(task,&usage);
        assert(usage.user_ns==100 && usage.kernel_ns==200 && accounting_cpu1_locks==before+1);
        forbid_cpu0_run=0;
    }
    *task=(struct kernel_task){0};
    puts("PASS user-return owner queues and local/remote task accounting lock scope");
}

int main(int argc,char **argv)
{
    if (argc==2 && !strcmp(argv[1],"--rt-balance-only")) {
        kernel_wait_domain_init();busy_rt_balance_cases();busy_rt_reschedule_cases();
        remote_rt_affinity();busy_rt_long_queue();local_fifo_cases();reservation_placement_cases();
#if BOAROS_MAX_CPUS >= 4
        busy_rt_concurrent_claim();
        busy_rt_new_predecessor();
        interrupt_cpu_handoff();
#endif
        return 0;
    }
    if(argc==2&&!strcmp(argv[1],"--fair-balance-only")) {
        kernel_wait_domain_init();ordinary_pull_affinity();ready_wait_migration();fair_long_queue();ordinary_busy_balance();
        fair_affinity_during_balance();fair_parallel_handoff();return 0;
    }
    if(argc==2&&!strcmp(argv[1],"--slice-only")) {kernel_wait_domain_init();ordinary_local_slice();return 0;}
    if (argc==2 && !strcmp(argv[1],"--deadline-only")) {
        kernel_wait_domain_init();posix_deadline_owner();remote_deadline_notification();return 0;
    }
    if (argc==2) {kernel_wait_domain_init();ordinary_local_park();return 0;}
    assert(!controlled_smp_main(0,0));
    current_service_locks();
    user_return_and_accounting();
    ordinary_local_park();
    local_fifo_cases();
    ordinary_local_claim();
    ordinary_local_wake();
    ordinary_idle_wake();
    posix_deadline_owner();
    remote_deadline_notification();
    monotonic_deadline_reindex();
    ordinary_wake_after_affinity_change();
    ordinary_pull();
    ordinary_pull_affinity();
    ordinary_local_slice();
    remote_fair_timer();
    ready_wait_migration();
    ordinary_busy_balance();
    fair_long_queue();
    fair_affinity_during_balance();
    fair_parallel_handoff();
    remote_rt_precedence();
    busy_rt_reschedule_cases();
    remote_rt_affinity();
    busy_rt_long_queue();
    reservation_placement_cases();
    scheduler = (struct kernel_scheduler){0};
    scheduler.rt_configuration.period_ns = 1000000000;
    scheduler.rt_configuration.runtime_ns = 950000000;
    for (unsigned i = 0; i < 2; i++) {
        kernel_cpu_initialize(&cpus[i], i ? 19 : 7, 0);
        cpus[i].logical_id = i;
        cpus[i].state = KERNEL_CPU_ONLINE;
        active = &cpus[i];
        idles[i] = (struct kernel_task){.state = KERNEL_THREAD_STATE_IDLE};
        idles[i].wait.on_cpu = 1;
        cpus[i].current = &idles[i];
        scheduler_cpu_initialize(active, &idles[i], 1);
    }
    active = &cpus[0];
#ifdef SOCKET_PROTOCOL_CASES
    kernel_cpu_set_boot_count(2);
    socket_protocol_cases();socket_shard_copy_cases();socket_shard_loopback_case();return 0;
#endif
    {
        struct kernel_task worker={.accounted=1,.cpu_mask=1,.state=KERNEL_THREAD_STATE_READY};
        struct kernel_task services[2];
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        for (unsigned i=0;i<2;i++) {
            services[i]=(struct kernel_task){.accounted=1,.cpu_mask=3,.arch.user_mode=1,
                .user_service=1,.state=KERNEL_THREAD_STATE_READY};
            ready_enqueue_locked(&services[i],0);
        }
        ready_enqueue_locked(&worker,0);
        struct kernel_task *eligible[] = {&services[0], &services[1], &worker};
        unsigned served = 0;
        for (unsigned i=0; i<3; ++i) {
            struct kernel_task *next=ready_best_locked();
            unsigned index=0;
            while (index<3 && eligible[index]!=next) ++index;
            assert(index<3 && !(served & (1U<<index)));
            served |= 1U<<index;
            ready_remove_locked(next);
            next->ready_node.fair.key += KERNEL_SCHED_WAKE_NS;
            ready_enqueue_locked(next,0);
        }
        ready_remove_locked(&worker);
        for (unsigned i=0;i<2;i++) ready_remove_locked(&services[i]);
        puts("PASS ordinary CPU0 services and their worker share the fair runqueue");
    }
    tasks[0] = (struct kernel_task){.accounted = 1, .cpu_mask = 2,
        .arch.user_mode = 1, .tid_owned=1, .tid=7, .state = KERNEL_THREAD_STATE_READY};
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        scheduler_user_service_set_locked(&tasks[0], 1);
        ready_enqueue_locked(&tasks[0], 0);
        assert(ready_best_locked() == &tasks[0]);
        assert(tasks[0].cpu_mask == 2); /* 临时服务资格不能改写请求affinity。 */
    }
    uint64_t mask;
    assert(!kernel_task_affinity_get(&tasks[0],0,&mask) && mask==2);
    assert(kernel_task_affinity_set(&tasks[0],0,4)==-22);
    active = &cpus[1];
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        assert(!ready_best_locked());
        scheduler_user_service_set_locked(&tasks[0], 0);
        assert(ready_best_locked() == &tasks[0]);
        selected[1] = scheduler_select_next_locked(active, active->current, 1);
        assert(selected[1] == &tasks[0]);
        kernel_wait_switch_finish_locked(&idles[1]);
        cpus[1].switch_previous = 0;
        scheduler_user_request_locked(&tasks[0]);
    }
    assert(tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        scheduler_signal_request_locked(&tasks[0]);
    }
    assert(kernel_scheduler_user_return_pending());
    assert(kernel_scheduler_take_signal_work());
    assert(!kernel_scheduler_take_signal_work() && (tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0));
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        scheduler_user_service_set_locked(&tasks[0], 1);
        tasks[0].state = KERNEL_THREAD_STATE_READY;
        tasks[0].wait.ready_pending = 1;
        selected[1] = scheduler_select_next_locked(active, &tasks[0], 1);
        assert(selected[1] == &idles[1]);
        assert(!tasks[0].ready_node.queued && tasks[0].wait.on_cpu);
    }
    active = &cpus[0];
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        assert(!ready_best_locked()); /* 旧栈尚未完成：另一核不能取得执行资格。 */
    }
    active = &cpus[1];
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        kernel_wait_switch_finish_locked(&tasks[0]);
        cpus[1].switch_previous = 0;
    }
    active = &cpus[0];
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        assert(ready_best_locked() == &tasks[0]);
        assert(tasks[0].ready_cpu==&cpus[0] && tasks[0].cpu_mask == 2);
    }
    /* 通知在CPU0消费旧位之后到达；恢复资格不能清掉这个新发布。 */
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain); scheduler_user_service_set_locked(&tasks[0],0); }
    active=&cpus[1];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(scheduler_select_next_locked(active,active->current,1)==&tasks[0]);
        kernel_wait_switch_finish_locked(&idles[1]); active->switch_previous=0;
    }
    kernel_scheduler_enter_user_service();
    assert(active==&cpus[0] && (tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0));
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain); scheduler_signal_request_locked(&tasks[0]); }
    kernel_scheduler_ack_user_service();
    assert(!(tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0) && kernel_scheduler_user_return_pending());
    assert(kernel_scheduler_take_signal_work() && !kernel_scheduler_user_return_pending());
    assert(!pthread_barrier_init(&gate,0,2)); pthread_t notifier;
    assert(!pthread_create(&notifier,0,late_service_notice,0));
    int barrier=pthread_barrier_wait(&gate);
    assert(!barrier || barrier==PTHREAD_BARRIER_SERIAL_THREAD);
    assert(!pthread_join(notifier,0)); pthread_barrier_destroy(&gate);
    kernel_scheduler_leave_user_service();
    assert(active==&cpus[1] && (tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0));
    kernel_scheduler_enter_user_service();
    assert(active==&cpus[0] && (tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0));
    kernel_scheduler_ack_user_service();
    assert(!(tasks[0].user_return_pending & KERNEL_USER_RETURN_CPU0));
    assert(active==&cpus[0] && active->current==&tasks[0] && tasks[0].user_service && tasks[0].cpu_mask==2);
    puts("PASS local signal notices and CPU0 requests consume only their own work, preserving concurrent publications");
    /* 实际任务临时服务不能把来源CPU的FIFO运行资格让给同级任务。 */
    assert(!kernel_sched_policy_set(&tasks[0].scheduling,KERNEL_SCHED_FIFO,40,0));
    kernel_scheduler_leave_user_service();
    assert(active==&cpus[1]);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      setup_task(1,2,40); tasks[1].arch.user_mode=1; }
    kernel_scheduler_enter_user_service();
    assert(active==&cpus[0]);
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain); assert(!ready_best_locked()); }
    active=&cpus[0];
    /* 更高实时用户可越过低优先级保留者；它也进入服务后，两份
     * 逻辑资格同时存活，来源核不能运行同级/低级等待者。 */
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      setup_task(2,2,60); tasks[2].arch.user_mode=1;
      assert(ready_best_locked()==&tasks[2]);
      assert(scheduler_select_next_locked(active,active->current,1)==&tasks[2]);
      kernel_wait_switch_finish_locked(&idles[1]); active->switch_previous=0;
      scheduler_user_service_set_locked(&tasks[2],1);
      assert(tasks[0].reservation_node.queued && tasks[2].reservation_node.queued);
      assert(!ready_best_locked());
      /* 模型手动完成CPU1->CPU0的机器尾部；生产finish结束旧栈owner。 */
      tasks[2].state=KERNEL_THREAD_STATE_READY; tasks[2].wait.ready_pending=1;
      assert(scheduler_select_next_locked(active,&tasks[2],1)==&idles[1]);
      kernel_wait_switch_finish_locked(&tasks[2]); active->switch_previous=0; }
    active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      /* 即使CPU0另有更高优先级USER任务，服务索引先接纳真实调用栈。 */
      setup_task(3,1,99); tasks[3].arch.user_mode=1;
      assert(ready_best_locked()==&tasks[2]);
      ready_remove_locked(&tasks[2]);
      scheduler_user_reservation_release_locked(&tasks[2]);
      assert(!tasks[2].reservation_node.queued && tasks[0].reservation_node.queued);
      scheduler_user_reservation_release_locked(&tasks[0]); }
    active=&cpus[1];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(ready_best_locked()==&tasks[1]);
      ready_remove_locked(&tasks[1]); ready_remove_locked(&tasks[3]);
      assert(!cpus[0].user_reservations.rt_first && !cpus[1].user_reservations.rt_first &&
             !scheduler.rt_services.rt_first && !kernel_sched_pick(&cpus[0].runqueue,1) && !kernel_sched_pick(&cpus[1].runqueue,1)); }
    active=&cpus[0];
    scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
    struct kernel_wait_token borrowed_token;
    assert(!kernel_wait_prepare(0,0,0,&borrowed_token));
    kernel_wait_task_pin(&tasks[0]);
    pthread_t borrower; assert(!pthread_create(&borrower,0,end_service_borrow,0));
    assert(!kernel_wait_finish(&borrowed_token));
    assert(!pthread_join(borrower,0) && quiesce_calls==1 && !tasks[0].wait.borrows);
    assert(!borrowed_token.task && kernel_wait_record_phase(&tasks[0].wait)==KERNEL_WAIT_FINISHED);
    active=&cpus[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      setup_task(3,2,60); tasks[3].arch.user_mode=1; tasks[3].magic=KERNEL_THREAD_MAGIC; }
    pthread_t stopper; assert(!pthread_create(&stopper,0,claim_during_stop,0));
    stop_armed=1; user_stop_case(&tasks[3]);
    assert(!pthread_join(stopper,0) && stop_claimed);
    assert(tasks[3].state==KERNEL_THREAD_STATE_RUNNING && tasks[3].wait.on_cpu);
    assert(tasks[3].signal_pending==(UINT64_C(1)<<18) && (tasks[3].user_return_pending & KERNEL_USER_RETURN_CPU0));
    assert(!tasks[3].ready_node.queued);
    active=&cpus[1];
    tasks[2]=(struct kernel_task){.magic=KERNEL_THREAD_MAGIC,.arch.user_mode=1,
        .state=KERNEL_THREAD_STATE_RUNNING,.accounted=1,.cpu_mask=1};
    assert(!kernel_sched_policy_set(&tasks[2].scheduling,KERNEL_SCHED_OTHER,0,0));
    user_signal_retarget_case(&tasks[3],&tasks[2]);
    active=&cpus[0];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_task *previous=active->current;
        assert(scheduler_select_next_locked(active,previous,1)==&tasks[2]);
        kernel_wait_switch_finish_locked(previous);active->switch_previous=0;
    }
    user_signal_take_retargeted(&tasks[2]);
    struct kernel_wait_token delivered={&tasks[2],kernel_wait_record_generation(&tasks[2].wait)};
    assert(!kernel_wait_finish(&delivered));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        tasks[2].state=KERNEL_THREAD_STATE_EXITED;
        assert(scheduler_select_next_locked(active,&tasks[2],1)!=&tasks[2]);
        kernel_wait_switch_finish_locked(&tasks[2]);active->switch_previous=0;
    }
    active=&cpus[1];cancel_stop_on_handoff=1;
    user_signal_stop_selection(&tasks[3]);
    assert(!cancel_stop_on_handoff && active==&cpus[1] && active->current==&tasks[3]);
    assert(!tasks[3].storage_borrows && !tasks[2].storage_borrows &&
           kernel_wait_record_phase(&tasks[2].wait)==KERNEL_WAIT_FINISHED &&
           kernel_wait_record_phase(&tasks[3].wait)==KERNEL_WAIT_FINISHED && !scheduler.stopped_head);
    puts("user SMP service eligibility and old-stack execution owner passed");
    return 0;
}
