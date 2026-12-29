/* Real pipe/MM/uaccess; only task execution and notification timing are modeled. */
#include <kernel/uaccess.h>
#include "../../kernel/sched/private.h"
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/async_io.h>
#include <string.h>
#include <stdlib.h>
extern _Thread_local uint64_t mm_test_context;
extern struct kernel_raw_lock kernel_wait_domain;
#define PIPE_SOURCE UINT64_C(0x100000)
#define PIPE_TARGET UINT64_C(0x400000)
static uint64_t pipe_context;
static unsigned char pipe_payload[16*16384+4096];
static unsigned pause_park,park_ready,resume_park,pause_copy,copy_ready,resume_copy,pause_read_copy;
static struct kernel_wait_queue *expected_queue;
static struct kernel_wait_token observed_token;
static struct kernel_vfs_mount *buffer_mount;
static struct kernel_open_file_description *buffer_owner;
enum kernel_scheduler_status __real_kernel_wait_park_and_finish(struct kernel_wait_token *,enum kernel_wait_wake_reason *);
enum kernel_scheduler_status __wrap_kernel_wait_park_and_finish(struct kernel_wait_token *token,enum kernel_wait_wake_reason *reason)
{
    if (kernel_cpu_current()->hardware_id==1 && __atomic_exchange_n(&pause_park,0,__ATOMIC_ACQ_REL)) {
        assert(!kernel_cpu_current()->raw_locks && !kernel_io_context_current()->locks);
        { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
          assert(expected_queue && expected_queue->registrations==1); }
        observed_token=*token;
        __atomic_store_n(&park_ready,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&resume_park,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return __real_kernel_wait_park_and_finish(token,reason);
}
enum kernel_uaccess_status __real_kernel_copy_from_user(struct kernel_mm *,void *,uint64_t,size_t,size_t *);
enum kernel_uaccess_status __wrap_kernel_copy_from_user(struct kernel_mm *mm,void *out,uint64_t address,size_t size,size_t *done)
{
    assert(!kernel_cpu_current()->raw_locks && "pipe copied user memory under raw lock");
    enum kernel_uaccess_status status=__real_kernel_copy_from_user(mm,out,address,size,done);
    if (kernel_cpu_current()->hardware_id==1 && __atomic_exchange_n(&pause_copy,0,__ATOMIC_ACQ_REL)) {
        assert(kernel_io_context_current()->locks && "selected fragment lacks copy ownership");
        __atomic_store_n(&copy_ready,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&resume_copy,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return status;
}
enum kernel_uaccess_status __real_kernel_copy_to_user(struct kernel_mm *,uint64_t,const void *,size_t,size_t *);
enum kernel_uaccess_status __wrap_kernel_copy_to_user(struct kernel_mm *mm,uint64_t address,const void *in,size_t size,size_t *done)
{
    assert(!kernel_cpu_current()->raw_locks && "pipe copied user memory under raw lock");
    enum kernel_uaccess_status status=__real_kernel_copy_to_user(mm,address,in,size,done);
    if(kernel_cpu_current()->hardware_id==1 && __atomic_exchange_n(&pause_read_copy,0,__ATOMIC_ACQ_REL)) {
        assert(kernel_io_context_current()->locks);
        __atomic_store_n(&copy_ready,1,__ATOMIC_RELEASE);
        while(!__atomic_load_n(&resume_copy,__ATOMIC_ACQUIRE))sched_yield();
    }
    return status;
}
static void pipe_bind(unsigned id,struct kernel_files *handle)
{
    mm_test_attach(id); mm_test_bind(&domain_mm); mm_test_bind_files(handle); mm_test_context=pipe_context;
}
static struct kernel_pipe *pipe_table(struct kernel_heap *heap)
{
    files=(struct kernel_files){0}; assert(!kernel_files_create(&files,heap));
    struct kernel_pipe *pipe=0; struct kernel_open_file_description *a=0,*b=0;
    assert(!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,1,0,&a));
    assert(!kernel_open_file_create_pipe(heap,pipe,2,0,&b));
    assert(!kernel_files_install_new_owned_at(&files,0,0,&a));
    assert(!kernel_files_install_new_owned_at(&files,1,0,&b));
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    return pipe;
}
struct pipe_actor { unsigned write,fd; uint64_t address,count; int64_t bytes; unsigned broken; };
static void *one_pipe_actor(void *argument)
{
    struct pipe_actor *actor=argument; pipe_bind(1,&views[1]);
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file=kernel_files_hold_fd(&views[1],actor->fd,&pin);
    assert(file);
    struct kernel_uaccess_iovec iov={actor->address,actor->count};
    if (actor->write) {
        struct kernel_pipe_result result;
        assert(!kernel_pipe_writev(file->pipe,&domain_mm,&iov,1,actor->count,kernel_open_file_flags(file),&result));
        actor->bytes=result.bytes; actor->broken=result.broken;
    } else assert(!kernel_pipe_readv(file->pipe,&domain_mm,&iov,1,actor->count,kernel_open_file_flags(file),&actor->bytes));
    kernel_files_pin_guard_release(&pin);
    assert(!kernel_files_release(&views[1]));
    mm_test_bind_files(0); mm_test_bind(0);
    return 0;
}
static void start_actor(struct pipe_actor *actor,pthread_t *thread)
{
    views[1]=(struct kernel_files){0}; assert(!kernel_files_acquire(&views[1],&files));
    park_ready=resume_park=copy_ready=resume_copy=0;
    assert(!pthread_create(thread,0,one_pipe_actor,actor));
}
static void pipe_boundary_cases(struct kernel_heap *heap)
{
    for (unsigned mode=0;mode<5;mode++) {
        pipe_bind(0,0); struct kernel_pipe *pipe=pipe_table(heap); mm_test_bind_files(&files);
        unsigned writing=mode==2 || mode==3;
        struct pipe_actor actor={.write=writing,.fd=writing?1:0,.address=writing?PIPE_SOURCE:PIPE_TARGET,
            .count=mode==3?KERNEL_PIPE_DEFAULT_CAPACITY+1:1};
        if (mode==2) {
            struct kernel_pipe_result fill;
            KERNEL_IRQ_SCOPE(irq);
            assert(!kernel_pipe_write_buffer(pipe,pipe_payload,KERNEL_PIPE_DEFAULT_CAPACITY,1,&fill) && fill.bytes==KERNEL_PIPE_DEFAULT_CAPACITY);
        }
        pause_park=1; expected_queue=actor.write?&pipe->write_queue:&pipe->read_queue;
        pthread_t thread; start_actor(&actor,&thread);
        while (!__atomic_load_n(&park_ready,__ATOMIC_ACQUIRE)) sched_yield();
        int64_t result;
        if (mode==0) {
            /* fd0 now names a different pipe, while the blocked operation owns its old OFD. */
            assert(!kernel_files_close(&files,0,&result) && !result);
            struct kernel_pipe *replacement=0; struct kernel_open_file_description *read=0;
            assert(!kernel_pipe_create(heap,&replacement));
            assert(!kernel_open_file_create_pipe(heap,replacement,1,0,&read));
            assert(!kernel_files_install_new_owned_at(&files,0,0,&read));
            KERNEL_IRQ_SCOPE(irq);
            struct kernel_pipe_result written;
            assert(!kernel_pipe_write_buffer(pipe,pipe_payload,1,1,&written) && written.bytes==1);
        } else if (mode==1) {
            assert(!kernel_files_close(&files,1,&result) && !result);
        } else if (mode==2) {
            struct kernel_uaccess_iovec iov={PIPE_TARGET,BOAROS_PAGE_SIZE};
            assert(!kernel_pipe_readv(pipe,&domain_mm,&iov,1,BOAROS_PAGE_SIZE,0,&result) && result==BOAROS_PAGE_SIZE);
        } else if (mode==3) {
            assert(!kernel_files_close(&files,0,&result) && !result);
        } else {
            assert(!kernel_wait_notify(&observed_token,KERNEL_WAIT_SIGNALLED));
        }
        __atomic_store_n(&resume_park,1,__ATOMIC_RELEASE);
        assert(!pthread_join(thread,0));
        if (mode==0) {
            unsigned char byte; size_t done;
            assert(actor.bytes==1 && !kernel_copy_from_user(&domain_mm,&byte,PIPE_TARGET,1,&done) && done==1 && byte==pipe_payload[0]);
        } else if (mode==1) assert(!actor.bytes);
        else if (mode==2) assert(actor.bytes==1 && !actor.broken);
        else if (mode==3) assert(actor.bytes==KERNEL_PIPE_DEFAULT_CAPACITY && actor.broken);
        else assert(actor.bytes==-KERNEL_ERESTARTSYS && !actor.broken && !signal_calls);
        assert(!kernel_files_release(&files));
    }
    /* A poll snapshot must progress while another CPU owns the copy mutex. */
    pipe_bind(0,0); struct kernel_pipe *pipe=pipe_table(heap); mm_test_bind_files(&files);
    struct pipe_actor actor={.write=1,.fd=1,.address=PIPE_SOURCE,.count=4096};
    pause_copy=1; pause_park=0;
    pthread_t thread; start_actor(&actor,&thread);
    while (!__atomic_load_n(&copy_ready,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!(kernel_pipe_poll(pipe,1,0,0)&KERNEL_POLLIN));
    assert(kernel_pipe_poll(pipe,2,0,0)&KERNEL_POLLOUT);
    __atomic_store_n(&resume_copy,1,__ATOMIC_RELEASE);
    assert(!pthread_join(thread,0) && actor.bytes==4096);
    assert(kernel_pipe_poll(pipe,1,0,0)&KERNEL_POLLIN);
    assert(!kernel_files_release(&files));
    puts("PASS pipe registration/park boundary: old FD identity, EOF, full write, partial EPIPE, signal and nonblocking poll");
}
static unsigned packet_seen[2][64];
static pthread_mutex_t packet_check=PTHREAD_MUTEX_INITIALIZER;
struct packet_actor { unsigned id,fd,writer,stream; };
static void *packet_actor(void *argument)
{
    struct packet_actor *actor=argument; pipe_bind(actor->id,&views[actor->id]);
    unsigned char packet[4096]; uint64_t address=actor->writer?
        PIPE_SOURCE+(uint64_t)actor->id*BOAROS_PAGE_SIZE:PIPE_TARGET+(uint64_t)actor->id*BOAROS_PAGE_SIZE;
    if (actor->writer) {
        for (unsigned n=0;n<64;n++) {
            memset(packet,(int)(0x40+actor->stream),sizeof(packet));
            packet[0]=(unsigned char)actor->stream; packet[1]=(unsigned char)n;
            size_t done; assert(!kernel_copy_to_user(&domain_mm,address,packet,sizeof(packet),&done) && done==sizeof(packet));
            KERNEL_FILES_PIN_SCOPE(pin); struct kernel_open_file_description *file=kernel_files_hold_fd(&views[actor->id],actor->fd,&pin);
            assert(file); struct kernel_uaccess_iovec iov={address,sizeof(packet)};
            struct kernel_pipe_result result;
            assert(!kernel_pipe_writev(file->pipe,&domain_mm,&iov,1,sizeof(packet),1,&result) && result.bytes==sizeof(packet) && !result.broken);
        }
    } else {
        for (;;) {
            KERNEL_FILES_PIN_SCOPE(pin); struct kernel_open_file_description *file=kernel_files_hold_fd(&views[actor->id],actor->fd,&pin);
            assert(file); struct kernel_uaccess_iovec iov={address,sizeof(packet)}; int64_t result;
            assert(!kernel_pipe_readv(file->pipe,&domain_mm,&iov,1,sizeof(packet),0,&result));
            if (!result) break;
            assert(result==sizeof(packet));
            size_t done; assert(!kernel_copy_from_user(&domain_mm,packet,address,sizeof(packet),&done) && done==sizeof(packet));
            assert(packet[0]<2 && packet[1]<64);
            for (unsigned i=2;i<sizeof(packet);i++) assert(packet[i]==0x40+packet[0]);
            assert(!pthread_mutex_lock(&packet_check));
            assert(!packet_seen[packet[0]][packet[1]]++);
            assert(!pthread_mutex_unlock(&packet_check));
        }
    }
    int64_t result; assert(!kernel_files_close(&views[actor->id],actor->fd,&result) && !result);
    assert(!kernel_files_release(&views[actor->id]));
    mm_test_bind_files(0); mm_test_bind(0);
    return 0;
}
static void pipe_packet_case(struct kernel_heap *heap,unsigned actors)
{
    pipe_bind(0,0); pipe_table(heap); mm_test_bind_files(&files);
    memset(packet_seen,0,sizeof(packet_seen)); pause_park=pause_copy=0;
    struct packet_actor arguments[4]; pthread_t threads[4]; unsigned writers=actors/2;
    for (unsigned i=0;i<actors;i++) {
        arguments[i]=(struct packet_actor){.id=i,.writer=i<writers,.stream=i};
        int64_t fd; assert(!kernel_files_dup(&files,i<writers?1:0,&fd) && fd>=2);
        arguments[i].fd=(unsigned)fd;
        views[i]=(struct kernel_files){0}; assert(!kernel_files_acquire(&views[i],&files));
    }
    int64_t result;
    assert(!kernel_files_close(&files,0,&result) && !result);
    assert(!kernel_files_close(&files,1,&result) && !result);
    for (unsigned i=0;i<actors;i++) assert(!pthread_create(&threads[i],0,packet_actor,&arguments[i]));
    for (unsigned i=0;i<actors;i++) assert(!pthread_join(threads[i],0));
    for (unsigned w=0;w<writers;w++) for (unsigned n=0;n<64;n++) assert(packet_seen[w][n]==1);
    struct kernel_files_statistics stats; kernel_files_get_statistics(&files,&stats);
    assert(!stats.current_open_fds && !kernel_files_release(&files));
    printf("PASS %u threads: PIPE_BUF packets isolated, ring wraps, EOF without retained endpoint owners\n",actors);
}
static void pipe_geometry_case(struct kernel_heap *heap)
{
    pipe_bind(0,0); struct kernel_pipe *pipe=pipe_table(heap); mm_test_bind_files(&files);
    for (unsigned n=4095;n<=4097;n++) {
        struct kernel_uaccess_iovec source[2]={{PIPE_SOURCE,n/2},{PIPE_SOURCE+n/2,n-n/2}};
        struct kernel_uaccess_iovec target[2]={{PIPE_TARGET,n/3},{PIPE_TARGET+n/3,n-n/3}};
        struct kernel_pipe_result result; int64_t bytes;
        assert(!kernel_pipe_writev(pipe,&domain_mm,source,2,n,1,&result) && result.bytes==n && !result.broken);
        assert(!kernel_pipe_readv(pipe,&domain_mm,target,2,n,0,&bytes) && bytes==n);
        size_t done;
        assert(!kernel_copy_from_user(&domain_mm,pipe_payload,PIPE_TARGET,n,&done) && done==n);
        for (unsigned i=0;i<n;i++) assert(pipe_payload[i]==0x71);
    }
    /* sendfile来源占独立片段，不能并入后继user write的可合并尾片段。 */
    struct kernel_pipe_result provenance;
    for (unsigned i=0;i<16;i++)
        assert(!kernel_pipe_write_buffer(pipe,"S",1,1|KERNEL_PIPE_NONBLOCK,&provenance) && provenance.bytes==1);
    struct kernel_uaccess_iovec one_read={PIPE_TARGET,1}, user_write={PIPE_SOURCE,3};
    int64_t consumed;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&one_read,1,1,0,&consumed) && consumed==1);
    assert(!kernel_pipe_writev(pipe,&domain_mm,&user_write,1,3,1,&provenance) && provenance.bytes==3);
    assert(!kernel_pipe_write_buffer(pipe,"S",1,1|KERNEL_PIPE_NONBLOCK,&provenance) &&
        provenance.bytes==-KERNEL_EAGAIN);
    assert(!kernel_files_release(&files));
    pipe_bind(0,0); pipe=pipe_table(heap); mm_test_bind_files(&files);
    assert(!kernel_mm_mprotect(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,0));
    struct kernel_uaccess_iovec broken={PIPE_SOURCE+BOAROS_PAGE_SIZE-16,32};
    struct kernel_pipe_result result;
    assert(!kernel_pipe_writev(pipe,&domain_mm,&broken,1,32,1,&result) && result.bytes==-KERNEL_EFAULT && !result.broken);
    assert(!(kernel_pipe_poll(pipe,1,0,0)&KERNEL_POLLIN));
    assert(!kernel_mm_mprotect(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    struct kernel_uaccess_iovec valid={PIPE_SOURCE,1},target_byte={PIPE_TARGET,1};
    assert(!kernel_pipe_writev(pipe,&domain_mm,&valid,1,1,1,&result) && result.bytes==1);
    assert(!kernel_mm_mprotect(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,0));
    assert(!kernel_pipe_writev(pipe,&domain_mm,&broken,1,32,1,&result) && result.bytes==-KERNEL_EFAULT);
    int64_t old_byte;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target_byte,1,1,0,&old_byte) && old_byte==1);
    assert(!kernel_mm_mprotect(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(!kernel_files_release(&files));
    pipe_bind(0,0); pipe=pipe_table(heap); mm_test_bind_files(&files);
    struct pipe_actor actor={.write=1,.fd=1,.address=PIPE_SOURCE,.count=BOAROS_PAGE_SIZE+16};
    pause_copy=1; pause_park=0; pthread_t thread; start_actor(&actor,&thread);
    while (!__atomic_load_n(&copy_ready,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_mm_munmap(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE));
    __atomic_store_n(&resume_copy,1,__ATOMIC_RELEASE);
    assert(!pthread_join(thread,0) && actor.bytes==BOAROS_PAGE_SIZE && !actor.broken);
    uint64_t restored;
    assert(!kernel_mm_mmap_anonymous(&domain_mm,PIPE_SOURCE+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&restored));
    assert(!kernel_files_release(&files));
    puts("PASS pipe 4095/4096/4097 vectored geometry, unreadable fragment rollback and munmap after copied prefix");
}

static void pipe_tmpfs_buffer_case(struct kernel_heap *heap)
{
    mm_test_bind_files(0); mm_test_bind(0);
    int error;
    assert(!kernel_tmpfs_create(heap,0,"",&buffer_mount));
    assert(!kernel_open_file_create_mode(heap,buffer_mount,"/buffers",0600,&buffer_owner,&error) && !error);
    buffer_owner->open_flags=2; /* 私有构造期设置访问方向，发布后只改status位。 */
    assert(!kernel_vfs_ftruncate(&buffer_owner->file,2*BOAROS_PAGE_SIZE));
    struct kernel_open_file_description *source=buffer_owner;
    assert(!kernel_open_file_acquire(source));
    pipe_bind(0,0);
    uint64_t address;
    assert(!kernel_mm_mmap_file_private(&domain_mm,&source,0x800000,2*BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_SHARED|KERNEL_MM_MAP_FIXED_NOREPLACE,
        &address) && !source);
    pipe_table(heap); mm_test_bind_files(&files);
    pause_copy=0; pause_park=1;
    struct pipe_actor actor={.fd=0,.address=address+BOAROS_PAGE_SIZE,.count=4096};
    expected_queue=&files.record->slots[0].description->pipe->read_queue;
    pthread_t thread; start_actor(&actor,&thread);
    while (!__atomic_load_n(&park_ready,__ATOMIC_ACQUIRE)) sched_yield();
    size_t copied;
    assert(!kernel_copy_to_user(&domain_mm,address,pipe_payload,4096,&copied) && copied==4096);
    struct kernel_uaccess_iovec input={address,4096};
    struct kernel_pipe_result result;
    assert(!kernel_pipe_writev(files.record->slots[1].description->pipe,&domain_mm,&input,1,4096,1,&result) && result.bytes==4096);
    __atomic_store_n(&resume_park,1,__ATOMIC_RELEASE);
    assert(!pthread_join(thread,0) && actor.bytes==4096);
    assert(!kernel_copy_from_user(&domain_mm,pipe_payload,address+BOAROS_PAGE_SIZE,4096,&copied) && copied==4096);
    for (unsigned i=0;i<4096;i++) assert(pipe_payload[i]==0x71);
    assert(!kernel_files_release(&files) && !kernel_mm_munmap(&domain_mm,address,2*BOAROS_PAGE_SIZE));
    puts("PASS cross-CPU pipe copy faults real tmpfs source/destination and returns exact contents");
}

extern unsigned mm_test_parked(unsigned id);
static unsigned overlap_read_done;
static void *overlap_reader(void *argument)
{
    struct pipe_actor *actor=argument;pipe_bind(2,&views[2]);
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file=kernel_files_hold_fd(&views[2],0,&pin);
    assert(file);
    uint64_t count=actor->count?actor->count:BOAROS_PAGE_SIZE;
    struct kernel_uaccess_iovec target={PIPE_TARGET,count};
    assert(!kernel_pipe_readv(file->pipe,&domain_mm,&target,1,count,0,&actor->bytes));
    kernel_files_pin_guard_release(&pin);
    assert(!kernel_files_release(&views[2]));
    mm_test_bind_files(0);mm_test_bind(0);
    __atomic_store_n(&overlap_read_done,1,__ATOMIC_RELEASE);
    return 0;
}
#if PHYSICAL_PAGE_PIPE_CACHES
static unsigned cache_translations;
static kernel_heap_physical_address_fn translate_pipe_page;
static int count_pipe_translation(const void *page,uint64_t *physical)
{
    ++cache_translations;
    return translate_pipe_page(page,physical);
}
#endif
static void pipe_page_ownership_case(struct kernel_heap *heap)
{
    pipe_bind(0,0);
    struct kernel_heap_statistics before_heap,after_heap;
    kernel_heap_get_statistics(heap,&before_heap);
    uint64_t before=physical_page_available(heap->page_allocator);
    struct kernel_pipe *empty=0;assert(!kernel_pipe_create(heap,&empty));
    kernel_heap_get_statistics(heap,&after_heap);
    assert(before-physical_page_available(heap->page_allocator)==after_heap.current_pages-before_heap.current_pages);
    assert(!kernel_pipe_destroy_unowned(empty));
#if PHYSICAL_PAGE_PIPE_CACHES
    translate_pipe_page=heap->physical_address;
    heap->physical_address=count_pipe_translation;
#endif
    struct kernel_pipe *pipe=pipe_table(heap);mm_test_bind_files(&files);
#if PHYSICAL_PAGE_PIPE_CACHES
    heap->physical_address=translate_pipe_page;
    cache_translations=0;
#endif
    size_t copied;unsigned char marker=0;
    assert(!kernel_copy_to_user(&domain_mm,PIPE_TARGET,&marker,1,&copied) && copied==1);
    before=physical_page_available(heap->page_allocator);
    struct kernel_pipe_result write;
    assert(!kernel_pipe_write_buffer(pipe,"x",1,1,&write) && write.bytes==1);
    assert(physical_page_available(heap->page_allocator)==before-1);
    uint64_t physical;
    assert(heap->physical_address(pipe->buffers[pipe->head].page,&physical));
    struct kernel_uaccess_iovec target={PIPE_TARGET,1};int64_t bytes;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,0,&bytes) && bytes==1);
#if PHYSICAL_PAGE_PIPE_CACHES
    assert(pipe->spare.page && !cache_translations);
#endif
    assert(physical_page_available(heap->page_allocator)==before-1);
    measured_pipe_metadata=kernel_pipe_metadata_lock(pipe);
    pipe_metadata_acquisitions=0;
    assert(!kernel_pipe_write_buffer(pipe,"y",1,1,&write) && write.bytes==1);
    assert(pipe_metadata_acquisitions==2 &&
        "The recycled page needs one acquisition for reservation and one for publication");
    measured_pipe_metadata=NULL;
    uint64_t reused;
    assert(heap->physical_address(pipe->buffers[pipe->head].page,&reused) && reused==physical);
    struct kernel_pipe_read_borrow borrow={0};
    measured_pipe_metadata=kernel_pipe_metadata_lock(pipe);
    pipe_metadata_acquisitions=0;
    assert(kernel_pipe_read_begin(pipe,1,0,&borrow)==1);
    const void *data;
    size_t count;
    kernel_pipe_read_fragment(&borrow,0,&data,&count);
    assert(count==1 && *(const char *)data=='y');
    kernel_pipe_read_finish(&borrow,1);
    assert(pipe_metadata_acquisitions==2 &&
        "The uncontended reservation and consumption each need one metadata acquisition");
    measured_pipe_metadata=NULL;
    struct physical_page_allocator *allocator=heap->page_allocator;
    uint64_t available=physical_page_available(allocator);
    assert(available==before-1);
#if PHYSICAL_PAGE_PIPE_CACHES
    assert(!cache_translations);
#endif
    uint64_t *held=calloc(available,sizeof(*held));
    assert(held);
    for (uint64_t i=0;i<available;i++) assert(!physical_page_allocate_order_nosleep(allocator,0,&held[i]));
    assert(!physical_page_available(allocator));
    assert(!physical_page_allocate_order_nosleep(allocator,0,&reused) && reused==physical);
#if PHYSICAL_PAGE_PIPE_CACHES
    assert(!pipe->spare.page && cache_translations==1);
#endif
    assert(!physical_page_release(allocator,reused));
    for (uint64_t i=0;i<available;i++) assert(!physical_page_release(allocator,held[i]));
    free(held);
    assert(physical_page_available(allocator)==before);
    assert(!kernel_pipe_write_buffer(pipe,"z",1,1,&write) && write.bytes==1);
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,0,&bytes) && bytes==1);
    assert(physical_page_available(allocator)==before-1);
    assert(!kernel_files_release(&files));
    assert(physical_page_available(allocator)>=before);
#if PHYSICAL_PAGE_PIPE_CACHES
    assert(cache_translations==2);
#endif
    puts("PASS pipe first fragment: one lock per read phase, reused payload, allocator pressure and close drained");
}
static void pipe_copy_overlap_case(struct kernel_heap *heap)
{
    pipe_bind(0,0);struct kernel_pipe *pipe=pipe_table(heap);mm_test_bind_files(&files);
    struct kernel_pipe_result fill;
    assert(!kernel_pipe_write_buffer(pipe,pipe_payload,BOAROS_PAGE_SIZE,1,&fill) && fill.bytes==BOAROS_PAGE_SIZE);
    struct pipe_actor writer={.write=1,.fd=1,.address=PIPE_SOURCE,.count=1},reader={0};
    pause_copy=1;pause_park=0;pthread_t producer,consumer;start_actor(&writer,&producer);
    while (!__atomic_load_n(&copy_ready,__ATOMIC_ACQUIRE)) sched_yield();
    views[2]=(struct kernel_files){0};assert(!kernel_files_acquire(&views[2],&files));
    overlap_read_done=0;unsigned parked=mm_test_parked(2);
    assert(!pthread_create(&consumer,0,overlap_reader,&reader));
    while (!__atomic_load_n(&overlap_read_done,__ATOMIC_ACQUIRE) && mm_test_parked(2)==parked) sched_yield();
    assert(__atomic_load_n(&overlap_read_done,__ATOMIC_ACQUIRE) && reader.bytes==BOAROS_PAGE_SIZE);
    __atomic_store_n(&resume_copy,1,__ATOMIC_RELEASE);
    assert(!pthread_join(producer,0) && !pthread_join(consumer,0) && writer.bytes==1);
    struct kernel_uaccess_iovec target={PIPE_TARGET,1};int64_t bytes;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,0,&bytes) && bytes==1);
    assert(!kernel_files_release(&files));
    puts("PASS pipe independent head/tail copy: reader completes while tail writer is paused before publication");
}

static void pipe_merge_copy_case(struct kernel_heap *heap)
{
    pipe_bind(0,0);struct kernel_pipe *pipe=pipe_table(heap);mm_test_bind_files(&files);
    struct kernel_uaccess_iovec source={PIPE_SOURCE,32};struct kernel_pipe_result fill;
    assert(!kernel_pipe_writev(pipe,&domain_mm,&source,1,32,1,&fill) && fill.bytes==32);
    struct pipe_actor writer={.write=1,.fd=1,.address=PIPE_SOURCE,.count=1},reader={.count=32};
    pause_copy=1;pause_park=0;pthread_t producer,consumer;start_actor(&writer,&producer);
    while (!__atomic_load_n(&copy_ready,__ATOMIC_ACQUIRE)) sched_yield();
    views[2]=(struct kernel_files){0};assert(!kernel_files_acquire(&views[2],&files));
    overlap_read_done=0;unsigned parked=mm_test_parked(2);
    assert(!pthread_create(&consumer,0,overlap_reader,&reader));
    while (!__atomic_load_n(&overlap_read_done,__ATOMIC_ACQUIRE) && mm_test_parked(2)==parked) sched_yield();
    assert(!__atomic_load_n(&overlap_read_done,__ATOMIC_ACQUIRE) && mm_test_parked(2)>parked);
    __atomic_store_n(&resume_copy,1,__ATOMIC_RELEASE);
    assert(!pthread_join(producer,0) && !pthread_join(consumer,0) && writer.bytes==1 && reader.bytes==32);
    struct kernel_uaccess_iovec target={PIPE_TARGET,1};int64_t bytes;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,0,&bytes) && bytes==1);
    assert(!kernel_files_release(&files));
    puts("PASS pipe same-page merge: reader waits actual writer qualification before consuming/freeing tail");
}

static void user_pipe_last_close(struct kernel_heap *heap)
{
    pipe_bind(0,0);pipe_table(heap);mm_test_bind_files(&files);
    pipe_bind(1,&files);struct kernel_task *task=kernel_task_current();
    assert(task);task->arch.user_mode=1;
    int64_t result;
    assert(!kernel_files_close(&files,0,&result)&&!result);
    assert(!kernel_files_close(&files,1,&result)&&!result);
    task->arch.user_mode=0;
    assert(!kernel_files_release(&files));pipe_bind(0,0);
    puts("PASS ordinary user last pipe close on CPU1: endpoint notification and final owner returned locally");
}

#include "pipe_capacity_cases.h"
static uint64_t splice_oom_address;
enum kernel_mm_status __real_kernel_mm_resolve_user_fault(struct kernel_mm *,uint64_t,uint32_t);
enum kernel_mm_status __wrap_kernel_mm_resolve_user_fault(struct kernel_mm *mm,uint64_t address,uint32_t access)
{
    if(splice_oom_address && (address&~BOAROS_PAGE_MASK)==splice_oom_address)return KERNEL_MM_STATUS_NO_MEMORY;
    return __real_kernel_mm_resolve_user_fault(mm,address,access);
}
enum kernel_mm_status __real_kernel_mm_resolve_user_pin(struct kernel_mm *,uint64_t,uint32_t,struct kernel_mm_user_pin *);
enum kernel_mm_status __wrap_kernel_mm_resolve_user_pin(struct kernel_mm *mm,uint64_t address,uint32_t access,struct kernel_mm_user_pin *pin)
{
    if(splice_oom_address && (address&~BOAROS_PAGE_MASK)==splice_oom_address)return KERNEL_MM_STATUS_NO_MEMORY;
    return __real_kernel_mm_resolve_user_pin(mm,address,access,pin);
}

struct pipe_link_actor {struct kernel_pipe *in,*out;unsigned id;int64_t result;pthread_barrier_t *start;};
static void *pipe_link_thread(void *argument)
{
    struct pipe_link_actor *actor=argument;pipe_bind(actor->id,0);
    pthread_barrier_wait(actor->start);unsigned broken=0;
    actor->result=kernel_pipe_link(actor->in,actor->out,32,0,1,&broken);assert(!broken);
    mm_test_bind(0);mm_test_context=0;return 0;
}
static void pipe_splice_pages_case(struct kernel_heap *heap)
{
    struct kernel_pipe *a=0,*b=0;
    assert(!kernel_pipe_create(heap,&a) && !kernel_pipe_create(heap,&b) &&
        !kernel_pipe_acquire_endpoint(a,KERNEL_PIPE_ENDPOINT_BOTH) && !kernel_pipe_acquire_endpoint(b,KERNEL_PIPE_ENDPOINT_BOTH));
    unsigned char *bytes=malloc(BOAROS_PAGE_SIZE);assert(bytes);memset(bytes,0xa1,BOAROS_PAGE_SIZE);
    struct kernel_pipe_result wrote;assert(!kernel_pipe_write_buffer(a,bytes,BOAROS_PAGE_SIZE,1,&wrote) && wrote.bytes==BOAROS_PAGE_SIZE);
    uint64_t physical;uint32_t references;
    assert(heap->physical_address(a->buffers[a->head].page,&physical) &&
        !physical_page_reference_count(heap->page_allocator,physical,&references) && references==1);
    unsigned broken=0;
    assert(kernel_pipe_link(a,b,17,0,0,&broken)==17 && !broken &&
        a->buffers[a->head].page==b->buffers[b->head].page && !b->buffers[b->head].can_merge &&
        !physical_page_reference_count(heap->page_allocator,physical,&references) && references==2);
    struct kernel_uaccess_iovec out={PIPE_TARGET,BOAROS_PAGE_SIZE};int64_t got;size_t done;
    assert(!kernel_pipe_readv(a,&domain_mm,&out,1,BOAROS_PAGE_SIZE,0,&got) && got==BOAROS_PAGE_SIZE &&
        !physical_page_reference_count(heap->page_allocator,physical,&references) && references==1);
    uint64_t free_before=physical_page_available(heap->page_allocator);
    assert(!kernel_pipe_readv(b,&domain_mm,&out,1,17,0,&got) && got==17 &&
        physical_page_available(heap->page_allocator)==free_before+1);
    uint64_t address;
    assert(!kernel_mm_mmap_anonymous(&domain_mm,PIPE_SOURCE+32*BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
    splice_oom_address=address;
    struct kernel_uaccess_iovec missing={address,1};
    assert(kernel_pipe_vmsplice(a,&domain_mm,&missing,1,1,0,&broken)==-KERNEL_ENOMEM && !broken && !a->bytes);
    struct kernel_uaccess_iovec prefix[]={{PIPE_SOURCE,19},{address,1}};
    assert(kernel_pipe_vmsplice(a,&domain_mm,prefix,2,20,0,&broken)==19 && !broken);
    assert(!kernel_pipe_readv(a,&domain_mm,&out,1,19,0,&got) && got==19);
    splice_oom_address=0;assert(!kernel_mm_munmap(&domain_mm,address,BOAROS_PAGE_SIZE));
    struct kernel_mm_user_pin pin={0};assert(!kernel_mm_pin_user_page(&domain_mm,PIPE_SOURCE,KERNEL_MM_READ,&pin));
    physical=pin.physical_address;void *source=pin.page;kernel_mm_unpin_user_page(&pin);
    assert(!physical_page_reference_count(heap->page_allocator,physical,&references));uint32_t original=references;
    struct kernel_uaccess_iovec from={PIPE_SOURCE+7,19};
    assert(kernel_pipe_vmsplice(a,&domain_mm,&from,1,19,0,&broken)==19 && !broken &&
        a->buffers[a->head].page==source && a->buffers[a->head].offset==7 && !a->buffers[a->head].can_merge &&
        !physical_page_reference_count(heap->page_allocator,physical,&references) && references==original+1);
    assert(!kernel_pipe_readv(a,&domain_mm,&out,1,19,0,&got) && got==19 &&
        !physical_page_reference_count(heap->page_allocator,physical,&references) && references==original);
    assert(!kernel_pipe_write_buffer(a,bytes,BOAROS_PAGE_SIZE,1,&wrote) && wrote.bytes==BOAROS_PAGE_SIZE);
    memset(bytes,0xb2,BOAROS_PAGE_SIZE);assert(!kernel_pipe_write_buffer(b,bytes,BOAROS_PAGE_SIZE,1,&wrote) && wrote.bytes==BOAROS_PAGE_SIZE);
    pthread_barrier_t start;assert(!pthread_barrier_init(&start,0,3));pthread_t tasks[2];
    struct pipe_link_actor actors[]={{a,b,1,0,&start},{b,a,2,0,&start}};
    for(unsigned i=0;i<2;i++)assert(!pthread_create(&tasks[i],0,pipe_link_thread,&actors[i]));
    pthread_barrier_wait(&start);
    for(unsigned i=0;i<2;i++)assert(!pthread_join(tasks[i],0) && actors[i].result==32);
    assert(!pthread_barrier_destroy(&start));
    for(unsigned side=0;side<2;side++) {
        assert(!kernel_pipe_readv(side?b:a,&domain_mm,&out,1,BOAROS_PAGE_SIZE,0,&got) && got==BOAROS_PAGE_SIZE &&
            !kernel_copy_from_user(&domain_mm,bytes,PIPE_TARGET,BOAROS_PAGE_SIZE,&done) && done==BOAROS_PAGE_SIZE);
        for(unsigned i=0;i<BOAROS_PAGE_SIZE;i++)assert(bytes[i]==(i<BOAROS_PAGE_SIZE-32?(side?0xb2:0xa1):(side?0xa1:0xb2)));
    }
    assert(!kernel_pipe_release_endpoint(a,KERNEL_PIPE_ENDPOINT_BOTH) && !kernel_pipe_release_endpoint(b,KERNEL_PIPE_ENDPOINT_BOTH));
    free(bytes);puts("PASS splice pages: real shared references, user-page loans, last release and simultaneous reverse transfers");
}
static unsigned pipe_async_inputs,pipe_async_outputs;
static void pipe_async_observer(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    (void)node;assert(!kernel_cpu_current()->raw_locks && reason==KERNEL_WAIT_WOKEN);
    if (event==KERNEL_ASYNC_POLL_IN) pipe_async_inputs++;
    else {assert(event==KERNEL_ASYNC_POLL_OUT);pipe_async_outputs++;}
}
static void pipe_writer_wake(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    assert(reason==KERNEL_WAIT_WOKEN && !event && !kernel_cpu_current()->raw_locks);
    (*(unsigned *)node->context)++;
}
static void pipe_async_cadence(struct kernel_heap *heap)
{
    pipe_bind(0,0);struct kernel_pipe *pipe=pipe_table(heap);mm_test_bind_files(&files);
    struct kernel_wait_node observer={0};kernel_wait_node_init_callback(&observer,pipe_async_observer,NULL);
    kernel_wait_queue_add(&pipe->async_events,&observer);
    struct kernel_pipe_result written;size_t count=3*BOAROS_PAGE_SIZE+13;
    assert(!kernel_pipe_write_buffer(pipe,pipe_payload,count,1,&written) && written.bytes==(int64_t)count);
    assert(pipe_async_inputs==1 && !pipe_async_outputs);
    struct kernel_uaccess_iovec target={PIPE_TARGET,count};int64_t got;
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,count,0,&got) && got==(int64_t)count);
    assert(pipe_async_inputs==1 && pipe_async_outputs==1);
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,KERNEL_PIPE_NONBLOCK,&got) && got==-KERNEL_EAGAIN);
    assert(pipe_async_outputs==2);
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,0,0,&got) && !got);
    assert(!kernel_pipe_write_buffer(pipe,pipe_payload,0,1,&written) && !written.bytes);
    assert(pipe_async_inputs==1 && pipe_async_outputs==2);
    assert(kernel_pipe_capacity(pipe,1031,BOAROS_PAGE_SIZE)==BOAROS_PAGE_SIZE);
    unsigned wakes=0;struct kernel_wait_node writer={0};
    kernel_wait_node_init_callback(&writer,pipe_writer_wake,&wakes);
    kernel_wait_queue_add(&pipe->write_queue,&writer);
    assert(!kernel_pipe_write_buffer(pipe,pipe_payload,4,1,&written) && written.bytes==4);
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,1,0,&got) && got==1 && !wakes);
    assert(!kernel_pipe_readv(pipe,&domain_mm,&target,1,3,0,&got) && got==3 && wakes==1);
    assert(!kernel_wait_node_remove_sync(&writer) && pipe_async_inputs==2 && pipe_async_outputs==4);
    assert(!kernel_files_close(&files,1,&got) && !got);
    assert(pipe_async_inputs==3 && pipe_async_outputs==5);
    assert(!kernel_wait_node_remove_sync(&observer) && !kernel_files_release(&files));
    puts("PASS pipe async cadence: one multi-page write, completed/empty reads, zero-count and last-writer directions");
}
static void pipe_cases(struct kernel_heap *heap)
{
    uint64_t address;
    assert(!kernel_mm_context(&domain_mm,&pipe_context)); mm_test_context=pipe_context; mm_test_bind(&domain_mm);
    assert(!kernel_mm_mmap_anonymous(&domain_mm,PIPE_SOURCE,17*BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
    assert(!kernel_mm_mmap_anonymous(&domain_mm,PIPE_TARGET,17*BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
    memset(pipe_payload,0x71,sizeof(pipe_payload)); size_t done;
    assert(!kernel_copy_to_user(&domain_mm,PIPE_SOURCE,pipe_payload,KERNEL_PIPE_DEFAULT_CAPACITY+1,&done) && done==KERNEL_PIPE_DEFAULT_CAPACITY+1);
    pipe_capacity_case(heap);pipe_capacity_merge_case(heap);pipe_capacity_copy_case(heap);
    pipe_capacity_wake_case(heap);pipe_capacity_quota_case(heap);
    pipe_async_cadence(heap);
    pipe_splice_pages_case(heap);
    pipe_page_ownership_case(heap);pipe_copy_overlap_case(heap);pipe_merge_copy_case(heap);
    pipe_boundary_cases(heap); pipe_geometry_case(heap); pipe_tmpfs_buffer_case(heap);user_pipe_last_close(heap);
    pipe_packet_case(heap,2); pipe_packet_case(heap,4);
    mm_test_bind_files(0); mm_test_bind(0); mm_test_context=0;
}
